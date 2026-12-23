# Qt display device layouts

`-display qt,layout=FILE` builds the window around the guest screen from a
JSON description, so one QEMU build can show any device's keys. Below the
management row (scale, Key Map, Exit QEMU) the window is the layout's node
tree. Without `layout=`, the window shows only the guest screen.

The file is parsed and checked once, at startup. An unknown node or property,
a wrong type, an unknown QKeyCode name, or anything other than exactly one
`"screen"` node is a fatal error. The error names the JSON path, for example
`/root/vbox/1/hbox/3/vbox/0/grid/29/key: unknown QKeyCode "pageup"`.

Device keys go through the machine's device keypad (`qt_bridge_keypad_key`).
On noah-virt that is the unbound usb-kbd, which the guest sees as event0. The
host keyboard goes to the USB keyboard that is bound to the console.

| file | device |
|------|--------|
| `np1501.json` | NP1500/NP1501: 320x240, top-shell keys, round D-pad, QWERTY block |
| `np2150.json` | NP2150: 480x272, slide-out keyboard with a number row |

## Top level

```json
{ "name": "NP2150", "screen": [480, 272], "key-size": [36, 26],
  "spacing": 4, "root": <node> }
```

- `screen`: the guest area's nominal size at 1x, in guest pixels. At scale N,
  the guest frame takes N times this in physical monitor pixels, and the guest
  framebuffer is letterboxed into it. If `screen` is omitted, the framebuffer's
  size when the window opens is used.
- `key-size`: the default keycap size, in logical pixels. The default is
  36x26.
- `spacing`: the default gap between cells inside grids. The default is 4.
- `root`: the node tree.
- `comment` is accepted anywhere and ignored. Its value can be anything.

## Nodes

A node is either a string (`"screen"` or `"stretch"`) or an object with
exactly one of these type keys:

| node | meaning |
|------|---------|
| `{"vbox": [nodes], "spacing": n, "margin": n}` | vertical box. Spacing defaults to 8. |
| `{"hbox": [nodes], "spacing": n, "margin": n}` | horizontal box |
| `{"grid": [cells], "spacing": n, "margin": n}` | grid. Each cell also needs `row` and `col`, and can have `rowspan` and `colspan`. |
| `"stretch"` / `{"stretch": factor}` | takes up spare space |
| `{"spacer": [w, h]}` | fixed empty space |
| `"screen"` / `{"screen": true}` | the guest screen. It gets the window's surplus first. |
| `{"key": QCODE, "label": s, "sub": s, "size": [w, h], "toggle": b, "layer": b}` | a keycap |
| `{"dpad": {"up": Q, "right": Q, "down": Q, "left": Q}, "size": d}` | a round 4-way key. The diameter defaults to 60. |

Keys:

- `key` is a QKeyCode name from `qapi/ui.json` (`"q"`, `"ret"`, `"f12"`,
  `"caps_lock"`, ...). The guest receives the Linux keycode QEMU maps it to.
- `label` is the main print and defaults to the qcode name. `sub` is the
  printed symbol layer, shown in the corner.
- In a grid, a key without `size` fills its span: `key-size` times the span,
  plus the gaps between cells.
- `toggle`: each click latches the key down or up (Shift).
- `layer`: requires `toggle`. While the key is latched, every keycap shows its
  `sub` print as the main print.

Key Map (management row) replaces each keycap's print with its qcode name.

## Choosing qcodes

Pick the qcode whose Linux keycode the vendor kernel's keypad driver reports
for that key. Then the vendor userland (qte reads event0) sees the same codes
as on the real device. Check the round trip in the guest: start
`cat /dev/input/event0 > /tmp/ev.bin`, inject `P <qcode> 1` / `P <qcode> 0` on
the `QEMU_QT_INJECT` socket, and decode with `od -d`. Some Linux keycodes don't
survive QEMU's USB HID keyboard. `KEY_SCALE` has no QKeyCode, and `kp_comma`
arrives as `KEY_RIGHTMETA`. Such a key needs a free function key and a keymap
change in the guest kernel (`EVIOCSKEYCODE`), which the noah-qpe `/init` does
for the NP2150's volume keys (F11/F12). Otherwise leave it out.
