/* PipeWire playback backend for the emulated OSS /dev/dsp.
 *
 * The guest writes raw PCM (the format/rate it configured via the
 * SNDCTL_DSP_* ioctls); a PipeWire output stream pulls from a ring buffer
 * in its process callback, so guest writes are bounded and the real-time
 * pacing lives in PipeWire (the only consumer that actually runs at audio
 * rate in this environment - plain ALSA devices accept writes instantly).
 *
 * All symbols come from libpipewire-0.3 at link time (meson dependency);
 * the whole file is only compiled when that dependency is found.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "qte-dsp-pw.h"

#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <pthread.h>
#include <time.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DSP_RING_CAP (128 * 1024)   /* ~1.3 s: writers block once full, like a real device */

struct dsp_pw_state {
    bool inited;
    struct pw_main_loop *loop;
    struct pw_stream *stream;
    pthread_t th;
    pthread_mutex_t mtx;
    char *ring;
    size_t cap, head, tail;
    int rate, channels;
    bool create_pending;
    int wakefd[2];
    pthread_cond_t not_full;
};

static struct dsp_pw_state g_pw;

static void state_cb(void *data, enum pw_stream_state old,
                     enum pw_stream_state state, const char *error)
{
    (void)data; (void)error;
    fprintf(stderr, "qemu-dsp: stream state %d -> %d\n", old, state);
}

static void on_process(void *data)
{
    (void)data;
    if (!g_pw.stream) return;
    struct pw_buffer *b = pw_stream_dequeue_buffer(g_pw.stream);
    if (!b) return;
    struct spa_buffer *sb = b->buffer;
    if (sb->datas[0].data == NULL) {
        pw_stream_queue_buffer(g_pw.stream, b);
        return;
    }
    struct spa_data *d = &sb->datas[0];
    const size_t want = d->chunk ? d->chunk->size : d->maxsize;
    pthread_mutex_lock(&g_pw.mtx);
    const size_t have = (g_pw.head - g_pw.tail + g_pw.cap) % g_pw.cap;
    const size_t n = have < want ? have : want;
    char *dst = (char *)d->data + (d->chunk ? d->chunk->offset : 0);
    for (size_t i = 0; i < n; i++)
        dst[i] = g_pw.ring[(g_pw.tail + i) % g_pw.cap];
    g_pw.tail = (g_pw.tail + n) % g_pw.cap;
    pthread_cond_broadcast(&g_pw.not_full);
    pthread_mutex_unlock(&g_pw.mtx);
    if (d->chunk) {
        d->chunk->size = n;
        d->chunk->stride = n;
    }
    if (n && getenv("QTE_DSP_DEBUG")) {
        static int nbuf = 0;
        static long long played = 0;
        if (++nbuf % 500 == 0)
            fprintf(stderr, "qemu-dsp: %d buffers played=%lld\n",
                    nbuf, played);
        static struct timespec last;
        played += n;
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (last.tv_sec == 0) last = now;
        if (now.tv_sec - last.tv_sec >= 1) {
            last = now;
            fprintf(stderr, "qemu-dsp: pid %d played %lld bytes\n",
                    (int)getpid(), played);
        }
    }
    pw_stream_queue_buffer(g_pw.stream, b);
}

static void *loop_thread(void *arg)
{
    (void)arg;
    pw_main_loop_run(g_pw.loop);
    return NULL;
}

static bool pw_connect(int rate, int channels)
{
    fprintf(stderr, "qemu-dsp: UNCOND pw_connect %d %d\n", rate, channels);
    struct pw_stream_events ev;
    memset(&ev, 0, sizeof(ev));
    ev.version = PW_VERSION_STREAM_EVENTS;
    ev.process = on_process;
    ev.state_changed = state_cb;
    g_pw.stream = pw_stream_new_simple(pw_main_loop_get_loop(g_pw.loop), "vle-dsp", NULL, &ev, NULL);
    if (!g_pw.stream) return false;
    const struct spa_audio_info_raw raw = {
        .format = SPA_AUDIO_FORMAT_S16_LE,
        .channels = (uint32_t)channels,
        .rate = (uint32_t)rate,
    };
    uint8_t buffer[1024];
    struct spa_pod_builder pb = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
    const struct spa_pod *params[1];
    params[0] = spa_format_audio_raw_build(&pb, SPA_PARAM_EnumFormat, &raw);
    if (pw_stream_connect(g_pw.stream, PW_DIRECTION_OUTPUT, PW_ID_ANY,
                          PW_STREAM_FLAG_AUTOCONNECT, params, 1) < 0) {
        if (getenv("QTE_DSP_DEBUG"))
            fprintf(stderr, "qemu-dsp: pw_stream_connect failed\n");
        pw_stream_destroy(g_pw.stream);
        g_pw.stream = NULL;
        return false;
    }
    if (getenv("QTE_DSP_DEBUG"))
        fprintf(stderr, "qemu-dsp: pid %d stream up @%dHz %uch\n",
                (int)getpid(), rate, channels);
    return true;
}

