/*
 * QEMU Qt display driver (QEMU side)
 *
 * See qt-bridge.h for the C/C++ split. This file implements:
 *  - the DisplayChangeListener callbacks (run on the QEMU main-loop
 *    thread): pixel updates are memcpy'd into a lock-protected
 *    framebuffer, then Qt events are posted to the GUI thread;
 *  - the input bridge functions (called from the GUI thread, which
 *    takes the QEMU global lock and wakes the main loop);
 *  - the display-backend registration.
 *
 * Copyright (c) 2026 OpenNoah
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qapi/qapi-types-ui.h"
#include "qapi/qapi-visit-sockets.h"
#include "qemu/cutils.h"
#include "qemu/error-report.h"
#include "qemu/main-loop.h"
#include "qemu/module.h"
#include "qemu/sockets.h"
#include "system/runstate.h"
#include "system/runstate-action.h"
#include "system/system.h"
#include "ui/console.h"
#include "ui/input.h"
#include "ui/kbd-state.h"

#include "qt-bridge.h"

struct qt_console {
    DisplayChangeListener dcl;
    QemuConsole *con;
    DisplayOptions *opts;
    QKbdState *kbd;
    DisplaySurface *surface;
    int idx;

    /* guarded by lock; written by the main-loop thread */
    QemuMutex lock;
    /* rows of 0x00RRGGBB pixels (QImage::Format_RGB32 byte layout) */
    uint32_t *fb;
    int fb_w;
    int fb_h;
    bool have_fb;
};

static struct qt_console *qt_consoles;
static int qt_num_outputs;

/* ------------------------------------------------------------------ */
/* Display change listener (QEMU main-loop thread)                     */

static bool qt_dpy_check_format(DisplayChangeListener *dcl,
                                pixman_format_code_t format)
{
    /*
     * The cache is a QImage::Format_RGB32 (0x00RRGGBB) buffer: accept
     * that layout verbatim plus the 16-bit r5g6b5 panel format the
     * Noah machines scan out (expanded while copying, see
     * qt_fb_copy_locked()).
     */
    return format == PIXMAN_x8r8g8b8 || format == PIXMAN_r5g6b5;
}

/*
 * Copy a (guest-coordinate) region of @surf into the RGB32 cache.
 * The caller holds scon->lock. 4-byte surfaces are copied verbatim;
 * 2-byte r5g6b5 is expanded per pixel:
 *   R8 = R5 << 3, G8 = G6 << 2, B8 = B5 << 3  (into 0x00RRGGBB).
 */
static void qt_fb_copy_locked(struct qt_console *scon,
                              DisplaySurface *surf,
                              int x, int y, int w, int h)
{
    const uint8_t *src = surface_data(surf);
    int stride = surface_stride(surf);
    int end_y, r, c;

    if (!scon->have_fb || w <= 0 || h <= 0) {
        return;
    }

    end_y = MIN(y + h, scon->fb_h);
    if (surface_bytes_per_pixel(surf) == 4) {
        for (r = y; r < end_y; r++) {
            int row_w = MIN(w, scon->fb_w - x);
            if (row_w > 0) {
                /*
                 * fb is a uint32_t * so pointer arithmetic already
                 * scales the pixel offset by 4 bytes; src is a uint8_t *
                 * and needs the byte offset explicitly.
                 */
                memcpy(scon->fb + (size_t)r * scon->fb_w + x,
                       src + (size_t)r * stride + (size_t)x * 4,
                       (size_t)row_w * 4);
            }
        }
    } else {
        for (r = y; r < end_y; r++) {
            const uint16_t *srow =
                (const uint16_t *)(src + (size_t)r * stride);
            int row_w = MIN(w, scon->fb_w - x);
            for (c = 0; c < row_w; c++) {
                uint32_t v = srow[x + c];
                scon->fb[(size_t)r * scon->fb_w + x + c] =
                    ((v & 0xf800u) << 8) |
                    ((v & 0x07e0u) << 5) |
                    ((v & 0x001fu) << 3);
            }
        }
    }
}

