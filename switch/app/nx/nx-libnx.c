/*
 * nx-libnx.c — the libnx translation unit of the Switch app
 *
 * Includes <switch.h> only (never the QEMU headers — the two collide
 * on type names; see nx-bridge.h). Implements:
 *
 *   - framebuffer ownership: 1280x720 PIXEL_FORMAT_RGBA_8888, double-
 *     buffered, linear layout (framebufferMakeLinear)
 *   - input polling: hidScanInput() + appletMainLoop() (home button
 *     exit detection)
 *   - the on-screen error screen (QEMU's VGA 8x16 font, drawn with
 *     plain pixel writes — vgafont.h is a bare data array)
 *   - main(): display init -> SD asset check -> QEMU init/attach/run
 *     -> cleanup
 *
 * Copyright (c) 2026 OpenNoah
 * SPDX-License-Identifier: MIT
 */

#include <switch.h>

#include <errno.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <poll.h>
#include <sys/mman.h>

#include "nx-bridge.h"
#include "vgafont.h"

#define NX_SCREEN_W 1280
#define NX_SCREEN_H 720

/*
 * SD asset root. libnx exposes the SD card as the filesystem root
 * ("/"), so "/noah/..." is the portable form: it works for fopen AND
 * for QEMU's block layer. The "sdmc:/..." prefix must NOT be used for
 * blockdev filenames — the block layer parses "X:" prefixes as
 * protocols ("Unknown protocol 'sdmc'") when it resolves the qcow2
 * overlay's relative backing file against the parent's directory.
 */
#define SD_ROOT "/noah"

/*
 * Milestone logging: every line is flushed immediately, so the last
 * line written survives a crash — the log file on the card
 * (sdmc:/noah/qemu-switch.log) is the post-mortem, retrievable over
 * FTP. QEMU's own stderr output (error_report/warn_report/qemu_log)
 * lands in the same file once stderr is redirected below.
 */
#define LOG(...)  do { fprintf(stderr, __VA_ARGS__); fflush(stderr); } while (0)

static const char *const required_files[] = {
    SD_ROOT "/jz4740.bin",
    SD_ROOT "/nand_base.qcow2",
    SD_ROOT "/nand_overlay.qcow2",
    SD_ROOT "/mmc_base.qcow2",
    SD_ROOT "/mmc_overlay.qcow2",
    SD_ROOT "/keymap.yaml",
};

/* ------------------------------------------------------------------ */
/* framebuffer                                                          */

static Framebuffer fb;
static bool fb_ok;

bool nx_fb_begin(uint32_t **buf, uint32_t *stride_bytes)
{
    uint32_t stride;
    uint32_t *p;

    if (!fb_ok) {
        return false;
    }
    p = (uint32_t *)framebufferBegin(&fb, &stride);
    if (!p) {
        return false;
    }
    *buf = p;
    *stride_bytes = stride;
    return true;
}

void nx_fb_end(void)
{
    if (fb_ok) {
        framebufferEnd(&fb);
    }
}

void nx_screen_size(uint32_t *w, uint32_t *h)
{
    *w = NX_SCREEN_W;
    *h = NX_SCREEN_H;
}

/* ------------------------------------------------------------------ */
/* input                                                                */
/*                                                                     */
/* This libnx uses the pad runtime API (switch/runtime/pad.h):        */
/* padConfigureInput()/padInitializeDefault() once, padUpdate() per    */
/* frame. nx_input_poll() also runs appletMainLoop() (home-button      */
/* exit); nx_pad_buttons() exposes the held buttons as NXBTN_* bits,   */
/* which the QEMU side maps onto the guest's matrix keypad (see        */
/* qemu-side.c).                                                        */
/* ------------------------------------------------------------------ */

static PadState pad;

bool nx_input_poll(void)
{
    padUpdate(&pad);
    return appletMainLoop();
}

void nx_hid_init(void)
{
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    padInitializeDefault(&pad);
}

void nx_hid_exit(void)
{
    /* the pad runtime has no teardown */
}

/*
 * Buttons held as of the last nx_input_poll() (which ran padUpdate).
 * HidNpadButton_* -> NXBTN_* translation; everything else (sticks,
 * ZL/ZR, ...) is unmapped for now.
 */
