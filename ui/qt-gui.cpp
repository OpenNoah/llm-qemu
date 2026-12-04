/*
 * QEMU Qt display driver (Qt side)
 *
 * See qt-bridge.h for the C/C++ split. This file implements:
 *  - the GUI app: a QApplication created on the QEMU main thread and
 *    pumped from the main loop (doc/qt-display.md, "Design"), so the
 *    window and its input run alongside the guest;
 *  - one window per guest display head (QtDisplayWindow): window
 *    lifecycle, exit key and event routing. The (lock-protected)
 *    guest framebuffer is drawn by a dedicated child widget,
 *    QtGuestFrame (qt-guest-frame.{h,cpp}), letterboxed and sized by
 *    QEMU_QT_SCALE (default 2): the guest frame is a nominal 320x240
 *    guest area (hardcoded for now) occupying N times that in
 *    *physical* monitor pixels (the Qt logical size divides by the
 *    screen's device pixel ratio), capped to the screen height on
 *    first show; the window is user-resizable, the real guest
 *    framebuffer is letterboxed into the area and mouse coordinates
 *    are mapped through the letterbox. With
 *    QEMU_QT_KEYPAD (console 0), the NP1500/NP1501 virtual keypad
 *    (qt-keypad.{h,cpp}) is merged into the window: a QGridLayout
 *    with a QEMU-management row (1x/2x/3x/4x guest screen size,
 *    Key Map, Exit QEMU) above the guest image,
 *    the top-shell D-pad and C/A/B/G keys flanking it, and the
 *    bottom-shell QWERTY block below.
 *    QtGuestFrame also owns all guest input: keyboard via the QKeyCode
 *    bridge (like the SDL2 driver), pointer input as absolute guest
 *    coordinates when the guest has an absolute input device (e.g. the
 *    JZ4740 ADC touchscreen), or as relative movement otherwise.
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
#include <ctime>

#include <glib.h>

#include "qt-bridge.h"

#include "qt-guest-frame.h"
#include "qt-keypad.h"

#include <QAbstractButton>
#include <QApplication>
#include <QByteArray>
#include <QButtonGroup>
#include <QCloseEvent>
#include <QColor>
#include <QEvent>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QImage>
#include <QLabel>
#include <QMap>
#include <QObject>
#include <QPainter>
#include <QPixmap>
#include <QScreen>
#include <QPushButton>
#include <QResizeEvent>
#include <QSurfaceFormat>
#include <QTimer>
#include <QVBoxLayout>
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

/*
 * The nominal guest framebuffer size for window sizing (hardcoded
 * for now): the guest frame of a window at scale factor N occupies
 * (kGuestW, kGuestH) x N in *physical* monitor pixels (the Qt
 * logical size divides by the screen's device pixel ratio). The real
 * guest framebuffer is letterboxed into that area by QtGuestFrame,
 * so the window size is independent of the guest's actual
 * resolution.
 */
static const int kGuestW = 320;
static const int kGuestH = 240;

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

    /*
     * Guest screen size factor (the management row's 1x..4x buttons
     * and QEMU_QT_SCALE): resize every window now and use it for the
     * windows created afterwards (the guest frame then occupies N
     * times the nominal 320x240 guest area in physical monitor
     * pixels).
     */
    void set_scale(int s);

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

/*
 * The QApplication owned by the GUI thread (created in
 * qt_bridge_gui_start below). Everything that needs it must go
 * through this pointer, never the qApp macro: qApp is
 * QCoreApplication::instance(), which is header-inline and reads the
 * QCoreApplication::self global — any reference to that global data
 * symbol from the executable makes the linker create a copy
 * relocation for it, splitting it between the executable's stale
 * copy and libQt6Core's live one, and this wayland build then
 * crashes in the startup screenAdded emit (qGuiApp NULL).
 */
static QApplication *qt_app = nullptr;
static QtGuiController *qt_controller = nullptr;

class QtDisplayWindow : public QWidget
{
public:
    QtDisplayWindow(int idx, int scale);

