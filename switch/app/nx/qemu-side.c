/*
 * qemu-side.c — the QEMU translation unit of the Switch app
 *
 * Includes the QEMU headers only (never <switch.h> — the two collide
 * on type names; see nx-bridge.h). Implements:
 *
 *   - the NX display backend: a QEMU DisplayChangeListener that blits
 *     the guest surface (Ingenic LCD, PIXMAN_x8r8g8b8, 320x240) into
 *     the libnx framebuffer (1280x720 RGBA8) — integer-scaled (3x),
 *     letterboxed, dirty-rect only, BGRX -> RGBX on the blit. The
 *     framebuffer itself is owned by the libnx side (nx_fb_begin /
 *     nx_fb_end from nx-bridge.h).
 *   - the fixed qemu_init() argument set (NP1501, SD-card disks).
 *   - the 16 ms input poll source (nx_input_poll from the libnx
 *     side; exit request -> guest shutdown).
 *
 * Copyright (c) 2026 OpenNoah
 * SPDX-License-Identifier: MIT
 */

#include "qemu/osdep.h"

#include "ui/console.h"
#include "ui/surface.h"
#include "ui/input.h"

#include "system/system.h"
#include "system/runstate.h"
#include "qapi/qapi-types-run-state.h"

#include "nx-bridge.h"

/*
 * SD asset root — libnx filesystem root form ("/noah/..."), NOT
 * "sdmc:/noah/...": QEMU's block layer parses "X:" prefixes as block
 * protocols, so the "sdmc:" prefix breaks relative backing-file
 * resolution for the qcow2 overlays ("Unknown protocol 'sdmc'").
 * "/..." works for fopen and for the block layer alike.
 */
#define SD_ROOT "/noah"

/* Milestone logging into the card log (stderr is freopen'd there by
 * nx-libnx.c).  Used to bracket hardware crashes that leave no other
 * trace (asserts print themselves; hard faults do not). */
#define NXLOG(...)  do { fprintf(stderr, __VA_ARGS__); fflush(stderr); } while (0)

/* ------------------------------------------------------------------ */
/* controller -> guest keypad injection                                 */
/*                                                                     */
/* The guest sees the NP1501's physical matrix keypad: the device model */
/* (hw/input/gpio_matrix_keypad.c) emulates the electrical scan matrix, */
/* and its QemuInputHandler maps QKeyCode input events to matrix        */
/* positions via sdmc:/noah/keymap.yaml. Injecting a guest keypress is  */
/* therefore a matter of sending QEMU key input events — the same path  */
/* VNC/SDL/... use (and QMP's input-send-event).                        */
/*                                                                     */
/* v1 maps the buttons with an unambiguous NP1501 counterpart (wiki     */
/* NP1500-Hardware "Matrix keypad layout"); the keymap slots are the    */
/* ones the host's physical keypad uses:                                */
/*                                                                     */
/*   Switch              NP1501 key              keymap slot            */
/*   D-pad up/down/left/right   arrows           row-0/1 cols           */
/*   A                   Enter (输入)            row-3 col-6  ret       */
/*   B                   Back (返回)             row-2 col-6  esc       */
/*   X                   Menu                    row-2 col-0  menu      */
/*   Y                   Space                   row-2 col-7  spc       */
/*   L / R               PgUp/A / PgDown/B       row-1 col-0/7          */
/*   Minus               Caps                    row-2 col-4            */
/*   Plus                HOST EXIT (debug-build way out that does not   */
/*                       require the HOME button; no guest key)         */
/*                                                                     */
/* Sticks, ZL/ZR: unmapped for now (the NP1501 has no analog concept;  */
/* stick pseudo-buttons would double-map the arrows and glitch the     */
/* device's hold tracking).                                            */
/* ------------------------------------------------------------------ */