uint64_t nx_pad_buttons(void)
{
    u64 buttons = padGetButtons(&pad);
    uint64_t mask = 0;

    if (buttons & HidNpadButton_Up)    mask |= NXBTN_DPAD_UP;
    if (buttons & HidNpadButton_Down)  mask |= NXBTN_DPAD_DOWN;
    if (buttons & HidNpadButton_Left)  mask |= NXBTN_DPAD_LEFT;
    if (buttons & HidNpadButton_Right) mask |= NXBTN_DPAD_RIGHT;
    if (buttons & HidNpadButton_A)     mask |= NXBTN_A;
    if (buttons & HidNpadButton_B)     mask |= NXBTN_B;
    if (buttons & HidNpadButton_X)     mask |= NXBTN_X;
    if (buttons & HidNpadButton_Y)     mask |= NXBTN_Y;
    if (buttons & HidNpadButton_L)     mask |= NXBTN_L;
    if (buttons & HidNpadButton_R)     mask |= NXBTN_R;
    if (buttons & HidNpadButton_Plus)  mask |= NXBTN_PLUS;
    if (buttons & HidNpadButton_Minus) mask |= NXBTN_MINUS;
    return mask;
}

/* ------------------------------------------------------------------ */
/* error screen                                                         */

#define GLYPH_W 8
#define GLYPH_H 16
#define TEXT_SCALE 2

#define BG_COLOR   0xFF101018u   /* dark blue-grey, NX RGBA8 */
#define FG_COLOR   0xFFFFFFFFu   /* white */
#define ACC_COLOR  0xFF66BBFFu   /* light blue (title) */

static void err_draw_char(uint32_t *fbp, uint32_t stride_px,
                          int px, int py, uint8_t ch, uint32_t color)
{
    const uint8_t *glyph = &vgafont16[ch * GLYPH_H];
    int row, col, bit, j, i;

    for (row = 0; row < GLYPH_H; row++) {
        uint8_t bits = glyph[row];
        for (col = 0; col < GLYPH_W; col++) {
            bit = 7 - col;
            if (!(bits & (1u << bit))) {
                continue;
            }
            for (j = 0; j < TEXT_SCALE; j++) {
                uint32_t *line = fbp + (size_t)(py + row * TEXT_SCALE + j)
                                   * stride_px + px + col * TEXT_SCALE;
                for (i = 0; i < TEXT_SCALE; i++) {
                    line[i] = color;
                }
            }
        }
    }
}

static int err_draw_text(uint32_t *fbp, uint32_t stride_px,
                         int px, int py, const char *s, uint32_t color)
{
    while (*s) {
        uint8_t ch = (uint8_t)*s++;
        if (ch == '\n') {
            px = 0;
            py += GLYPH_H * TEXT_SCALE;
            continue;
        }
        if (px + GLYPH_W * TEXT_SCALE > NX_SCREEN_W) {
            px = 0;
            py += GLYPH_H * TEXT_SCALE;
            if (py + GLYPH_H * TEXT_SCALE > NX_SCREEN_H) {
                break; /* screen full */
            }
        }
        err_draw_char(fbp, stride_px, px, py, ch, color);
        px += GLYPH_W * TEXT_SCALE;
    }
    return py;
}

void nx_err_show(const char *title, const char *fmt, ...)
{
    uint32_t *fbp;
    uint32_t stride;
    char buf[512];
    va_list ap;
    int y;
    uint32_t row;

    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    if (!nx_fb_begin(&fbp, &stride)) {
        return; /* no framebuffer: nothing visible to report to */
    }

    stride /= 4; /* stride in pixels */

    for (row = 0; row < NX_SCREEN_H; row++) {
        uint32_t *line = fbp + (size_t)row * stride;
        uint32_t x;
        for (x = 0; x < NX_SCREEN_W; x++) {
            line[x] = BG_COLOR;
        }
    }

    y = 80;
    if (title) {
        y = err_draw_text(fbp, stride, 40, y, title, ACC_COLOR)
            + GLYPH_H * TEXT_SCALE;
    }
    err_draw_text(fbp, stride, 40, y, buf, FG_COLOR);

    nx_fb_end();

    /*
     * Hold the screen: idle in the applet loop so the message stays up
     * and the user can exit with the home button.
     */
    while (appletMainLoop()) {
        /* idle */
    }
}

/* ------------------------------------------------------------------ */
/* main                                                                 */

static bool file_exists(const char *path)
{
    FILE *f = fopen(path, "rb");

    if (f) {
        fclose(f);
        return true;
    }
    return false;
}

