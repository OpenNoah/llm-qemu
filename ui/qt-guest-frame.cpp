/*
 * QEMU Qt display driver: guest-frame child widget (QtGuestFrame)
 *
 * The guest content gets its own dedicated paint path: paintEvent
 * dark-fills its region and draws the guest image with an explicitly
 * opaque alpha channel (see the alpha-forcing loop in paintEvent and
 * doc/qt-display.md "Window frame / native Wayland CSD" for why the
 * alpha matters).
 *
 * This widget also owns all guest input: it covers the whole window
 * and holds keyboard focus, so keyboard/mouse/wheel events are mapped
 * here and delivered to QEMU through the bridge (the window's Exit
 * button is a sibling child on top and takes its own events).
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

#include <cstdint>
#include <cstdio>

#include <glib.h>

/*
 * The generated QAPI header references the QAPI "QObject" builtin type
 * (normally supplied by qemu/typedefs.h, which cannot be included from
 * C++). Rename it for the duration of the include: it would otherwise
 * collide with Qt's QObject class.
 */
#define QObject QemuQapiQObject
typedef struct QObject QObject;
typedef struct Error Error;
typedef struct QNull QNull;
#include "qapi/qapi-types-ui.h" /* QKeyCode, InputButton */
#undef QObject

#include "qt-bridge.h"

#include <QColor>
#include <QImage>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QPaintEvent>
#include <QString>
#include <QWheelEvent>

#include "qt-guest-frame.h"

static void qt_dump_frame(const QImage &img, int idx);

QtGuestFrame::QtGuestFrame(int idx, QWidget *parent)
    : QWidget(parent)
    , idx(idx)
{
    /*
     * paintEvent fills the whole painted region dark before drawing
     * the (opaque) guest image: no theme background can ever show
     * through, whatever the palette is.
     */
    setAttribute(Qt::WA_OpaquePaintEvent);

    /*
     * All guest input lands on this widget: it covers the whole
     * window and tracks pointer motion. StrongFocus (not just
     * ClickFocus) so the window's activation focus walk finds this
     * widget (the Exit button is NoFocus); setFocus() now records it
     * as the window's focus_child, so keyboard focus lands here as
     * soon as the window is active.
     */
    setMouseTracking(true);
    setFocusPolicy(Qt::StrongFocus);
    setFocus();
}

void QtGuestFrame::set_pinned_size(const QSize &s)
{
    size_hint = s;
    /*
     * Exact match for the lit scale factor's nominal guest area: the
     * Fixed size policy makes the layout give the frame exactly its
     * sizeHint (the stretches on either side of it take the
     * surplus), so it cannot shrink or expand. The minimum/maximum
     * sizes are deliberately left alone — the policy + sizeHint
     * carry the constraint.
     */
    setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    /*
     * Tell the parent layout the frame's size requirements changed:
     * re-query the sizeHint and re-run the geometry pass.
     */
    updateGeometry();
}

void QtGuestFrame::set_free_size(const QSize &s)
{
    /*
     * All scale factors deactivated: the frame changes freely. The
     * sizeHint becomes the nominal 1x guest area (s) and the
     * MinimumExpanding size policy lets the frame grow to fill the
     * space available in its cell, never below the 1x size. The
     * minimum/maximum sizes are deliberately left alone.
     */
    size_hint = s;
    setSizePolicy(QSizePolicy::MinimumExpanding,
                  QSizePolicy::MinimumExpanding);
    /*
     * Tell the parent layout the frame's size requirements changed:
     * re-query the sizeHint and re-run the geometry pass.
     */
    updateGeometry();
}

QSize QtGuestFrame::sizeHint() const
{
    return size_hint;
}

QRect QtGuestFrame::image_rect(const QSize &win_size, const QSize &img_size)
{
    QRect a(0, 0, win_size.width(), win_size.height());
    a.adjust(kImageBorder, kImageBorder, -kImageBorder, -kImageBorder);
    if (img_size.width() <= 0 || img_size.height() <= 0) {
        return a;
    }
    /* QRect has no scaled() in Qt: scale the size and center it. */
    QSize s = img_size.scaled(a.size(), Qt::KeepAspectRatio);
    int x = a.x() + (a.width() - s.width()) / 2;
    int y = a.y() + (a.height() - s.height()) / 2;
    return QRect(x, y, s.width(), s.height());
}