    /*
     * Guest framebuffer region changed (guest coordinates). Schedules
     * a full repaint of the window — see updateRegion() for why the
     * update is not per-row partial.
     */
    void updateRegion(int gw, int gh, int x, int y);

    /*
     * Diagnostic (QEMU_QT_EXIT_TEST): programmatically click the
     * Exit QEMU key (merged keypad) or button (no-keypad mode) —
     * same signal path as a real mouse click.
     */
    void exit_test_click();

    /*
     * The "Key Map" toggle (keypad mode only): flip every keycap and
     * the D-pad's four directions into the key-map view — each prints
     * the QKeyCode it drives in the guest's matrix instead of its key
     * print — and back on the next click. No dialog, no input change:
     * the keys still send what they sent, the guest keeps running.
     */
    void show_keymap();

    /*
     * The guest-frame child widget (painting and all guest input live
     * there); the controller's selftest reaches it through this.
     */
    QtGuestFrame *guest_frame() const { return guest; }

    /*
     * The guest screen size factor (the management row's 1x..4x
     * buttons): the guest frame then occupies N times the nominal
     * 320x240 guest area in *physical* monitor pixels (HiDPI: the
     * Qt logical size divides by the device pixel ratio); with the
     * merged keypad the frame around the image (D-pad, C/A/B/G
     * column, key block, management row) is kept.
     */
    void set_scale(int s);

protected:
    void paintEvent(QPaintEvent *ev) override;
    void closeEvent(QCloseEvent *) override;
    void resizeEvent(QResizeEvent *) override;

private:
    /* Reposition the exit button (bottom-right, no-keypad mode). */
    void layout_exit_btn();
    /* Window size for a (gw, gh) guest image area. */
    QSize guest_size(int gw, int gh) const;
    /* Apply the scale factor: resize to guest_size(gw, gh) at it. */
    void apply_scale();
    /*
     * The 1x..4x buttons describe the nominal size only: once the
     * user has resized the window, the guest frame no longer matches
     * the lit factor, so the lit button is deactivated (unchecked)
     * until a factor is picked again — a factor click then resizes
     * the window back to the nominal size.
     */
    void deactivate_scale_lit();

    int idx;
    int scale;  /* guest screen size factor (N x the nominal guest area) */
    /*
     * Set by apply_scale() around its resize(): the resizeEvent()s
     * it produces are programmatic (a factor was picked) and must
     * not be read as user resizes — size comparison can't tell the
     * two apart (the window's settled size doesn't exactly match
     * guest_size(), e.g. the startup layout race). An event belongs
     * to the operation only when it lands on pending_scale_target:
     * un-maximizing first emits an intermediate restore event.
     */
    bool pending_scale_resize;
    QSize pending_scale_target;
    QtGuestFrame *guest;
    QPushButton *exit_btn;

    /*
     * The merged NP1500 virtual keypad (QEMU_QT_KEYPAD, console 0):
     * all children of this window, kept in the constructor's
     * QGridLayout (row 0: management row, row 1: D-pad | guest |
     * C/A/B/G, row 2: the QWERTY block).
     */
    bool keypad_mode;
    QtKeypad *keypad;    /* the bottom-shell QWERTY block */
    QWidget *mgmt;       /* the QEMU-management row */
    QtDpad *dpad;        /* the top-shell 4-directional key */
    QWidget *top_keys;   /* the top-shell C/A/B/G column */
    QtKeypadKey *exit_key;  /* the Exit QEMU management key */
    QWidget *pin_keys;  /* the dedicated pin keys (Power + 3 toggles) */
    QPushButton *keymap_btn;  /* the Key Map toggle button */
    bool keymap_view;  /* the Key Map toggle state (keycaps show qcodes) */
    QButtonGroup *scale_group;  /* the 1x..4x guest size buttons (keypad mode) */
};

/* ------------------------------------------------------------------ */
/* Window implementation                                               */