/*
 * Round 33 — live log streaming (user request).  The SD-card log is
 * locked while the NRO runs (Atmosphere-fs: a second opener gets
 * "Device or resource busy"), so it can only be fetched post-mortem.
 * Instead, connect OUT to the dev-machine log listener (same direction
 * as the reverse-serial telnet) and dup the socket onto stdout/stderr:
 * LOG milestones + QEMU stderr (ramcache:/ra:/heap:/vcpu: …) stream
 * live; the listener (switch/tools/netlog-listener.py) appends
 * arrival-stamped lines to /tmp/opencode/switch-netlog.log.
 *
 * Round 33d — WHEN to connect: libnx sockets do not exist until
 * socketInitializeDefault() runs (step 2 of main).  The round-33
 * step-0 connect failed fast with errno=0 for exactly that reason —
 * the socket stack was down and libnx doesn't set errno on that path.
 * (The serial chardev's connect works because qemu_init runs long
 * after socket init.)  So: main() step 0 always freopen's the SD-card
 * log (early lines captured), and the netlog connect is RETRIED right
 * after socketInitializeDefault(); on success the socket replaces
 * stdout/stderr and everything from that point streams live (the SD
 * file keeps the early lines).  Best-effort both ways: if the connect
 * fails, logging silently stays on the SD card.  SIGPIPE is ignored
 * so a listener death mid-run can't kill the app — logging just
 * stops, the run continues (serial feed is a separate connection).
 */
#define NETLOG_IP   "10.2.7.197"
#define NETLOG_PORT 4446

/* Diagnostics of the last nx_netlog_connect() failure — logged by
 * main() so a failed connect is diagnosable from the SD log:
 * g_netlog_rc  = raw return value of the failing call (-1 = POSIX
 *                error; 0 = success).  A -1 with errno=0 means libnx
 *                failed the call without setting errno (e.g. socket
 *                stack not initialized — the round-33 step-0 case).
 * g_netlog_err = errno: ECONNREFUSED(111) = nothing listening,
 *                ETIMEDOUT(110) = SYN dropped, ENETUNREACH(101)/
 *                EHOSTUNREACH(113) = routing.
 * g_netlog_bsd = socketGetLastResult(): the bsd: service driver's
 *                Switch result code (0 = success).  Nonzero = the
 *                socket layer itself failed (driver down/unready). */
static int g_netlog_err;
static int g_netlog_rc;
static unsigned g_netlog_bsd;

static bool nx_netlog_connect(void)
{
    struct sockaddr_in sa;
    int s;

    g_netlog_err = 0;
    g_netlog_rc  = 0;
    g_netlog_bsd = 0;
    signal(SIGPIPE, SIG_IGN);   /* peer gone => EPIPE, not death */

    s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) {
        g_netlog_rc  = -1;
        g_netlog_err = errno;
        g_netlog_bsd = socketGetLastResult();
        return false;
    }
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port   = htons(NETLOG_PORT);
    if (inet_pton(AF_INET, NETLOG_IP, &sa.sin_addr) != 1) {
        g_netlog_err = EINVAL;
        close(s);
        return false;
    }

    /* Plain blocking connect — the same pattern as QEMU's proven
     * inet_connect_addr() (reverse-serial telnet), no pre-connect
     * SO_*TIMEO.  Round 33c removed the timeouts as a suspect; round
     * 33d found the real cause of the fast errno=0 failures: the call
     * ran BEFORE socketInitializeDefault() — libnx BSD sockets are a
     * service driver (bsd:u/s) that is simply down before that, and
     * it fails calls without setting errno.  The retry now happens
     * right after socket init, so a fast failure here means a real
     * network/listener problem — rc/errno/bsd_result say which. */
    {
        int crc = connect(s, (struct sockaddr *)&sa, sizeof(sa));

        if (crc != 0) {
            g_netlog_rc  = crc;
            g_netlog_err = errno;
            g_netlog_bsd = socketGetLastResult();
            close(s);
            return false;
        }
    }
    if (dup2(s, STDOUT_FILENO) < 0 || dup2(s, STDERR_FILENO) < 0) {
        g_netlog_err = errno;
        close(s);
        return false;
    }
    if (s > STDERR_FILENO) {
        close(s);
    }
    return true;
}

