/*
 * QEMU Qt display driver (Qt side)
 *
 * See qt-bridge.h for the C/C++ split. This file implements:
 *  - the GUI thread: a QApplication on its own thread, so the window
 *    and its input work independently of the QEMU main loop;
 *  - one window per guest display head, painting the (lock-protected)
 *    framebuffer with a letterbox, scaled by QEMU_QT_SCALE (default 2)
 *    and capped to the screen height on first show; the window is
 *    user-resizable, the image stays letterboxed and mouse coordinates
 *    are mapped through the letterbox;
 *  - keyboard input via the QKeyCode bridge (like the SDL2 driver),
 *    pointer input as absolute guest coordinates when the guest has an
 *    absolute input device (e.g. the JZ4740 ADC touchscreen), or as
 *    relative movement otherwise.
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
#include <cstdlib>
#include <cstring>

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

#include <QApplication>
#include <QByteArray>
#include <QCloseEvent>
#include <QColor>
#include <QCursor>
#include <QEvent>
#include <QGuiApplication>
#include <QImage>
#include <QKeyEvent>
#include <QMap>
#include <QMouseEvent>
#include <QObject>
#include <QPainter>
#include <QPixmap>
#include <QScreen>
#include <QPushButton>
#include <QResizeEvent>
#include <QSurfaceFormat>
#include <QTimer>
#include <QWheelEvent>
#include <QWidget>

/* ------------------------------------------------------------------ */
/* Cross-thread events                                                 */

class QtGuiEvent : public QEvent
{
public:
    QtGuiEvent(QEvent::Type type, int idx, int w, int h, int x, int y,
               const void *data, size_t data_len)
        : QEvent(type),
          idx(idx), w(w), h(h), x(x), y(y)
    {
        if (data && data_len) {
            this->data.append((const char *)data, data_len);
        }
    }

    int idx;
    int w, h;
    int x, y;
    QByteArray data;
};

void *qt_bridge_event_new(int type, int idx, int w, int h, int x, int y,
                          const void *data, size_t data_len)
{
    /* The id is offset by QEvent::User so Qt treats it as a custom
     * event; the handler subtracts the offset again. */
    return new QtGuiEvent((QEvent::Type)((int)QEvent::User + type),
                          idx, w, h, x, y, data, data_len);
}

/* ------------------------------------------------------------------ */
/* GUI thread objects                                                  */

class QtDisplayWindow;

class QtGuiController : public QObject
{
public:
    explicit QtGuiController(int scale)
        : scale(scale),
          selftest_taps(0)
    {
        selftest_timer.setInterval(15 * 1000);
        QObject::connect(&selftest_timer, &QTimer::timeout,
                         this, &QtGuiController::selftest_timeout);
    }

protected:
    bool event(QEvent *e) override;

private:
    QtDisplayWindow *window_for(int idx, int w, int h);
    void selftest_timeout();

    QMap<int, QtDisplayWindow *> windows;
    int scale;
    QTimer selftest_timer;
    int selftest_taps;
};

class QtDisplayWindow : public QWidget
{
public:
    QtDisplayWindow(int idx, int scale, int w, int h);

    void applyCursor(const QByteArray &data, int w, int h, int hot_x,
                     int hot_y);

    /*
     * Mark a (guest-coordinate) framebuffer region dirty: maps it
     * through the letterbox into window coordinates and schedules a
     * partial repaint of exactly that area.
     */
    void updateRegion(int gw, int gh, int x, int y);

    /*
     * Diagnostic (QEMU_QT_SELFTEST): tap the center of the image
     * through the real input bridge, to exercise the Qt -> QEMU
     * pointer path end to end.
     */
    void selftest_tap();

