/*
 * QEMU Qt display driver: device key widgets (implementation)
 *
 * See qt-keypad.h. The keycaps and D-pads are created by the layout
 * builder (qt-layout.cpp) from the device's layout description:
 *
 *  - QtKeypadKey: one keycap. A QAbstractButton (NoFocus, no
 *    auto-repeat) whose pressed()/released() are wired to
 *    qt_bridge_keypad_key() — not the host keyboard's qt_bridge_key()
 *    (qt-guest-frame.cpp): the keypad events go to the machine's
 *    device keypad (on noah-virt the unbound usb-kbd, event0, which
 *    qte reads with the keypad's Shift symbol layer), the host keys to
 *    its USB keyboard (no remapping), like a physical keypress versus
 *    a plugged-in keyboard. Both handlers run inside the main-loop
 *    pump with the BQL held, like all of the guest window's input.
 *    A management key (host_action) is not a guest key: clicked() on
 *    a full press+release requests a guest poweroff
 *    (qt_bridge_shutdown) — the window's Exit QEMU button.
 *
 *  - QtDpad: a round 4-directional key — one physical button whose
 *    four edges are separate keys.
 *
 * A toggle key with "layer" set (Shift) works like on the device:
 * clicking it arms the symbol layer (the guest's matrix then keeps
 * Shift down, one edge per click, like a finger resting on the
 * physical key, and the window switches every keycap's print to the
 * symbol layer); the next keycap press is a Shift+key chord, and a
 * second click disarms it. A tap on any other key alone sends just
 * that key.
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
#include <cstdlib>

#include <glib.h>

/*
 * The generated QAPI header uses GLib macros (G_DEFINE_AUTOPTR_CLEANUP_FUNC)
 * and references the QAPI "QObject" builtin type (normally supplied by
 * qemu/typedefs.h, which cannot be included from C++). Include <glib.h>
 * first and rename QObject for the duration of the include: it would
 * otherwise collide with Qt's QObject class. (Same trick as
 * qt-guest-frame.cpp.)
 */
#define QObject QemuQapiQObject
typedef struct QObject QObject;
typedef struct Error Error;
typedef struct QNull QNull;
#include "qapi/qapi-types-ui.h" /* QKeyCode */
#undef QObject

#include "qt-bridge.h"
#include "qt-keymap-shim.h"
#include "qt-keypad.h"

#include <QApplication>
#include <QFont>
#include <QFontMetrics>
#include <QPainter>
#include <QPaintEvent>
#include <QPolygon>

/* ------------------------------------------------------------------ */
/* One keycap                                                          */

QtKeypadKey::QtKeypadKey(const QString &label, const QString &sub,
                         int qcode, int idx, QWidget *parent,
                         bool host_action, bool toggle_key,
                         bool toggle_invert, bool toggle_armed)
    : QAbstractButton(parent)
    , label(label)
    , sub(sub)
    , qcode(qcode)
    , idx(idx)
    , host(host_action)
    , toggle(toggle_key)
    , invert(toggle_invert)
    , on(toggle_armed)
    , symbols(false)
    , keymap_view(false)
{
    /*
     * The host keyboard keeps going to the guest frame (it holds
     * focus); a keycap is pointer-only.
     */
    setFocusPolicy(Qt::NoFocus);
    setAutoRepeat(false);
    setAttribute(Qt::WA_OpaquePaintEvent);
    QFont f = font();
    f.setPointSizeF(10);
    setFont(f);

    if (host) {
        /*
         * A QEMU-management key: not a guest key. clicked() fires on
         * a full press+release inside the keycap and requests a
         * guest poweroff — the display window's former Exit QEMU
         * button (same path as closing the window).
         */
        QObject::connect(this, &QAbstractButton::clicked, this, []() {
            qt_bridge_shutdown();
        });
    } else if (toggle) {
        /*
         * A toggle key (Shift): each click sends a single matrix edge
         * — down=1 when arming, down=0 when disarming — so the
         * modifier stays down in the guest between clicks, like a
         * finger resting on the physical Shift. The release sends
         * nothing: the state, not the press duration, is what the
         * guest's matrix needs for the symbol-layer chords.
         */
        QObject::connect(this, &QAbstractButton::pressed, this, [this]() {
            on = !on;
            /*
             * An inverted toggle (the dedicated-pin state keys) is
             * lit while the guest's pin is HIGH: the console press
             * edge drives the pin low, so the lit state sends the
             * release edge and the unlit one the press edge.
             */
            qt_bridge_keypad_key(this->idx, this->qcode,
                                 invert ? !on : on);
        });
    } else {
        /*
         * QAbstractButton emits pressed() on the mouse press and
         * released() on the release — inside or outside the widget
         * (the press grabs the mouse, which delivers the release),
         * so a key held past the keycap's edge is still released and
         * can never get stuck in the guest's matrix.
         */
        QObject::connect(this, &QAbstractButton::pressed, this, [this]() {
            qt_bridge_keypad_key(this->idx, this->qcode, true);
        });
        QObject::connect(this, &QAbstractButton::released, this, [this]() {
            qt_bridge_keypad_key(this->idx, this->qcode, false);
        });
    }
}

