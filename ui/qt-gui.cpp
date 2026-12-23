/*
 * QEMU Qt display driver (Qt side)
 *
 * See qt-bridge.h for the C/C++ split. This file implements:
 *  - the GUI app: a QApplication and its event loop on the initial
 *    thread, while QEMU's main loop runs in a thread of its own (see
 *    "Threads" in qt-bridge.h);
 *  - one window per guest display head (QtDisplayWindow): window
 *    lifecycle, exit key and event routing. The window is a VBox of
 *    a QEMU-management row (1x/2x/3x/4x guest screen size, Key Map,
 *    Exit QEMU) and the device around the guest screen, built from
 *    the device layout description (-display qt,layout=FILE;
 *    qt-layout.{h,cpp}, ui/qt-layouts/README.md) out of the key
 *    widgets in qt-keypad.{h,cpp}. The (lock-protected) guest
 *    framebuffer is drawn by a dedicated child widget, QtGuestFrame
 *    (qt-guest-frame.{h,cpp}), letterboxed and sized by the scale
 *    factor (the screen's HiDPI ratio at startup, the 1x..4x buttons
 *    change it): the guest frame is the nominal screen size (the
 *    layout's "screen", else the guest framebuffer size when the
 *    window is created) occupying N times that in *physical* monitor
 *    pixels (the Qt logical size divides by the screen's device
 *    pixel ratio), capped to the screen height on first show; the
 *    real guest framebuffer is letterboxed into the area and mouse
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
#include "qt-layout.h"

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
#include <QMetaObject>
#include <QObject>
#include <QPainter>
#include <QPixmap>
#include <QScreen>
#include <QPushButton>
#include <QResizeEvent>
#include <QSurfaceFormat>
#include <QVBoxLayout>
#include <QWindow>
#include <QWidget>

#ifdef _WIN32
#include <windows.h>
#endif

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
 * The device layout description (qt_bridge_gui_start(): the
 * -display qt,layout= file, or the screen-only default). Its "screen"
 * is the nominal guest framebuffer size for window sizing: the guest
 * frame of a window at scale factor N occupies screen x N in
 * *physical* monitor pixels (the Qt logical size divides by the
 * screen's device pixel ratio). Without one, the guest framebuffer's
 * size when the window is created is used. The real guest framebuffer
 * is letterboxed into that area by QtGuestFrame, so later guest mode
 * changes do not resize the window.
 */
static QtLayoutDesc qt_layout;

class QtDisplayWindow;

class QtGuiController : public QObject
{
public:
    explicit QtGuiController(int scale)
        : scale(scale)
    {
    }

protected:
    bool event(QEvent *e) override;

private:
    QtDisplayWindow *window_for(int idx, int w, int h);

    QMap<int, QtDisplayWindow *> windows;
    int scale;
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

/*
 * Qt creates a fixed-size window without a maximize button on Windows and
 * does not add it when the size limits are lifted later: keep the button
 * in step with them. Other platforms follow the size hints by themselves.
 */
static void qt_set_maximizable(QWidget *w, bool on)
{
#ifdef _WIN32
    HWND hwnd = (HWND)w->winId();
    LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);

    if (!on && w->isMaximized()) {
        /* a scale factor sets the size, which a maximized window ignores */
        w->showNormal();
        style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    }
    style = on ? style | WS_MAXIMIZEBOX : style & ~(LONG_PTR)WS_MAXIMIZEBOX;
    SetWindowLongPtrW(hwnd, GWL_STYLE, style);
    SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE |
                 SWP_FRAMECHANGED);
#endif
}

class QtDisplayWindow : public QWidget
{
public:
    /* @guest_size: the nominal guest screen size (see qt_layout) */
    QtDisplayWindow(int idx, int scale, QSize guest_size);

    /*
     * Guest framebuffer region changed (guest coordinates). Schedules
     * a full repaint of the window — see updateRegion() for why the
     * update is not per-row partial.
     */
    void updateRegion(int gw, int gh, int x, int y);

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
     * there).
     */
    QtGuestFrame *guest_frame() const { return guest; }

    /*
     * The guest screen size factor (the management row's 1x..4x
     * buttons): the guest frame then occupies N times the nominal
     * guest area in *physical* monitor pixels (HiDPI: the Qt logical
     * size divides by the device pixel ratio); the device around the
     * image (the layout's keys) and the management row are kept.
     */
    void set_scale(int s);

    /*
     * Lower the scale factor (via its button) until the window's
     * minimum height fits @avail, or 1x is reached.
     */
    void fit_height(int avail);

