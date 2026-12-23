/*
 * QEMU Qt display driver: C <-> C++ bridge
 *
 * The Qt display backend is split in three files:
 *
 *  - ui/qt-display.c  the QEMU side: the DisplayChangeListener
 *    callbacks (run on the QEMU main-loop thread), the per-console
 *    framebuffer, the input and the backend registration.
 *
 *  - ui/qt-gui.cpp    the Qt side: the QApplication (created on the QEMU
 *    main thread and pumped from the main loop, see qt_bridge_pump),
 *    the window(s): lifecycle, exit button, event routing.
 *
 *  - ui/qt-guest-frame.{h,cpp}
 *                     the QtGuestFrame child widget that draws the
 *    guest's framebuffer and owns all guest input (keyboard, pointer,
 *    wheel) (kept out of qt-gui.cpp so the main window code stays
 *    clean).
 *
 * QEMU's public headers are C23 and cannot be included from C++
 * (qom/object.h uses "class" and "typename" as identifiers), so all
 * calls across the language boundary go through the extern "C"
 * functions declared here. The Qt side never sees QEMU types: consoles
 * are addressed by index, and QKeyCode/InputButton values (qapi/ui.json
 * enums) are passed as plain integers.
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

#ifndef QEMU_QT_BRIDGE_H
#define QEMU_QT_BRIDGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

/*
 * Cross-thread event ids, offset by QEvent::User on the Qt side.
 */
enum {
    QT_GUI_EVENT_SURFACE = 1,   /* w/h: create or resize the window */
    QT_GUI_EVENT_SURFACE_GONE,  /* destroy the window */
    QT_GUI_EVENT_UPDATE,        /* repaint */
};

/*
 * Qt application (implemented in qt-gui.cpp; created and destroyed from
 * the QEMU main thread).
 */
bool qt_bridge_gui_start(const char *layout, char **err);

/*
 * Pump pending Qt events. Called from the QEMU main loop after each poll
 * (with the BQL held), so the display repaints and input handlers run on
 * the main thread.
 */
void qt_bridge_pump(void);

/*
 * Tear the Qt application down. Safe to call more than once.
 */
void qt_bridge_gui_stop(void);

/*
 * Guest name for the window title (e.g. "noah_np1501"). Empty unless
 * -name is given.
 */
const char *qt_bridge_guest_name(void);

/*
 * QEMU version string (e.g. "11.0.0") for the window title.
 */
const char *qt_bridge_qemu_version(void);

/*
 * Whether -display qt,window-close=off was given (window close only
 * hides the window instead of powering off the guest).
 */
bool qt_bridge_window_close_allowed(void);

/*
 * Events (implemented in qt-gui.cpp). @type is one of the
 * QT_GUI_EVENT_* ids. @data/@data_len are currently unused (kept for
 * event-size stability).
 */
void *qt_bridge_event_new(int type, int idx, int w, int h, int x, int y,
                          const void *data, size_t data_len);

/*
 * Post @ev to the Qt event loop (or delete it if the GUI thread is not
 * running any more). Thread-safe.
 */
void qt_bridge_post_event(void *ev);

/*
 * Framebuffer (owned by qt-display.c, read by the GUI thread while
 * painting). Lock, copy out, unlock.
 */
void qt_bridge_fb_lock(int idx);
bool qt_bridge_fb_get(int idx, uint32_t *w, uint32_t *h,
                      const uint32_t **pixels);
void qt_bridge_fb_unlock(int idx);

/*
 * Input (implemented in qt-display.c). These run on the QEMU main thread
 * (invoked from the Qt event pump), which already holds the QEMU global
 * lock, so they queue events and flush them directly.
 */

/*
 * Keyboard. @qcode is a QKeyCode value (qapi/ui.json) or -1.
 * qt_bridge_key() is the host keyboard: it is sent with the console,
 * so it reaches the keyboard bound to it (the Noah machines' USB
 * keyboard). qt_bridge_keypad_key() is the window's virtual keypad: it
 * is sent with no console and reaches an unbound keyboard (the Noah
 * machines' device keypad, event0, which qte gives the keypad's
 * Shift symbol layer).
 */
void qt_bridge_key(int idx, int qcode, bool down, bool ctrl);
void qt_bridge_keypad_key(int idx, int qcode, bool down);

/*
 * Host keyboard by physical key: @scancode is an AT set 1 scancode,
 * with 0xe000 or'ed in for the extended (E0-prefixed) keys. Returns
 * false if the key is unknown; use qt_bridge_key() then.
 */
bool qt_bridge_key_atset1(int idx, unsigned scancode, bool down);

/*
 * Pointer press/release. @button is an InputButton value
 * (qapi/ui.json), or -1. If @have_pos is true, @gx/@gy are
 * guest-screen coordinates.
 */
void qt_bridge_button(int idx, int button, bool down,
                      int gx, int gy, bool have_pos);

/*
 * Pointer move. If @have_pos is true, @gx/@gy are guest-screen
 * coordinates; otherwise @rel_x/@rel_y are window pixel deltas.
 */
void qt_bridge_move(int idx, int gx, int gy, bool have_pos,
                    int rel_x, int rel_y);

/*
 * One wheel step. @button is an INPUT_BUTTON_WHEEL_* value; a
 * press+release pair is sent, positioned at @gx/@gy (guest
 * coordinates) first when @have_pos.
 */
void qt_bridge_wheel(int idx, int button, int gx, int gy, bool have_pos);

/*
 * Request a guest poweroff (window close).
 */
void qt_bridge_shutdown(void);

#if defined(__cplusplus)
}
#endif

#endif /* QEMU_QT_BRIDGE_H */
