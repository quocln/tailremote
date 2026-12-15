#pragma once

#include <stddef.h>

/* PulseAudio capture of the default output, for machines without a PipeWire daemon. */
typedef struct tr_audio_pulse tr_audio_pulse_t;

/* Interleaved 48 kHz float stereo; called on the capture thread. */
typedef void (*tr_audio_pulse_cb)(const float *pcm, size_t frames, void *userdata);

#ifdef TAILREMOTE_HAS_PULSE
tr_audio_pulse_t *tr_audio_pulse_start(tr_audio_pulse_cb on_pcm, void *userdata);
void tr_audio_pulse_stop(tr_audio_pulse_t *pulse);
#else
static inline tr_audio_pulse_t *tr_audio_pulse_start(tr_audio_pulse_cb on_pcm, void *userdata) {
    (void)on_pcm;
    (void)userdata;
    return NULL;
}
static inline void tr_audio_pulse_stop(tr_audio_pulse_t *pulse) { (void)pulse; }
#endif
