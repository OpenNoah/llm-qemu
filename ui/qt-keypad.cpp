/*
 * QEMU Qt display driver: virtual keypad (NP1500/NP1501) implementation
 *
 * See qt-keypad.h for the split. The widgets render the device's
 * physical keys as children of the display window (QtDisplayWindow
 * keeps them in a QGridLayout around the guest image):
 *
 *  - QtKeypadKey: one keycap. A QAbstractButton (NoFocus, no
 *    auto-repeat) whose pressed()/released() are wired to
 *    qt_bridge_key() — the same entry point the guest window's host
 *    keyboard uses (qt-guest-frame.cpp), so the event lands on the
 *    console's QKbdState and, for the Noah machines, on the
 *    gpio-matrix-keypad device exactly like a physical keypress. Both
 *    handlers run inside the main-loop pump with the BQL held, like
 *    all of the guest window's input (doc/qt-display.md, "Design").
 *    A management key (host_action) is not a guest key: clicked() on
 *    a full press+release requests a guest poweroff
 *    (qt_bridge_shutdown) — the window's former Exit QEMU button.
 *
 *  - QtDpad: the round 4-directional key of the top shell — one
 *    physical button whose four edges are the keymap's
 *    Right/Down/Left/Up "(Top)" keys.
 *
 *  - QtKeypad: the bottom-shell QWERTY block with its printed symbol
 *    layer and the tall 返回/输入 side keys.
 *
 *  - qt_keypad_top_keys(): the 4 keys right of the screen on the top
 *    shell, printed Back/PgUp/PgDown/Enter like the device's C/A/B/G;
 *    C and G duplicate the bottom shell's 返回/输入, so the keymap
 *    sends them as Fn keys (F5/F4) — the round element among them on
 *    the device is decoration, not a key.
 *
 * The symbol layer works like on the device: the SHIFT keycap is a
 * toggle — clicking it arms the symbol layer (the guest's matrix then
 * keeps Shift down, one edge per click, like a finger resting on the
 * physical key, and every keycap's print switches to the symbol
 * layer); the next keycap press is a Shift+key chord (Q = 1), and a
 * second click on SHIFT disarms it. A tap on any other key alone
 * sends just that key.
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
#include <QVBoxLayout>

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
            qt_bridge_key(this->idx, this->qcode,
                          invert ? !on : on, false);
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
            qt_bridge_key(this->idx, this->qcode, true, false);
        });
        QObject::connect(this, &QAbstractButton::released, this, [this]() {
            qt_bridge_key(this->idx, this->qcode, false, false);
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
/* The top-shell D-pad                                                 */

QtDpad::QtDpad(int idx, QApplication *app, QWidget *parent)
    : QWidget(parent)
    , app(app)
    , idx(idx)
    , pressed(-1)
    , keymap_view(false)
{
    setFixedSize(kSize, kSize);
    setFocusPolicy(Qt::NoFocus);
    setAttribute(Qt::WA_OpaquePaintEvent);
}

int QtDpad::dir_at(const QPoint &p) const
{
    int dx = p.x() - width() / 2;
    int dy = p.y() - height() / 2;
    /* the small center dead zone presses nothing */
    if (dx * dx + dy * dy < (kSize / 4) * (kSize / 4)) {
        return -1;
    }
    if (abs(dx) > abs(dy)) {
        return dx > 0 ? Q_KEY_CODE_RIGHT : Q_KEY_CODE_LEFT;
    }
    return dy > 0 ? Q_KEY_CODE_DOWN : Q_KEY_CODE_UP;
}