static void wake_cb(void *data, int fd, uint32_t mask)
{
    (void)data; (void)fd; (void)mask;
    char c;
    while (read(g_pw.wakefd[0], &c, 1) > 0) {}
}

static void create_idle(void *data)
{
    (void)data;
    fprintf(stderr, "qemu-dsp: create_idle enter stream=%p pend=%d\n",
            (void*)g_pw.stream, (int)g_pw.create_pending);
    if (g_pw.stream) { g_pw.create_pending = false; return; }
    pw_connect(g_pw.rate, g_pw.channels);
    g_pw.create_pending = false;
}

bool qte_dsp_pw_init(void)
{
    if (g_pw.inited) return g_pw.stream != NULL || g_pw.loop != NULL;
    g_pw.inited = true;
    pw_init(NULL, NULL);
    g_pw.loop = pw_main_loop_new(NULL);
    if (!g_pw.loop) {
        if (getenv("QTE_DSP_DEBUG"))
            fprintf(stderr, "qemu-dsp: pw_main_loop_new failed\n");
        return false;
    }
    pthread_mutex_init(&g_pw.mtx, NULL);
    pthread_cond_init(&g_pw.not_full, NULL);
    g_pw.cap = DSP_RING_CAP;
    g_pw.ring = malloc(g_pw.cap);
    if (!g_pw.ring) return false;
    if (pipe(g_pw.wakefd) != 0) return false;
    fcntl(g_pw.wakefd[0], F_SETFL, O_NONBLOCK);
    pw_loop_add_io(pw_main_loop_get_loop(g_pw.loop), g_pw.wakefd[0],
                   SPA_IO_IN, false, wake_cb, NULL);
    if (pthread_create(&g_pw.th, NULL, loop_thread, NULL) != 0) return false;
    return true;
}

bool qte_dsp_pw_write(const void *buf, int len, int rate, int channels)
{
    fprintf(stderr, "qemu-dsp: UNCOND pw_write rate=%d ch=%d inited=%d stream=%p\n",
            rate, channels, (int)g_pw.inited, (void*)g_pw.stream);
    if (!g_pw.inited) {
        if (!qte_dsp_pw_init()) return false;
        g_pw.rate = rate > 0 ? rate : 24000;
        g_pw.channels = channels > 0 ? channels : 2;
    }
    /* stream creation must happen in the loop thread (PipeWire context
     * check); queue it and let the bytes wait in the ring */
    if (!g_pw.stream && !g_pw.create_pending) {
        g_pw.create_pending = true;
        pw_loop_add_idle(pw_main_loop_get_loop(g_pw.loop), true, create_idle, NULL);
        char c = 1;
        if (write(g_pw.wakefd[1], &c, 1) != 1) {}   /* wake the loop thread */
        /* short-lived guests must not exit before the stream exists */
        struct timespec t0, t;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        while (!g_pw.stream) {
            clock_gettime(CLOCK_MONOTONIC, &t);
            if ((t.tv_sec - t0.tv_sec) * 1000000000ll +
                (t.tv_nsec - t0.tv_nsec) > 300000000ll) break;
            usleep(1000);
        }
    }
    pthread_mutex_lock(&g_pw.mtx);
    const char *src = (const char *)buf;
    size_t left = (size_t)len;
    while (left) {
        const size_t used = (g_pw.head - g_pw.tail + g_pw.cap) % g_pw.cap;
        const size_t free = g_pw.cap - 1 - used;
        if (!free) {
            /* drop overflow instead of blocking: a stream that never
             * reaches STREAMING (observed on this host) must not stall
             * the guest UI thread */
            break;
        }
        const size_t n = left < free ? left : free;
        memcpy(g_pw.ring + g_pw.head, src, n);
        g_pw.head = (g_pw.head + n) % g_pw.cap;
        src += n;
        left -= n;
    }
    pthread_mutex_unlock(&g_pw.mtx);
    return true;
}