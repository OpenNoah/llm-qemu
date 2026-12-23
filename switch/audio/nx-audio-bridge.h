/*
 * nx-audio-bridge.h — bridge between the QEMU-side audio backend and
 * the libnx audren wrapper
 *
 * The backend (nx-audio-qemu.c, QEMU headers only) cannot include
 * <switch.h> — QEMU and libnx collide on type names (same reason as
 * the app's nx/ two-TU split) — and the audren wrapper
 * (nx-audio-nx.c, <switch.h> only) must not include QEMU headers.
 * This header carries plain C types only, so both TUs can include it.
 *
 * Copyright (c) 2026 OpenNoah
 * SPDX-License-Identifier: MIT
 */

#ifndef NX_AUDIO_BRIDGE_H
#define NX_AUDIO_BRIDGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Wavebuf states, mirroring libnx's AudioDriverWaveBufState. */
enum {
    NXA_WAVE_FREE = 0,    /* ready for the QEMU side to fill        */
    NXA_WAVE_WAITING,     /* submitted, not yet queued by renderer  */
    NXA_WAVE_QUEUED,      /* queued, not yet playing                */
    NXA_WAVE_PLAYING,     /* playing                                */
    NXA_WAVE_DONE,        /* finished — recycled by nxa_update()    */
};

/*
 * Initialize the audio renderer: audrenInitialize + audrvCreate +
 * device sink + audrenStartAudioRenderer. @num_voices sizes the
 * renderer's voice pool. Returns false when no audio output is
 * available (the backend then runs silent — the guest is unaffected).
 */
bool nxa_init(int num_voices);
void nxa_exit(void);

/* One renderer voice: Int32 samples, @nch channels (1 or 2), @rate Hz.
 * Returns false when the renderer rejects the configuration (e.g. an
 * unsupported sample rate); the caller must then run the voice silent
 * — there is no pitch-shifting fallback. */
bool nxa_voice_init(int id, int nch, int rate);
void nxa_voice_start(int id);
void nxa_voice_stop(int id);   /* discard queued wavebufs            */
void nxa_voice_drop(int id);   /* stop + release the voice           */

/* Register a memory pool (the caller memalign's it to 0x1000 and
 * DCacheFlush's it before first use) that wavebuf data may live in.
 * Returns the pool id, or -1 on failure. */
int nxa_mempool_add(void *ptr, size_t size);
void nxa_mempool_attach(int pool_id);
void nxa_dcache_flush(void *ptr, size_t size);

/* Wavebuf slots for one voice. The QEMU side owns the @slots array
 * (one entry per slot); the nx side mirrors it with renderer wavebuf
 * descriptors. Data pointers must be inside an attached pool. */
typedef struct NxaWaveSlot {
    void    *data;
    uint64_t size;    /* bytes */
    uint32_t start;   /* first frame played from the buffer */
    uint32_t end;     /* one past the last frame             */
} NxaWaveSlot;

bool nxa_voice_add_slots(int id, NxaWaveSlot *slots, int n);
int  nxa_slot_state(int id, int slot);    /* NXA_WAVE_* */
bool nxa_slot_submit(int id, int slot);   /* DCacheFlush + queue for playback */

/* Push renderer state (wavebuf completions etc.). The backend calls
 * this periodically (~5 ms) from its update timer; wavebuf states are
 * only as fresh as the last call. */
void nxa_update(void);

#endif /* NX_AUDIO_BRIDGE_H */