void QtGuestFrame::paintEvent(QPaintEvent *ev)
{
    QImage img;
    {
        uint32_t w, h;
        const uint32_t *px;
        qt_bridge_fb_lock(idx);
        if (qt_bridge_fb_get(idx, &w, &h, &px)) {
            /*
             * copy() takes a deep copy while the framebuffer is still
             * locked, so the painted image is owned by the QImage.
             */
            img = QImage((const uint8_t *)px, (int)w, (int)h,
                         (int)(w * 4), QImage::Format_RGB32)
                    .copy();
            /*
             * Force the alpha channel to opaque. The guest fb has no
             * alpha (its A byte is 0x00). With client-side
             * decorations the Wayland surface (and the backing store)
             * is ARGB8888, and Qt's scaled drawImage() keeps the
             * source's A byte: with A=0x00 every guest pixel commits
             * fully transparent and the compositor shows whatever is
             * behind the window instead ("CSD white-out", verified by
             * dumping the committed shm buffer). Borderless surfaces
             * are XRGB8888, where the A byte is ignored, so the
             * white-out only appears with CSD.
             */
            for (int r = 0; r < img.height(); r++) {
                QRgb *line = reinterpret_cast<QRgb *>(img.scanLine(r));
                for (int c = 0; c < img.width(); c++) {
                    line[c] |= 0xFF000000;
                }
            }
        }
        qt_bridge_fb_unlock(idx);
    }

    qt_dump_frame(img, idx);

    QPainter p(this);
    /*
     * The window is repainted in full on every guest update (see
     * QtDisplayWindow::updateRegion), so the painted region is
     * normally the whole widget. The dark fill covers the letterbox
     * margins (so an oversized window does not show the widget's
     * theme background) and the image area before the image is drawn
     * over it. The window frame itself is the compositor's: native
     * mutter frame on X11, CSD on Wayland — see kImageBorder.
     */
    QRegion dirty = ev->region();
    for (int i = 0; i < dirty.rectCount(); i++) {
        p.fillRect(dirty.rects()[i], QColor(0x10, 0x10, 0x10));
    }
    if (img.isNull()) {
        return;
    }

    QRect ir = image_rect(size(), QSize(img.width(), img.height()));
    if (ir.width() <= 0 || ir.height() <= 0) {
        return;
    }
    dirty = dirty.intersected(QRegion(ir));
    if (dirty.isNull()) {
        return;
    }

    p.setRenderHint(QPainter::SmoothPixmapTransform, false);
    if (dirty.rectCount() == 1 && dirty.rects()[0] == ir) {
        /* whole image area is dirty: single full draw (fast path) */
        p.drawImage(ir, img);
        return;
    }

    /*
     * Per-rect partial repaint: map each window rect back to guest
     * coordinates (with a 1 px margin for the integer scaling in
     * both directions), then draw that guest sub-rect at the mapped
     * window position. drawImage() with a source sub-rect scales
     * nearest-neighbor (SmoothPixmapTransform is off), matching the
     * full-frame mapping.
     */
    for (int i = 0; i < dirty.rectCount(); i++) {
        QRect wr = dirty.rects()[i];
        int gx  = (wr.x() - ir.x()) * img.width() / ir.width() - 1;
        int gy  = (wr.y() - ir.y()) * img.height() / ir.height() - 1;
        int gx2 = (wr.right() - ir.x()) * img.width() / ir.width() + 1;
        int gy2 = (wr.bottom() - ir.y()) * img.height() / ir.height() + 1;
        QRect gr(gx, gy, gx2 - gx + 1, gy2 - gy + 1);
        gr = gr.intersected(QRect(0, 0, img.width(), img.height()));
        if (gr.isNull()) {
            continue;
        }
        int wx  = ir.x() + gr.x() * ir.width() / img.width();
        int wy  = ir.y() + gr.y() * ir.height() / img.height();
        int wx2 = ir.x() + (gr.right() + 1) * ir.width() / img.width();
        int wy2 = ir.y() + (gr.bottom() + 1) * ir.height() / img.height();
        p.drawImage(QRect(wx, wy, wx2 - wx, wy2 - wy), img, gr);
    }
}

/* ------------------------------------------------------------------ */
/* Keyboard                                                            */