QtDisplayWindow::QtDisplayWindow(int idx, int scale)
    : idx(idx)
    , scale(scale < 1 ? 1 : scale)
    , pending_scale_resize(false)
    , pending_scale_target()
    , guest(nullptr)
    , exit_btn(nullptr)
    , keypad_mode(idx == 0 && getenv("QEMU_QT_KEYPAD") != nullptr)
    , keypad(nullptr)
    , mgmt(nullptr)
    , dpad(nullptr)
    , top_keys(nullptr)
    , exit_key(nullptr)
    , pin_keys(nullptr)
    , keymap_btn(nullptr)
    , keymap_view(false)
    , scale_group(nullptr)
{
    /*
     * Title matches QEMU's own VNC/SPICE connection name: the -name
     * value if given, otherwise "QEMU <version>" (e.g. "QEMU 11.0.0").
     */
    const char *guest_name = qt_bridge_guest_name();
    QString title = (guest_name && *guest_name)
                        ? QString::fromUtf8(guest_name)
                        : QString("QEMU %1").arg(qt_bridge_qemu_version());
    if (idx > 0) {
        title += QString(" (console %1)").arg(idx);
    }
    setWindowTitle(title);

    /*
     * Child that draws the guest's framebuffer and receives all guest
     * input (see qt-guest-frame.h).
     */
    guest = new QtGuestFrame(idx, this);

    if (keypad_mode) {
        /*
         * The NP1500/NP1501 virtual keypad merged into this window
         * (doc/qt-display.md): the physical clamshell layout as a
         * QGridLayout —
         *
         *   row 0: the QEMU-management row (host controls: Key Map,
         *          Exit QEMU — the window's former exit button, moved
         *          here);
         *   row 1: the dedicated pin keys at the top of the D-pad
         *          column, below the management row (qt_keypad_
         *          pin_keys(): Power — the device's physical power
         *          button, pin 0/f12 — plus the USB port / Charging /
         *          SD card state toggles, pins 2/1/3, f10/f9/f11) |
         *          the guest image (spanning rows 1-2) | the 4 keys
         *          right of the screen (the device's C/A/B/G, printed
         *          Back/PgUp/PgDown/Enter; C/G duplicate 返回/输入 so
         *          the keymap sends them as Fn keys F5/F4; the round
         *          element among them is decoration);
         *   row 2: the top-shell D-pad, below the pin keys in the
         *          same column;
         *   row 3: the bottom-shell QWERTY block (QtKeypad).
         *
         * Every device key drives console 0 through the same
         * qt_bridge_key() path as the host keyboard; the keycaps are
         * NoFocus children, so the guest frame keeps keyboard focus.
         */
        keypad = new QtKeypad(idx, this);
        dpad = new QtDpad(idx, qt_app, this);
        top_keys = qt_keypad_top_keys(idx, this);

        /*
         * The device's dedicated pin keys (np1501/keymap.yaml
         * pin-0..3): Power (press/release) below it the USB port /
         * Charging / SD card state toggles — see qt_keypad_pin_keys()
         * in qt-keypad.cpp for the wiring and each pin's meaning.
         */
        pin_keys = qt_keypad_pin_keys(idx, this);

        /* the QEMU-management row: host controls, not guest keys */
        mgmt = new QWidget(this);
        QHBoxLayout *mh = new QHBoxLayout(mgmt);
        mh->setContentsMargins(0, 0, 0, 0);
        QLabel *tag = new QLabel("QEMU", mgmt);
        tag->setStyleSheet("color: #8a8a8a;");
        exit_key = new QtKeypadKey("Exit QEMU", QString(), 0, idx,
                                   mgmt, /* host_action */ true);
        exit_key->setFixedSize(88, 24);

        /*
         * The keycap-style button palette shared by the Key Map
         * toggle and the 1x..4x guest size buttons: mirrors the
         * keycap palette of QtKeypadKey's paintEvent (dark body,
         * blue while active — the buttons stay lit with their
         * state, :checked not :pressed).
         */
        static const char mgmt_btn_style[] =
            "QPushButton { background: #303030; color: #eeeeee;"
            "  border: 1px solid #1a1a1a; border-radius: 4px; }"
            "QPushButton:hover { background: #3d3d3d; }"
            "QPushButton:checked { background: #24507e;"
            "  border-color: #4a7ab5; }";

        /*
         * Toggles the keycaps' key-map display. A plain checkable
         * button, not a QtKeypadKey: it is a host control with no
         * matrix keycap of its own.
         */
        keymap_btn = new QPushButton("Key Map", mgmt);
        keymap_btn->setFocusPolicy(Qt::NoFocus);
        keymap_btn->setCheckable(true);
        keymap_btn->setFixedSize(72, 24);
        keymap_btn->setStyleSheet(mgmt_btn_style);
        QObject::connect(keymap_btn, &QPushButton::clicked, this,
                         [this]() { show_keymap(); });

        mh->addWidget(tag);
        mh->addStretch();

        /*
         * Guest screen size (1x..4x): the guest frame occupies N
         * times the nominal 320x240 guest area in *physical*
         * monitor pixels (HiDPI: the Qt logical size divides by the
         * screen's device pixel ratio). One lit at a time; the
         * window's current factor starts lit.
         *
         * The group is deliberately NOT exclusive: Qt refuses to
         * uncheck a lit button that belongs to an exclusive group
         * (QAbstractButton::setChecked(false) silently returns),
         * which would make "deactivate on user resize" impossible.
         * Exclusivity is maintained in the buttonToggled handler
         * below instead.
         */
        scale_group = new QButtonGroup(mgmt);
        scale_group->setExclusive(false);
        for (int s = 1; s <= 4; s++) {
            QPushButton *b = new QPushButton(QString("%1x").arg(s),
                                             mgmt);
            b->setFocusPolicy(Qt::NoFocus);
            b->setCheckable(true);
            b->setFixedSize(30, 24);
            b->setStyleSheet(mgmt_btn_style);
            scale_group->addButton(b, s);
            mh->addWidget(b);
        }
        if (QAbstractButton *cur = scale_group->button(scale)) {
            cur->setChecked(true);
        }
        QObject::connect(scale_group, &QButtonGroup::buttonToggled, this,
                         [this](QAbstractButton *b, bool on) {
                             if (!on) {
                                 return;
                             }
                             /*
                              * The group is non-exclusive, so
                              * exclusivity is managed here: clear
                              * the other factors before applying
                              * the chosen one (unchecking a sibling
                              * re-enters this handler with on=false
                              * only, which returns above).
                              */
                             for (QAbstractButton *other
                                      : scale_group->buttons()) {
                                 if (other != b && other->isChecked()) {
                                     other->setChecked(false);
                                 }
                             }
                             qt_controller->set_scale(scale_group->id(b));
                         });
        mh->addSpacing(10);
        mh->addWidget(keymap_btn);
        mh->addWidget(exit_key);

        QGridLayout *grid = new QGridLayout(this);
        grid->setContentsMargins(8, 8, 8, 8);
        grid->setSpacing(8);
        grid->addWidget(mgmt, 0, 0, 1, 3);
        grid->addWidget(pin_keys, 1, 0);
        /*
         * AlignCenter: the guest is pinned to the nominal size by
         * apply_scale() (setFixedSize), so when the window is wider
         * than the natural layout (the fixed-size keypad frame at
         * small scale factors) the frame stays its size and is
         * centered in the stretched cell instead of growing with it.
         */
        grid->addWidget(guest, 1, 1, 2, 1, Qt::AlignCenter);
        grid->addWidget(top_keys, 1, 2, 2, 1, Qt::AlignCenter);
        grid->addWidget(dpad, 2, 0, Qt::AlignCenter);
        grid->addWidget(keypad, 3, 0, 1, 3);
        grid->setColumnStretch(1, 1);
        /*
         * All the stretch goes to the D-pad row: the pin keys stay
         * flush below the management row, the D-pad keeps its
         * centered place next to the guest.
         */
        grid->setRowStretch(2, 1);

        /* start sized so the guest image keeps its normal size */
        apply_scale();
    } else {
        apply_scale();
        guest->setGeometry(0, 0, width(), height());

        /*
         * Small overlay button (bottom-right corner) that requests a
         * guest poweroff — same path as closing the window
         * (qt_bridge_shutdown -> SHUTDOWN_CAUSE_HOST_UI). NoFocus
         * keeps the keyboard going to the guest; as a child widget
         * it also naturally swallows its own mouse events (no guest
         * input while over the button).
         */
        exit_btn = new QPushButton("Exit QEMU", this);
        exit_btn->setFocusPolicy(Qt::NoFocus);
        exit_btn->setFixedSize(76, 22);
        layout_exit_btn();
        QObject::connect(exit_btn, &QPushButton::clicked, this,
                         []() { qt_bridge_shutdown(); });
    }
}

