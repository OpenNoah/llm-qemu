/* ALSA playback backend for the emulated OSS /dev/dsp.
 *
 * Kept in its own translation unit: syscall.c includes the kernel UAPI
 * <sound/asound.h>, whose typedefs conflict with the user-space ALSA
 * headers, so the ALSA code cannot live in syscall.c.
 */
#include "qte-dsp-alsa.h"

#include <alsa/asoundlib.h>

void *qte_dsp_alsa_open(int rate, int channels, int fmt)
{
    /* kernel-backed device first: the pipewire ALSA plugin path proved
     * unreliable inside qemu-user; hw:0,0 talks to kernel ALSA directly */
    static const char *const names[] = { "hw:0,0", "plughw:0,0", "default" };
    for (unsigned i = 0; i < sizeof(names)/sizeof(names[0]); i++) {
        snd_pcm_t *pcm = NULL;
        snd_pcm_format_t f = fmt == 1 ? SND_PCM_FORMAT_U8 :
                           (fmt == 4 ? SND_PCM_FORMAT_S32_LE
                                     : SND_PCM_FORMAT_S16_LE);
        if (snd_pcm_open(&pcm, names[i], SND_PCM_STREAM_PLAYBACK, 0) < 0)
            continue;
        if (snd_pcm_set_params(pcm, f, SND_PCM_ACCESS_RW_INTERLEAVED,
                               (unsigned)channels, (unsigned)rate,
                               0, 100000) == 0)
            return pcm;
        snd_pcm_close(pcm);
    }
    return NULL;
}

long qte_dsp_alsa_write(void *pcm, const void *buf, unsigned long frames)
{
    long w = snd_pcm_writei((snd_pcm_t *)pcm, buf, frames);
    if (w == -EPIPE) {
        snd_pcm_recover((snd_pcm_t *)pcm, (int)w, 0);
        w = snd_pcm_writei((snd_pcm_t *)pcm, buf, frames);
    }
    return w;
}

void qte_dsp_alsa_prepare(void *pcm)
{
    if (pcm) snd_pcm_prepare((snd_pcm_t *)pcm);
}

void qte_dsp_alsa_close(void *pcm)
{
    if (pcm) {
        snd_pcm_drain((snd_pcm_t *)pcm);
        snd_pcm_close((snd_pcm_t *)pcm);
    }
}