static void qt_dpy_gfx_switch(DisplayChangeListener *dcl,
                              DisplaySurface *new_surface)
{
    struct qt_console *scon = container_of(dcl, struct qt_console, dcl);
    int w, h;
    void *ev;

    scon->surface = new_surface;

    if (!qemu_console_is_graphic(dcl->con)) {
        return;
    }

    if (surface_is_placeholder(new_surface) &&
        qemu_console_get_index(dcl->con)) {
        /* secondary head with no output: destroy its window */
        qemu_mutex_lock(&scon->lock);
        scon->have_fb = false;
        qemu_mutex_unlock(&scon->lock);

        ev = qt_bridge_event_new(QT_GUI_EVENT_SURFACE_GONE, scon->idx,
                                 0, 0, 0, 0, NULL, 0);
        qt_bridge_post_event(ev);
        return;
    }

    w = surface_width(new_surface);
    h = surface_height(new_surface);

    qemu_mutex_lock(&scon->lock);
    if (scon->fb_w != w || scon->fb_h != h || !scon->have_fb) {
        uint32_t *nfb = g_malloc0((size_t)w * h * sizeof(uint32_t));
        int cw = MIN(scon->fb_w, w);
        int ch = MIN(scon->fb_h, h);
        int r;

        for (r = 0; r < ch; r++) {
            memcpy(nfb + (size_t)r * w,
                   scon->fb + (size_t)r * scon->fb_w,
                   (size_t)cw * sizeof(uint32_t));
        }
        g_free(scon->fb);
        scon->fb = nfb;
        scon->fb_w = w;
        scon->fb_h = h;
        scon->have_fb = true;
    }
    /*
     * Prime the cache with the current surface contents: a console
     * can register after the guest already painted (and the machine's
     * shadow-diff refresh only reports *changes*), so without this
     * the window would stay black until the next guest draw.
     */
    qt_fb_copy_locked(scon, new_surface, 0, 0, w, h);
    qemu_mutex_unlock(&scon->lock);

    ev = qt_bridge_event_new(QT_GUI_EVENT_SURFACE, scon->idx, w, h,
                             0, 0, NULL, 0);
    qt_bridge_post_event(ev);
}

static void qt_dpy_gfx_update(DisplayChangeListener *dcl,
                              int x, int y, int w, int h)
{
    struct qt_console *scon = container_of(dcl, struct qt_console, dcl);
    DisplaySurface *surf = scon->surface;
    void *ev;

    if (!surf) {
        return;
    }

    qemu_mutex_lock(&scon->lock);
    qt_fb_copy_locked(scon, surf, x, y, w, h);
    qemu_mutex_unlock(&scon->lock);

    /*
     * Forward the dirty region (guest coordinates) so the window
     * repaints only what changed; the display backend's dpy_refresh
     * coalescing still applies as usual.
     */
    ev = qt_bridge_event_new(QT_GUI_EVENT_UPDATE, scon->idx,
                             w, h, x, y, NULL, 0);
    qt_bridge_post_event(ev);
}

static const DisplayChangeListenerOps qt_dcl_ops = {
    .dpy_name             = "qt",
    .dpy_gfx_update       = qt_dpy_gfx_update,
    .dpy_gfx_switch       = qt_dpy_gfx_switch,
    .dpy_gfx_check_format = qt_dpy_check_format,
};

/* ------------------------------------------------------------------ */
/* Bridge: framebuffer (read by the GUI thread)                        */

void qt_bridge_fb_lock(int idx)
{
    qemu_mutex_lock(&qt_consoles[idx].lock);
}

bool qt_bridge_fb_get(int idx, uint32_t *w, uint32_t *h,
                      const uint32_t **pixels)
{
    const struct qt_console *scon = &qt_consoles[idx];

    if (!scon->have_fb || scon->fb_w <= 0 || scon->fb_h <= 0) {
        return false;
    }
    *w = scon->fb_w;
    *h = scon->fb_h;
    *pixels = scon->fb;
    return true;
}

void qt_bridge_fb_unlock(int idx)
{
    qemu_mutex_unlock(&qt_consoles[idx].lock);
}