void QtDpad::press_dir(int qcode)
{
    if (qcode < 0 || pressed >= 0) {
        return;
    }
    qt_bridge_key(idx, qcode, true, false);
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
    qt_bridge_key(idx, pressed, false, false);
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
    static const Arrow arrows[] = {
        { Q_KEY_CODE_UP, 0, -1 },
        { Q_KEY_CODE_RIGHT, 1, 0 },
        { Q_KEY_CODE_DOWN, 0, 1 },
        { Q_KEY_CODE_LEFT, -1, 0 },
    };
    int cx = width() / 2, cy = height() / 2;
    const int r0 = 18, ah = 8, aw = 4;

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

/* ------------------------------------------------------------------ */
/* The bottom-shell QWERTY block                                       */

QtKeypad::QtKeypad(int idx, QWidget *parent)
    : QWidget(parent)
    , idx(idx)
{
    /*
     * The QWERTY block as on the device: 10 columns x 4 rows, the
     * tall 返回/输入 side keys spanning the last two rows. @label is
     * the keycap print, @sub the printed symbol layer. QKeyCodes from
     * np1501/keymap.yaml.
     */
    setAttribute(Qt::WA_OpaquePaintEvent);

    QVBoxLayout *box = new QVBoxLayout(this);
    box->setContentsMargins(kMargin, kMargin, kMargin, kMargin);
    box->setSpacing(kGap);

    QGridLayout *grid = new QGridLayout;
    grid->setContentsMargins(0, 0, 0, 0);
    grid->setSpacing(kGap);

    auto add = [&](int r, int c, const char *label, const char *sub,
                   int qcode, int row_span = 1, int col_span = 1,
                   bool toggle_key = false) -> QtKeypadKey * {
        QtKeypadKey *b = new QtKeypadKey(QString::fromUtf8(label),
                                         QString::fromUtf8(sub), qcode,
                                         idx, this, false, toggle_key);
        b->setFixedSize(col_span > 1
                            ? kKeyW * col_span + kGap * (col_span - 1) : kKeyW,
                        row_span > 1
                            ? kKeyH * row_span + kGap * (row_span - 1) : kKeyH);
        grid->addWidget(b, r, c, row_span, col_span);
        keys.append(b);
        return b;
    };

    /* number row */
    add(0, 0, "Q", "1", Q_KEY_CODE_Q);
    add(0, 1, "W", "2", Q_KEY_CODE_W);
    add(0, 2, "E", "3", Q_KEY_CODE_E);
    add(0, 3, "R", "4", Q_KEY_CODE_R);
    add(0, 4, "T", "5", Q_KEY_CODE_T);
    add(0, 5, "Y", "6", Q_KEY_CODE_Y);
    add(0, 6, "U", "7", Q_KEY_CODE_U);
    add(0, 7, "I", "8", Q_KEY_CODE_I);
    add(0, 8, "O", "9", Q_KEY_CODE_O);
    add(0, 9, "P", "0", Q_KEY_CODE_P);

    /* home row */
    add(1, 0, "A", "!", Q_KEY_CODE_A);
    add(1, 1, "S", "@", Q_KEY_CODE_S);
    add(1, 2, "D", "#", Q_KEY_CODE_D);
    add(1, 3, "F", "%", Q_KEY_CODE_F);
    add(1, 4, "G", ",", Q_KEY_CODE_G);
    add(1, 5, "H", ".", Q_KEY_CODE_H);
    add(1, 6, "J", "*", Q_KEY_CODE_J);
    add(1, 7, "K", "(", Q_KEY_CODE_K);
    add(1, 8, "L", ")", Q_KEY_CODE_L);

    /* bottom letter row, with the tall 返回/输入 side keys */
    add(2, 0, "返回", "", Q_KEY_CODE_ESC, /* row span */ 2);
    add(2, 1, "Z", "<", Q_KEY_CODE_Z);
    add(2, 2, "X", ">", Q_KEY_CODE_X);
    add(2, 3, "C", "/", Q_KEY_CODE_C);
    add(2, 4, "V", "?", Q_KEY_CODE_V);
    add(2, 5, "B", ":", Q_KEY_CODE_B);
    add(2, 6, "N", ";", Q_KEY_CODE_N);
    add(2, 7, "M", "\\", Q_KEY_CODE_M);
    add(2, 8, "'", "\"", Q_KEY_CODE_APOSTROPHE);
    add(2, 9, "输入", "", Q_KEY_CODE_RET, /* row span */ 2);

    /* function row (the wide 空格 key spans two columns) */
    shift_key = add(3, 1, "SHIFT", "", Q_KEY_CODE_SHIFT, 1, 1,
                    /* toggle_key */ true);
    add(3, 2, "目录", "", Q_KEY_CODE_MENU);
    add(3, 3, "输入法", "", Q_KEY_CODE_F3);
    add(3, 4, "空格", "", Q_KEY_CODE_SPC, 1, /* col span */ 2);
    add(3, 6, "Caps", "", Q_KEY_CODE_CAPS_LOCK);
    add(3, 7, "删除", "", Q_KEY_CODE_BACKSPACE);
    add(3, 8, "发音", "", Q_KEY_CODE_F2);

    /*
     * SHIFT is a toggle: while armed, the guest's matrix keeps Shift
     * down (one edge per click), so the next keycap press is a
     * Shift+key chord — the printed symbol layer, like holding the
     * physical key. Armed, every keycap switches its print to the
     * symbol layer so the user sees the key they are getting.
     */
    QObject::connect(shift_key, &QAbstractButton::pressed, this, [this]() {
        set_symbol_layer(shift_key->is_on());
    });

    /* center the fixed-size key block when the panel is wider */
    QHBoxLayout *center = new QHBoxLayout;
    center->setContentsMargins(0, 0, 0, 0);
    center->addStretch();
    center->addLayout(grid);
    center->addStretch();
    box->addLayout(center);
}

void QtKeypad::set_symbol_layer(bool s)
{
    /* the shift key has no sublayer: the swap is a no-op for it */
    for (QtKeypadKey *k : keys) {
        k->set_symbol_layer(s);
    }
}

void QtKeypad::set_keymap_view(bool on)
{
    for (QtKeypadKey *k : keys) {
        k->set_keymap_view(on);
    }
}

void QtKeypad::paintEvent(QPaintEvent *ev)
{
    /*
     * Dark fill like the guest window's letterbox margins: the keycaps
     * paint themselves on top (no theme background can show through,
     * whatever the palette is).
     */
    QPainter p(this);
    QRegion dirty = ev->region();
    for (int i = 0; i < dirty.rectCount(); i++) {
        p.fillRect(dirty.rects()[i], QColor(0x10, 0x10, 0x10));
    }
}

/* ------------------------------------------------------------------ */
/* The top-shell C/A/B/G column                                        */

/*
 * The 4 keys right of the screen on the top shell, printed
 * Back/PgUp/PgDown/Enter like the device's C/A/B/G (the round element
 * among them is decoration, not a key, so it is not rendered). Back
 * and Enter duplicate the bottom shell's 返回/输入, and the matrix
 * keypad's qcode lookup takes the first match — so the keymap sends
 * the duplicates as Fn keys (f5/f4) while the keycaps keep printing
 * Back/Enter; PgUp/PgDown are what they print. Unlike the QWERTY
 * block, these keys have no symbol layer — the Shift toggle does not
 * touch them (they are created outside the QtKeypad block, whose
 * set_symbol_layer only reaches its own keycaps). The display
 * window's Key Map toggle reaches them through
 * qt_keypad_column_set_keymap_view().
 */
struct TopKey { const char *label; int qcode; };
static const TopKey top_keys[] = {
    { "Back",   Q_KEY_CODE_F5 },   /* device C: prints Back, sends F5 */
    { "PgUp",   Q_KEY_CODE_PGUP },
    { "PgDown", Q_KEY_CODE_PGDN },
    { "Enter",  Q_KEY_CODE_F4 },   /* device G: prints Enter, sends F4 */
};

QWidget *qt_keypad_top_keys(int idx, QWidget *parent)
{
    QWidget *col = new QWidget(parent);
    QVBoxLayout *box = new QVBoxLayout(col);
    box->setContentsMargins(0, 0, 0, 0);
    box->setSpacing(QtKeypad::kGap);
    for (const TopKey &k : top_keys) {
        QtKeypadKey *b = new QtKeypadKey(QString::fromUtf8(k.label),
                                         QString(), k.qcode, idx, col);
        b->setFixedSize(64, QtKeypad::kKeyH);
        box->addWidget(b);
    }
    return col;
}

/*
 * The device's dedicated pin keys (np1501/keymap.yaml pin-0..3, the
 * machine's pin-out connections give each one's meaning): the power
 * button (pin 0, f12 — a press/release like the physical button) and
 * three inverted state toggles: the machine pulls the pins high at
 * boot (the guest sees the USB port connected, charging done and the
 * SD card inserted), so they start lit (armed) and the lit state
 * tracks the pin's HIGH level — one click sends the pin's other edge
 * and holds it between clicks. USB port (pin 2, f10: 1 = connected),
 * Charging (pin 1, f9: 1 = done), SD card (pin 3, f11: 1 =
 * inserted). A column widget for the display window's grid (top of
 * the D-pad column, below the management row).
 */
QWidget *qt_keypad_pin_keys(int idx, QWidget *parent)
{
    struct PinKey { const char *label; int qcode; bool toggle, invert,
                        armed; };
    static const PinKey pin_keys[] = {
        { "Power",    Q_KEY_CODE_F12, false, false, false },
        { "USB port", Q_KEY_CODE_F10, true,  true,  true  },
        /* "Charging" abbreviated: the keycap is only 60 px wide */
        { "ChrgDone", Q_KEY_CODE_F9,  true,  true,  true  },
        { "SD card",  Q_KEY_CODE_F11, true,  true,  true  },
    };
    QWidget *col = new QWidget(parent);
    QVBoxLayout *box = new QVBoxLayout(col);
    box->setContentsMargins(0, 0, 0, 0);
    box->setSpacing(QtKeypad::kGap);
    for (const PinKey &k : pin_keys) {
        QtKeypadKey *b = new QtKeypadKey(QString::fromUtf8(k.label),
                                         QString(), k.qcode, idx, col,
                                         /* host_action */ false,
                                         k.toggle, k.invert, k.armed);
        b->setFixedSize(QtDpad::kSize, QtKeypad::kKeyH);
        box->addWidget(b);
    }
    return col;
}

/* ------------------------------------------------------------------ */
/* The "Key Map" toggle                                                */

void qt_keypad_column_set_keymap_view(QWidget *col, bool on)
{
    /*
     * The column's children are the four keycaps (and its layout).
     * dynamic_cast, not findChildren<QtKeypadKey*>: the moc-free
     * build has no Q_OBJECT, so Qt's meta-object cast is out.
     */
    for (QObject *c : col->children()) {
        if (QtKeypadKey *k = dynamic_cast<QtKeypadKey *>(c)) {
            k->set_keymap_view(on);
        }
    }
}
