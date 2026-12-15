#include "tr_encoder.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void *tr_x264_create(const tr_encoder_cfg_t *cfg, tr_packet_cb on_pkt, void *userdata);
int tr_x264_encode(void *ctx, const tr_frame_t *frame, bool force_idr);
int tr_x264_set_bitrate(void *ctx, uint32_t bitrate_bps);
void tr_x264_destroy(void *ctx);

#define CHECK(cond)                                                      \
    do {                                                                 \
        if (!(cond)) {                                                   \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond);   \
            exit(1);                                                     \
        }                                                                \
    } while (0)

typedef struct {
    int    packets;
    bool   keyframe;
    bool   annexb;
    bool   has_sps;
    size_t size;
} sink_t;

static void on_pkt(const tr_encoded_pkt_t *pkt, void *userdata) {
    sink_t *s = (sink_t *)userdata;
    s->packets++;
    s->keyframe = pkt->is_keyframe;
    s->size = pkt->size;
    s->annexb = pkt->size > 4 && memcmp(pkt->data, "\0\0\0\1", 4) == 0;
    s->has_sps = s->annexb && (pkt->data[4] & 0x1f) == 7;
}

static void fill(uint32_t *px, uint32_t w, uint32_t h, uint32_t seed) {
    for (uint32_t i = 0; i < w * h; ++i) {
        seed = seed * 1664525u + 1013904223u;
        px[i] = seed >> 8;
    }
}

static void run(uint32_t src_w, uint32_t src_h, uint32_t enc_w, uint32_t enc_h) {
    sink_t sink = {0};
    tr_encoder_cfg_t cfg = {
        .codec = TR_CODEC_H264, .width = enc_w, .height = enc_h,
        .fps = 30, .bitrate_bps = 4000000, .h264_profile_idc = 100,
    };
    void *enc = tr_x264_create(&cfg, on_pkt, &sink);
    CHECK(enc);
    /* Exact allocation, so a sanitizer build catches reads past odd-sized frames. */
    uint32_t *px = (uint32_t *)malloc((size_t)src_w * src_h * 4u);
    CHECK(px);
    tr_frame_t f = {
        .width = src_w, .height = src_h, .stride = src_w * 4u, .drm_format = 0x34325258u,
        .dmabuf_fd = -1, .shm_data = (const uint8_t *)px, .shm_size = (size_t)src_w * src_h * 4u,
    };

    fill(px, src_w, src_h, 1);
    CHECK(tr_x264_encode(enc, &f, false) == 0);
    CHECK(sink.packets == 1 && sink.keyframe && sink.has_sps);

    fill(px, src_w, src_h, 2);
    CHECK(tr_x264_encode(enc, &f, false) == 0);
    CHECK(sink.packets == 2 && !sink.keyframe && sink.annexb);

    CHECK(tr_x264_encode(enc, &f, true) == 0);
    CHECK(sink.packets == 3 && sink.keyframe && sink.has_sps);

    /* The cap must take effect on a live encoder: noise at 1 Mbps stays near 1 Mbps. */
    CHECK(tr_x264_set_bitrate(enc, 1000000) == 0);
    size_t total = 0;
    for (uint32_t i = 0; i < 60; ++i) {
        fill(px, src_w, src_h, 100 + i);
        CHECK(tr_x264_encode(enc, &f, false) == 0);
        total += i >= 30 ? sink.size : 0;
    }
    CHECK(total * 8 < 1500000);

    f.is_dmabuf = true;
    CHECK(tr_x264_encode(enc, &f, false) != 0);
    free(px);
    tr_x264_destroy(enc);
}

int main(void) {
    run(320, 240, 320, 240);
    run(321, 241, 321, 241); /* odd desktop size */
    run(640, 480, 320, 240); /* viewer-limited size */

    tr_encoder_cfg_t hevc = {.codec = TR_CODEC_HEVC, .width = 320, .height = 240};
    CHECK(tr_x264_create(&hevc, on_pkt, NULL) == NULL);
    puts("ok");
    return 0;
}