protected:
    void paintEvent(QPaintEvent *ev) override;
    void closeEvent(QCloseEvent *) override;
    void resizeEvent(QResizeEvent *) override;

private:
    /* The nominal guest image area for scale factor s (logical px). */
    QSize nominal_guest_area(int s) const;
    /* Apply the scale factor: pin the frame at the nominal area. */
    void apply_scale();

    /* flip every keycap's printed layer (a layer toggle, Shift) */
    void set_symbol_layer(bool s);

    int idx;
    int scale;  /* guest screen size factor (N x the nominal guest area) */
    QSize guest_size;  /* the nominal guest area at 1x (guest pixels) */
    QtGuestFrame *guest;

    /*
     * The device around the guest screen: children of this window
     * built from the layout description (qt_layout_build()).
     */
    QtLayoutWidgets device;
    QWidget *mgmt;       /* the QEMU-management row */
    QtKeypadKey *exit_key;  /* the Exit QEMU management key */
    QPushButton *keymap_btn;  /* the Key Map toggle button */
    bool keymap_view;  /* the Key Map toggle state (keycaps show qcodes) */
    QButtonGroup *scale_group;  /* the 1x..4x guest size buttons */
};

/* ------------------------------------------------------------------ */
/* Window implementation                                               */

QtDisplayWindow::QtDisplayWindow(int idx, int scale, QSize guest_size)
    : idx(idx)
    , scale(scale < 1 ? 1 : scale)
    , guest_size(guest_size)
    , guest(nullptr)
    , mgmt(nullptr)
    , exit_key(nullptr)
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
     * times the nominal guest area in *physical*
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
                             qt_set_maximizable(this, true);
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
     * The window layout — a VBox of the management row and the
     * device: the layout description's tree (qt_layout_build()),
     * with the guest frame at its "screen" node. The guest carries
     * the device's only automatic stretch factor: first claim on
     * any surplus, capped by its size policy — pinned to the lit
     * factor it is Fixed at the factor's nominal size; with all
     * factors deactivated it drops its hint to the nominal 1x size
     * and gains the MinimumExpanding size policy (set_free_size()),
     * so it fills all the space available, never below the 1x size.
     * A factor click re-pins it (apply_scale()). Stretches in the
     * description center the keys around it.
     *
     * Every device key drives console idx's device keypad through
     * qt_bridge_keypad_key(), apart from the host keyboard's
     * qt_bridge_key() path (the USB keyboard); the keycaps are
     * NoFocus children, so the guest frame keeps keyboard focus.
     */
    QVBoxLayout *outer = new QVBoxLayout(this);
    outer->setContentsMargins(8, 8, 8, 8);
    outer->setSpacing(8);
    outer->addWidget(mgmt);
    outer->addLayout(qt_layout_build(qt_layout, this, idx, qt_app, guest,
                                     &device), 1);

    /*
     * A layer toggle (Shift) switches every keycap's print to the
     * printed symbol layer while armed, so the user sees the key
     * they are getting.
     */
    for (QtKeypadKey *k : device.layer_keys) {
        QObject::connect(k, &QAbstractButton::pressed, this, [this, k]() {
            set_symbol_layer(k->is_on());
        });
    }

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
     * Flip every keycap and D-pad into — or back out of — the
     * key-map view, where each prints the QKeyCode it drives in the
     * guest's matrix.
     */
    keymap_view = !keymap_view;
    for (QtKeypadKey *k : device.keys) {
        k->set_keymap_view(keymap_view);
    }
    for (QtDpad *d : device.dpads) {
        d->set_keymap_view(keymap_view);
    }
    keymap_btn->setChecked(keymap_view);
}

void QtDisplayWindow::set_symbol_layer(bool s)
{
    /* keys without a printed layer ignore it */
    for (QtKeypadKey *k : device.keys) {
        k->set_symbol_layer(s);
    }
}

void QtDisplayWindow::fit_height(int avail)
{
    while (scale > 1 && minimumSize().height() > avail) {
        if (QAbstractButton *b = scale_group->button(scale - 1)) {
            b->click();
        } else {
            set_scale(scale - 1);
        }
    }
}