/* ------------------------------------------------------------------ */
/* Bridge: input (called from the GUI thread, takes the BQL)           */

void qt_bridge_key(int idx, int qcode, bool down, bool ctrl)
{
    struct qt_console *scon = &qt_consoles[idx];

    if (qcode < 0) {
        return;
    }

    /*
     * 11.1's QKbdState is Linux-keycode based: it tracks modifiers in
     * KEY_* codes and hands them to qemu_input_event_send_key_linux().
     * The keypad and host-key tables speak QKeyCode (a different
     * numbering: QKeyCode 'q' is 23, Linux KEY_Q is 16), so convert
     * here — passing QKeyCode values straight through made the guest
     * see the wrong character for nearly every key.
     */
    if (qcode >= (int)qemu_input_map_qcode_to_linux_len) {
        return;
    }
    qkbd_state_key_event(scon->kbd,
                         qemu_input_map_qcode_to_linux[qcode], down);

    /*
     * The upstream tree this backend was ported from also injected
     * keys into QemuTextConsole via qemu_text_console_put_qcode();
     * that helper was removed upstream ("no longer used") with no
     * generic QKeyCode replacement, and this tree's machines expose
     * graphic consoles only, so the text-console path is dropped.
     * qkbd_state_key_event() above is the live path: it feeds the
     * console's input handlers (e.g. usb-kbd) like every other
     * frontend's keyboard. @ctrl is kept for signature stability.
     */
    (void)ctrl;
}

bool qt_bridge_key_atset1(int idx, unsigned scancode, bool down)
{
    struct qt_console *scon = &qt_consoles[idx];
    unsigned lnx;

    if (scancode >= qemu_input_map_atset1_to_linux_len) {
        return false;
    }
    lnx = qemu_input_map_atset1_to_linux[scancode];
    if (!lnx) {
        return false;
    }
    qkbd_state_key_event(scon->kbd, lnx, down);
    return true;
}

void qt_bridge_keypad_key(int idx, int qcode, bool down)
{
    (void)idx;
    if (qcode < 0 || qcode >= (int)qemu_input_map_qcode_to_linux_len) {
        return;
    }
    /*
     * Sent with no console, so the event reaches an input handler not
     * bound to one: the Noah machines bind their USB keyboard to the
     * console and leave the device keypad unbound (noah_virt.c). Not
     * through a QKbdState: it forwards only for a graphic console, and
     * the keycaps always send press/release pairs anyway.
     */
    qemu_input_event_send_key_linux(NULL,
                                    qemu_input_map_qcode_to_linux[qcode],
                                    down);
}

/*
 * The guest's input device decides whether pointer events are absolute
 * (e.g. the JZ4740 ADC touchscreen) or relative (a mouse). The sequence
 * mirrors the VNC driver's pointer_event(): absolute axis updates, a
 * button change, then an event sync that flushes to (legacy) input
 * handlers. The caller holds the BQL.
 */
static void qt_pointer_locked(struct qt_console *scon, int button,
                              bool down, bool send_button,
                              int gx, int gy, bool have_pos,
                              int rel_x, int rel_y)
{
    QemuConsole *con = scon->con;
    int sw, sh;

    if (qemu_input_is_absolute(con)) {
        sw = surface_width(scon->surface);
        sh = surface_height(scon->surface);
        if (have_pos && sw > 0 && sh > 0) {
            gx = CLAMP(gx, 0, sw - 1);
            gy = CLAMP(gy, 0, sh - 1);
            qemu_input_queue_abs(con, INPUT_AXIS_X, gx, 0, sw);
            qemu_input_queue_abs(con, INPUT_AXIS_Y, gy, 0, sh);
        }
    } else {
        if (rel_x) {
            qemu_input_queue_rel(con, INPUT_AXIS_X, rel_x);
        }
        if (rel_y) {
            qemu_input_queue_rel(con, INPUT_AXIS_Y, rel_y);
        }
    }

    if (send_button && button >= 0) {
        qemu_input_queue_btn(con, (InputButton)button, down);
    }

    qemu_input_event_sync();
}

