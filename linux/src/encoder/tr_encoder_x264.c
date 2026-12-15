#include "tr_encoder.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <x264.h>

/*
 * Software H.264 fallback for hosts without NVENC or VA-API. Quality-targeted (CRF) and capped
 * by VBV at the congestion controller's bitrate, so a still desktop costs almost nothing.
 */
enum {
    X264_CRF_VALUE    = 21,
    X264_MAX_THREADS  = 4,
    X264_MIN_VBV_KBIT = 64,
};

typedef struct {
    x264_t        *h;
    x264_param_t   param;
    x264_picture_t pic;
    bool           pic_ready;
    uint32_t       width;  /* requested size; coded size is rounded down to even */
    uint32_t       height;
    int64_t        next_pts;
    bool           first_frame;

    uint8_t  *scale_buf;
    uint32_t *scale_x; /* per output column: source column << 8 | weight */

    tr_packet_cb on_pkt;
    void        *userdata;
} tr_x264_ctx_t;

void tr_x264_destroy(void *ctx_ptr);

static double mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static void apply_bitrate(x264_param_t *p, uint32_t bitrate_bps) {
    int kbps = (int)(bitrate_bps / 1000u);
    if (kbps < 100) kbps = 100;
    int vbv = kbps / 4;
    p->rc.i_vbv_max_bitrate = kbps;
    p->rc.i_vbv_buffer_size = vbv < X264_MIN_VBV_KBIT ? X264_MIN_VBV_KBIT : vbv;
}

void *tr_x264_create(const tr_encoder_cfg_t *cfg, tr_packet_cb on_pkt, void *userdata) {
    if (!cfg || !on_pkt || cfg->codec != TR_CODEC_H264 || cfg->width < 2 || cfg->height < 2) {
        return NULL;
    }
    tr_x264_ctx_t *enc = (tr_x264_ctx_t *)calloc(1, sizeof(*enc));
    if (!enc) {
        return NULL;
    }
    enc->width = cfg->width;
    enc->height = cfg->height;
    enc->first_frame = true;
    enc->on_pkt = on_pkt;
    enc->userdata = userdata;

    x264_param_t *p = &enc->param;
    if (x264_param_default_preset(p, "veryfast", "zerolatency") < 0) {
        free(enc);
        return NULL;
    }
    long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    int threads = cpus > 1 ? (int)(cpus / 2) : 1;
    p->i_threads = threads > X264_MAX_THREADS ? X264_MAX_THREADS : threads;
    p->b_sliced_threads = p->i_threads > 1;
    p->i_log_level = X264_LOG_ERROR;
    p->i_width = (int)(cfg->width & ~1u);
    p->i_height = (int)(cfg->height & ~1u);
    p->i_csp = X264_CSP_I420;
    p->i_fps_num = cfg->fps > 0 ? cfg->fps : 60;
    p->i_fps_den = 1;
    p->b_vfr_input = 0;
    /* Keyframes only on request: the receiver asks for one after loss. */
    p->i_keyint_max = X264_KEYINT_MAX_INFINITE;
    p->i_scenecut_threshold = 0;
    p->b_repeat_headers = 1;
    p->b_annexb = 1;
    p->rc.i_rc_method = X264_RC_CRF;
    p->rc.f_rf_constant = X264_CRF_VALUE;
    apply_bitrate(p, cfg->bitrate_bps);
    p->vui.b_fullrange = 0;
    p->vui.i_colorprim = 1; /* BT.709 */
    p->vui.i_transfer = 1;
    p->vui.i_colmatrix = 1;
    const char *profile = cfg->h264_profile_idc == 66 ? "baseline"
                        : cfg->h264_profile_idc == 77 ? "main" : "high";
    if (x264_param_apply_profile(p, profile) < 0) {
        free(enc);
        return NULL;
    }

    enc->h = x264_encoder_open(p);
    if (!enc->h || x264_picture_alloc(&enc->pic, p->i_csp, p->i_width, p->i_height) < 0) {
        fprintf(stderr, "[x264] encoder open failed (%ux%u)\n", cfg->width, cfg->height);
        tr_x264_destroy(enc);
        return NULL;
    }
    enc->pic_ready = true;
    return enc;
}