void QtKeypadKey::set_symbol_layer(bool s)
{
    if (s == symbols) {
        return;
    }
    symbols = s;
    update();
}

void QtKeypadKey::set_keymap_view(bool v)
{
    if (v == keymap_view) {
        return;
    }
    keymap_view = v;
    update();
}

void QtKeypadKey::paintEvent(QPaintEvent *ev)
{
    Q_UNUSED(ev)

    QPainter p(this);
    /*
     * The whole widget is painted (WA_OpaquePaintEvent): the dark
     * fill covers the rounded-rect corners against the window
     * background, then the keycap body.
     */
    p.fillRect(rect(), QColor(0x10, 0x10, 0x10));

    /*
     * Lit while the mouse is down — and, for a toggle key, while
     * armed: it reads as a key that stays physically pressed (Shift).
     */
    bool lit = isDown() || (toggle && on);

    QRectF r = QRectF(rect()).adjusted(1, 1, -1, -1);
    QColor bg, border;
    if (host) {
        /* an accent color: a host control, not a device key */
        if (lit) {
            bg = QColor(0x8a, 0x45, 0x20);
            border = QColor(0xd0, 0x7a, 0x40);
        } else if (underMouse()) {
            bg = QColor(0x6e, 0x3a, 0x1e);
            border = QColor(0x2a, 0x1a, 0x12);
        } else {
            bg = QColor(0x5e, 0x32, 0x1a);
            border = QColor(0x2a, 0x1a, 0x12);
        }
    } else if (lit) {
        bg = QColor(0x24, 0x50, 0x7e);
        border = QColor(0x4a, 0x7a, 0xb5);
    } else if (underMouse()) {
        bg = QColor(0x3d, 0x3d, 0x3d);
        border = QColor(0x1a, 0x1a, 0x1a);
    } else {
        bg = QColor(0x30, 0x30, 0x30);
        border = QColor(0x1a, 0x1a, 0x1a);
    }
    p.setPen(border);
    p.setBrush(bg);
    p.drawRoundedRect(r, 4, 4);

    /*
     * Main keycap print, centered (nudged in when the corner print
     * sits in the top-right). In the symbol layer (Shift armed) the
     * printed symbol becomes the main print and the letter moves to
     * the corner. Auto-fit: shrink the font until the print fits the
     * keycap width — "PgDown" and the 3-character CJK print 输入法
     * are wider than a 10 pt print on a 36 px key.
     */
    QString main = label, corner = sub;
    if (keymap_view && !host) {
        /*
         * The Key Map toggle: print the QKeyCode this keycap drives
         * in the guest's matrix instead of the key print (the C shim
         * does the name lookup — the qapi enum-name helper will not
         * link from this C++ TU in this build). Overrides the symbol
         * layer while on. A management key (host) has no matrix key
         * and keeps its print.
         */
        main = QString::fromUtf8(qt_keypad_qcode_name(qcode));
        corner = QString();
    } else if (symbols && !sub.isEmpty()) {
        main = sub;
        corner = label;
    }
    QFont f = font();
    for (int i = 0; i < 12; i++) {
        if (QFontMetrics(f).horizontalAdvance(main) <= rect().width() - 8) {
            break;
        }
        f.setPointSizeF(f.pointSizeF() - 0.5);
    }
    p.setFont(f);
    p.setPen(QColor(0xee, 0xee, 0xee));
    QRect lr = rect().adjusted(3, corner.isEmpty() ? 0 : 3, -3,
                               corner.isEmpty() ? 0 : -3);
    p.drawText(lr, Qt::AlignCenter, main);

    /* the other printed layer, top-right */
    if (!corner.isEmpty()) {
        QFont sf = font();
        sf.setPointSizeF(sf.pointSizeF() * 0.72);
        p.setFont(sf);
        p.setPen(host ? QColor(0xd8, 0xb0, 0x90) : QColor(0xa8, 0xb0, 0xb8));
        p.drawText(rect().adjusted(0, 1, -5, -5),
                   Qt::AlignTop | Qt::AlignRight, corner);
    }
}

