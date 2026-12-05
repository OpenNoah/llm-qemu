/*
 * QEMU Qt display driver (Qt side)
 *
 * See qt-bridge.h for the C/C++ split. This file implements:
 *  - the GUI app: a QApplication created on the QEMU main thread and
 *    pumped from the main loop (doc/qt-display.md, "Design"), so the
 *    window and its input run alongside the guest;
 *  - one window per guest display head (QtDisplayWindow): window
 *    lifecycle, exit key and event routing. The NP1500/NP1501
 *    virtual keypad (qt-keypad.{h,cpp}) is merged into the window:
 *    a VBox of a QEMU-management row (1x/2x/3x/4x guest screen
 *    size, Key Map, Exit QEMU), an HBox with the guest image
 *    flanked by the top-shell pin keys / D-pad (left) and the
 *    C/A/B/G keys (right), and the bottom-shell QWERTY block
 *    below. The (lock-protected) guest framebuffer is drawn by a
 *    dedicated child widget, QtGuestFrame (qt-guest-frame.{h,cpp}),
 *    letterboxed and sized by the scale factor (the screen's HiDPI
 *    ratio at startup, the 1x..4x buttons change it): the guest
 *    frame is a nominal 320x240 guest area (hardcoded for now)
 *    occupying N times that in *physical* monitor pixels (the Qt
 *    logical size divides by the screen's device pixel ratio),
 *    capped to the screen height on first show; the real guest
 *    framebuffer is letterboxed into the area and mouse
 *    coordinates are mapped through the letterbox.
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
#include <QWindow>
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

/*
 * Let Qt deliver the pending repaint (see the update() calls next
 * to the qt_flush_wayland_commit() calls below), so the commit
 * carrying the just-changed size hints is *issued* before the next
 * stage's requests are queued.
 *
 * Needed to split a scale transition into two commits (see
 * apply_scale()): mutter processes the client resize a commit
 * carries before it applies that same commit's new min/max size
 * hints, so a commit carrying both a resize and new hints clamps
 * the resize against the previous factor's (stale) pin — and the
 * compositor's size record, still at the previous factor's
 * dimensions, is re-sent to the client on the next state change
 * (a resize grab, a focus change), making the window jump back to
 * the previous factor's size. A hints-only commit issued before
 * the geometry commit keeps the resize valid against the hints the
 * compositor already has. One event loop turn is enough: issued
 * order is enough — both commits travel the same socket, so mutter
 * sees them in that order even if the wire flush is still pending.
 */
static void qt_flush_wayland_commit()
{
    QCoreApplication::processEvents();
}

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
     * Exit QEMU key in the management row — same signal path as a
     * real mouse click.
     */
    void exit_test_click();

    /*
     * The "Key Map" toggle: flip every keycap and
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
    /* The nominal guest image area for scale factor s (logical px). */
    QSize nominal_guest_area(int s) const;
    /* Apply the scale factor: pin the frame at the nominal area. */
    void apply_scale();

    int idx;
    int scale;  /* guest screen size factor (N x the nominal guest area) */
    QtGuestFrame *guest;

    /*
     * The merged NP1500 virtual keypad: all children of this
     * window, kept in the constructor's box layout (management
     * row | D-pad + pin keys / guest / C/A/B/G | the QWERTY
     * block).
     */
    QtKeypad *keypad;    /* the bottom-shell QWERTY block */
    QWidget *mgmt;       /* the QEMU-management row */
    QtDpad *dpad;        /* the top-shell 4-directional key */
    QWidget *top_keys;   /* the top-shell C/A/B/G column */
    QtKeypadKey *exit_key;  /* the Exit QEMU management key */
    QWidget *pin_keys;  /* the dedicated pin keys (Power + 3 toggles) */
    QPushButton *keymap_btn;  /* the Key Map toggle button */
    bool keymap_view;  /* the Key Map toggle state (keycaps show qcodes) */
    QButtonGroup *scale_group;  /* the 1x..4x guest size buttons */
};

/* ------------------------------------------------------------------ */
/* Window implementation                                               */