/* Bilinear resize of 32-bit pixels; pixel centers line up with the hardware backends. */
static bool scale_frame(tr_x264_ctx_t *enc, const tr_frame_t *f, uint32_t stride) {
    const uint32_t dw = enc->width;
    const uint32_t dh = enc->height;
    if (!enc->scale_buf) {
        enc->scale_buf = (uint8_t *)malloc((size_t)dw * dh * 4u);
        enc->scale_x = (uint32_t *)malloc((size_t)dw * sizeof(uint32_t));
        if (!enc->scale_buf || !enc->scale_x) {
            return false;
        }
    }
    for (uint32_t x = 0; x < dw; ++x) {
        int64_t pos = (((2LL * x + 1) * f->width - dw) << 8) / (2LL * dw);
        const int64_t max = (int64_t)(f->width - 1u) << 8;
        enc->scale_x[x] = (uint32_t)(pos < 0 ? 0 : pos > max ? max : pos);
    }
    for (uint32_t y = 0; y < dh; ++y) {
        int64_t pos = (((2LL * y + 1) * f->height - dh) << 8) / (2LL * dh);
        const int64_t max = (int64_t)(f->height - 1u) << 8;
        pos = pos < 0 ? 0 : pos > max ? max : pos;
        const uint32_t y0 = (uint32_t)(pos >> 8);
        const uint32_t y1 = y0 + 1u < f->height ? y0 + 1u : y0;
        const uint32_t wy = (uint32_t)(pos & 0xff);
        const uint8_t *r0 = f->shm_data + (size_t)y0 * stride;
        const uint8_t *r1 = f->shm_data + (size_t)y1 * stride;
        uint8_t *out = enc->scale_buf + (size_t)y * dw * 4u;
        for (uint32_t x = 0; x < dw; ++x) {
            const uint32_t x0 = enc->scale_x[x] >> 8;
            const uint32_t x1 = x0 + 1u < f->width ? x0 + 1u : x0;
            const uint32_t wx = enc->scale_x[x] & 0xffu;
            for (uint32_t c = 0; c < 3; ++c) {
                const uint32_t top = r0[x0 * 4u + c] * (256u - wx) + r0[x1 * 4u + c] * wx;
                const uint32_t bot = r1[x0 * 4u + c] * (256u - wx) + r1[x1 * 4u + c] * wx;
                out[x * 4u + c] = (uint8_t)((top * (256u - wy) + bot * wy + 32768u) >> 16);
            }
            out[x * 4u + 3u] = 255;
        }
    }
    return true;
}

/* 32-bit RGB to I420, BT.709 limited range. rs/bs are the bit offsets of red and blue. */
static void convert_row_y(const uint32_t *restrict src, uint8_t *restrict dst, int w,
                          int rs, int bs) {
    for (int x = 0; x < w; ++x) {
        const uint32_t p = src[x];
        dst[x] = (uint8_t)((47u * ((p >> rs) & 0xffu) + 157u * ((p >> 8) & 0xffu) +
                            16u * ((p >> bs) & 0xffu) + (16u << 8) + 128u) >> 8);
    }
}

static void convert_row_uv(const uint32_t *restrict a, const uint32_t *restrict b,
                           uint8_t *restrict u, uint8_t *restrict v, int half_w,
                           int rs, int bs) {
    for (int x = 0; x < half_w; ++x) {
        const uint32_t p0 = a[2 * x], p1 = a[2 * x + 1];
        const uint32_t p2 = b[2 * x], p3 = b[2 * x + 1];
        /* Sum odd and even bytes in parallel: four 8-bit values fit in 16-bit lanes. */
        const uint32_t rb = (p0 & 0xff00ffu) + (p1 & 0xff00ffu) +
                            (p2 & 0xff00ffu) + (p3 & 0xff00ffu);
        const int g = (int)(((p0 >> 8) & 0xffu) + ((p1 >> 8) & 0xffu) +
                            ((p2 >> 8) & 0xffu) + ((p3 >> 8) & 0xffu));
        const int r = (int)((rb >> rs) & 0xffffu);
        const int bl = (int)((rb >> bs) & 0xffffu);
        u[x] = (uint8_t)((-26 * r - 86 * g + 112 * bl + (128 << 10) + 512) >> 10);
        v[x] = (uint8_t)((112 * r - 102 * g - 10 * bl + (128 << 10) + 512) >> 10);
    }
}

