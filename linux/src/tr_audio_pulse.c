#include "tr_audio_pulse.h"

#include <pulse/pulseaudio.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    PULSE_RATE        = 48000,
    PULSE_CHANNELS    = 2,
    PULSE_FRAG_FRAMES = 960, /* 20 ms, one Opus packet */
};

struct tr_audio_pulse {
    tr_audio_pulse_cb     on_pcm;
    void                 *userdata;
    pa_threaded_mainloop *loop;
    pa_context           *context;
    pa_stream            *stream;
};

static void on_stream_read(pa_stream *stream, size_t nbytes, void *userdata) {
    struct tr_audio_pulse *pulse = (struct tr_audio_pulse *)userdata;
    static const float k_silence[PULSE_FRAG_FRAMES * PULSE_CHANNELS];
    const size_t stride = sizeof(float) * PULSE_CHANNELS;
    (void)nbytes;

    while (pa_stream_readable_size(stream) > 0) {
        const void *data = NULL;
        size_t size = 0;
        if (pa_stream_peek(stream, &data, &size) < 0 || size == 0) {
            return;
        }
        if (data) {
            pulse->on_pcm((const float *)data, size / stride, pulse->userdata);
        } else {
            /* A hole in the recording: fill it so later audio keeps its timing. */
            for (size_t left = size / stride; left > 0;) {
                const size_t n = left < PULSE_FRAG_FRAMES ? left : PULSE_FRAG_FRAMES;
                pulse->on_pcm(k_silence, n, pulse->userdata);
                left -= n;
            }
        }
        pa_stream_drop(stream);
    }
}

static void on_context_state(pa_context *context, void *userdata) {
    struct tr_audio_pulse *pulse = (struct tr_audio_pulse *)userdata;
    const pa_context_state_t state = pa_context_get_state(context);
    if (state == PA_CONTEXT_FAILED) {
        fprintf(stderr, "PulseAudio connection failed: %s\n", pa_strerror(pa_context_errno(context)));
        return;
    }
    if (state != PA_CONTEXT_READY || pulse->stream) {
        return;
    }

    const pa_sample_spec spec = {
        .format = PA_SAMPLE_FLOAT32LE, .rate = PULSE_RATE, .channels = PULSE_CHANNELS,
    };
    pulse->stream = pa_stream_new(context, "Screen sharing", &spec, NULL);
    if (!pulse->stream) {
        return;
    }
    pa_stream_set_read_callback(pulse->stream, on_stream_read, pulse);

    pa_buffer_attr attr;
    memset(&attr, 0xff, sizeof(attr)); /* (uint32_t)-1 selects the server default */
    attr.fragsize = (uint32_t)pa_frame_size(&spec) * PULSE_FRAG_FRAMES;
    if (pa_stream_connect_record(pulse->stream, "@DEFAULT_MONITOR@", &attr, PA_STREAM_ADJUST_LATENCY) < 0) {
        fprintf(stderr, "PulseAudio capture failed: %s\n", pa_strerror(pa_context_errno(context)));
    }
}

tr_audio_pulse_t *tr_audio_pulse_start(tr_audio_pulse_cb on_pcm, void *userdata) {
    struct tr_audio_pulse *pulse = (struct tr_audio_pulse *)calloc(1, sizeof(*pulse));
    if (!pulse) {
        return NULL;
    }
    pulse->on_pcm = on_pcm;
    pulse->userdata = userdata;
    pulse->loop = pa_threaded_mainloop_new();
    if (pulse->loop) {
        pulse->context = pa_context_new(pa_threaded_mainloop_get_api(pulse->loop), "TailRemote");
    }
    if (pulse->context) {
        pa_context_set_state_callback(pulse->context, on_context_state, pulse);
    }
    if (!pulse->context ||
        pa_context_connect(pulse->context, NULL, PA_CONTEXT_NOAUTOSPAWN, NULL) < 0 ||
        pa_threaded_mainloop_start(pulse->loop) < 0) {
        tr_audio_pulse_stop(pulse);
        return NULL;
    }
    return pulse;
}

void tr_audio_pulse_stop(tr_audio_pulse_t *pulse) {
    if (!pulse) {
        return;
    }
    if (pulse->loop) {
        pa_threaded_mainloop_stop(pulse->loop); /* joins, so no callback runs past here */
    }
    if (pulse->stream) {
        pa_stream_disconnect(pulse->stream);
        pa_stream_unref(pulse->stream);
    }
    if (pulse->context) {
        pa_context_set_state_callback(pulse->context, NULL, NULL);
        pa_context_disconnect(pulse->context);
        pa_context_unref(pulse->context);
    }
    if (pulse->loop) {
        pa_threaded_mainloop_free(pulse->loop);
    }
    free(pulse);
}