static const struct {
    uint64_t btn;
    QKeyCode qcode;
} nx_key_map[] = {
    { NXBTN_DPAD_UP,    Q_KEY_CODE_UP },
    { NXBTN_DPAD_DOWN,  Q_KEY_CODE_DOWN },
    { NXBTN_DPAD_LEFT,  Q_KEY_CODE_LEFT },
    { NXBTN_DPAD_RIGHT, Q_KEY_CODE_RIGHT },
    { NXBTN_A,          Q_KEY_CODE_RET },
    { NXBTN_B,          Q_KEY_CODE_ESC },
    { NXBTN_X,          Q_KEY_CODE_MENU },
    { NXBTN_Y,          Q_KEY_CODE_SPC },
    { NXBTN_L,          Q_KEY_CODE_PGUP },
    { NXBTN_R,          Q_KEY_CODE_PGDN },
    /* PLUS is the host-exit button now (see nx_input_send_buttons) */
    { NXBTN_MINUS,      Q_KEY_CODE_CAPS_LOCK },
};

static uint64_t nx_prev_buttons;

/* Edge-detect the pad state and inject press/release events. Called
 * from the 16 ms input source right after nx_input_poll().
 * Returns false when the app should exit (PLUS pressed — same shutdown
 * path as the home button). */
static bool nx_input_send_buttons(void)
{
    uint64_t now = nx_pad_buttons();
    uint64_t changed = now ^ nx_prev_buttons;
    size_t i;

    if ((changed & NXBTN_PLUS) && (now & NXBTN_PLUS)) {
        NXLOG("input: PLUS pressed -> shutdown request\n");
        qemu_system_shutdown_request(SHUTDOWN_CAUSE_HOST_UI);
        nx_prev_buttons = now;
        return false;
    }
    for (i = 0; i < ARRAY_SIZE(nx_key_map); i++) {
        if (changed & nx_key_map[i].btn) {
            qemu_input_event_send_key_qcode(NULL, nx_key_map[i].qcode,
                                            (now & nx_key_map[i].btn) != 0);
        }
    }
    nx_prev_buttons = now;
    return true;
}

/* ------------------------------------------------------------------ */
/* display backend                                                      */

typedef struct NxDisplay {
    DisplayChangeListener dcl;
    DisplaySurface *surface;     /* current guest surface (console-owned) */
    int scale;                   /* integer guest -> screen scale */
    int dst_x, dst_y;            /* letterbox offset */
} NxDisplay;

static NxDisplay nx_dpy;

/*
 * Guest pixel (PIXMAN_x8r8g8b8: memory [B][G][R][00], value
 * 0x00RRGGBB) -> NX framebuffer pixel (PIXEL_FORMAT_RGBA_8888: memory
 * [R][G][B][A], value 0xFFBBGGRR).
 */
static inline uint32_t nx_pixel(uint32_t v)
{
    return ((v >> 16) & 0xFF)        /* R -> byte 0 */
         | (v & 0xFF00)              /* G -> byte 1 */
         | ((v & 0xFF) << 16)        /* B -> byte 2 */
         | 0xFF000000u;              /* A = opaque */
}

/* Blit the guest dirty rectangle into an open framebuffer pass. */
static void nx_blit_into(uint32_t *fb, uint32_t stride_bytes,
                         int sx, int sy, int sw, int sh)
{
    const uint32_t *src;
    int src_stride_px;
    int x, y;

    if (!nx_dpy.surface || sw <= 0 || sh <= 0) {
        return;
    }
    src = surface_data(nx_dpy.surface);
    src_stride_px = surface_stride(nx_dpy.surface) / 4;
    if (!src) {
        return;
    }

    for (y = 0; y < sh; y++) {
        const uint32_t *srow = src + (size_t)(sy + y) * src_stride_px + sx;
        uint32_t *drow = fb + (size_t)(nx_dpy.dst_y + (sy + y) * nx_dpy.scale)
                              * (stride_bytes / 4)
                    + nx_dpy.dst_x + sx * nx_dpy.scale;
        for (x = 0; x < sw; x++) {
            uint32_t px = nx_pixel(srow[x]);
            /* ADVANCE the destination per guest column — the round-21
             * blit bug: drow was never advanced here, so every pixel
             * in a row overwrote the same 3x3 block and only the
             * first guest column (scale px wide) ever reached the
             * screen (the "3 px vertical line"). */
            uint32_t *dcol = drow + x * nx_dpy.scale;
            int i, j;
            for (j = 0; j < nx_dpy.scale; j++) {
                uint32_t *line = dcol + j * (stride_bytes / 4);
                for (i = 0; i < nx_dpy.scale; i++) {
                    line[i] = px;
                }
            }
        }
    }
}