static int qt_key_to_qcode(const QKeyEvent *ev)
{
    /*
     * The QKeyCode letter values are in keyboard (QWERTY) order, not
     * alphabetical: use an explicit table, never arithmetic on the
     * letter index for the target value.
     */
    static const QKeyCode letter_qcode[26] = {
        /* a b c d e f g h i j */
        Q_KEY_CODE_A, Q_KEY_CODE_B, Q_KEY_CODE_C, Q_KEY_CODE_D,
        Q_KEY_CODE_E, Q_KEY_CODE_F, Q_KEY_CODE_G, Q_KEY_CODE_H,
        Q_KEY_CODE_I, Q_KEY_CODE_J,
        /* k l m n o p q r s t */
        Q_KEY_CODE_K, Q_KEY_CODE_L, Q_KEY_CODE_M, Q_KEY_CODE_N,
        Q_KEY_CODE_O, Q_KEY_CODE_P, Q_KEY_CODE_Q, Q_KEY_CODE_R,
        Q_KEY_CODE_S, Q_KEY_CODE_T,
        /* u v w x y z          */
        Q_KEY_CODE_U, Q_KEY_CODE_V, Q_KEY_CODE_W, Q_KEY_CODE_X,
        Q_KEY_CODE_Y, Q_KEY_CODE_Z,
    };
    static const QKeyCode digit_qcode[10] = {
        Q_KEY_CODE_0, Q_KEY_CODE_1, Q_KEY_CODE_2, Q_KEY_CODE_3,
        Q_KEY_CODE_4, Q_KEY_CODE_5, Q_KEY_CODE_6, Q_KEY_CODE_7,
        Q_KEY_CODE_8, Q_KEY_CODE_9,
    };

    /* QKeyEvent::key() returns int in Qt 6 */
    Qt::Key key = (Qt::Key)ev->key();

    if (key >= Qt::Key_A && key <= Qt::Key_Z) {
        return letter_qcode[key - Qt::Key_A];
    }
    if (key >= Qt::Key_0 && key <= Qt::Key_9) {
        return digit_qcode[key - Qt::Key_0];
    }

    switch (key) {
    case Qt::Key_Escape:       return Q_KEY_CODE_ESC;
    case Qt::Key_Tab:          return Q_KEY_CODE_TAB;
    case Qt::Key_Backspace:    return Q_KEY_CODE_BACKSPACE;
    case Qt::Key_Return:       return Q_KEY_CODE_RET;
    case Qt::Key_Enter:        return Q_KEY_CODE_KP_ENTER;
    case Qt::Key_Insert:       return Q_KEY_CODE_INSERT;
    case Qt::Key_Delete:       return Q_KEY_CODE_DELETE;
    case Qt::Key_Home:         return Q_KEY_CODE_HOME;
    case Qt::Key_End:          return Q_KEY_CODE_END;
    case Qt::Key_PageUp:       return Q_KEY_CODE_PGUP;
    case Qt::Key_PageDown:     return Q_KEY_CODE_PGDN;
    case Qt::Key_Pause:        return Q_KEY_CODE_PAUSE;
    case Qt::Key_Print:        return Q_KEY_CODE_PRINT;
    case Qt::Key_ScrollLock:   return Q_KEY_CODE_SCROLL_LOCK;
    case Qt::Key_Up:           return Q_KEY_CODE_UP;
    case Qt::Key_Down:         return Q_KEY_CODE_DOWN;
    case Qt::Key_Left:         return Q_KEY_CODE_LEFT;
    case Qt::Key_Right:        return Q_KEY_CODE_RIGHT;
    case Qt::Key_F1:           return Q_KEY_CODE_F1;
    case Qt::Key_F2:           return Q_KEY_CODE_F2;
    case Qt::Key_F3:           return Q_KEY_CODE_F3;
    case Qt::Key_F4:           return Q_KEY_CODE_F4;
    case Qt::Key_F5:           return Q_KEY_CODE_F5;
    case Qt::Key_F6:           return Q_KEY_CODE_F6;
    case Qt::Key_F7:           return Q_KEY_CODE_F7;
    case Qt::Key_F8:           return Q_KEY_CODE_F8;
    case Qt::Key_F9:           return Q_KEY_CODE_F9;
    case Qt::Key_F10:          return Q_KEY_CODE_F10;
    case Qt::Key_F11:          return Q_KEY_CODE_F11;
    case Qt::Key_F12:          return Q_KEY_CODE_F12;
    case Qt::Key_F13:          return Q_KEY_CODE_F13;
    case Qt::Key_F14:          return Q_KEY_CODE_F14;
    case Qt::Key_F15:          return Q_KEY_CODE_F15;
    case Qt::Key_F16:          return Q_KEY_CODE_F16;
    case Qt::Key_F17:          return Q_KEY_CODE_F17;
    case Qt::Key_F18:          return Q_KEY_CODE_F18;
    case Qt::Key_F19:          return Q_KEY_CODE_F19;
    case Qt::Key_F20:          return Q_KEY_CODE_F20;
    case Qt::Key_F21:          return Q_KEY_CODE_F21;
    case Qt::Key_F22:          return Q_KEY_CODE_F22;
    case Qt::Key_F23:          return Q_KEY_CODE_F23;
    case Qt::Key_F24:          return Q_KEY_CODE_F24;
    case Qt::Key_Shift:        return Q_KEY_CODE_SHIFT;
    case Qt::Key_Control:      return Q_KEY_CODE_CTRL;
    case Qt::Key_Alt:          return Q_KEY_CODE_ALT;
    case Qt::Key_Meta:         return Q_KEY_CODE_MENU;
    case Qt::Key_CapsLock:     return Q_KEY_CODE_CAPS_LOCK;
    case Qt::Key_NumLock:      return Q_KEY_CODE_NUM_LOCK;
    case Qt::Key_Space:        return Q_KEY_CODE_SPC;
    case Qt::Key_Minus:        return Q_KEY_CODE_MINUS;
    case Qt::Key_Equal:        return Q_KEY_CODE_EQUAL;
    case Qt::Key_BracketLeft:  return Q_KEY_CODE_BRACKET_LEFT;
    case Qt::Key_BracketRight: return Q_KEY_CODE_BRACKET_RIGHT;
    case Qt::Key_Semicolon:    return Q_KEY_CODE_SEMICOLON;
    case Qt::Key_Apostrophe:   return Q_KEY_CODE_APOSTROPHE;
    case Qt::Key_QuoteLeft:    return Q_KEY_CODE_GRAVE_ACCENT;
    case Qt::Key_Backslash:    return Q_KEY_CODE_BACKSLASH;
    case Qt::Key_Comma:        return Q_KEY_CODE_COMMA;
    case Qt::Key_Period:       return Q_KEY_CODE_DOT;
    case Qt::Key_Slash:        return Q_KEY_CODE_SLASH;
    case Qt::Key_Asterisk:     return Q_KEY_CODE_ASTERISK;
    case Qt::Key_Less:         return Q_KEY_CODE_LESS;
    case Qt::Key_Help:         return Q_KEY_CODE_HELP;
    case Qt::Key_Menu:         return Q_KEY_CODE_MENU;
    /*
     * Note: Qt 6.12 no longer has dedicated Qt::Key constants for the
     * keypad (Key_Kp0..Key_Kp9, Key_KpEnter, ...) or for multiply/
     * divide, so those keys are not mapped.
     */
    default:
        return -1;
    }
}

