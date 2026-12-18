/*
 * Keymap shim for the Qt keypad's key-mapping display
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
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 */

/*
 * The display window's "Key Map" toggle makes every keypad keycap
 * (and the D-pad's four directions) print the QKeyCode it drives in
 * the guest's matrix instead of its key print. The QKeyCode name
 * lookup has to happen here in C: this build's generated qapi headers
 * lack C++ linkage guards, so a C++ reference to qapi_enum_lookup
 * (what QKeyCode_str expands to) would not link — a C reference to
 * the C definition in libqemuutil links fine.
 */

#include "qemu/osdep.h"
#include "qapi/qapi-types-ui.h"  /* QKeyCode, QKeyCode_str */
#include "qapi/util.h"
#include "qt-keymap-shim.h"

const char *qt_keypad_qcode_name(int qcode)
{
    return QKeyCode_str(qcode);
}

int qt_keypad_qcode_from_name(const char *name)
{
    return qapi_enum_parse(&QKeyCode_lookup, name, -1, NULL);
}