static void nx_render_rect(int sx, int sy, int sw, int sh)
{
    uint32_t *fb;
    uint32_t stride;

    if (!nx_fb_begin(&fb, &stride)) {
        static bool fb_fail_logged;
        if (!fb_fail_logged) {
            fb_fail_logged = true;
            NXLOG("dpy: fb_begin FAILED\n");
        }
        return;
    }
    {
        static unsigned rend_n;
        rend_n++;
        if (rend_n <= 3) {
            NXLOG("dpy: render#%u surf=%p src=%p scale=%d (%d,%d)+%dx%d\n",
                  rend_n, (void *)nx_dpy.surface,
                  nx_dpy.surface ? (void *)surface_data(nx_dpy.surface)
                                 : NULL,
                  nx_dpy.scale, nx_dpy.dst_x, nx_dpy.dst_y, sw, sh);
        }
    }
    nx_blit_into(fb, stride, sx, sy, sw, sh);
    {
        /* Round-20 "3 px line" investigation: for the first few
         * real (wide) rects, sample the source surface AND the
         * framebuffer at the rect's top-left and centre — inside
         * the open fb pass — so one log line shows whether guest
         * pixels exist (src) and whether the blit landed (fb). */
        static unsigned probe_n;
        if (sw >= 100 && probe_n < 5) {
            DisplaySurface *srf = nx_dpy.surface;
            const uint32_t *pxs =
                srf ? (const uint32_t *)surface_data(srf) : NULL;
            int sbpp = srf ? surface_bits_per_pixel(srf) : 0;
            int sstr = srf ? surface_stride(srf) / 4 : 0;
            int fbstr = (int)(stride / 4);
            uint32_t screen_w, screen_h;
            int fx0, fy0, fxm, fym;
            probe_n++;
            nx_screen_size(&screen_w, &screen_h);
            fx0 = nx_dpy.dst_x + sx * nx_dpy.scale;
            fy0 = nx_dpy.dst_y + sy * nx_dpy.scale;
            fxm = nx_dpy.dst_x + (sx + sw / 2) * nx_dpy.scale;
            fym = nx_dpy.dst_y + (sy + sh / 2) * nx_dpy.scale;
            NXLOG("dpy: probe#%u fb=%p fbs=%u scr=%ux%u scale=%d"
                  " lb=(%d,%d) srf=%p sbpp=%d sstr=%d rect=%dx%d@(%d,%d)"
                  " src00=%08x srcmid=%08x fb00=%08x fbmid=%08x\n",
                  probe_n, (void *)fb, stride, screen_w, screen_h,
                  nx_dpy.scale, nx_dpy.dst_x, nx_dpy.dst_y,
                  (void *)srf, sbpp, sstr, sw, sh, sx, sy,
                  (pxs && sbpp == 32) ? pxs[sy * sstr + sx] : 0xfeedfaceu,
                  (pxs && sbpp == 32)
                      ? pxs[(sy + sh / 2) * sstr + sx + sw / 2] : 0xfeedfaceu,
                  (fx0 >= 0 && fx0 < (int)screen_w &&
                   fy0 >= 0 && fy0 < (int)screen_h)
                      ? fb[fy0 * fbstr + fx0] : 0xdeadbeefu,
                  (fxm >= 0 && fxm < (int)screen_w &&
                   fym >= 0 && fym < (int)screen_h)
                      ? fb[fym * fbstr + fxm] : 0xdeadbeefu);
        }
    }
    nx_fb_end();
}

static void nx_dpy_gfx_update(DisplayChangeListener *dcl,
                              int x, int y, int w, int h)
{
    static unsigned upd_n;

    upd_n++;
    if (upd_n <= 30 || (upd_n & 0xFFF) == 0) {
        NXLOG("dpy: upd#%u %dx%d at (%d,%d)\n", upd_n, w, h, x, y);
    }
    nx_render_rect(x, y, w, h);
}