/* ------------------------------------------------------------------ */
/* The D-pad                                                           */

QtDpad::QtDpad(int idx, QApplication *app, QWidget *parent,
               const int qcodes[4], int size)
    : QWidget(parent)
    , app(app)
    , idx(idx)
    , pressed(-1)
    , keymap_view(false)
{
    for (int i = 0; i < 4; i++) {
        this->qcodes[i] = qcodes[i];
    }
    setFixedSize(size, size);
    setFocusPolicy(Qt::NoFocus);
    setAttribute(Qt::WA_OpaquePaintEvent);
}

int QtDpad::dir_at(const QPoint &p) const
{
    int dx = p.x() - width() / 2;
    int dy = p.y() - height() / 2;
    int r = width() / 4;
    /* the small center dead zone presses nothing */
    if (dx * dx + dy * dy < r * r) {
        return -1;
    }
    if (abs(dx) > abs(dy)) {
        return dx > 0 ? qcodes[1] : qcodes[3];
    }
    return dy > 0 ? qcodes[2] : qcodes[0];
}

void QtDpad::press_dir(int qcode)
{
    if (qcode < 0 || pressed >= 0) {
        return;
    }
    qt_bridge_keypad_key(idx, qcode, true);
    pressed = qcode;
    /*
     * No mouse grab: the Wayland platform plugin grabs only popup
     * windows ("This plugin supports grabbing the mouse only for
     * popup windows"), so a release outside the widget would never
     * reach it — and Qt's grab state stuck across releases on this
     * platform, making the D-pad steal every later mouse event of
     * the window. While a direction is pressed, an application-level
     * event filter ends it on the next mouse release anywhere, so
     * the key is still released when the pointer is dragged away and
     * can never get stuck in the guest's matrix.
     *
     * The filter is installed on the @ref app pointer the display
     * bridge owns, NOT on the qApp macro: qApp is
     * QCoreApplication::instance(), which is header-inline and
     * reads the QCoreApplication::self global. Any reference to
     * that global data symbol from the executable makes the linker
     * create a copy relocation for it, splitting it between the
     * executable's stale copy and libQt6Core's live one — this
     * wayland build then crashes in the startup screenAdded emit
     * (qGuiApp NULL) before the first frame. Do not "simplify"
     * this back to qApp (doc/qt-display.md, "Known issue: wayland
     * startup segfault").
     */
    app->installEventFilter(this);
}