void QtDisplayWindow::show_keymap()
{
    /*
     * Flip every keycap (the QWERTY block, the top-shell column, the
     * D-pad) into — or back out of — the key-map view, where each
     * prints the QKeyCode it drives in the guest's matrix. The top
     * column's keys live outside the QtKeypad block, hence the
     * separate helper (qt-keypad.h).
     */
    keymap_view = !keymap_view;
    keypad->set_keymap_view(keymap_view);
    dpad->set_keymap_view(keymap_view);
    qt_keypad_column_set_keymap_view(top_keys, keymap_view);
    qt_keypad_column_set_keymap_view(pin_keys, keymap_view);
    keymap_btn->setChecked(keymap_view);
}

QSize QtDisplayWindow::guest_size(int gw, int gh) const
{
    if (!keypad_mode) {
        return QSize(gw, gh);
    }
    /*
     * The fixed frame around the guest image: the side columns
     * (D-pad column + C/A/B/G) for the width, the management row +
     * key block for the height, each with the grid margins/spacing
     * (4 rows: 2 margins + 3 spacings = 6 * 8 — the pin-keys row sits
     * inside the guest's row span). Never narrower than the key block
     * (centered in the panel).
     */
    int frame_w = dpad->width() + top_keys->width() + 4 * 8;
    int frame_h = mgmt->sizeHint().height() + keypad->sizeHint().height()
                  + 6 * 8;
    return QSize(qMax(gw + frame_w, keypad->sizeHint().width()),
                 gh + frame_h);
}