static void nx_dpy_gfx_switch(DisplayChangeListener *dcl,
                              DisplaySurface *new_surface)
{
    uint32_t screen_w, screen_h;
    int sw, sh;

    nx_dpy.surface = new_surface;
    if (!new_surface) {
        return;
    }

    sw = pixman_image_get_width(new_surface->image);
    sh = pixman_image_get_height(new_surface->image);
    if (sw <= 0 || sh <= 0) {
        return;
    }

    nx_screen_size(&screen_w, &screen_h);

    /* integer scale, letterboxed */
    nx_dpy.scale = screen_w / sw;
    if (screen_h / sh < (uint32_t)nx_dpy.scale) {
        nx_dpy.scale = screen_h / sh;
    }
    if (nx_dpy.scale < 1) {
        nx_dpy.scale = 1;
    }
    nx_dpy.dst_x = (int)((screen_w - (uint32_t)(sw * nx_dpy.scale)) / 2);
    nx_dpy.dst_y = (int)((screen_h - (uint32_t)(sh * nx_dpy.scale)) / 2);

    NXLOG("dpy: switch %dx%d scale=%d letterbox=(%d,%d)\n",
          sw, sh, nx_dpy.scale, nx_dpy.dst_x, nx_dpy.dst_y);

    /* fresh full frame (the letterbox bars stay black: the framebuffer
     * was cleared at creation and only guest pixels are ever written) */
    nx_render_rect(0, 0, sw, sh);
}

static bool nx_dpy_gfx_check_format(DisplayChangeListener *dcl,
                                    pixman_format_code_t format)
{
    /* The Ingenic LCD decodes its guest pixel formats to x8r8g8b8
     * (hw/display/ingenic_lcd.c); accept exactly that. */
    return format == PIXMAN_x8r8g8b8;
}

static const DisplayChangeListenerOps nx_dpy_ops = {
    .dpy_name              = "switch",
    .dpy_gfx_update        = nx_dpy_gfx_update,
    .dpy_gfx_switch        = nx_dpy_gfx_switch,
    .dpy_gfx_check_format  = nx_dpy_gfx_check_format,
};

/* ------------------------------------------------------------------ */
/* input poll source                                                    */

