/*
 * nx-audio-qemu.c — Nintendo Switch audio backend (libnx audren)
 *
 * Registers as "audio-none": audio/audio.c's driver priority list
 * always ends with "none" (CONFIG_AUDIO_DRIVERS only seeds the front
 * of it), and audio/noaudio.c — the stock "none" backend that just
 * drops samples — is excluded from the Switch build. The JZ4740 AIC's
 * audio_be_check() during machine init therefore lands here with no
 * QEMU-tree change and no QAPI change; -audiodev driver=none still
 * selects it explicitly.
 *
 * Shape of the backend (mirrors audio/noaudio.c on the mixeng side):
 *
 *   - one AudioMixengBackend; the mix engine (audio/mixeng.c) mixes
 *     voices and drains them through audio_generic_run_buffer_out ->
 *     nx_write() on its QEMU_CLOCK_VIRTUAL timer.
 *   - nx_write() is rate-limited like noaudio's (audio_rate_get_bytes)
 *     and copies the samples into wavebuf slots; a slot is handed to
 *     the audren renderer (nx-audio-nx.c) when free. No free slot ->
 *     write() consumes less -> backpressure through the emul buffer
 *     (no dropped samples while the renderer catches up).
 *   - a QEMU_CLOCK_HOST timer calls nxa_update() every 5 ms
 *     (AUDREN_TIMER_PERIOD_MS): renderer state push + wavebuf recycle
 *     (Done -> Free). Host clock on purpose: the renderer consumes in
 *     real time, so updates must not stall with the VM.
 *   - enable_out() is the play/stop signal: the AIC toggles it on
 *     play/stop and FIFO flush (and the VM-change handler on pause/
 *     resume). Stop discards queued wavebufs (matches the FIFO-flush
 *     semantics the guest expects); start re-bases the rate control.
 *
 * The AIC opens its voice with AUDIO_FORMAT_S32, 1-2 channels, and a
 * guest-selected rate (8k-48k, hw/audio/ingenic_aic.c). Its samples
 * are left-justified in the 32-bit FIFO words (v << (32 - bitw)), so
 * the mixed S32 stream is correctly scaled Int32 audio at any bit
 * width — fed to the renderer as PcmFormat_Int32 as-is. Rates the
 * renderer rejects get a silent voice (logged); there is no
 * pitch-shifting fallback.
 *
 * Copyright (c) 2026 OpenNoah
 * SPDX-License-Identifier: MIT
 */

#include "qemu/osdep.h"

#include <malloc.h>   /* memalign (newlib, __SWITCH__) */

#include "qemu/audio.h"
#include "audio_int.h"
#include "qemu/timer.h"
#include "qemu/log.h"
#include "qemu/error-report.h"

#include "nx-audio-bridge.h"

#define NX_AUDIO_VOICES   8     /* renderer voices (the AIC uses one) */
#define NX_SLOT_FRAMES    480   /* frames per wavebuf: 10 ms @ 48 kHz */
#define NX_VOICE_SLOTS    8     /* wavebufs per voice: ~80 ms @ 48 kHz */
#define NX_UPDATE_NS      (5 * 1000 * 1000)  /* nxa_update() period */

#define TYPE_AUDIO_NONE "audio-none"
OBJECT_DECLARE_SIMPLE_TYPE(AudioNx, AUDIO_NONE)

struct AudioNx {
    AudioMixengBackend parent_obj;

    bool drv_tried;      /* nxa_init() attempted?                  */
    bool drv_ok;         /* renderer up?                           */
    QEMUTimer *upd_timer;
    int next_voice;      /* renderer voice id allocator (ring)     */
};

typedef struct NxVoiceOut {
    HWVoiceOut hw;
    RateCtl rate;
    int audrv_id;        /* renderer voice, -1 = silent            */
    NxaWaveSlot *slots;  /* NX_VOICE_SLOTS descriptors             */
    void *pool;          /* memalign'ed region backing the slots   */
    size_t pool_size;
} NxVoiceOut;

/* ------------------------------------------------------------------ */
/* update timer                                                        */

static void nx_update_cb(void *opaque)
{
    AudioNx *s = opaque;
    static bool first_upd;

    if (!first_upd) {
        first_upd = true;
        fprintf(stderr, "audio: first update timer\n");
        fflush(stderr);
    }

    nxa_update();
    timer_mod(s->upd_timer,
              qemu_clock_get_ns(QEMU_CLOCK_HOST) + NX_UPDATE_NS);
}

/* ------------------------------------------------------------------ */
/* voice setup                                                         */