void QtDisplayWindow::set_scale(int s)
{
    scale = s < 1 ? 1 : s;
    apply_scale();
}

void QtDisplayWindow::apply_scale()
{
    /*
     * The guest frame occupies `scale` times the nominal 320x240
     * guest area in *physical* monitor pixels. Qt sizes are logical
     * (physical = logical x device pixel ratio), so divide — on a
     * 2x HiDPI monitor 2x is a 320x240 logical area, on a 1x
     * display a 640x480 one.
     */
    double dpr = devicePixelRatioF();
    if (dpr <= 0.0) {
        dpr = 1.0;
    }
    int glw = qMax(1, (int)qRound(kGuestW * scale / dpr));
    int glh = qMax(1, (int)qRound(kGuestH * scale / dpr));
    if (keypad_mode) {
        /*
         * Pin the guest frame to the nominal guest area (scale x the
         * 320x240 nominal in physical px). It must not stretch with
         * the window: the fixed-size keypad frame (the QWERTY block)
         * is wider than guest+side-columns at small scale factors, so
         * the window is wider than the natural layout and the grid's
         * column/row stretch would otherwise grow the guest frame and
         * scale the image up (490x368 instead of 320x240 at 1x). The
         * image is letterboxed to the widget in image_rect(), so a
         * widget that exactly matches the nominal area draws it at
         * the intended size; the surplus window space stays dark
         * around the centered frame.
         */
        guest->setFixedSize(glw, glh);
    }
    QSize target = guest_size(glw, glh);
    if (target != size()) {
        /*
         * Arm the flag so the resizeEvent()s this produces are not
         * read as user resizes (see deactivate_scale_lit()). The
         * != size() guard matters: a resize() to the current size
         * produces no resizeEvent, and a stale flag would then
         * swallow the user's next manual resize.
         */
        pending_scale_resize = true;
        pending_scale_target = target;
        if (isMaximized() || isFullScreen()) {
            /*
             * Un-maximize first, then resize after a short 100 ms
             * delay: the compositor answers the un-maximize with a
             * configure carrying the pre-maximize geometry, and it
             * is processed *after* any configure emitted in the same
             * event-loop pass, so a same-pass resize() — even one
             * deferred by QTimer::singleShot(0) — gets clobbered by
             * that restore configure (the window flashes to the
             * factor size, then snaps back). 100 ms clears the
             * un-maximize round trip. The pending flag keeps the
             * restore event from deactivating the just-picked
             * factor.
             */
            showNormal();
            QTimer::singleShot(100, this, [this]() {
                resize(pending_scale_target);
            });
        } else {
            resize(target);
        }
    }
}