static void convert_to_i420(tr_x264_ctx_t *enc, const uint8_t *src, uint32_t stride, bool bgr_order) {
    const int rs = bgr_order ? 16 : 0;
    const int bs = bgr_order ? 0 : 16;
    const int w = enc->param.i_width;
    const x264_image_t *img = &enc->pic.img;
    for (int y = 0; y < enc->param.i_height; y += 2) {
        const uint32_t *a = (const uint32_t *)(const void *)(src + (size_t)y * stride);
        const uint32_t *b = (const uint32_t *)(const void *)(src + (size_t)(y + 1) * stride);
        convert_row_y(a, img->plane[0] + (ptrdiff_t)y * img->i_stride[0], w, rs, bs);
        convert_row_y(b, img->plane[0] + (ptrdiff_t)(y + 1) * img->i_stride[0], w, rs, bs);
        convert_row_uv(a, b, img->plane[1] + (ptrdiff_t)(y / 2) * img->i_stride[1],
                       img->plane[2] + (ptrdiff_t)(y / 2) * img->i_stride[2], w / 2, rs, bs);
    }
}

int tr_x264_encode(void *ctx_ptr, const tr_frame_t *frame, bool force_idr) {
    tr_x264_ctx_t *enc = (tr_x264_ctx_t *)ctx_ptr;
    if (!enc || !frame || frame->is_dmabuf || !frame->shm_data ||
        frame->width == 0 || frame->height == 0) {
        return -1; /* a DMA-BUF failure makes the host switch capture to shared memory */
    }
    const double t0 = mono_ms();
    const uint8_t *src = frame->shm_data;
    uint32_t stride = frame->stride ? frame->stride : frame->width * 4u;
    if (frame->width != enc->width || frame->height != enc->height) {
        if (!scale_frame(enc, frame, stride)) {
            return -1;
        }
        src = enc->scale_buf;
        stride = enc->width * 4u;
    }
    /* 'AB24' / 'XB24' store R first; everything else the capture layer emits stores B first. */
    const bool bgr_order = frame->drm_format != 0x34324241u && frame->drm_format != 0x34324258u;
    convert_to_i420(enc, src, stride, bgr_order);

    enc->pic.i_type = (force_idr || enc->first_frame) ? X264_TYPE_IDR : X264_TYPE_AUTO;
    enc->pic.i_pts = enc->next_pts++;
    x264_nal_t *nals = NULL;
    int nal_count = 0;
    x264_picture_t out;
    int size = x264_encoder_encode(enc->h, &nals, &nal_count, &enc->pic, &out);
    if (size < 0) {
        return -1;
    }
    enc->first_frame = false;
    if (size > 0 && nal_count > 0) {
        tr_encoded_pkt_t pkt;
        pkt.data = nals[0].p_payload; /* x264 lays NAL payloads out contiguously */
        pkt.size = (size_t)size;
        pkt.pts_us = frame->pts_us;
        pkt.is_keyframe = out.b_keyframe != 0;
        pkt.encode_ms = mono_ms() - t0;
        enc->on_pkt(&pkt, enc->userdata);
    }
    return 0;
}

int tr_x264_set_bitrate(void *ctx_ptr, uint32_t bitrate_bps) {
    tr_x264_ctx_t *enc = (tr_x264_ctx_t *)ctx_ptr;
    if (!enc || bitrate_bps == 0) {
        return -1;
    }
    apply_bitrate(&enc->param, bitrate_bps);
    return x264_encoder_reconfig(enc->h, &enc->param) < 0 ? -1 : 0;
}

const char *tr_x264_backend_name(const void *ctx_ptr) {
    (void)ctx_ptr;
    return "x264_h264";
}

void tr_x264_destroy(void *ctx_ptr) {
    tr_x264_ctx_t *enc = (tr_x264_ctx_t *)ctx_ptr;
    if (!enc) {
        return;
    }
    if (enc->h) {
        x264_encoder_close(enc->h);
    }
    if (enc->pic_ready) {
        x264_picture_clean(&enc->pic);
    }
    free(enc->scale_buf);
    free(enc->scale_x);
    free(enc);
}