/* One mempool region (0x1000-aligned, as the audren service requires)
 * holding NX_VOICE_SLOTS wavebuf slots; registered + attached, then
 * mirrored on the nx side. */
static void nx_alloc_slots(AudioNx *s, NxVoiceOut *nx, int nch)
{
    size_t slot_bytes = NX_SLOT_FRAMES * nch * 4;   /* Int32 */
    size_t pool_size = (slot_bytes * NX_VOICE_SLOTS + 0xFFF) & ~(size_t)0xFFF;
    void *pool;
    int i, pool_id;

    pool = memalign(0x1000, pool_size);
    if (!pool) {
        return;
    }
    memset(pool, 0, pool_size);
    nxa_dcache_flush(pool, pool_size);

    pool_id = nxa_mempool_add(pool, pool_size);
    if (pool_id < 0) {
        free(pool);
        return;
    }
    nxa_mempool_attach(pool_id);

    nx->slots = g_new0(NxaWaveSlot, NX_VOICE_SLOTS);
    if (!nx->slots) {
        free(pool);
        return;
    }
    for (i = 0; i < NX_VOICE_SLOTS; i++) {
        nx->slots[i].data  = (char *)pool + i * slot_bytes;
        nx->slots[i].size  = slot_bytes;
        nx->slots[i].start = 0;
        nx->slots[i].end   = NX_SLOT_FRAMES;
    }
    nx->pool = pool;
    nx->pool_size = pool_size;

    if (!nxa_voice_add_slots(nx->audrv_id, nx->slots, NX_VOICE_SLOTS)) {
        free(pool);
        g_free(nx->slots);
        nx->slots = NULL;
    }
}

static int nx_init_out(HWVoiceOut *hw, struct audsettings *as)
{
    AudioNx *s = AUDIO_NONE(hw->s);
    NxVoiceOut *nx = (NxVoiceOut *)hw;
    int id;

    audio_pcm_init_info(&hw->info, as);
    hw->samples = NX_SLOT_FRAMES;
    audio_rate_start(&nx->rate);

    nx->audrv_id = -1;
    nx->slots = NULL;
    nx->pool = NULL;
    nx->pool_size = 0;

    if (!s->drv_tried) {
        s->drv_tried = true;
        fprintf(stderr, "audio: nxa_init begin (%d voices)\n",
                NX_AUDIO_VOICES);
        fflush(stderr);
        s->drv_ok = nxa_init(NX_AUDIO_VOICES);
        fprintf(stderr, "audio: nxa_init %s\n",
                s->drv_ok ? "ok" : "FAILED");
        fflush(stderr);
        if (s->drv_ok) {
            s->upd_timer = timer_new_ns(QEMU_CLOCK_HOST, nx_update_cb, s);
            timer_mod(s->upd_timer,
                      qemu_clock_get_ns(QEMU_CLOCK_HOST) + NX_UPDATE_NS);
        } else {
            warn_report("nx-audio: no audio output available; "
                        "the guest runs silent");
        }
    }

    if (s->drv_ok) {
        if (as->fmt == AUDIO_FORMAT_S32 &&
            (as->nchannels == 1 || as->nchannels == 2)) {
            id = s->next_voice++ % NX_AUDIO_VOICES;
            if (nxa_voice_init(id, as->nchannels, as->freq)) {
                nx->audrv_id = id;
                nx_alloc_slots(s, nx, as->nchannels);
            } else {
                warn_report("nx-audio: renderer rejected %d Hz / %d ch; "
                            "voice runs silent", as->freq, as->nchannels);
            }
        } else {
            warn_report("nx-audio: unsupported voice settings "
                        "(fmt=%d ch=%d); voice runs silent",
                        as->fmt, as->nchannels);
        }
    }
    return 0;
}

static void nx_fini_out(HWVoiceOut *hw)
{
    NxVoiceOut *nx = (NxVoiceOut *)hw;

    if (nx->audrv_id >= 0) {
        nxa_voice_drop(nx->audrv_id);
        nx->audrv_id = -1;
    }
    g_free(nx->slots);
    nx->slots = NULL;
    if (nx->pool) {
        free(nx->pool);
        nx->pool = NULL;
        nx->pool_size = 0;
    }
}

/* ------------------------------------------------------------------ */
/* data path                                                           */