QtDisplayWindow::QtDisplayWindow(int idx, int scale)
    : idx(idx)
    , scale(scale < 1 ? 1 : scale)

    , guest(nullptr)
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

    /*
      * The NP1500/NP1501 virtual keypad merged into this window
      * (doc/qt-display.md): the physical clamshell layout as a
      * VBox of HBoxes/VBoxes —
      *
      *   top: the QEMU-management row (host controls: Key Map,
      *         Exit QEMU — the window's former exit button, moved
      *         here);
      *   middle (an HBox): the dedicated pin keys at the top of
      *         the left column (qt_keypad_pin_keys(): Power —
      *         the device's physical power button, pin 0/f12 —
      *         plus the USB port / Charging / SD card state
      *         toggles, pins 2/1/3, f10/f9/f11) with the
      *         top-shell D-pad centered below it by stretches |
      *         the guest image (all of the middle row's surplus
      *         space goes to it) | the 4 keys right of the screen
      *         (the device's C/A/B/G, printed
      *         Back/PgUp/PgDown/Enter; C/G duplicate 返回/输入 so
      *         the keymap sends them as Fn keys F5/F4; the round
      *         element among them is decoration), centered
      *         vertically by stretches;
      *   bottom (an HBox): the bottom-shell QWERTY block
      *         (QtKeypad), centered by stretches.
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
    /* the row's left label: names the 1x..4x scale buttons it
     * precedes */
    QLabel *tag = new QLabel("Scale", mgmt);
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

    /*
     * Guest screen size (1x..4x): the guest frame occupies N
     * times the nominal 320x240 guest area in *physical*
     * monitor pixels (HiDPI: the Qt logical size divides by the
     * screen's device pixel ratio). One lit at a time; the
     * window's current factor starts lit.
     *
     * The group is deliberately NOT exclusive: it must end up
     * with no checked button when the user re-clicks the lit
     * factor (all deactivated — the guest frame then changes
     * freely, see the buttonToggled handler below), and Qt
     * refuses to uncheck a lit button that belongs to an
     * exclusive group (QAbstractButton::setChecked(false)
     * silently returns). Exclusivity is maintained in the
     * buttonToggled handler below instead.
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
    QObject::connect(scale_group, &QButtonGroup::buttonToggled, this,
                     [this](QAbstractButton *b, bool on) {
                         if (on) {
                             /*
                              * The group is non-exclusive, so
                              * exclusivity is managed here:
                              * clear the other factors before
                              * applying the chosen one
                              * (unchecking a sibling re-enters
                              * this handler with on=false only,
                              * which is handled below).
                              */
                             for (QAbstractButton *other
                                      : scale_group->buttons()) {
                                 if (other != b
                                     && other->isChecked()) {
                                     other->setChecked(false);
                                 }
                             }
                             set_scale(scale_group->id(b));
                         } else if (scale_group->checkedButton()
                                    == nullptr) {
                             /*
                              * All scale factors deactivated
                              * (the lit factor was re-clicked):
                              * free the guest frame around
                              * its nominal 1x size (see
                              * set_free_size()); the window
                              * keeps its current size and
                              * becomes user-resizable again
                              * (apply_scale() had pinned its
                              * maximum to the layout
                              * minimum); a factor click
                              * re-pins both (apply_scale()).
                              */
                             /*
                               * Loosen the maximum first and let that hint commit flush
                               * before the layout minimum drops (see qt_flush_wayland_commit()):
                               * freeing the frame can grow the window (it was pinned smaller
                               * than the layout minimum), and that resize must be valid
                               * against the hints mutter already has - with the maximum still
                               * pinned it would be clamped.
                               */
                             setMaximumSize(QWIDGETSIZE_MAX,
                                            QWIDGETSIZE_MAX);
                             update();
                             qt_flush_wayland_commit();
                             guest->set_free_size(
                                                  nominal_guest_area(1));
                         }
                     });
    /*
     * Left-aligned: the scale buttons sit flush after the tag;
     * the stretch pushes the Key Map / Exit buttons to the right
     * edge.
     */
    mh->addStretch();
    mh->addSpacing(10);
    mh->addWidget(keymap_btn);
    mh->addWidget(exit_key);

    /*
     * The window layout — a VBox of the management row, the
     * middle row (an HBox), and the keypad row (an HBox):
     *
     *   mgmt (full width)
     *   [pin_keys, stretch,        [stretch]  [guest
     *    dpad, stretch]  [stretch] (stretch  [stretch,
     *   (left VBox)               1)]        top_keys,
     *                                                  stretch]
     *                                                 (right VBox)
     *   [stretch, keypad, stretch] (bottom HBox)
     *
     * The only stretch factor goes to the guest; the stretches
     * on either side of it take whatever surplus its size
     * policy doesn't, centering it between the left and right
     * columns. The D-pad, the top-shell buttons, and the keypad
     * are centered by the stretches around them.
     */
    QVBoxLayout *outer = new QVBoxLayout(this);
    outer->setContentsMargins(8, 8, 8, 8);
    outer->setSpacing(8);
    outer->addWidget(mgmt);

    QHBoxLayout *mid = new QHBoxLayout();
    mid->setSpacing(8);
    QVBoxLayout *left = new QVBoxLayout();
    left->setSpacing(8);
    left->addWidget(pin_keys);
    /*
     * Stretches on either side of the D-pad absorb any vertical
     * surplus in the middle row, centering it.
     */
    left->addStretch();
    left->addWidget(dpad);
    left->addStretch();
    QVBoxLayout *right = new QVBoxLayout();
    right->setSpacing(8);
    /*
     * Stretches on top and bottom of the top-shell buttons
     * right of the screen (C/A/B/G) keep them at their natural
     * size.
     */
    right->addStretch();
    right->addWidget(top_keys);
    right->addStretch();
    mid->addLayout(left);
    /*
     * The guest carries the only stretch factor: first claim on
     * any horizontal surplus, capped by its size policy —
     * pinned to the lit factor it is Fixed at the factor's
     * nominal size; with all factors deactivated it drops its
     * hint to the nominal 1x size and gains the MinimumExpanding
     * size policy (set_free_size()), so it fills all the space
     * available, never below the 1x size. A factor click
     * re-pins it (apply_scale()). The stretches on either side
     * take whatever surplus the guest's policy doesn't,
     * centering it between the left and right columns.
     */
    mid->addStretch();
    mid->addWidget(guest, 1);
    mid->addStretch();
    mid->addLayout(right);
    outer->addLayout(mid);

    QHBoxLayout *bottom = new QHBoxLayout();
    bottom->setSpacing(8);
    /*
     * Stretches on either side of the keypad absorb any
     * horizontal surplus, keeping the keypad centered.
     */
    bottom->addStretch();
    bottom->addWidget(keypad);
    bottom->addStretch();
    outer->addLayout(bottom);

    /*
     * Click the button for the initial scale factor: the click
     * emits the button's signals, and the buttonToggled handler
     * (connected above) drives the initial sizing — the same path
     * a factor click takes. A factor without a button has no
     * signal to send, so size it directly (a guard; the default
     * factor always has one).
     */
    if (QAbstractButton *cur = scale_group->button(scale)) {
        cur->click();
    } else {
        apply_scale();
    }}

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

