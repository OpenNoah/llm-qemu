/*
 * nx-bridge.h — the QEMU-side / libnx-side bridge for the Switch app
 *
 * The app is split into two translation units because QEMU and libnx
 * both define type names (ThreadContext, MemoryRegion, ...) that
 * collide when a single TU includes both <qemu/osdep.h> and
 * <switch.h>:
 *
 *   - qemu-side.c  includes the QEMU headers only: the display
 *     listener, the qemu_init/qemu_main_loop wrappers, the input
 *     poll source.
 *   - nx-libnx.c   includes <switch.h> only: framebuffer management,
 *     hid/applet polling, the error screen, and main().
 *
 * This header carries plain C types only (no QEMU types, no libnx
 * types), so both TUs can include it.
 *
 * Copyright (c) 2026 OpenNoah
 * SPDX-License-Identifier: MIT
 */

#ifndef NX_BRIDGE_H
#define NX_BRIDGE_H

#include <stdbool.h>
#include <stdint.h>

/* ---- implemented by nx-libnx.c (the libnx side) ---- */

/* Open a framebuffer render pass. @buf receives the linear RGBA8
 * buffer, @stride_bytes its row stride in bytes. False if the
 * framebuffer is unavailable. */
bool nx_fb_begin(uint32_t **buf, uint32_t *stride_bytes);
void nx_fb_end(void);

/* Switch screen size (1280x720). */
void nx_screen_size(uint32_t *w, uint32_t *h);

/* One input poll: hidScanInput() + appletMainLoop(). Returns false
 * when the system requested an exit (home button). */
bool nx_input_poll(void);
void nx_hid_init(void);
void nx_hid_exit(void);

/* ---- controller -> guest input bridge ----
 *
 * The QEMU side never sees libnx types: nx-libnx.c maps the
 * HidNpadButton_* bits onto these plain bits, and the QEMU side
 * edge-detects them and injects QEMU key input events (which the
 * gpio-matrix-keypad device model turns into matrix scans).
 */
#define NXBTN_DPAD_UP    (1ULL << 0)
#define NXBTN_DPAD_DOWN  (1ULL << 1)
#define NXBTN_DPAD_LEFT  (1ULL << 2)
#define NXBTN_DPAD_RIGHT (1ULL << 3)
#define NXBTN_A          (1ULL << 4)
#define NXBTN_B          (1ULL << 5)
#define NXBTN_X          (1ULL << 6)
#define NXBTN_Y          (1ULL << 7)
#define NXBTN_L          (1ULL << 8)
#define NXBTN_R          (1ULL << 9)
#define NXBTN_PLUS       (1ULL << 10)
#define NXBTN_MINUS      (1ULL << 11)

/* Buttons held down as of the last nx_input_poll() (bitmask of the
 * NXBTN_* bits above). Must be called after nx_input_poll(). */
uint64_t nx_pad_buttons(void);

/* Full-screen error message; idles in the applet loop afterwards so
 * the user can read it and exit. */
void nx_err_show(const char *title, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

/* ---- implemented by qemu-side.c (the QEMU side) ---- */

/* qemu_init() with the fixed NP1501 argument set (disks from
 * sdmc:/noah/). Call after the SD assets are verified. */
void nx_qemu_init(void);

/* Register the NX display listener on the default console (after
 * nx_qemu_init). */
void nx_qemu_display_attach(void);

/* Start the 16 ms input poll source inside the QEMU main loop. */
void nx_qemu_input_start(void);

/* qemu_main_loop(): runs until the guest shuts down or an exit is
 * requested. Returns when done. */
int nx_qemu_run(void);

/* Point tpidr_el0 at this thread's TLS block before touching any
 * __thread variable (implemented in switch/os/os-switch.c; also
 * declared in system/os-switch.h for the QEMU-side callers). */
void nx_tls_init_current_thread(void);

#endif /* NX_BRIDGE_H */