void qt_bridge_button(int idx, int button, bool down,
                      int gx, int gy, bool have_pos)
{
    struct qt_console *scon = &qt_consoles[idx];

    if (button < 0) {
        return;
    }
    qt_pointer_locked(scon, button, down, true, gx, gy, have_pos, 0, 0);
}

void qt_bridge_move(int idx, int gx, int gy, bool have_pos,
                    int rel_x, int rel_y)
{
    struct qt_console *scon = &qt_consoles[idx];

    qt_pointer_locked(scon, -1, false, false, gx, gy, have_pos,
                      rel_x, rel_y);
}

void qt_bridge_wheel(int idx, int button, int gx, int gy, bool have_pos)
{
    struct qt_console *scon = &qt_consoles[idx];
    QemuConsole *con = scon->con;

    if (button < 0) {
        return;
    }

    if (have_pos && qemu_input_is_absolute(con)) {
        int sw = surface_width(scon->surface);
        int sh = surface_height(scon->surface);
        if (sw > 0 && sh > 0) {
            /*
             * The legacy input path delivers wheel steps from the
             * button event with the current axis values, so position
             * first.
             */
            qemu_input_queue_abs(con, INPUT_AXIS_X,
                                 CLAMP(gx, 0, sw - 1), 0, sw);
            qemu_input_queue_abs(con, INPUT_AXIS_Y,
                                 CLAMP(gy, 0, sh - 1), 0, sh);
        }
    }

    qemu_input_queue_btn(con, (InputButton)button, true);
    qemu_input_event_sync();
}

/* ------------------------------------------------------------------ */
/* Bridge: misc                                                        */

const char *qt_bridge_guest_name(void)
{
    return qemu_name;
}

const char *qt_bridge_qemu_version(void)
{
    return QEMU_VERSION;
}

bool qt_bridge_window_close_allowed(void)
{
    return qt_consoles == NULL ||
        !qt_consoles[0].opts->has_window_close ||
        qt_consoles[0].opts->window_close;
}

void qt_bridge_shutdown(void)
{
    shutdown_action = SHUTDOWN_ACTION_POWEROFF;
    qemu_system_shutdown_request(SHUTDOWN_CAUSE_HOST_UI);
}

/* ------------------------------------------------------------------ */
/* Display backend registration                                        */

/*
 * Pump Qt events from the QEMU main loop. The main-loop poll notifier
 * runs with the BQL held, so the input handlers invoked by
 * processEvents() already hold the BQL (they must not re-acquire it).
 */
static Notifier qt_pump_notifier;

static void qt_main_loop_poll(Notifier *n, void *opaque)
{
    MainLoopPoll *mlpoll = opaque;

    if (mlpoll->state == MAIN_LOOP_POLL_OK) {
        qt_bridge_pump();
    }
}

#ifdef _WIN32
/*
 * On Linux, Qt dispatches through GLib, so its event sources wake the
 * QEMU main loop by themselves. On Windows Qt uses its own dispatcher
 * on the thread's message queue, which the main loop does not wait on:
 * window input and repaints would sit there until some unrelated timer
 * or fd ended the poll. This source adds the message queue to the
 * poll; the messages themselves are handled by qt_bridge_pump(), which
 * runs from the poll notifier right after.
 */
static GPollFD qt_msg_pollfd = {
    .fd = G_WIN32_MSG_HANDLE,
    .events = G_IO_IN,
};
static GSource *qt_msg_source;

static gboolean qt_msg_prepare(GSource *source, gint *timeout)
{
    *timeout = -1;
    return GetQueueStatus(QS_ALLINPUT) != 0;
}

static gboolean qt_msg_check(GSource *source)
{
    return (qt_msg_pollfd.revents & G_IO_IN) != 0;
}

static gboolean qt_msg_dispatch(GSource *source, GSourceFunc cb, gpointer op)
{
    return G_SOURCE_CONTINUE;
}

static GSourceFuncs qt_msg_funcs = {
    .prepare  = qt_msg_prepare,
    .check    = qt_msg_check,
    .dispatch = qt_msg_dispatch,
};