static size_t nx_write(HWVoiceOut *hw, void *buf, size_t size)
{
    NxVoiceOut *nx = (NxVoiceOut *)hw;
    static bool first_write;

    if (!first_write) {
        first_write = true;
        fprintf(stderr, "audio: first write %zu bytes\n", size);
        fflush(stderr);
    }

    size_t bytes = audio_rate_get_bytes(&nx->rate, &hw->info, size);
    size_t consumed = 0;
    size_t slot_bytes;
    int i;

    if (nx->audrv_id < 0 || !nx->slots) {
        return bytes;   /* silent voice: consume and drop */
    }

    slot_bytes = nx->slots[0].size;
    while (consumed < bytes) {
        int slot = -1;
        size_t chunk;

        for (i = 0; i < NX_VOICE_SLOTS; i++) {
            if (nxa_slot_state(nx->audrv_id, i) == NXA_WAVE_FREE) {
                slot = i;
                break;
            }
        }
        if (slot < 0) {
            break;   /* renderer behind: backpressure, keep pending */
        }

        chunk = MIN(bytes - consumed, slot_bytes);
        memcpy(nx->slots[slot].data, (char *)buf + consumed, chunk);
        if (chunk < slot_bytes) {
            /* rate limiter trimmed the chunk: silence the tail so a
             * reused slot never plays stale samples */
            memset((char *)nx->slots[slot].data + chunk, 0,
                   slot_bytes - chunk);
        }
        if (!nxa_slot_submit(nx->audrv_id, slot)) {
            break;
        }
        consumed += chunk;
    }
    return consumed;
}

static void nx_enable_out(HWVoiceOut *hw, bool enable)
{
    NxVoiceOut *nx = (NxVoiceOut *)hw;

    if (enable) {
        /* re-base the rate control: after a VM pause the wall clock
         * moved on, and the first write must not burst the whole
         * elapsed time at once */
        audio_rate_start(&nx->rate);
        if (nx->audrv_id >= 0) {
            nxa_voice_start(nx->audrv_id);
        }
    } else {
        /* play stop / FIFO flush / VM pause: discard what is queued */
        if (nx->audrv_id >= 0) {
            nxa_voice_stop(nx->audrv_id);
        }
    }
}

/* ------------------------------------------------------------------ */
/* capture (the AIC's rec path is unimplemented in the machine; keep
 * the noaudio discard semantics so nothing can break if it changes)  */

typedef struct NxVoiceIn {
    HWVoiceIn hw;
    RateCtl rate;
} NxVoiceIn;

static int nx_init_in(HWVoiceIn *hw, struct audsettings *as)
{
    NxVoiceIn *nx = (NxVoiceIn *)hw;

    audio_pcm_init_info(&hw->info, as);
    hw->samples = NX_SLOT_FRAMES;
    audio_rate_start(&nx->rate);
    return 0;
}

static void nx_fini_in(HWVoiceIn *hw)
{
    (void)hw;
}

static size_t nx_read(HWVoiceIn *hw, void *buf, size_t size)
{
    NxVoiceIn *nx = (NxVoiceIn *)hw;
    int64_t bytes = audio_rate_get_bytes(&nx->rate, &hw->info, size);

    audio_pcm_info_clear_buf(&hw->info, buf,
                             bytes / hw->info.bytes_per_frame);
    return bytes;
}

static void nx_enable_in(HWVoiceIn *hw, bool enable)
{
    NxVoiceIn *nx = (NxVoiceIn *)hw;

    if (enable) {
        audio_rate_start(&nx->rate);
    }
}

/* ------------------------------------------------------------------ */
/* type registration                                                   */

static void audio_nx_class_init(ObjectClass *klass, const void *data)
{
    AudioMixengBackendClass *k = AUDIO_MIXENG_BACKEND_CLASS(klass);

    k->max_voices_out = NX_AUDIO_VOICES;
    k->max_voices_in = INT_MAX;
    k->voice_size_out = sizeof(NxVoiceOut);
    k->voice_size_in = sizeof(NxVoiceIn);

    k->init_out = nx_init_out;
    k->fini_out = nx_fini_out;
    k->write = nx_write;
    k->buffer_get_free = audio_generic_buffer_get_free;
    k->run_buffer_out = audio_generic_run_buffer_out;
    k->enable_out = nx_enable_out;

    k->init_in = nx_init_in;
    k->fini_in = nx_fini_in;
    k->read = nx_read;
    k->run_buffer_in = audio_generic_run_buffer_in;
    k->enable_in = nx_enable_in;
}

static const TypeInfo audio_nx_types[] = {
    {
        .name = TYPE_AUDIO_NONE,
        .parent = TYPE_AUDIO_MIXENG_BACKEND,
        .instance_size = sizeof(AudioNx),
        .class_init = audio_nx_class_init,
    },
};

DEFINE_TYPES(audio_nx_types)
module_obj(TYPE_AUDIO_NONE);