void QtDpad::release_dir()
{
    if (pressed < 0) {
        return;
    }
    qt_bridge_keypad_key(idx, pressed, false);
    pressed = -1;
    app->removeEventFilter(this);
    /*
     * Drop any mouse grab Qt took for the press (it would otherwise
     * keep stealing the window's mouse events).
     */
    releaseMouse();
}

void QtDpad::mousePressEvent(QMouseEvent *ev)
{
    press_dir(dir_at(ev->pos()));
    ev->accept();
}

void QtDpad::mouseReleaseEvent(QMouseEvent *ev)
{
    release_dir();
    ev->accept();
}

bool QtDpad::eventFilter(QObject *obj, QEvent *event)
{
    Q_UNUSED(obj)
    /*
     * The press is ended by the next mouse release, wherever it
     * happens — including outside the widget, which no grab can
     * deliver.
     */
    if (pressed >= 0 && event->type() == QEvent::MouseButtonRelease) {
        release_dir();
    }
    return QWidget::eventFilter(obj, event);
}

void QtDpad::set_keymap_view(bool v)
{
    if (v == keymap_view) {
        return;
    }
    keymap_view = v;
    update();
}

void QtDpad::paintEvent(QPaintEvent *ev)
{
    Q_UNUSED(ev)

    QPainter p(this);
    p.fillRect(rect(), QColor(0x10, 0x10, 0x10));
    /* the round button body */
    p.setPen(QColor(0x1a, 0x1a, 0x1a));
    p.setBrush(QColor(0x30, 0x30, 0x30));
    p.drawEllipse(QRectF(rect()).adjusted(2, 2, -2, -2));

    /* the four directions: arrow triangles (the pressed one lit) */
    struct Arrow { int qcode; int vx, vy; };
    const Arrow arrows[] = {
        { qcodes[0], 0, -1 },
        { qcodes[1], 1, 0 },
        { qcodes[2], 0, 1 },
        { qcodes[3], -1, 0 },
    };
    int cx = width() / 2, cy = height() / 2;
    /* arrow geometry, scaled from the 60 px default */
    const int r0 = width() * 18 / 60, ah = width() * 8 / 60,
              aw = qMax(2, width() * 4 / 60);

    if (keymap_view) {
        /*
         * The Key Map toggle: each direction prints its QKeyCode
         * (up/right/down/left) at the arrow's place instead of the
         * triangle — the name from the C shim, the pressed one lit.
         */
        for (const Arrow &a : arrows) {
            QColor c = (pressed == a.qcode)
                           ? QColor(0x6a, 0xa8, 0xe8)
                           : QColor(0x9a, 0x9a, 0x9a);
            QString name = QString::fromUtf8(qt_keypad_qcode_name(a.qcode));
            QFont f = font();
            f.setPointSizeF(6);
            for (int i = 0; i < 8; i++) {
                if (QFontMetrics(f).horizontalAdvance(name) <= r0) {
                    break;
                }
                f.setPointSizeF(f.pointSizeF() - 0.5);
            }
            p.setFont(f);
            p.setPen(c);
            int tx = cx + a.vx * r0, ty = cy + a.vy * r0;
            p.drawText(QRectF(tx - r0, ty - r0, 2 * r0, 2 * r0),
                       Qt::AlignCenter, name);
        }
        return;
    }

    for (const Arrow &a : arrows) {
        QColor c = (pressed == a.qcode)
                       ? QColor(0x6a, 0xa8, 0xe8)
                       : QColor(0x9a, 0x9a, 0x9a);
        p.setPen(c);
        p.setBrush(c);
        int px = -a.vy, py = a.vx;  /* perpendicular */
        int tx = cx + a.vx * r0, ty = cy + a.vy * r0;
        int bx = cx + a.vx * (r0 - ah), by = cy + a.vy * (r0 - ah);
        QPolygon tri;
        tri << QPoint(tx, ty)
            << QPoint(bx + px * aw, by + py * aw)
            << QPoint(bx - px * aw, by - py * aw);
        p.drawPolygon(tri);
    }
}