    /*
     * Diagnostic (QEMU_QT_EXIT_TEST): programmatically click the
     * Exit QEMU button — same signal path as a real mouse click.
     */
    void exit_test_click();

protected:
    void paintEvent(QPaintEvent *ev) override;
    void keyPressEvent(QKeyEvent *) override;
    void keyReleaseEvent(QKeyEvent *) override;
    void mousePressEvent(QMouseEvent *) override;
    void mouseReleaseEvent(QMouseEvent *) override;
    void mouseMoveEvent(QMouseEvent *) override;
    void wheelEvent(QWheelEvent *) override;
    void closeEvent(QCloseEvent *) override;
    void resizeEvent(QResizeEvent *) override;

private:
    /*
     * Widget coordinates -> guest coordinates. Returns false outside
     * the (letterboxed) image.
     */
    bool to_guest_point(const QPoint &p, int *gx, int *gy) const;

    /* Letterboxed image rectangle for a @img_size image in this window. */
    QRect image_rect(const QSize &img_size) const;

    /* Reposition the exit button (bottom-right corner). */
    void layout_exit_btn();

    int idx;
    QPoint last_pos;
    QPushButton *exit_btn;
};

/* ------------------------------------------------------------------ */
/* Window implementation                                               */

/*
 * Border painted around the image. This is 0: the window frame is
 * drawn by the compositor, not by us. On X11 (the default here) that
 * is a real native mutter frame (title bar + close button + shadow);
 * on native Wayland it is Qt's client-side decoration. A self-painted
 * ring would sit inside that frame and read as a doubled border.
 */
static const int kImageBorder = 0;

QtDisplayWindow::QtDisplayWindow(int idx, int scale, int w, int h)
    : idx(idx)
{
    /*
     * Title matches QEMU's own VNC/SPICE connection name: the -name
     * value if given, otherwise "QEMU <version>" (e.g. "QEMU 11.0.0").
     */
    const char *guest = qt_bridge_guest_name();
    QString title = (guest && *guest) ? QString::fromUtf8(guest)
                                      : QString("QEMU %1").arg(qt_bridge_qemu_version());
    if (idx > 0) {
        title += QString(" (console %1)").arg(idx);
    }
    setWindowTitle(title);
    setMouseTracking(true);
    resize(w * scale, h * scale);

    /*
     * Small overlay button (bottom-right corner) that requests a
     * guest poweroff — same path as closing the window
     * (qt_bridge_shutdown -> SHUTDOWN_CAUSE_HOST_UI). NoFocus keeps
     * the keyboard going to the guest; as a child widget it also
     * naturally swallows its own mouse events (no guest input while
     * over the button).
     */
    exit_btn = new QPushButton("Exit QEMU", this);
    exit_btn->setFocusPolicy(Qt::NoFocus);
    exit_btn->setFixedSize(76, 22);
    layout_exit_btn();
    QObject::connect(exit_btn, &QPushButton::clicked, this,
                     []() { qt_bridge_shutdown(); });
}

void QtDisplayWindow::layout_exit_btn()
{
    int inset = kImageBorder + 4;
    exit_btn->move(width() - exit_btn->width() - inset,
                   height() - exit_btn->height() - inset);
}

void QtDisplayWindow::resizeEvent(QResizeEvent *e)
{
    QWidget::resizeEvent(e);
    layout_exit_btn();
}

