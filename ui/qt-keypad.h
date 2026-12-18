/*
 * QEMU Qt display driver: virtual keypad (NP1500/NP1501)
 *
 * The NP1500/NP1501 tablet is a clamshell: the screen (top shell)
 * sits above the physical matrix keypad (bottom shell). This file
 * renders the device's keys as child widgets of the display window —
 * QtDisplayWindow keeps them in a box layout around the guest image
 * (doc/qt-display.md, "Input path"):
 *
 *   - qt_keypad_top_keys(): the 4 keys right of the screen on the top
 *     shell — the device's C/A/B/G, printed Back/PgUp/PgDown/Enter;
 *     C and G duplicate the bottom shell's 返回/输入 and send the
 *     same Esc/Return; the round element among them on
 *     the device is decoration, not a key;
 *   - QtDpad: the round 4-directional key of the top shell — the
 *     keymap's Right/Down/Left/Up "(Top)" keys (one physical button,
 *     four edges);
 *   - QtKeypad: the bottom shell — the QWERTY block with its printed
 *     symbol layer and the tall 返回/输入 side keys.
 *
 * The key prints/QKeyCodes come from the device and np1501/keymap.yaml
 * (the gpio-matrix-keypad map). Every keycap press/release is
 * delivered through qt_bridge_keypad_key() to the machine's device
 * keypad (on noah-virt the unbound usb-kbd, event0), separate from
 * the host keyboard's qt_bridge_key() path (the USB keyboard), so the
 * keys get the keypad's handling exactly like physical keypresses. The
 * printed symbol layer is armed with the SHIFT keycap, a toggle:
 * while armed the guest's matrix keeps Shift down (one edge per
 * click) and the keycaps' prints switch to the symbol layer, so the
 * next keycap press is a Shift+key chord (Q = 1), like holding the
 * physical Shift. All the widgets are children of the display window
 * (NoFocus keycaps), so using them never steals the guest frame's
 * keyboard focus.
 *
 * No Q_OBJECT: like the rest of the backend, only the base classes'
 * existing signals and virtual overrides are used, so the plain
 * static_library build (no moc) applies (doc/qt-display.md, "Design").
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

#ifndef QEMU_QT_KEYPAD_H
#define QEMU_QT_KEYPAD_H

#include <QAbstractButton>
#include <QApplication>
#include <QEvent>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QList>
#include <QMouseEvent>
#include <QPoint>
#include <QString>
#include <QWidget>

/*
 * One keycap: a plain QAbstractButton (NoFocus, no auto-repeat) whose
 * press/release are mapped to a QKeyCode through the bridge. The base
 * class also emits released() when the mouse is released outside the
 * widget (the press grabs the mouse, which delivers the release), so
 * a held key can never get stuck.
 *
 * A toggle key (@toggle_key, e.g. Shift) maps a *click* to a single
 * matrix edge — down=1 when armed, down=0 when disarmed — so the
 * modifier stays down in the guest between clicks, like a finger
 * resting on the physical key; it is painted lit while armed.
 *
 * An inverted toggle (@toggle_invert, the dedicated-pin state keys
 * USB port / Charging / SD card) is lit while the guest's pin is
 * *high*: the console press edge drives the pin low, so arming
 * sends the release edge. @toggle_armed starts it already lit,
 * matching the machine's pin pull-ups (the guest boots with the USB
 * port connected, charging done and the SD card inserted).
 *
 * A management key (@host_action) is not a guest key: it fires on a
 * full press+release inside the keycap (clicked) and requests a guest
 * poweroff (qt_bridge_shutdown) — the display window's former Exit
 * QEMU button. It is painted in an accent color so it reads as a host
 * control, not a device key.
 */
class QtKeypadKey : public QAbstractButton
{
public:
    /*
     * @label is the main keycap print (e.g. "Q"), @sub the printed
     * symbol/letter layer (e.g. "1"; empty for function keys),
     * @qcode a QKeyCode value (qapi/ui.json, unused for a management
     * key), @idx the console index, @host_action makes it a
     * QEMU-management key, @toggle_key makes it a toggle key (Shift),
     * @toggle_invert makes a toggle key's lit state track the pin's
     * high level (see the class comment), @toggle_armed starts a
     * toggle key already lit.
     */
    QtKeypadKey(const QString &label, const QString &sub, int qcode,
                int idx, QWidget *parent, bool host_action = false,
                bool toggle_key = false, bool toggle_invert = false,
                bool toggle_armed = false);

    bool is_host_action() const { return host; }
    /* a toggle key's state after the last click (armed = on) */
    bool is_on() const { return on; }
    /*
     * Show the printed symbol layer as the main print (the main print
     * moves to the corner) — the keypad calls this on every keycap
     * when the Shift toggle flips.
     */
    void set_symbol_layer(bool symbols);

    /*
     * The "Key Map" toggle: while on, the keycap prints the QKeyCode
     * it drives in the guest's matrix instead of its key print
     * (overrides the symbol layer while on). The display window flips
     * every keycap — the QWERTY block, the top-shell keys, and the
     * D-pad — from its management row.
     */
    void set_keymap_view(bool on);

protected:
    void paintEvent(QPaintEvent *ev) override;

private:
    QString label;
    QString sub;
    int qcode;
    int idx;
    bool host;
    bool toggle;
    bool invert;   /* lit state tracks the release edge (pin high) */
    bool on;        /* toggle state (armed) */
    bool symbols;   /* show the symbol layer as the main print */
    bool keymap_view;  /* print the QKeyCode, not the key print */
};

