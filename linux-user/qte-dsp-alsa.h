/* ALSA playback backend for the emulated OSS /dev/dsp (qte-dsp-alsa.c).
 * Opaque handle type keeps the ALSA types out of syscall.c. */
#pragma once

void *qte_dsp_alsa_open(int rate, int channels, int fmt);
long qte_dsp_alsa_write(void *pcm, const void *buf, unsigned long frames);
void qte_dsp_alsa_prepare(void *pcm);
void qte_dsp_alsa_close(void *pcm);