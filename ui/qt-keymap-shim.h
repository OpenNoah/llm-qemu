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

#ifndef QEMU_QT_KEYPAD_SHIM_H
#define QEMU_QT_KEYPAD_SHIM_H

#ifdef __cplusplus
extern "C" {
#endif

/*
 * The QKeyCode's name (QKeyCode_str). Exposed here because this
 * build's generated qapi headers lack C++ linkage guards — a C++
 * reference to qapi_enum_lookup (what QKeyCode_str expands to) would
 * not link — so the name lookup stays on the C side. Used by the
 * keypad's "Key Map" display toggle, which prints each keycap's
 * QKeyCode instead of its key print.
 */
const char *qt_keypad_qcode_name(int qcode);
/* QKeyCode for a qapi name ("q", "ret", "f12"), or -1 if unknown */
int qt_keypad_qcode_from_name(const char *name);

#ifdef __cplusplus
}
#endif

#endif /* QEMU_QT_KEYPAD_SHIM_H */
