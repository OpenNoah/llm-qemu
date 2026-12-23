/* PipeWire playback backend for the emulated OSS /dev/dsp (qte-dsp-pw.c). */
#pragma once
#include <stdbool.h>

/* Initialise the backend (idempotent).  Returns false when PipeWire is
 * unavailable; the caller then falls back to plain ALSA. */
bool qte_dsp_pw_init(void);

/* Queue raw PCM bytes for playback at the given rate/channels (S16 LE
 * interleaved).  Never blocks; drops only when the ring is full. */
bool qte_dsp_pw_write(const void *buf, int len, int rate, int channels);