static gboolean nx_input_source(gpointer opaque)
{
    static bool first_tick;

    (void)opaque;

    if (!first_tick) {
        first_tick = true;
        NXLOG("input: first tick (main loop alive)\n");
    }

    if (!nx_input_poll()) {
        /* exit requested (home button / applet close) */
        qemu_system_shutdown_request(SHUTDOWN_CAUSE_HOST_UI);
        return G_SOURCE_REMOVE;
    }
    if (!nx_input_send_buttons()) {
        /* PLUS pressed -> shutdown already requested */
        return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
}

/* ------------------------------------------------------------------ */
/* public API                                                           */

void nx_qemu_init(void)
{
    /*
     * Remote-debug endpoints (fixed ports for now; change here and
     * rebuild to move them):
     *   serial console : REVERSE telnet client -> 10.2.7.197:4444
     *                    (dev machine runs the listener; QEMU connects
     *                    out, so guest UART output is captured from
     *                    the very first byte — no connect race with
     *                    the fast early bootrom output)
     *   QMP            : telnet 0.0.0.0:4445
     *   gdbserver      : tcp  ::1234   (gdb: target remote <ip>:1234)
     * The socket stack is initialized by nx-libnx.c before this runs.
     */
    char *qemu_argv[] = {
        (char *)"qemu-system-mipsel",
        (char *)"-M",            (char *)"noah_np1501",
        (char *)"-bios",         (char *)SD_ROOT "/jz4740.bin",
        (char *)"-accel",        (char *)"tcg,thread=single,tb-size=64",
        (char *)"-display",      (char *)"none",
        /* Guest-error tracing only (rare, survives crashes via
         * unbuffered stderr).  The round-10 diagnostics
         * (int,guest_errors,exec,nochain) are GONE: with nochain +
         * exec, every TB logs a Trace line to the SD card (~43 ms
         * per line!) — that throttled the guest to ~20 TB/s and made
         * MMIO-heavy phases (NAND status polling) look frozen. */
        (char *)"-d",            (char *)"guest_errors",
        /* No text console: with CONFIG_PIXMAN, QEMU defaults the
         * parallel port to a "vc:80Cx24C" virtual console when no
         * -parallel is given, adding a second graphic console that
         * would compete with the guest LCD for our single display
         * listener (the host launcher also passes -parallel null). */
        (char *)"-parallel",     (char *)"null",
        (char *)"-serial",
        (char *)"telnet:10.2.7.197:4444,server=off",
        (char *)"-qmp",
        (char *)"telnet:0.0.0.0:4445,server,nowait",
        (char *)"-gdb",          (char *)"tcp::1234",
        (char *)"-blockdev",
        (char *)"driver=file,node-name=nand_qcow2,filename="
                SD_ROOT "/nand_overlay.qcow2",
        (char *)"-blockdev",     (char *)"qcow2,node-name=nand,file=nand_qcow2",
        (char *)"-global",       (char *)"ingenic-emc-nand.drive=nand",
        (char *)"-blockdev",
        (char *)"driver=file,node-name=mmc_qcow2,filename="
                SD_ROOT "/mmc_overlay.qcow2",
        (char *)"-blockdev",     (char *)"qcow2,node-name=mmc,file=mmc_qcow2",
        (char *)"-device",       (char *)"sd-card,spec_version=3,drive=mmc",
        (char *)"-global",
        (char *)"gpio-matrix-keypad.map-file=" SD_ROOT "/keymap.yaml",
        NULL,
    };
    int n = 0;

    while (qemu_argv[n]) {
        n++;
    }
    /* Log the exact argv: a crash inside qemu_init leaves this (and
     * whatever qemu_log wrote before dying) in the card log. */
    fprintf(stderr, "nx_qemu_init: qemu_init begin (%d args)\n", n);
    for (int a = 0; a < n; a++) {
        fprintf(stderr, "argv[%d] = %s\n", a, qemu_argv[a]);
    }
    fflush(stderr);
    qemu_init(n, qemu_argv);
    fprintf(stderr, "nx_qemu_init: qemu_init done\n");
    fflush(stderr);
}

void nx_qemu_display_attach(void)
{
    QemuConsole *con = qemu_console_lookup_default();

    nx_dpy.dcl.ops = &nx_dpy_ops;
    /*
     * Bind the listener to the guest's graphic console (the Ingenic
     * LCD).  Both dpy_gfx_update() and dpy_gfx_replace_surface()
     * filter listeners with a STRICT `con == dcl->con` test — a
     * listener left with con == NULL only ever sees the "no graphic
     * display device" dummy surface at registration time and then
     * goes deaf to every real console update/resize (the round-19
     * black screen).  Every built-in UI (sdl2/vnc/gtk/curses/...)
     * sets dcl.con explicitly; qemu_console_lookup_default() picks
     * the first graphic console, same as curses.
     */
    nx_dpy.dcl.con = con;
    if (con) {
        NXLOG("dpy: bind console idx=%d graphic=%d\n",
              qemu_console_get_index(con),
              qemu_console_is_graphic(con));
    } else {
        NXLOG("dpy: WARNING no console found (dummy surface only)\n");
    }
    register_displaychangelistener(&nx_dpy.dcl);
}

void nx_qemu_input_start(void)
{
    g_timeout_add(16, nx_input_source, NULL);
}

int nx_qemu_run(void)
{
    int status = qemu_main_loop();
    /*
     * Round 27 — "exit by calling qemu shutdown".  Standard QEMU
     * (system/main.c: qemu_default_main) runs qemu_cleanup(status)
     * after the main loop; we used to skip it and return straight to
     * our main(), leaving the vCPU threads and the socket chardevs
     * ALIVE at process exit.  That race with libnx/hbmenu teardown is
     * what crashed the system on + exit (round 26 crash report: the
     * faulting thread was nx-hbmenu's, our threads were mid-flight).
     *
     * qemu_cleanup() -> vm_shutdown() -> do_vm_stop(RUN_STATE_SHUTDOWN)
     * -> pause_all_vcpus() stops every vCPU synchronously (waits on
     * qemu_pause_cond), then closes chardevs/blockdevs/etc.  After it
     * returns, no QEMU thread is running — main() can then return into
     * libnx's normal finalization with nothing left to race.
     *
     * BQL + replay mutex are held on return from qemu_main_loop()
     * (qemu_init took them and we never drop them; main_loop_wait
     * re-acquires the BQL before returning) — exactly the context
     * qemu_cleanup/pause_all_vcpus require.
     */
    qemu_cleanup(status);
    return status;
}