QSize QtDisplayWindow::nominal_guest_area(int s) const
{
    /*
     * `s` times the nominal 320x240 guest area, in *physical*
     * monitor pixels. Qt sizes are logical (physical = logical x
     * device pixel ratio), so divide — on a 2x HiDPI monitor 2x is a
     * 320x240 logical area, on a 1x display a 640x480 one.
     */
    double dpr = devicePixelRatioF();
    if (dpr <= 0.0) {
        dpr = 1.0;
    }
    return QSize(qMax(1, (int)qRound(kGuestW * s / dpr)),
                 qMax(1, (int)qRound(kGuestH * s / dpr)));
}

void QtDisplayWindow::set_scale(int s)
{
    scale = s < 1 ? 1 : s;
    apply_scale();
}

void QtDisplayWindow::apply_scale()
{
    QSize area = nominal_guest_area(scale);

    /*
     * Set the frame's size to exactly match the selected scale:
     * fixed at the nominal guest area — it cannot shrink or
     * expand. The frame's size policy/sizeHint is all that
     * changes, and the box layout positions it.
     *
     * Resizing the window must come after activating the layout:
     * the frame's size change invalidates the layout, and
     * activating it settles the window's minimumSize (Qt syncs a
     * top-level window's minimum from the layout's total
     * minimum in QLayout::activate()); resizing first would
     * clamp to the previous factor's larger minimum. The window's
     * maximum size is pinned to the same value, so the window is
     * not user-resizable while a factor is lit; re-clicking the
     * lit factor frees the frame and the window (buttonToggled
     * handler). Window resize events are ignored (see
     * resizeEvent()).
     */
    if (!windowHandle() || !windowHandle()->isExposed()) {
        /*
         * Unmapped (the initial sizing at construction): there is
         * no Wayland surface yet, so one commit of hints +
         * geometry is fine — there are no stale hints to clamp
         * against.
         */
        guest->set_pinned_size(area);
        if (QLayout *lay = layout()) {
            lay->activate();
            setMaximumSize(minimumSize());
            resize(minimumSize());
        }
        return;
    }

    /*
     * Mapped: split the transition into two commits (see
     * qt_flush_wayland_commit()). First probe the target window
     * size: pinning the guest re-runs the layout synchronously,
     * and on a pin-up the grown minimum makes Qt resize the
     * window right there. Read the target, then UNDO the probe —
     * no event loop has turned, so nothing was committed; the
     * pending Wayland state is last-write-wins at commit time and
     * the undo overwrites the probe's trace.
     */
    QSizePolicy old_policy = guest->sizePolicy();
    QSize old_hint = guest->layout_size();
    QSize cur = size();
    QSize target = cur;
    bool growing = false;
    if (QLayout *lay = layout()) {
        guest->set_pinned_size(area);
        lay->activate();
        target = minimumSize();
        growing = target.width() > cur.width() ||
                   target.height() > cur.height();
        if (growing) {
            /*
             * Undo the probe: restore the guest's previous policy
             * (the layout's minimum — and the window's — back at
             * the old value) and the window back to its size.
             */
            if (old_policy.horizontalPolicy() == QSizePolicy::Fixed) {
                guest->set_pinned_size(old_hint);
            } else {
                guest->set_free_size(old_hint);
            }
            lay->activate();
            resize(cur);
        }
    }

    if (growing) {
        /*
         * Commit 1 (hints only, window keeps its size): loosen the
         * maximum. The guest is back at its previous policy, so a
         * layout pass during the flush leaves the window's minimum
         * (and its size) untouched.
         */
        setMaximumSize(QWIDGETSIZE_MAX, QWIDGETSIZE_MAX);
        update();
        qt_flush_wayland_commit();

        /*
         * Commit 2 (geometry): pin the guest at the target, sync
         * the window's minimum, and resize the window to it — the
         * growth is valid against the loosened maximum commit 1
         * just settled.
         */
        guest->set_pinned_size(area);
        if (QLayout *lay = layout()) {
            lay->activate();
            setMaximumSize(minimumSize());
            resize(minimumSize());
        }
    } else {
        /*
         * Shrinking (or no size change): pin the guest at the
         * target and sync the window's minimum down to it (still
         * <= the current size, so the window keeps its size for
         * commit 1, which then carries just the lowered minimum).
         */
        guest->set_pinned_size(area);
        if (QLayout *lay = layout()) {
            lay->activate();
        }
        update();
        qt_flush_wayland_commit();

        /*
         * Commit 2 (geometry): re-pin the maximum and resize the
         * window down to the target — valid against the lowered
         * minimum.
         */
        if (layout()) {
            setMaximumSize(minimumSize());
            resize(minimumSize());
        }
    }
}

