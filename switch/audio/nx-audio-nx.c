/*
 * nx-audio-nx.c — libnx audren wrapper (the <switch.h> side)
 *
 * Implements the nx-audio-bridge.h API on top of libnx's AudioDriver
 * (switch/audio/driver.h — the audren wrapper used by the devkitPro
 * audio examples): one AudioDriver instance, Int32 voices, wavebuf
 * slots per voice, audrvUpdate() driven by the QEMU backend's timer.
 *
 * Includes <switch.h> only (never the QEMU headers — see
 * nx-audio-bridge.h).
 *
 * Copyright (c) 2026 OpenNoah
 * SPDX-License-Identifier: MIT
 */

#include <switch.h>

#include <stdlib.h>
#include <string.h>

#include "nx-audio-bridge.h"

#define NXA_MAX_VOICES 16

typedef struct NxaVoice {
    AudioDriverWaveBuf *bufs;   /* one per registered slot */
    int n_bufs;
} NxaVoice;

static AudioDriver drv;
static bool drv_ok;
static NxaVoice voices[NXA_MAX_VOICES];

bool nxa_init(int num_voices)
{
    static const u8 sink_channels[] = { 0, 1 };
    AudioRendererConfig cfg = {
        .output_rate     = AudioRendererOutputRate_48kHz,
        .num_voices      = num_voices,
        .num_effects     = 0,
        .num_sinks       = 1,
        .num_mix_objs    = 1,
        .num_mix_buffers = 2,
    };
    Result res;

    if (drv_ok) {
        return true;
    }
    if (num_voices < 1 || num_voices > NXA_MAX_VOICES) {
        return false;
    }

    res = audrenInitialize(&cfg);
    if (R_FAILED(res)) {
        return false;
    }
    res = audrvCreate(&drv, &cfg, 2);   /* 2 = final mix channels */
    if (R_FAILED(res)) {
        audrenExit();
        return false;
    }
    audrvDeviceSinkAdd(&drv, AUDREN_DEFAULT_DEVICE_NAME, 2, sink_channels);
    audrvUpdate(&drv);
    res = audrenStartAudioRenderer();
    if (R_FAILED(res)) {
        audrvClose(&drv);
        audrenExit();
        return false;
    }

    drv_ok = true;
    return true;
}

void nxa_exit(void)
{
    int i;

    if (!drv_ok) {
        return;
    }
    for (i = 0; i < NXA_MAX_VOICES; i++) {
        free(voices[i].bufs);
        voices[i].bufs = NULL;
        voices[i].n_bufs = 0;
    }
    audrvClose(&drv);
    audrenExit();
    drv_ok = false;
}

bool nxa_voice_init(int id, int nch, int rate)
{
    int ch;

    if (!drv_ok || id < 0 || id >= NXA_MAX_VOICES ||
        (nch != 1 && nch != 2) || rate <= 0) {
        return false;
    }
    if (!audrvVoiceInit(&drv, id, nch, PcmFormat_Int32, rate)) {
        return false;
    }
    audrvVoiceSetDestinationMix(&drv, id, AUDREN_FINAL_MIX_ID);
    for (ch = 0; ch < nch; ch++) {
        audrvVoiceSetMixFactor(&drv, id, 1.0f, ch, ch);
    }
    audrvVoiceStart(&drv, id);
    return true;
}

void nxa_voice_start(int id)
{
    if (drv_ok && id >= 0 && id < NXA_MAX_VOICES) {
        audrvVoiceStart(&drv, id);
    }
}

void nxa_voice_stop(int id)
{
    if (drv_ok && id >= 0 && id < NXA_MAX_VOICES) {
        audrvVoiceStop(&drv, id);
    }
}

void nxa_voice_drop(int id)
{
    if (!drv_ok || id < 0 || id >= NXA_MAX_VOICES) {
        return;
    }
    audrvVoiceDrop(&drv, id);
    free(voices[id].bufs);
    voices[id].bufs = NULL;
    voices[id].n_bufs = 0;
}

int nxa_mempool_add(void *ptr, size_t size)
{
    int id;

    if (!drv_ok || !ptr || size == 0) {
        return -1;
    }
    id = audrvMemPoolAdd(&drv, ptr, size);
    if (id < 0) {
        return -1;
    }
    return id;
}

void nxa_mempool_attach(int pool_id)
{
    if (drv_ok && pool_id >= 0) {
        audrvMemPoolAttach(&drv, pool_id);
    }
}

void nxa_dcache_flush(void *ptr, size_t size)
{
    if (ptr && size) {
        armDCacheFlush(ptr, size);
    }
}

bool nxa_voice_add_slots(int id, NxaWaveSlot *slots, int n)
{
    NxaVoice *v;
    int i;

    if (!drv_ok || !slots || n <= 0 || n > NXA_MAX_VOICES ||
        id < 0 || id >= NXA_MAX_VOICES) {
        return false;
    }

    v = &voices[id];
    free(v->bufs);
    v->bufs = calloc(n, sizeof(*v->bufs));
    if (!v->bufs) {
        v->n_bufs = 0;
        return false;
    }
    v->n_bufs = n;
    for (i = 0; i < n; i++) {
        AudioDriverWaveBuf *wb = &v->bufs[i];

        wb->data_raw            = slots[i].data;
        wb->size                = slots[i].size;
        wb->start_sample_offset = slots[i].start;
        wb->end_sample_offset   = slots[i].end;
        wb->state               = AudioDriverWaveBufState_Free;
    }
    return true;
}

int nxa_slot_state(int id, int slot)
{
    NxaVoice *v;

    if (id < 0 || id >= NXA_MAX_VOICES) {
        return NXA_WAVE_FREE;
    }
    v = &voices[id];
    if (!v->bufs || slot < 0 || slot >= v->n_bufs) {
        return NXA_WAVE_FREE;
    }

    switch (v->bufs[slot].state) {
    case AudioDriverWaveBufState_Free:
        return NXA_WAVE_FREE;
    case AudioDriverWaveBufState_Waiting:
        return NXA_WAVE_WAITING;
    case AudioDriverWaveBufState_Queued:
        return NXA_WAVE_QUEUED;
    case AudioDriverWaveBufState_Playing:
        return NXA_WAVE_PLAYING;
    case AudioDriverWaveBufState_Done:
        return NXA_WAVE_DONE;
    }
    return NXA_WAVE_FREE;
}

bool nxa_slot_submit(int id, int slot)
{
    NxaVoice *v;
    AudioDriverWaveBuf *wb;

    if (!drv_ok || id < 0 || id >= NXA_MAX_VOICES) {
        return false;
    }
    v = &voices[id];
    if (!v->bufs || slot < 0 || slot >= v->n_bufs) {
        return false;
    }

    wb = &v->bufs[slot];
    /* The CPU filled the buffer; make the stores visible to the
     * audio renderer before queueing it (devkitPro audio examples
     * DCacheFlush wavebuf memory the same way). */
    armDCacheFlush((void *)wb->data_raw, wb->size);
    audrvVoiceAddWaveBuf(&drv, id, wb);
    return true;
}

void nxa_update(void)
{
    if (drv_ok) {
        audrvUpdate(&drv);
    }
}