int main(int argc, char **argv)
{
    size_t i;
    Result rc;
    bool socks_ok;

    (void)argc;
    (void)argv;

    /* 0. logging first: ALWAYS append to the SD-card log so every
     *    early line (TLS/jit/heap probes) is captured even if netlog
     *    never connects.  (The file is locked while we run —
     *    Atmosphere-fs gives a second opener "Device or resource
     *    busy" — so it is only fetchable post-mortem.)  The live
     *    stream (netlog to the dev-machine listener) is attempted in
     *    step 2b, right after socketInitializeDefault(): libnx BSD
     *    sockets are a service driver (bsd:u/s) that does not exist
     *    before that — the round-33 step-0 connect failed fast with
     *    errno=0 for exactly this reason.  If netlog connects in 2b,
     *    the socket replaces stdout/stderr and the tail streams live;
     *    the SD file keeps the early lines. */
    if (freopen(SD_ROOT "/qemu-switch.log", "a", stderr)) {
        freopen(SD_ROOT "/qemu-switch.log", "a", stdout);
    }
    LOG("=== qemu-switch run ===\n");

    /* 0b. TLS first: give this thread its own TLS block (the
     *     [tpidrro_el0 + 504] slot __aarch64_read_tp reads) before
     *     anything touches a __thread variable.  The build uses real
     *     TLS (no -D__thread=): the BQL ownership flag, the coroutine
     *     leader/current contexts, tcg_ctx and current_cpu are
     *     per-thread, and the vCPU thread gets its own block from
     *     qemu_thread_start(). */
    nx_tls_init_current_thread();
    LOG("tls: main thread TLS block installed\n");

    /* 0c. jit-perms: the TCG code_gen_buffer comes from the compat
     *     mmap() = aligned heap (switch/compat: prot accepted and
     *     IGNORED, mprotect a no-op returning 0, on the assumption of
     *     a "flat RWX address space").  The guest's first TB fetch
     *     kills the process right after "tbexec: pre" — ask the
     *     kernel for the real permissions of candidate regions with
     *     svcQueryMemory (no fatal test calls needed). */
    {
        static uint8_t jit_bss[64] __attribute__((aligned(64)));
        static uint8_t jit_data[16] = { 1, 2, 3, 4 };
        char jit_stk;
        uintptr_t jit_text = (uintptr_t)main;
        void *jit_hb;
        size_t k;
        const char *jit_names[] = {
            "text(main)", "bss", "data", "stack"
        };
        const void *jit_addrs[] = {
            (const void *)jit_text, jit_bss, jit_data, &jit_stk
        };

        for (k = 0; k < 4; k++) {
            MemoryInfo mi;
            u32 pageinfo = 0;
            Result rc = svcQueryMemory(&mi, &pageinfo,
                                       (u64)(uintptr_t)jit_addrs[k]);
            LOG("jit-perms: %-11s addr=%p rc=%d type=%#x perm=%#x"
                " RWX=%d%d%d attr=%#x size=%#llx\n",
                jit_names[k], jit_addrs[k], (int)rc,
                rc == 0 ? (unsigned)mi.type : 0u,
                rc == 0 ? (unsigned)mi.perm : 0u,
                rc == 0 ? (int)!!(mi.perm & Perm_R) : -1,
                rc == 0 ? (int)!!(mi.perm & Perm_W) : -1,
                rc == 0 ? (int)!!(mi.perm & Perm_X) : -1,
                rc == 0 ? (unsigned)mi.attr : 0u,
                rc == 0 ? (unsigned long long)mi.size : 0ull);
        }
        jit_hb = mmap(NULL, 1 << 20, PROT_READ | PROT_WRITE | PROT_EXEC,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        LOG("jit-perms: compat mmap(1MiB RWX) = %p errno=%d\n",
            jit_hb, errno);
        if (jit_hb != MAP_FAILED) {
            MemoryInfo mi;
            u32 pageinfo = 0;
            Result rc = svcQueryMemory(&mi, &pageinfo,
                                       (u64)(uintptr_t)jit_hb);
            LOG("jit-perms: heap-mmap   rc=%d type=%#x perm=%#x"
                " RWX=%d%d%d attr=%#x size=%#llx\n",
                (int)rc, rc == 0 ? (unsigned)mi.type : 0u,
                rc == 0 ? (unsigned)mi.perm : 0u,
                rc == 0 ? (int)!!(mi.perm & Perm_R) : -1,
                rc == 0 ? (int)!!(mi.perm & Perm_W) : -1,
                rc == 0 ? (int)!!(mi.perm & Perm_X) : -1,
                rc == 0 ? (unsigned)mi.attr : 0u,
                rc == 0 ? (unsigned long long)mi.size : 0ull);
        }
    }

    /* 0c5. Round-33 heap-budget probe: the round-32 ramcache's single
     *     2112 MiB g_try_malloc0 FAILED on Switch even though the
     *     heap-mmap region above is ~3.1 GiB (0xc65a6000).  libnx sizes
     *     the malloc window at startup (__libnx_initheap -> newlib's
     *     fake_heap_start/end; default formula off svcGetInfo, or a
     *     loader heap override).  Measure what the NRO can actually get:
     *     log the window, then probe descending malloc sizes (each freed
     *     at once) so the ramcache ladder and any future large alloc
     *     know the real budget.  NOTE: compat mmap() is memalign() from
     *     this same heap (switch/compat/src/compat.c), so mmap buys
     *     nothing here — malloc IS the kernel-heap window. */
    {
        extern void *fake_heap_start;   /* libsysbase.a (newlib glue) */
        extern void *fake_heap_end;
        static const size_t probe_mib[] = {
            3072, 2560, 2112, 1792, 1536, 1280, 1024, 768, 512, 256, 128
        };
        size_t i;
        size_t win_mib = 0;

        if ((char *)fake_heap_end > (char *)fake_heap_start) {
            win_mib = (size_t)((char *)fake_heap_end - (char *)fake_heap_start)
                      >> 20;
        }
        LOG("heap: override=%d fake_heap=[%p,%p) window=%llu MiB\n",
            (int)envHasHeapOverride(), fake_heap_start, fake_heap_end,
            (unsigned long long)win_mib);
        for (i = 0; i < sizeof(probe_mib) / sizeof(probe_mib[0]); i++) {
            void *p = malloc(probe_mib[i] << 20);
            LOG("heap: probe %4zu MiB malloc %s\n", probe_mib[i],
                p != NULL ? "OK" : "FAILED");
            free(p);
        }
    }

    /* 0d. jit-h: libnx's JIT API (switch/kernel/jit.h, plutoo):
     *     jitCreate -> rw/rx aliases + W^X transitions.  (The old raw
     *     svcCreateCodeMemory probe showed that creating code memory
     *     from a region invalidates the original RW mapping — the app
     *     died writing src right after create.  jit.h owns the
     *     lifecycle.)  This validates the exact pipeline the QEMU
     *     integration will use: qemu_thread_jit_write/execute ->
     *     jitTransition*, emit via the rw alias, execute via the rx
     *     alias, cache maintenance via dc cvau / ic ivau. */
    {
        static Jit g_jit;
        Result rc;
        u32 code[2];

        LOG("jit-h: jitCreate(1MiB)...\n");
        rc = jitCreate(&g_jit, 1 << 20);
        LOG("jit-h: jitCreate rc=%#x type=%d src=%p rw=%p rx=%p\n",
            (unsigned)rc, (int)g_jit.type, g_jit.src_addr,
            g_jit.rw_addr, g_jit.rx_addr);
        if (R_SUCCEEDED(rc)) {
            rc = jitTransitionToWritable(&g_jit);
            LOG("jit-h: toWritable rc=%#x is_exec=%d\n",
                (unsigned)rc, (int)g_jit.is_executable);
            if (R_SUCCEEDED(rc)) {
                code[0] = 0xd2800000u | (0x7u << 5); /* mov x0, #7 */
                code[1] = 0xd65f03c0u;               /* ret x30  */
                memcpy(jitGetRwAddr(&g_jit), code, sizeof(code));
                LOG("jit-h: wrote test code via rw\n");
                rc = jitTransitionToExecutable(&g_jit);
                LOG("jit-h: toExecutable rc=%#x is_exec=%d\n",
                    (unsigned)rc, (int)g_jit.is_executable);
                if (R_SUCCEEDED(rc)) {
                    uintptr_t rw = (uintptr_t)jitGetRwAddr(&g_jit);
                    uintptr_t rx = (uintptr_t)jitGetRxAddr(&g_jit);
                    uintptr_t k;
                    /* cache maintenance like QEMU's flush_idcache_range */
                    for (k = rw & ~(uintptr_t)63; k < rw + 64; k += 64) {
                        asm volatile("dc\tcvau, %0" :: "r"(k) : "memory");
                    }
                    asm volatile("dsb\tish" ::: "memory");
                    for (k = rx & ~(uintptr_t)64; k < rx + 64; k += 64) {
                        asm volatile("ic\tivau, %0" :: "r"(k) : "memory");
                    }
                    asm volatile("dsb\tish" ::: "memory");
                    asm volatile("isb" ::: "memory");
                    LOG("jit-h: flush done, calling rx...\n");
                    u64 (*fp)(void) = (u64 (*)(void))rx;
                    u64 r = fp();
                    LOG("jit-h: CALL OK r=%llu"
                        " <<< JIT PIPELINE WORKS >>>\n",
                        (unsigned long long)r);

                    /* Integration read-back checks: QEMU's C code reads
                     * TB structs via the RW alias while the region is
                     * EXECUTABLE (cpu_tb_exec post-processing), and the
                     * backend reads jmp_target_addr via the RX alias
                     * (c_tb = tcg_splitwx_to_rx(tb)) while it is
                     * WRITABLE (tb_set_jmp_target).  If a transition
                     * makes the inactive alias inaccessible, these die. */
                    {
                        u32 v = *(volatile u32 *)jitGetRwAddr(&g_jit);
                        LOG("jit-h: rw readable in EXEC state: %#x\n", v);
                    }
                    rc = jitTransitionToWritable(&g_jit);
                    LOG("jit-h: back toWritable rc=%#x\n", (unsigned)rc);
                    if (R_SUCCEEDED(rc)) {
                        u32 v = *(volatile u32 *)jitGetRxAddr(&g_jit);
                        LOG("jit-h: rx readable in WRITE state: %#x\n", v);
                    }
                }
            }
            rc = jitClose(&g_jit);
            LOG("jit-h: jitClose rc=%#x\n", (unsigned)rc);
        }
    }

    /* 0e. jit-big: same pipeline at 64 MiB — the size the QEMU
     *     integration will request via -accel tcg,tb-size=64. */
    {
        Jit j2;
        Result rc = jitCreate(&j2, 64u << 20);
        LOG("jit-big: jitCreate(64MiB) rc=%#x\n", (unsigned)rc);
        if (R_SUCCEEDED(rc)) {
            LOG("jit-big: type=%d rw=%p rx=%p\n", (int)j2.type,
                j2.rw_addr, j2.rx_addr);
            Result r1 = jitTransitionToWritable(&j2);
            if (R_SUCCEEDED(r1)) {
                *(u32 *)jitGetRwAddr(&j2) = 0xd65f03c0u; /* ret */
            }
            Result r2 = jitTransitionToExecutable(&j2);
            LOG("jit-big: transitions w=%#x x=%#x\n",
                (unsigned)r1, (unsigned)r2);
            if (R_SUCCEEDED(r2)) {
                uintptr_t rw = (uintptr_t)jitGetRwAddr(&j2);
                uintptr_t rx = (uintptr_t)j2.rx_addr, k;
                for (k = rw & ~(uintptr_t)63; k < rw + 64; k += 64) {
                    asm volatile("dc\tcvau, %0" :: "r"(k) : "memory");
                }
                asm volatile("dsb\tish" ::: "memory");
                for (k = rx & ~(uintptr_t)64; k < rx + 64; k += 64) {
                    asm volatile("ic\tivau, %0" :: "r"(k) : "memory");
                }
                asm volatile("dsb\tish" ::: "memory");
                asm volatile("isb" ::: "memory");
                u64 (*fp)(void) = (u64 (*)(void))rx;
                LOG("jit-big: CALL OK r=%llu\n",
                    (unsigned long long)fp());
            }
            jitClose(&j2);
            LOG("jit-big: closed\n");
        }
    }

    /* 1. display first: every later failure is reportable on screen */
    rc = framebufferCreate(&fb, nwindowGetDefault(),
                           NX_SCREEN_W, NX_SCREEN_H,
                           PIXEL_FORMAT_RGBA_8888, 2);
    fb_ok = R_SUCCEEDED(rc);
    LOG("framebuffer: %s (rc=%d)\n", fb_ok ? "ok" : "FAIL", (int)rc);
    if (fb_ok) {
        /* linear layout: easy row-major blits (shadow buffer) */
        framebufferMakeLinear(&fb);
    }

    /* 2. the BSD socket stack — the serial console (telnet), QMP and
     *    gdbserver endpoints are socket chardevs opened during
     *    qemu_init(), so this must come first */
    rc = socketInitializeDefault();
    socks_ok = R_SUCCEEDED(rc);
    LOG("sockets: %s (rc=%d)\n", socks_ok ? "ok" : "FAIL", (int)rc);
    if (!socks_ok) {
        nx_err_show("OpenNoah NP1501 (Switch)",
                    "socketInitializeDefault failed (rc=%d).\n\n"
                    "The serial/QMP/gdb telnet endpoints need the "
                    "BSD socket service.", (int)rc);
        return 1;
    }

    /* 2b. netlog live-stream attempt — the socket stack exists now.
     *     Round-33 errno=0 mystery, solved: the step-0 connect ran
     *     before socketInitializeDefault(), and libnx fails socket
     *     calls without setting errno while the bsd: service driver
     *     is down.  (The serial chardev's connect works because
     *     qemu_init runs long after socket init.)  On success
     *     nx_netlog_connect() dup2's the socket onto stdout/stderr:
     *     everything from here on streams live to the dev machine
     *     (the SD file keeps the early lines).  On failure logging
     *     silently stays on the SD card — the run continues. */
    if (nx_netlog_connect()) {
        LOG("netlog: CONNECTED — streaming to %s:%d\n",
            NETLOG_IP, NETLOG_PORT);
    } else {
        LOG("netlog: FAILED (rc=%d errno=%d bsd_result=%08x) — "
            "SD-card log continues\n",
            g_netlog_rc, g_netlog_err, g_netlog_bsd);
    }

    /*
     * Self-tests for the two libnx primitives qemu_init leans on
     * hardest, logged before anything can crash:
     *   - pipe(): glib's main-context wakeup pipe and QEMU's event
     *     notifier (compat emulates it with a TCP loopback pair)
     *   - a listening socket: the telnet/QMP/gdb chardevs bind +
     *     listen on libnx sockets during qemu_init
     */
    {
        int fds[2];

        if (pipe(fds) == 0) {
            char msg = 'X', c = 0;
            ssize_t w = write(fds[1], &msg, 1);
            ssize_t r = read(fds[0], &c, 1);
            LOG("selftest pipe: ok (wrote %zd, read %zd, char '%c')\n",
                w, r, c);
            /* poll() self-test: the main loop's very first poll() is
             * the prime crash suspect (it dies on hardware ~2 s after
             * "main loop enter") — verify poll() survives on a TCP-pair
             * fd before qemu_init runs. */
            {
                struct pollfd p;
                int pr;
                p.fd = fds[0];
                p.events = POLLIN;
                p.revents = 0;
                pr = poll(&p, 1, 0);
                LOG("selftest poll pipefd: rc=%d revents=0x%x errno=%d\n",
                    pr, (pr >= 0) ? (unsigned)p.revents : 0u, errno);
            }
            close(fds[0]);
            close(fds[1]);
        } else {
            LOG("selftest pipe: FAIL (errno=%d)\n", errno);
        }

        int s = socket(AF_INET, SOCK_STREAM, 0);

        if (s < 0) {
            LOG("selftest socket: FAIL socket() errno=%d\n", errno);
        } else {
            struct sockaddr_in a;

            memset(&a, 0, sizeof(a));
            a.sin_family = AF_INET;
            a.sin_addr.s_addr = htonl(INADDR_ANY);
            a.sin_port = htons(14444);
            int br = bind(s, (struct sockaddr *)&a, sizeof(a));
            int lr = (br == 0) ? listen(s, 5) : -1;
            LOG("selftest socket: fd=%d bind=%d listen=%d errno=%d\n",
                s, br, lr, errno);
            /* poll() self-test on a listening socket (same as the
             * telnet/QMP/gdb chardev listen fds) */
            {
                struct pollfd p;
                int pr;
                p.fd = s;
                p.events = POLLIN;
                p.revents = 0;
                pr = poll(&p, 1, 0);
                LOG("selftest poll listenfd: rc=%d revents=0x%x errno=%d\n",
                    pr, (pr >= 0) ? (unsigned)p.revents : 0u, errno);
            }
            close(s);
        }

        /*
         * poll() self-test with MULTIPLE fds in one call: the main
         * loop's first poll() passes 6 fds; if libnx's poll()/bsdPoll
         * chokes on nfds > 1, this dies here (before qemu_init).
         */
        {
            int pfds[2] = { -1, -1 };
            int ls = socket(AF_INET, SOCK_STREAM, 0);
            struct pollfd ps[2];
            int pr;

            if (pipe(pfds) == 0 && ls >= 0) {
                ps[0].fd = pfds[0];
                ps[0].events = POLLIN;
                ps[0].revents = 0;
                ps[1].fd = ls;
                ps[1].events = POLLIN;
                ps[1].revents = 0;
                LOG("selftest poll 2fd: calling poll(nfds=2)...\n");
                pr = poll(ps, 2, 0);
                LOG("selftest poll 2fd: rc=%d revents=0x%x/0x%x errno=%d\n",
                    pr, (pr >= 0) ? (unsigned)ps[0].revents : 0u,
                    (pr >= 0) ? (unsigned)ps[1].revents : 0u, errno);
            } else {
                LOG("selftest poll 2fd: setup FAIL (errno=%d)\n", errno);
            }
            if (pfds[0] >= 0) {
                close(pfds[0]);
                close(pfds[1]);
            }
            if (ls >= 0) {
                close(ls);
            }
        }
    }

    /* 3. SD card assets */
    for (i = 0; i < sizeof(required_files) / sizeof(required_files[0]);
         i++) {
        bool present = file_exists(required_files[i]);

        LOG("check %s: %s\n", required_files[i],
            present ? "ok" : "MISSING");
        if (!present) {
            nx_err_show("OpenNoah NP1501 (Switch)",
                        "Missing file:\n\n%s\n\n"
                        "Copy the np1501 image set to sdmc:/noah/ "
                        "on the SD card:\n\n"
                        "  jz4740.bin\n"
                        "  nand_base.qcow2\n"
                        "  nand_overlay.qcow2\n"
                        "  mmc_base.qcow2\n"
                        "  mmc_overlay.qcow2\n"
                        "  keymap.yaml\n",
                        required_files[i]);
            goto done;
        }
    }

    /* 4. QEMU: init, attach the display, start polling, run */
    LOG("qemu: init begin\n");
    nx_qemu_init();
    LOG("qemu: init done\n");
    nx_qemu_display_attach();
    LOG("qemu: display attached\n");
    nx_hid_init();
    LOG("qemu: hid ok\n");
    nx_qemu_input_start();
    LOG("qemu: input started\n");
    LOG("qemu: main loop enter\n");
    nx_qemu_run();
    LOG("qemu: main loop exit\n");

done:
    /* 5. cleanup — minimal, then a NORMAL return from main.
     *
     * The Atmosphere crash report for the + exit (round 25) showed the
     * faulting thread is an nx-hbmenu thread (whole call stack inside
     * nx-hbmenu, NULL deref) — our NRO's threads were alive and fine.
     * So hbmenu itself dies when the app exits.  Most plausible cause:
     * _exit(0) skips libnx's exit finalization (applet-exit handshake /
     * service teardown) that hbmenu's waiting thread depends on, leaving
     * it in an inconsistent state.  Every other homebrew exits by simply
     * returning from main, so do that: let libnx finalize cleanly.
     *
     * Still close NOTHING explicitly (framebuffer/socket teardown raced
     * the vCPU thread in earlier rounds) and pause first so the vCPU
     * thread settles into its idle wait after vm_stop before libnx
     * finalization touches shared services.
     */
    LOG("cleanup\n");
    /*
     * Round 31 — display teardown.  socketExit (round 30) stopped the
     * bsdsocket crash, but the hbmenu NULL-deref (nx-hbmenu+0x196f38,
     * fault addr 0x0 — the actual system-crash dialog) still fires on
     * + exit, and the faulting hbmenu thread's registers hold display
     * geometry (X24=720, X25=1280 == NX_SCREEN_H/W).  We create a
     * framebuffer on the default nwindow (framebufferCreate) but never
     * close it; release it cleanly here.  Safe: nx_qemu_run() ->
     * qemu_cleanup() stopped the vCPUs and the main loop has exited, so
     * no blit / framebufferBegin can race this close.
     */
    if (fb_ok) {
        framebufferClose(&fb);
        LOG("cleanup: framebuffer closed\n");
    }
    /*
     * Round 30 — socket teardown.  We call socketInitializeDefault() but
     * never socketExit(), so at exit the bsd:u sessions are torn down
     * underneath the service, which takes a User Break (the bsdsocket
     * crash report, title 0100000000000012).  Deinitialize cleanly.
     * Safe now: qemu_cleanup() stopped the vCPUs and closed the chardev
     * sockets, so nothing is mid-call on a socket.
     */
    socketExit();
    LOG("cleanup: socketExit done\n");
    usleep(300 * 1000);
    LOG("cleanup: returning from main\n");
    return 0;
}