QRect QtDisplayWindow::image_rect(const QSize &img_size) const
{
    /* letterbox the image inside the window, inset by the border */
    QRect a(0, 0, size().width(), size().height());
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

bool QtDisplayWindow::to_guest_point(const QPoint &p, int *gx, int *gy) const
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
    QRect r = image_rect(QSize((int)w, (int)h));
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

void QtDisplayWindow::applyCursor(const QByteArray &data, int w, int h,
                                  int hot_x, int hot_y)
{
    if (w <= 0 || h <= 0 || data.size() != w * h * 4) {
        return;
    }
    /*
     * QEMUCursor pixels are 32-bit 0xAARRGGBB. Qt's QCursor has no
     * QImage constructor: go through a QPixmap.
     */
    QImage img((const uint8_t *)data.constData(), w, h, w * 4,
               QImage::Format_ARGB32);

    /*
     * Scale the guest cursor to the window's physical pixel scale,
     * like the rest of the guest image. The X11 cursor protocol is
     * not DPI-aware, so on this 2x-scaled host (1 guest px = 4
     * physical px here) the raw 12x19 guest cursor would show as a
     * speck next to the host's 48-px native cursor.
     */
    double ps = 1.0;  /* guest px -> physical px */
    {
        uint32_t gw, gh;
        const uint32_t *px;
        bool have;

        qt_bridge_fb_lock(idx);
        have = qt_bridge_fb_get(idx, &gw, &gh, &px);
        qt_bridge_fb_unlock(idx);
        if (have && gw) {
            ps = double(width() * qMax(1.0, devicePixelRatio())) / double(gw);
        }
    }
    if (ps > 1.01) {
        int sw = int(w * ps + 0.5), sh = int(h * ps + 0.5);
        if (sw > 0 && sh > 0) {
            img = img.scaled(sw, sh, Qt::IgnoreAspectRatio,
                             Qt::SmoothTransformation);
            hot_x = int(hot_x * ps + 0.5);
            hot_y = int(hot_y * ps + 0.5);
        }
    }
    setCursor(QCursor(QPixmap::fromImage(img), hot_x, hot_y));
}

void QtDisplayWindow::selftest_tap()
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
    QPoint p = image_rect(QSize((int)w, (int)h)).center();
    have = to_guest_point(p, &gx, &gy);
    qt_bridge_button(idx, INPUT_BUTTON_LEFT, true, gx, gy, have);
    qt_bridge_button(idx, INPUT_BUTTON_LEFT, false, gx, gy, have);
    fprintf(stderr, "QEMU_QT: selftest tap at guest (%d,%d)\n", gx, gy);
}

void QtDisplayWindow::exit_test_click()
{
    /*
     * click() emits clicked() exactly as a real mouse press/release
     * would, so this exercises the whole chain: button ->
     * qt_bridge_shutdown() -> SHUTDOWN_CAUSE_HOST_UI.
     */
    fprintf(stderr, "QEMU_QT: exit-test: clicking Exit QEMU button\n");
    exit_btn->click();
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

void QtDisplayWindow::paintEvent(QPaintEvent *ev)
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
        }
        qt_bridge_fb_unlock(idx);
    }

    qt_dump_frame(img, idx);

    QPainter p(this);
    /*
     * Only the dirty region is repainted (updateRegion() maps the
     * guest's changed rows through the letterbox). The dark fill
     * covers letterbox margins (so an oversized window does not show
     * the widget's theme background) and the image area before the
     * image is drawn over it. The window frame itself is the
     * compositor's: native mutter frame on X11, CSD on Wayland — see
     * kImageBorder.
     */
    QRegion dirty = ev->region();
    for (int i = 0; i < dirty.rectCount(); i++) {
        p.fillRect(dirty.rects()[i], QColor(0x10, 0x10, 0x10));
    }
    if (img.isNull()) {
        return;
    }

    QRect ir = image_rect(QSize(img.width(), img.height()));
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