void QtDisplayWindow::deactivate_scale_lit()
{
    /*
     * The window was resized outside apply_scale() (the user dragged
     * a border, maximized, ...): the guest frame no longer matches
     * the lit factor, so it is deactivated (QButtonGroup allows the
     * group to end up with no checked button; the buttonToggled
     * handler only acts on checking) until a factor is picked again
     * — a factor click resizes the window back to the nominal size
     * and lights up.
     */
    if (QAbstractButton *lit = scale_group->checkedButton()) {
        bool before = lit->isChecked();
        lit->setChecked(false);
        /*
         * The button's own repaint of the small check-state change is
         * not reliably flushed by the main-loop pump; a full window
         * repaint (which re-enters the window's paintEvent) always is.
         */
        update();
        if (getenv("QEMU_QT_DEBUG")) {
            fprintf(stderr, "QEMU_QT: t=%.1f window %d resized to %dx%d "
                    "by the user, deactivating %s: checked %d -> %d\n",
                    (double)time(NULL), idx, width(), height(),
                    lit->text().toUtf8().constData(), before,
                    lit->isChecked());
        }
    }
}

void QtDisplayWindow::layout_exit_btn()
{
    int inset = QtGuestFrame::kImageBorder + 4;
    exit_btn->move(width() - exit_btn->width() - inset,
                   height() - exit_btn->height() - inset);
}

void QtDisplayWindow::resizeEvent(QResizeEvent *e)
{
    QWidget::resizeEvent(e);
    if (keypad_mode) {
        if (pending_scale_resize) {
            /*
             * A programmatic resize is in flight: an event belongs to
             * it only when it lands on the target size; anything
             * else (e.g. the restore geometry the compositor sends
             * after the showNormal() of apply_scale()) must not
             * deactivate the just-picked factor.
             */
            if (size() == pending_scale_target) {
                pending_scale_resize = false;
            }
        } else {
            deactivate_scale_lit();
        }
        if (getenv("QEMU_QT_DEBUG")) {
            fprintf(stderr, "QEMU_QT: t=%.1f window %d resize to %dx%d: "
                    "1x=%d 2x=%d 3x=%d 4x=%d (pending=%d)\n",
                    (double)time(NULL), idx, width(), height(),
                    scale_group->button(1)->isChecked(),
                    scale_group->button(2)->isChecked(),
                    scale_group->button(3)->isChecked(),
                    scale_group->button(4)->isChecked(),
                    pending_scale_resize);
        }
        return;  /* the grid layout keeps the keypad pieces in place */
    }
    guest->setGeometry(0, 0, width(), height());
    layout_exit_btn();
}