void QtDisplayWindow::resizeEvent(QResizeEvent *e)
{
    QWidget::resizeEvent(e);
    /*
     * Window resize events are ignored: the guest frame is
     * pinned to the lit scale factor (fixed at the factor's
     * nominal size — the window is not user-resizable while a
     * factor is lit, apply_scale() pins its maximum to the
     * layout minimum) or free (all factors deactivated — the
     * MinimumExpanding size policy, sizeHint at the nominal 1x
     * size, filling the cell; see set_free_size()), and both
     * states are set by the scale buttons, not by resize
     * events. The box layout keeps the keypad pieces in place
     * (stretches around the D-pad, the top-shell buttons, and
     * the keypad absorb any surplus).
     */
}

void QtDisplayWindow::exit_test_click()
{
    /*
     * click() emits clicked() exactly as a real mouse press/release
     * would, so this exercises the whole chain: the Exit QEMU
     * key/button -> qt_bridge_shutdown() -> SHUTDOWN_CAUSE_HOST_UI.
     */
    fprintf(stderr, "QEMU_QT: exit-test: clicking Exit QEMU key\n");
    exit_key->click();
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
        /* the merged keypad frame (management row + key block) */
        avail -= 224;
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
         * The window creates its own merged virtual keypad as
         * child widgets (doc/qt-display.md).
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

    /*
     * The initial scale factor follows the screen's HiDPI ratio:
     * the guest frame then occupies the nominal 320x240 area in
     * *logical* pixels (physical = dpr x nominal — one guest pixel
     * per dpr x dpr monitor pixels), rounded to the nearest button
     * factor and clamped to 1x..4x. Fall back to 2x when there is
     * no screen (or a broken dpr). The 1x..4x buttons in the
     * management row change it at runtime.
     */
    int scale = 2;
    if (QScreen *scr = qt_app->primaryScreen()) {
        double dpr = scr->devicePixelRatio();
        if (dpr > 0.0) {
            scale = qBound(1, (int)qRound(dpr), 4);
        }
    }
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
        fprintf(stderr, "QEMU_QT: initial scale factor %dx\n", scale);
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