void QtDisplayWindow::updateRegion(int gw, int gh, int x, int y)
{
    uint32_t w, h;
    const uint32_t *px;

    qt_bridge_fb_lock(idx);
    bool have = qt_bridge_fb_get(idx, &w, &h, &px);
    qt_bridge_fb_unlock(idx);

    if (!have) {
        update();
        return;
    }
    /* full-frame update (e.g. right after a resize): repaint all */
    if (x <= 0 && y <= 0 && gw >= (int)w && gh >= (int)h) {
        update();
        return;
    }

    QRect ir = image_rect(QSize((int)w, (int)h));
    if (ir.width() <= 0 || ir.height() <= 0) {
        update();
        return;
    }
    int rx = ir.x() + (int64_t)x * ir.width() / w;
    int ry = ir.y() + (int64_t)y * ir.height() / h;
    int rw = (int64_t)gw * ir.width() / w + 1;
    int rh = (int64_t)gh * ir.height() / h + 1;
    QRect r(rx, ry, rw, rh);
    r = r.intersected(rect());
    if (!r.isNull()) {
        update(r);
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

void QtDisplayWindow::keyPressEvent(QKeyEvent *ev)
{
    int qcode = qt_key_to_qcode(ev);
    if (qcode < 0) {
        return;
    }
    qt_bridge_key(idx, qcode, true,
                  (ev->modifiers() & Qt::ControlModifier) != 0);
}

void QtDisplayWindow::keyReleaseEvent(QKeyEvent *ev)
{
    int qcode = qt_key_to_qcode(ev);
    if (qcode < 0) {
        return;
    }
    qt_bridge_key(idx, qcode, false, false);
}

/* ------------------------------------------------------------------ */
/* Pointer                                                             */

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

void QtDisplayWindow::mousePressEvent(QMouseEvent *ev)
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

void QtDisplayWindow::mouseReleaseEvent(QMouseEvent *ev)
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

void QtDisplayWindow::mouseMoveEvent(QMouseEvent *ev)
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

void QtDisplayWindow::wheelEvent(QWheelEvent *ev)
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

void QtDisplayWindow::closeEvent(QCloseEvent *e)
{
    if (qt_bridge_window_close_allowed()) {
        e->accept();
        close();
        qt_bridge_shutdown();
    } else {
        e->ignore();
        hide();
    }
}

/* ------------------------------------------------------------------ */
/* Controller (receives the posted cross-thread events)                */

/*
 * Events posted with qt_bridge_post_event() are owned by Qt's event
 * dispatcher (deleted after the receiver's QObject::event() has run),
 * so no manual delete here.
 */
bool QtGuiController::event(QEvent *e)
{
    if (e->type() < QEvent::User) {
        return QObject::event(e);
    }

    const QtGuiEvent *ev = static_cast<const QtGuiEvent *>(e);
    switch ((int)e->type() - (int)QEvent::User) {
    case QT_GUI_EVENT_SURFACE:
        window_for(ev->idx, ev->w, ev->h);
        break;
    case QT_GUI_EVENT_SURFACE_GONE:
        delete windows.take(ev->idx);
        break;
    case QT_GUI_EVENT_UPDATE:
        if (QtDisplayWindow *win = windows.value(ev->idx)) {
            win->updateRegion(ev->w, ev->h, ev->x, ev->y);
        }
        break;
    case QT_GUI_EVENT_CURSOR:
        if (QtDisplayWindow *win = windows.value(ev->idx)) {
            win->applyCursor(ev->data, ev->w, ev->h, ev->x, ev->y);
        }
        break;
    default:
        break;
    }
    return true;
}

QtDisplayWindow *QtGuiController::window_for(int idx, int w, int h)
{
    QtDisplayWindow *win = windows.value(idx, nullptr);
    int eff = scale;
    /* do not start with a window taller than the screen */
    if (QScreen *scr = QGuiApplication::primaryScreen()) {
        int fit = h > 0 ? scr->availableGeometry().height() / h : 0;
        if (fit > 0 && fit < eff) {
            eff = fit;
        }
    }
    if (!win) {
        win = new QtDisplayWindow(idx, eff, w, h);
        windows.insert(idx, win);
        win->show();
    } else {
        win->resize(w * eff, h * eff);
    }
    if (idx == 0 && getenv("QEMU_QT_SELFTEST") &&
        !selftest_timer.isActive()) {
        selftest_timer.start();
    }
    if (idx == 0 && getenv("QEMU_QT_EXIT_TEST")) {
        /*
         * Diagnostic: verify the Exit QEMU button end to end without
         * a host pointer — click it 10 s after the window is shown
         * (the desktop must be up first for the exit to be visible).
         */
        QTimer::singleShot(10000, win, [win]() {
            win->exit_test_click();
        });
    }
    if (getenv("QEMU_QT_DEBUG")) {
        fprintf(stderr, "QEMU_QT: window %d %dx%d (eff scale %d)\n",
                idx, win->width(), win->height(), eff);
    }
    return win;
}

void QtGuiController::selftest_timeout()
{
    if (++selftest_taps > 12) {
        selftest_timer.stop();
        return;
    }
    if (QtDisplayWindow *win = windows.value(0)) {
        win->selftest_tap();
    }
}

/* ------------------------------------------------------------------ */
/* GUI thread                                                          */

static QApplication *qt_app = nullptr;
static QtGuiController *qt_controller = nullptr;

/*
 * The QApplication is created on the QEMU main-loop thread and its events
 * are pumped from the main loop (see qt_bridge_pump()), instead of running
 * a blocking exec() on a second thread.
 *
 * This Qt build dispatches events through GLib (QPAEventDispatcherGlib),
 * and in this environment every thread sees the same default GMainContext
 * (g_main_context_default() is not per-thread here). Running Qt's event
 * loop on a second thread would therefore drive that context concurrently
 * with QEMU's own main-loop GLib dispatch, corrupting the shared source
 * list. Keeping Qt on the main thread makes all GLib access single-threaded
 * (the same arrangement as QEMU's GTK backend).
 */
void qt_bridge_gui_start(void)
{
    int scale = 2;
    const char *env = getenv("QEMU_QT_SCALE");

    if (env) {
        scale = atoi(env);
    }
    if (scale < 1) {
        scale = 1;
    }

    /*
     * The display window is opaque: request a no-alpha surface
     * (XRGB8888). Some Qt builds flush the software (shm) Wayland
     * buffer with zeroed alpha bytes; with an ARGB surface format the
     * compositor then shows the (white) desktop background through
     * the whole window. With no alpha channel the window content is
     * always composited as opaque.
     */
    QSurfaceFormat fmt = QSurfaceFormat::defaultFormat();
    fmt.setAlphaBufferSize(0);
    QSurfaceFormat::setDefaultFormat(fmt);

    /*
     * Qt keeps this raw char** for the lifetime of the app:
     * QCoreApplicationPrivate::appName() and applicationFilePath() read
     * d->argv[0] lazily (the xcb platform plugin does so while handling
     * X session-manager messages). It must therefore live in static
     * storage; a stack array dangles the moment this function returns
     * and the first late read crashes.
     */
    static const char app_name[] = "qemu-system";
    static int argc = 1;
    static char *argv[] = { (char *)app_name, nullptr };
    qt_app = new QApplication(argc, argv);
    qt_controller = new QtGuiController(scale);

    if (getenv("QEMU_QT_DEBUG")) {
        if (QScreen *scr = QGuiApplication::primaryScreen()) {
            fprintf(stderr,
                "QEMU_QT: screen %dx%d dpr=%.2f available %dx%d\n",
                scr->geometry().width(), scr->geometry().height(),
                scr->devicePixelRatio(),
                scr->availableGeometry().width(),
                scr->availableGeometry().height());
        }
    }
}

/*
 * Pump pending Qt events. Called from the QEMU main loop (with the BQL
 * held) after each poll, so the display repaints and input handlers run
 * on the main thread.
 */
void qt_bridge_pump(void)
{
    if (qt_app) {
        qt_app->processEvents();
    }
}

void qt_bridge_gui_stop(void)
{
    delete qt_controller;
    qt_controller = nullptr;
    delete qt_app;
    qt_app = nullptr;
}

void qt_bridge_post_event(void *ev)
{
    QEvent *qev = static_cast<QEvent *>(ev);

    /*
     * Ownership of the event passes to Qt's event dispatcher (Qt
     * deletes it after the receiver's QObject::event() has run).
     * Everything runs on the main thread, so a plain pointer check is
     * enough; the event is picked up by the next qt_bridge_pump().
     */
    if (qt_controller) {
        QCoreApplication::postEvent(qt_controller, qev);
        return;
    }
    delete qev;
}