void QtGuestFrame::keyPressEvent(QKeyEvent *ev)
{
    int qcode = qt_key_to_qcode(ev);
    if (qcode < 0) {
        return;
    }
    qt_bridge_key(idx, qcode, true,
                  (ev->modifiers() & Qt::ControlModifier) != 0);
}

void QtGuestFrame::keyReleaseEvent(QKeyEvent *ev)
{
    int qcode = qt_key_to_qcode(ev);
    if (qcode < 0) {
        return;
    }
    qt_bridge_key(idx, qcode, false, false);
}

/* ------------------------------------------------------------------ */
/* Pointer                                                             */

bool QtGuestFrame::to_guest_point(const QPoint &p, int *gx, int *gy) const
{
    uint32_t w, h;
    const uint32_t *px;
    bool have;

    qt_bridge_fb_lock(idx);
    have = qt_bridge_fb_get(idx, &w, &h, &px);
    qt_bridge_fb_unlock(idx);

    if (!have) {
        return false;
    }
    QRect r = image_rect(size(), QSize((int)w, (int)h));
    if (!r.contains(p)) {
        return false;
    }
    *gx = (p.x() - r.x()) * (int)w / r.width();
    *gy = (p.y() - r.y()) * (int)h / r.height();
    if (*gx >= (int)w) {
        *gx = (int)w - 1;
    }
    if (*gy >= (int)h) {
        *gy = (int)h - 1;
    }
    return true;
}