static void qt_msg_source_add(void)
{
    qt_msg_source = g_source_new(&qt_msg_funcs, sizeof(GSource));
    g_source_set_name(qt_msg_source, "qt-win32-messages");
    g_source_add_poll(qt_msg_source, &qt_msg_pollfd);
    g_source_attach(qt_msg_source, NULL);
}

static void qt_msg_source_remove(void)
{
    if (qt_msg_source) {
        g_source_destroy(qt_msg_source);
        g_source_unref(qt_msg_source);
        qt_msg_source = NULL;
    }
}
#else
static void qt_msg_source_add(void)
{
}

static void qt_msg_source_remove(void)
{
}
#endif

static void qt_display_cleanup(void)
{
    int i;

    qt_msg_source_remove();
    main_loop_poll_remove_notifier(&qt_pump_notifier);
    qt_bridge_gui_stop();

    for (i = 0; i < qt_num_outputs; i++) {
        qkbd_state_free(qt_consoles[i].kbd);
        qemu_mutex_destroy(&qt_consoles[i].lock);
        g_free(qt_consoles[i].fb);
    }
    g_free(qt_consoles);
    qt_consoles = NULL;
    qt_num_outputs = 0;
}

static void qt_display_early_init(DisplayOptions *o)
{
    assert(o->type == DISPLAY_TYPE_QT);
}

/* ------------------------------------------------------------------ */
/* Bridge: debug input injection socket (QEMU_QT_INJECT=<address>)      */
/*                                                                      */
/* <address> is "tcp:host:port", "unix:path", or a bare unix socket     */
/* path (TCP is the convenient one on Windows, where few client tools   */
/* speak AF_UNIX).                                                      */
/*                                                                      */
/* Debug-only: a socket with a line protocol so host-side tooling       */
/* can inject touch and keyboard input without going through the host   */
/* pointer/keyboard plumbing (flaky under an active RDP session, and    */
/* coordinate-mapping through it is guesswork):                         */
/*                                                                      */
/*   K <qcode> <0|1>     host-keyboard key press/release (QKeyCode)     */
/*   P <qcode> <0|1>     keypad key press/release, as the keypad buttons */
/*   M <gx> <gy>         pointer move to guest coordinates              */
/*   T <gx> <gy> <0|1>   touch press/release at guest coordinates       */
/*                                                                      */
/* Dispatch runs on the main loop — the same thread and BQL context as  */
/* the regular Qt input callbacks, so the bridge functions may be       */
/* called directly.                                                      */

static int qt_inject_listen_fd = -1;
static int qt_inject_conn_fd = -1;
static char qt_inject_buf[512];
static size_t qt_inject_len = 0;

static void qt_inject_line(char *line)
{
    int idx = 0; /* the noah-virt machine has a single console */
    int a, b, c;

    fprintf(stderr, "QTINJDBG: line=%s\n", line);
    switch (line[0]) {
    case 'K':
        if (sscanf(line, "K %d %d", &a, &b) == 2) {
            qt_bridge_key(idx, a, b != 0, false);
        }
        break;
    case 'P':
        if (sscanf(line, "P %d %d", &a, &b) == 2) {
            qt_bridge_keypad_key(idx, a, b != 0);
        }
        break;
    case 'M':
        if (sscanf(line, "M %d %d", &a, &b) == 2) {
            qt_bridge_move(idx, a, b, true, 0, 0);
        }
        break;
    case 'T':
        if (sscanf(line, "T %d %d %d", &a, &b, &c) == 3) {
            qt_bridge_button(idx, INPUT_BUTTON_LEFT, c != 0, a, b, true);
        }
        break;
    }
}

static void qt_inject_close(void)
{
    if (qt_inject_conn_fd >= 0) {
        qemu_set_fd_handler(qt_inject_conn_fd, NULL, NULL, NULL);
        close(qt_inject_conn_fd);
        qt_inject_conn_fd = -1;
    }
    qt_inject_len = 0;
}