void QtDisplayWindow::exit_test_click()
{
    /*
     * click() emits clicked() exactly as a real mouse press/release
     * would, so this exercises the whole chain: the Exit QEMU
     * key/button -> qt_bridge_shutdown() -> SHUTDOWN_CAUSE_HOST_UI.
     */
    fprintf(stderr, "QEMU_QT: exit-test: clicking Exit QEMU %s\n",
            keypad_mode ? "key" : "button");
    QAbstractButton *btn =
        keypad_mode ? static_cast<QAbstractButton *>(exit_key)
                    : static_cast<QAbstractButton *>(exit_btn);
    btn->click();
}

void QtDisplayWindow::paintEvent(QPaintEvent *ev)
{
    /*
     * The guest's framebuffer is drawn by the guest child widget (see
     * QtGuestFrame). This window itself only dark-fills whatever
     * reaches it (e.g. transient resize leftovers) so the theme
     * background never shows through.
     */
    QPainter p(this);
    for (int i = 0; i < ev->region().rectCount(); i++) {
        p.fillRect(ev->region().rects()[i], QColor(0x10, 0x10, 0x10));
    }
}

void QtDisplayWindow::updateRegion(int gw, int gh, int x, int y)
{
    Q_UNUSED(gw)
    Q_UNUSED(gh)
    Q_UNUSED(x)
    Q_UNUSED(y)
    /*
     * Always repaint the whole window, not just the changed guest
     * rows: a full repaint rewrites every pixel of the guest area
     * (and dark-fills the rest) on each update, so the committed
     * Wayland buffer can never mix stale states (e.g. while the
     * window is being dragged or resized). The guest framebuffer is
     * only 320x240, so a full repaint is cheap.
     */
    guest->update();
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
        int avail = scr->availableGeometry().height();
        if (idx == 0 && getenv("QEMU_QT_KEYPAD") != nullptr) {
            /* the merged keypad frame (management row + key block) */
            avail -= 224;
        }
        /*
         * The logical guest area at factor N is kGuestH * N / dpr
         * (physical monitor pixels = logical x dpr), so the largest
         * N that fits the screen height is avail * dpr / kGuestH.
         */
        double dpr = scr->devicePixelRatio();
        if (dpr <= 0.0) {
            dpr = 1.0;
        }
        int fit = (int)(avail * dpr / kGuestH);
        if (fit > 0 && fit < eff) {
            eff = fit;
        }
    }
    if (!win) {
        /*
         * The window creates its own merged virtual keypad
         * (QEMU_QT_KEYPAD, console 0) as child widgets
         * (doc/qt-display.md).
         */
        win = new QtDisplayWindow(idx, eff);
        windows.insert(idx, win);
        win->show();
    }
    /*
     * An existing window is never resized by the framebuffer's
     * size: the guest frame is a fixed nominal area (the image is
     * letterboxed into it) and keeps the scale factor the user
     * picked; the UPDATE event repaints it.
     */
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

void QtGuiController::set_scale(int s)
{
    /*
     * Defined after QtDisplayWindow (its set_scale() would be an
     * incomplete-type use inside the class body above).
     */
    scale = s < 1 ? 1 : s;
    for (auto it = windows.begin(); it != windows.end(); ++it) {
        (*it)->set_scale(scale);
    }
}

void QtGuiController::selftest_timeout()
{
    if (++selftest_taps > 12) {
        selftest_timer.stop();
        return;
    }
    if (QtDisplayWindow *win = windows.value(0)) {
        win->guest_frame()->selftest_tap();
    }
}

/* ------------------------------------------------------------------ */
/* GUI thread                                                          */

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
     * Request an opaque (no-alpha) surface: on X11 the window is
     * XRGB8888. On Wayland the shm backing store takes the *screen's*
     * format regardless (ARGB8888 on this host — unavoidable with
     * client-side decorations, whose margins need alpha), so opacity
     * there comes from the painted pixels instead: the guest image is
     * drawn with an explicitly opaque alpha channel (see
     * QtGuestFrame::paintEvent; doc/qt-display.md "Window frame /
     * native Wayland CSD").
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
