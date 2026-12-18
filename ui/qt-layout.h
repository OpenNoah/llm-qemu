/*
 * QEMU Qt display driver: device layout description
 *
 * The window around the guest screen — the device's keys and where they
 * sit — comes from an external JSON description (-display
 * qt,layout=FILE), so one build serves every device model. The file is
 * parsed and fully validated once at startup (qt_layout_load()), then
 * instantiated for each display window (qt_layout_build()). The schema
 * is documented in ui/qt-layouts/README.md.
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

#ifndef QEMU_QT_LAYOUT_H
#define QEMU_QT_LAYOUT_H

#include <vector>

#include <QApplication>
#include <QLayout>
#include <QList>
#include <QSize>
#include <QString>
#include <QWidget>

class QtKeypadKey;
class QtDpad;

/* One node of the layout tree (see ui/qt-layouts/README.md). */
struct QtLayoutNode {
    enum Type { VBOX, HBOX, GRID, STRETCH, SPACER, SCREEN, KEY, DPAD };

    Type type = STRETCH;

    /* VBOX/HBOX/GRID: children, spacing (-1 = default) and margin */
    std::vector<QtLayoutNode> children;
    int spacing = -1;
    int margin = 0;

    /* STRETCH: stretch factor; SPACER/KEY/DPAD: fixed size (0 = auto) */
    int stretch = 1;
    QSize size;

    /* GRID child placement */
    int row = 0, col = 0, rowspan = 1, colspan = 1;

    /* KEY */
    QString label;      /* main keycap print */
    QString sub;        /* printed symbol layer ("" = none) */
    int qcode = -1;     /* QKeyCode */
    bool toggle = false;  /* a click latches the key down/up */
    bool layer = false;   /* toggling flips the window's symbol layer */

    /* DPAD: QKeyCodes of up, right, down, left */
    int dpad[4] = { -1, -1, -1, -1 };
};

/* A parsed layout description. */
struct QtLayoutDesc {
    QString name;
    QSize screen;        /* nominal guest screen size (empty = guest's) */
    QSize key_size;      /* default keycap size */
    int spacing = 4;     /* default spacing inside grids */
    QtLayoutNode root;
};

/* The interactive widgets a build created (for the window's toggles). */
struct QtLayoutWidgets {
    QList<QtKeypadKey *> keys;
    QList<QtKeypadKey *> layer_keys;
    QList<QtDpad *> dpads;
};

/*
 * Parse and validate the description at @path into @out. Returns false
 * and sets @err on any error (I/O, JSON syntax, unknown node or
 * property, unknown QKeyCode name, missing or duplicate "screen").
 */
bool qt_layout_load(const char *path, QtLayoutDesc *out, QString *err);

/* The layout used without a description file: the guest screen only. */
void qt_layout_default(QtLayoutDesc *out);

/*
 * Instantiate @desc as children of @parent for console @idx: returns
 * the root layout (owned by the caller, typically added to the
 * window's layout), places @screen where the "screen" node is, and
 * records the keys/D-pads in @out.
 */
QLayout *qt_layout_build(const QtLayoutDesc &desc, QWidget *parent, int idx,
                         QApplication *app, QWidget *screen,
                         QtLayoutWidgets *out);

#endif /* QEMU_QT_LAYOUT_H */