/*
 * The round 4-directional key (D-pad) of the top shell: the physical
 * device has a single round button whose four edges are the Right /
 * Down / Left / Up "(Top)" keys. Pressing an edge presses that
 * direction; the press is ended by the next mouse release *anywhere*
 * (a transient application-level event filter), so a direction is
 * still released when the pointer is dragged away from the key and
 * can never get stuck — a mouse grab cannot be used for this: the
 * Wayland plugin grabs only popup windows, and Qt's grab state stuck
 * across releases on this platform. The small center dead zone
 * presses nothing.
 */
class QtDpad : public QWidget
{
public:
    /* keycap size (smaller than the guest image, like on the device) */
    static constexpr int kSize = 60;

    /*
     * @param app the QApplication; the D-pad installs an
     *        application-level event filter on it while a
     *        direction is held. It must be the app pointer the
     *        display bridge owns, not the qApp macro — see the
     *        note in press_dir() (qt-keypad.cpp).
     */
    QtDpad(int idx, QApplication *app, QWidget *parent);

    /*
     * The "Key Map" toggle (QtKeypadKey::set_keymap_view): while on,
     * the four direction prints become the QKeyCodes (up/right/
     * down/left) instead of the arrow triangles.
     */
    void set_keymap_view(bool on);

protected:
    void paintEvent(QPaintEvent *ev) override;
    void mousePressEvent(QMouseEvent *ev) override;
    void mouseReleaseEvent(QMouseEvent *ev) override;
    /* ends the pressed direction on the next mouse release anywhere */
    bool eventFilter(QObject *obj, QEvent *event) override;

private:
    /* the direction @p points at (QKeyCode), or -1 (center dead zone) */
    int dir_at(const QPoint &p) const;
    void press_dir(int qcode);
    void release_dir();

    QApplication *app;  /* install/removeEventFilter target (never qApp) */
    int idx;
    int pressed;  /* the pressed direction's QKeyCode, or -1 */
    bool keymap_view;  /* print the QKeyCodes, not the arrows */
};

/*
 * The bottom shell: the QWERTY block with its printed symbol layer
 * and the tall 返回/输入 side keys (see np1501/keymap.yaml for the
 * QKeyCode of every key). A child widget docked below the guest image
 * by the display window's grid layout; the fixed-size key block is
 * centered when the window is wider than it.
 */
class QtKeypad : public QWidget
{
public:
    /*
     * Keycap geometry, shared with the top-shell keys and used by the
     * display window for sizing. kBlockWidth is the minimum window
     * width: 10 keycaps of 36 px + 9 gaps of 4 px + 2 margins of 8 px.
     */
    static constexpr int kKeyW = 36;
    static constexpr int kKeyH = 26;
    static constexpr int kGap = 4;
    static constexpr int kMargin = 8;
    static constexpr int kBlockWidth = 10 * kKeyW + 9 * kGap + 2 * kMargin;

    explicit QtKeypad(int idx, QWidget *parent);

    /*
     * The "Key Map" toggle (QtKeypadKey::set_keymap_view) for the
     * block's keycaps. The top-shell keys live outside the block
     * (qt_keypad_top_keys()) and the D-pad is its own widget — the
     * display window reaches them separately.
     */
    void set_keymap_view(bool on);

protected:
    void paintEvent(QPaintEvent *ev) override;

private:
    /* flip every keycap's printed layer (the Shift toggle) */
    void set_symbol_layer(bool s);

    int idx;
    QtKeypadKey *shift_key;
    /*
     * All the keycaps of the block (findChildren<QtKeypadKey*>() is
     * out: it requires Q_OBJECT, and the moc-free build has none).
     */
    QList<QtKeypadKey *> keys;
};

/*
 * The 4 keys right of the screen on the top shell, printed
 * Back/PgUp/PgDown/Enter like the device's C/A/B/G letters (C and G
 * duplicate the bottom shell's 返回/输入 and send the same
 * Esc/Return; the round element among them on the device is
 * decoration, not a key). The device's corner C/A/B/G letters are
 * not rendered, and the keys have no symbol layer (the Shift toggle
 * does not touch them). A column widget for the display window's
 * grid, placed to the right of the guest image.
 */
QWidget *qt_keypad_top_keys(int idx, QWidget *parent);

/*
 * The device's dedicated pin keys, stacked at the top of the D-pad
 * column (the display window puts it there, below the management
 * row): the power button (pin 0, f12 — press/release, like the
 * physical button) and three inverted state toggles: the machine
 * boots with the pins high (the guest sees USB connected, charging
 * done, SD inserted), so they start lit, the lit state tracks the
 * pin's high level, and one click flips it (held between clicks):
 * USB port (pin 2, f10), Charging (pin 1, f9), SD card (pin 3,
 * f11). np1501/keymap.yaml pins and the machine's pin-out
 * connections give each one's meaning.
 */
QWidget *qt_keypad_pin_keys(int idx, QWidget *parent);

/*
 * The "Key Map" toggle for a keycap column's keycaps (qt_keypad_
 * top_keys() / qt_keypad_pin_keys()): they are created outside the
 * QtKeypad block, so the display window cannot reach them through
 * QtKeypad::set_keymap_view.
 */
void qt_keypad_column_set_keymap_view(QWidget *col, bool on);

#endif /* QEMU_QT_KEYPAD_H */