QSize QtDisplayWindow::nominal_guest_area(int s) const
{
    /*
     * `s` times the nominal guest area, in *physical* monitor
     * pixels. Qt sizes are logical (physical = logical x device
     * pixel ratio), so divide — for a 320x240 screen, on a 2x HiDPI
     * monitor 2x is a 320x240 logical area, on a 1x display a
     * 640x480 one.
     */
    double dpr = devicePixelRatioF();
    if (dpr <= 0.0) {
        dpr = 1.0;
    }
    return QSize(qMax(1, (int)qRound(guest_size.width() * s / dpr)),
                 qMax(1, (int)qRound(guest_size.height() * s / dpr)));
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
    qt_set_maximizable(this, false);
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
     * events. The layout keeps the device's keys in place
     * (the description's stretches absorb any surplus).
     */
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
     * window is being dragged or resized). The device framebuffers
     * are small (a few hundred pixels a side), so a full repaint is
     * cheap.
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
        qt_bridge_update_taken(ev->idx);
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
    if (!win) {
        /*
         * The nominal guest area: the layout's screen size, else the
         * guest framebuffer's size now.
         */
        QSize gs = qt_layout.screen.isValid() ? qt_layout.screen
                                              : QSize(qMax(1, w), qMax(1, h));
        /*
         * The window builds the device around the guest screen as
         * its child widgets (qt-layout.h).
         */
        win = new QtDisplayWindow(idx, scale, gs);
        /* do not start with a window taller than the screen */
        if (QScreen *scr = QGuiApplication::primaryScreen()) {
            win->fit_height(scr->availableGeometry().height());
        }
        windows.insert(idx, win);
        win->show();
    }
    /*
     * An existing window is never resized by the framebuffer's
     * size: the guest frame is a fixed nominal area (the image is
     * letterboxed into it) and keeps the scale factor the user
     * picked; the UPDATE event repaints it.
     */
    return win;
}

/* ------------------------------------------------------------------ */
/* GUI thread                                                          */

/*
 * Qt and GLib: on Linux, Qt can dispatch through GLib, and its main thread
 * then uses GLib's default main context. That context belongs to QEMU's
 * main loop, which runs in another thread; Qt would dispatch QEMU's event
 * sources without the BQL, and QEMU would dispatch Qt's. So Qt has to use
 * its own poll() based dispatcher (QT_NO_GLIB), and must not load the GTK
 * platform theme, whose GTK event sources also attach to that context.
 */
bool qt_bridge_gui_start(const char *layout, char **err)
{
    /* the device layout description: validated before any window */
    if (layout && *layout) {
        QString e;
        if (!qt_layout_load(layout, &qt_layout, &e)) {
            *err = g_strdup(e.toUtf8().constData());
            return false;
        }
    } else {
        qt_layout_default(&qt_layout);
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
#ifndef _WIN32
    qputenv("QT_NO_GLIB", "1");
    QApplication::setDesktopSettingsAware(false);
#endif
    qt_app = new QApplication(argc, argv);
    /* the guest's shutdown ends the program, not a closed window */
    qt_app->setQuitOnLastWindowClosed(false);

    /*
     * The initial scale factor follows the screen's HiDPI ratio:
     * the guest frame then occupies the nominal guest area in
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
    return true;
}

static bool qt_finished;    /* GUI thread only */

int qt_bridge_gui_run(void)
{
    int status = qt_app->exec();

    while (!qt_finished) {
        /*
         * Something else asked the application to quit (e.g. the end of
         * the desktop session): shut the guest down first.
         */
        qt_bridge_shutdown();
        status = qt_app->exec();
    }

    /*
     * Here rather than from atexit(): by then this thread's thread-local
     * data is gone, and Qt crashes on it.
     */
    delete qt_controller;
    qt_controller = nullptr;
    delete qt_app;
    qt_app = nullptr;
    return status;
}

void qt_bridge_gui_quit(int status)
{
    /* queued: runs in exec(), even if that has yet to start */
    QMetaObject::invokeMethod(qt_controller, [status]() {
        qt_finished = true;
        QCoreApplication::exit(status);
    }, Qt::QueuedConnection);
}

void qt_bridge_post_event(void *ev)
{
    QEvent *qev = static_cast<QEvent *>(ev);

    /*
     * Ownership of the event passes to Qt's event dispatcher (Qt
     * deletes it after the receiver's QObject::event() has run).
     * postEvent() is thread-safe, and the controller only goes away
     * once the main loop thread has finished.
     */
    if (qt_controller) {
        QCoreApplication::postEvent(qt_controller, qev);
        return;
    }
    delete qev;
}