static void qt_inject_read(void *opaque)
{
    char rd[256];
    ssize_t n;
    char *nl;

    n = recv(qt_inject_conn_fd, rd, sizeof(rd), 0);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK ||
                  errno == EINTR)) {
        return;
    }
    if (n <= 0) {
        qt_inject_close();
        return;
    }
    if (qt_inject_len + (size_t)n >= sizeof(qt_inject_buf)) {
        qt_inject_len = 0;
    }
    memcpy(qt_inject_buf + qt_inject_len, rd, (size_t)n);
    qt_inject_len += (size_t)n;
    qt_inject_buf[qt_inject_len] = '\0';
    /* the consumed line is moved out, so always rescan from the start */
    while ((nl = strchr(qt_inject_buf, '\n'))) {
        *nl = '\0';
        qt_inject_line(qt_inject_buf);
        qt_inject_len -= (size_t)(nl + 1 - qt_inject_buf);
        memmove(qt_inject_buf, nl + 1, qt_inject_len + 1);
    }
}

static void qt_inject_accept(void *opaque)
{
    int fd = qemu_accept(qt_inject_listen_fd, NULL, NULL);

    if (fd < 0) {
        return;
    }
    if (!qemu_set_blocking(fd, false, NULL)) {
        close(fd);
        return;
    }
    /* one client at a time: a new one replaces the old */
    qt_inject_close();
    qt_inject_conn_fd = fd;
    qemu_set_fd_handler(fd, qt_inject_read, NULL, NULL);
}

static void qt_inject_start(const char *str)
{
    g_autoptr(SocketAddress) addr = NULL;
    g_autofree char *full = NULL;
    Error *err = NULL;
    int fd;

    if (!strstart(str, "tcp:", NULL) && !strstart(str, "unix:", NULL)) {
        full = g_strdup_printf("unix:%s", str);
        str = full;
    }
    addr = socket_parse(str, &err);
    if (!addr) {
        error_reportf_err(err, "qt: inject socket: ");
        return;
    }
    fd = socket_listen(addr, 4, &err);
    if (fd < 0) {
        error_reportf_err(err, "qt: inject socket: ");
        return;
    }
    qt_inject_listen_fd = fd;
    qemu_set_fd_handler(fd, qt_inject_accept, NULL, NULL);
}

static void qt_display_init(DisplayState *ds, DisplayOptions *o)
{
    int i;

    assert(o->type == DISPLAY_TYPE_QT);

    for (i = 0; qemu_console_lookup_by_index(i); i++) {
    }
    qt_num_outputs = i;
    if (qt_num_outputs == 0) {
        return;
    }

    /*
     * Create the Qt application on the main thread; it must exist
     * before the listeners are registered, because registration posts
     * events to it.
     */
    {
        char *err = NULL;
        const char *layout = o->u.qt.layout;

        if (!qt_bridge_gui_start(layout, &err)) {
            error_report("qt: layout %s: %s", layout, err ? err : "invalid");
            g_free(err);
            exit(1);
        }
    }

    qt_consoles = g_new0(struct qt_console, qt_num_outputs);
    for (i = 0; i < qt_num_outputs; i++) {
        struct qt_console *scon = &qt_consoles[i];
        scon->idx = i;
        scon->con = qemu_console_lookup_by_index(i);
        scon->opts = o;
        qemu_mutex_init(&scon->lock);
        scon->kbd = qkbd_state_init(scon->con);
        /* 11.1 renamed register_displaychangelistener() to this
         * form; it assigns dcl->con/dcl->ops itself. */
        qemu_console_register_listener(scon->con, &scon->dcl,
                                       &qt_dcl_ops);
    }

    /* pump Qt events from the main loop (display + input, main thread) */
    qt_pump_notifier.notify = qt_main_loop_poll;
    main_loop_poll_add_notifier(&qt_pump_notifier);
    qt_msg_source_add();

    {
        const char *inject = getenv("QEMU_QT_INJECT");
        if (inject && *inject) {
            qt_inject_start(inject);
        }
    }

    atexit(qt_display_cleanup);
}

static QemuDisplay qemu_display_qt = {
    .type       = DISPLAY_TYPE_QT,
    .early_init = qt_display_early_init,
    .init       = qt_display_init,
};

static void register_qt_display(void)
{
    qemu_display_register(&qemu_display_qt);
}

type_init(register_qt_display);