static int qt_input_button(Qt::MouseButton b)
{
    switch (b) {
    case Qt::LeftButton:
        return INPUT_BUTTON_LEFT;
    case Qt::MiddleButton:
        return INPUT_BUTTON_MIDDLE;
    case Qt::RightButton:
        return INPUT_BUTTON_RIGHT;
    default:
        return -1;
    }
}

void QtGuestFrame::mousePressEvent(QMouseEvent *ev)
{
    int btn = qt_input_button(ev->button());
    QPoint p = ev->position().toPoint();
    int gx = 0, gy = 0;

    if (btn < 0) {
        return;
    }
    last_pos = p;
    qt_bridge_button(idx, btn, true, gx, gy,
                     to_guest_point(p, &gx, &gy));
}

void QtGuestFrame::mouseReleaseEvent(QMouseEvent *ev)
{
    int btn = qt_input_button(ev->button());
    QPoint p = ev->position().toPoint();
    int gx = 0, gy = 0;

    if (btn < 0) {
        return;
    }
    last_pos = p;
    qt_bridge_button(idx, btn, false, gx, gy,
                     to_guest_point(p, &gx, &gy));
}

void QtGuestFrame::mouseMoveEvent(QMouseEvent *ev)
{
    /*
     * Like the VNC driver, every motion is forwarded: on a touch
     * screen this updates the touch position (used while dragging),
     * on a relative mouse it moves the cursor.
     */
    QPoint p = ev->position().toPoint();
    int gx = 0, gy = 0;
    int dx = p.x() - last_pos.x();
    int dy = p.y() - last_pos.y();
    bool have = to_guest_point(p, &gx, &gy);

    last_pos = p;
    qt_bridge_move(idx, gx, gy, have, have ? 0 : dx, have ? 0 : dy);
}

void QtGuestFrame::wheelEvent(QWheelEvent *ev)
{
    QPoint p = ev->position().toPoint();
    int gx = 0, gy = 0;
    int btn;

    if (ev->angleDelta().y() > 0) {
        btn = INPUT_BUTTON_WHEEL_UP;
    } else if (ev->angleDelta().y() < 0) {
        btn = INPUT_BUTTON_WHEEL_DOWN;
    } else if (ev->angleDelta().x() < 0) {
        btn = INPUT_BUTTON_WHEEL_LEFT;
    } else if (ev->angleDelta().x() > 0) {
        btn = INPUT_BUTTON_WHEEL_RIGHT;
    } else {
        return;
    }

    bool have = to_guest_point(p, &gx, &gy);
    qt_bridge_wheel(idx, btn, gx, gy, have);
}

void QtGuestFrame::selftest_tap()
{
    uint32_t w, h;
    const uint32_t *px;
    int gx = 0, gy = 0;
    bool have;

    qt_bridge_fb_lock(idx);
    have = qt_bridge_fb_get(idx, &w, &h, &px);
    qt_bridge_fb_unlock(idx);
    if (!have) {
        return;
    }

    /*
     * Center of the (letterboxed) image, mapped like a real press.
     * Runs on the main thread under the BQL (via the event pump),
     * so the bridge calls must not take the lock.
     */
    QPoint p = image_rect(size(), QSize((int)w, (int)h)).center();
    have = to_guest_point(p, &gx, &gy);
    qt_bridge_button(idx, INPUT_BUTTON_LEFT, true, gx, gy, have);
    qt_bridge_button(idx, INPUT_BUTTON_LEFT, false, gx, gy, have);
    fprintf(stderr, "QEMU_QT: selftest tap at guest (%d,%d)\n", gx, gy);
}

/*
 * Diagnostic (off by default): with QEMU_QT_PNG_DIR set, save one
 * frame per ~5 s from console 0's paint path. The PNG shows exactly
 * what the window is painting (the framebuffer interpreted as
 * 0x00RRGGBB), which separates guest/device color issues from Qt
 * rendering issues.
 */
static void qt_dump_frame(const QImage &img, int idx)
{
    static const char *dir = getenv("QEMU_QT_PNG_DIR");
    static int count;
    static gint64 last;

    if (!dir || idx != 0 || img.isNull()) {
        return;
    }
    gint64 now = g_get_monotonic_time();
    if (now - last < 5 * G_USEC_PER_SEC) {
        return;
    }
    last = now;
    if (count >= 120) {
        return;
    }
    img.save(QString("%1/frame-%2.png")
               .arg(dir)
               .arg(QString::number(count++).rightJustified(3, '0')));
}
