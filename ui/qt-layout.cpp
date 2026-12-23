/*
 * QEMU Qt display driver: device layout description (implementation)
 *
 * See qt-layout.h and ui/qt-layouts/README.md. The JSON is read with
 * QtCore's QJsonDocument (no moc needed); every node and property is
 * checked at load time, so a typo fails at startup with the JSON path
 * of the offending element instead of silently dropping a key.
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

#include "qt-layout.h"
#include "qt-keymap-shim.h"
#include "qt-keypad.h"

#include <QBoxLayout>
#include <QFile>
#include <QGridLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QJsonValue>
#include <QSet>
#include <QSpacerItem>
#include <QStringList>

namespace {

struct Parser {
    QString err;
    int screens = 0;

    bool fail(const QString &path, const QString &msg)
    {
        if (err.isEmpty()) {
            err = QString("%1: %2").arg(path.isEmpty() ? "/" : path, msg);
        }
        return false;
    }

    bool get_int(const QJsonObject &o, const char *k, int *v,
                 const QString &path, int min = 0)
    {
        if (!o.contains(k)) {
            return true;
        }
        QJsonValue j = o.value(k);
        if (!j.isDouble() || j.toDouble() != (double)j.toInt() ||
            j.toInt() < min) {
            return fail(path + "/" + k,
                        QString("expected an integer >= %1").arg(min));
        }
        *v = j.toInt();
        return true;
    }

    bool get_size(const QJsonObject &o, const char *k, QSize *v,
                  const QString &path)
    {
        if (!o.contains(k)) {
            return true;
        }
        QJsonArray a = o.value(k).toArray();
        if (!o.value(k).isArray() || a.size() != 2 || !a[0].isDouble() ||
            !a[1].isDouble() || a[0].toInt() < 1 || a[1].toInt() < 1) {
            return fail(path + "/" + k, "expected [width, height] > 0");
        }
        *v = QSize(a[0].toInt(), a[1].toInt());
        return true;
    }

    bool get_str(const QJsonObject &o, const char *k, QString *v,
                 const QString &path)
    {
        if (!o.contains(k)) {
            return true;
        }
        if (!o.value(k).isString()) {
            return fail(path + "/" + k, "expected a string");
        }
        *v = o.value(k).toString();
        return true;
    }

    bool get_bool(const QJsonObject &o, const char *k, bool *v,
                  const QString &path)
    {
        if (!o.contains(k)) {
            return true;
        }
        if (!o.value(k).isBool()) {
            return fail(path + "/" + k, "expected true or false");
        }
        *v = o.value(k).toBool();
        return true;
    }

    bool qcode(const QJsonValue &j, int *v, const QString &path)
    {
        if (!j.isString()) {
            return fail(path, "expected a QKeyCode name (qapi/ui.json)");
        }
        QByteArray name = j.toString().toUtf8();
        int q = qt_keypad_qcode_from_name(name.constData());
        if (q < 0) {
            return fail(path, QString("unknown QKeyCode \"%1\"")
                                  .arg(j.toString()));
        }
        *v = q;
        return true;
    }

    bool only(const QJsonObject &o, const QStringList &allowed,
              const QString &path)
    {
        for (const QString &k : o.keys()) {
            if (!allowed.contains(k) && k != "comment") {
                return fail(path + "/" + k, "unknown property");
            }
        }
        return true;
    }

    bool node(const QJsonValue &j, QtLayoutNode *n, const QString &path,
              bool in_grid);
};

bool Parser::node(const QJsonValue &j, QtLayoutNode *n, const QString &path,
                  bool in_grid)
{
    if (j.isString()) {
        if (j.toString() == "stretch") {
            n->type = QtLayoutNode::STRETCH;
        } else if (j.toString() == "screen") {
            n->type = QtLayoutNode::SCREEN;
            screens++;
        } else {
            return fail(path, QString("unknown node \"%1\"")
                                  .arg(j.toString()));
        }
        if (in_grid) {
            return fail(path, "grid children need \"row\" and \"col\"");
        }
        return true;
    }
    if (!j.isObject()) {
        return fail(path, "expected a node (string or object)");
    }

    QJsonObject o = j.toObject();
    static const QStringList kinds = {
        "vbox", "hbox", "grid", "stretch", "spacer", "screen", "key", "dpad",
    };
    QString kind;
    for (const QString &k : kinds) {
        if (o.contains(k)) {
            if (!kind.isEmpty()) {
                return fail(path, QString("both \"%1\" and \"%2\"")
                                      .arg(kind, k));
            }
            kind = k;
        }
    }
    if (kind.isEmpty()) {
        return fail(path, "no node type (one of vbox, hbox, grid, stretch, "
                          "spacer, screen, key, dpad)");
    }

    QStringList allowed = { kind };
    if (in_grid) {
        allowed << "row" << "col" << "rowspan" << "colspan";
        if (!o.contains("row") || !o.contains("col")) {
            return fail(path, "grid children need \"row\" and \"col\"");
        }
        if (!get_int(o, "row", &n->row, path) ||
            !get_int(o, "col", &n->col, path) ||
            !get_int(o, "rowspan", &n->rowspan, path, 1) ||
            !get_int(o, "colspan", &n->colspan, path, 1)) {
            return false;
        }
    }

    if (kind == "vbox" || kind == "hbox" || kind == "grid") {
        n->type = kind == "vbox" ? QtLayoutNode::VBOX
                : kind == "hbox" ? QtLayoutNode::HBOX : QtLayoutNode::GRID;
        allowed << "spacing" << "margin";
        if (!only(o, allowed, path) ||
            !get_int(o, "spacing", &n->spacing, path) ||
            !get_int(o, "margin", &n->margin, path)) {
            return false;
        }
        if (!o.value(kind).isArray()) {
            return fail(path + "/" + kind, "expected an array of nodes");
        }
        QJsonArray a = o.value(kind).toArray();
        for (int i = 0; i < a.size(); i++) {
            QtLayoutNode c;
            if (!node(a[i], &c, QString("%1/%2/%3").arg(path, kind).arg(i),
                      n->type == QtLayoutNode::GRID)) {
                return false;
            }
            n->children.push_back(c);
        }
        return true;
    }
    if (kind == "stretch") {
        n->type = QtLayoutNode::STRETCH;
        return only(o, allowed, path) &&
               get_int(o, "stretch", &n->stretch, path);
    }
    if (kind == "spacer") {
        n->type = QtLayoutNode::SPACER;
        return only(o, allowed, path) && get_size(o, "spacer", &n->size, path);
    }
    if (kind == "screen") {
        n->type = QtLayoutNode::SCREEN;
        screens++;
        if (!o.value("screen").isBool() || !o.value("screen").toBool()) {
            return fail(path + "/screen", "expected true");
        }
        return only(o, allowed, path);
    }
    if (kind == "key") {
        n->type = QtLayoutNode::KEY;
        allowed << "label" << "sub" << "size" << "toggle" << "layer";
        if (!only(o, allowed, path) ||
            !qcode(o.value("key"), &n->qcode, path + "/key") ||
            !get_str(o, "label", &n->label, path) ||
            !get_str(o, "sub", &n->sub, path) ||
            !get_size(o, "size", &n->size, path) ||
            !get_bool(o, "toggle", &n->toggle, path) ||
            !get_bool(o, "layer", &n->layer, path)) {
            return false;
        }
        if (!o.contains("label")) {
            n->label = o.value("key").toString();
        }
        if (n->layer && !n->toggle) {
            return fail(path + "/layer", "a layer key must be a toggle");
        }
        return true;
    }
    /* dpad */
    n->type = QtLayoutNode::DPAD;
    allowed << "size";
    if (!only(o, allowed, path)) {
        return false;
    }
    int sz = 0;
    if (!get_int(o, "size", &sz, path, 24)) {
        return false;
    }
    n->size = sz ? QSize(sz, sz) : QSize();
    QJsonObject d = o.value("dpad").toObject();
    if (!o.value("dpad").isObject()) {
        return fail(path + "/dpad",
                    "expected {\"up\", \"right\", \"down\", \"left\"}");
    }
    static const char *const dirs[4] = { "up", "right", "down", "left" };
    for (const QString &k : d.keys()) {
        if (k != "up" && k != "right" && k != "down" && k != "left") {
            return fail(path + "/dpad/" + k, "unknown direction");
        }
    }
    for (int i = 0; i < 4; i++) {
        if (!qcode(d.value(dirs[i]), &n->dpad[i],
                   path + "/dpad/" + dirs[i])) {
            return false;
        }
    }
    return true;
}

} /* namespace */

bool qt_layout_load(const char *path, QtLayoutDesc *out, QString *err)
{
    QFile f(QString::fromLocal8Bit(path));
    if (!f.open(QIODevice::ReadOnly)) {
        *err = f.errorString();
        return false;
    }
    QJsonParseError pe;
    QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &pe);
    if (doc.isNull()) {
        *err = QString("offset %1: %2").arg(pe.offset).arg(pe.errorString());
        return false;
    }
    if (!doc.isObject()) {
        *err = "the top level must be an object";
        return false;
    }

    QJsonObject o = doc.object();
    Parser p;
    QtLayoutDesc d;
    d.key_size = QSize(36, 26);
    if (p.only(o, { "name", "screen", "key-size", "spacing", "root" }, "") &&
        p.get_str(o, "name", &d.name, "") &&
        p.get_size(o, "screen", &d.screen, "") &&
        p.get_size(o, "key-size", &d.key_size, "") &&
        p.get_int(o, "spacing", &d.spacing, "")) {
        if (!o.contains("root")) {
            p.fail("", "no \"root\" node");
        } else if (p.node(o.value("root"), &d.root, "/root", false)) {
            if (p.screens != 1) {
                p.fail("/root", QString("needs exactly one \"screen\" node "
                                        "(found %1)").arg(p.screens));
            }
        }
    }
    if (!p.err.isEmpty()) {
        *err = p.err;
        return false;
    }
    *out = d;
    return true;
}

void qt_layout_default(QtLayoutDesc *out)
{
    QtLayoutDesc d;
    d.key_size = QSize(36, 26);
    d.root.type = QtLayoutNode::HBOX;
    QtLayoutNode stretch, screen;
    stretch.type = QtLayoutNode::STRETCH;
    screen.type = QtLayoutNode::SCREEN;
    d.root.children = { stretch, screen, stretch };
    *out = d;
}

namespace {

/*
 * Stretch factor of the screen and of every nested layout that holds it.
 * It outweighs the description's own stretches, so the guest image gets
 * all of the surplus while it can grow. Pinned to a scale factor it is at
 * its maximum size already, and the stretches share the surplus by their
 * own factors.
 */
constexpr int kScreenStretch = 10000;

bool has_screen(const QtLayoutNode &n)
{
    if (n.type == QtLayoutNode::SCREEN) {
        return true;
    }
    for (const QtLayoutNode &c : n.children) {
        if (has_screen(c)) {
            return true;
        }
    }
    return false;
}

struct Builder {
    const QtLayoutDesc &desc;
    QWidget *parent;
    int idx;
    QApplication *app;
    QWidget *screen;
    QtLayoutWidgets *out;

    /* the leaf widget for a KEY/DPAD node (@span_size: grid cell size) */
    QWidget *leaf(const QtLayoutNode &n, const QSize &span_size)
    {
        if (n.type == QtLayoutNode::KEY) {
            QtKeypadKey *k = new QtKeypadKey(n.label, n.sub, n.qcode, idx,
                                             parent, false, n.toggle);
            k->setFixedSize(n.size.isValid() ? n.size : span_size);
            out->keys.append(k);
            if (n.layer) {
                out->layer_keys.append(k);
            }
            return k;
        }
        QtDpad *d = new QtDpad(idx, app, parent, n.dpad,
                               n.size.isValid() ? n.size.width()
                                                : QtDpad::kSize);
        out->dpads.append(d);
        return d;
    }

    QSize key_span(int rows, int cols) const
    {
        int g = desc.spacing;
        return QSize(desc.key_size.width() * cols + g * (cols - 1),
                     desc.key_size.height() * rows + g * (rows - 1));
    }

    QLayout *layout(const QtLayoutNode &n)
    {
        if (n.type == QtLayoutNode::GRID) {
            QGridLayout *g = new QGridLayout;
            g->setContentsMargins(n.margin, n.margin, n.margin, n.margin);
            g->setSpacing(n.spacing >= 0 ? n.spacing : desc.spacing);
            for (const QtLayoutNode &c : n.children) {
                if (c.type == QtLayoutNode::KEY ||
                    c.type == QtLayoutNode::DPAD) {
                    g->addWidget(leaf(c, key_span(c.rowspan, c.colspan)),
                                 c.row, c.col, c.rowspan, c.colspan);
                } else if (c.type == QtLayoutNode::SCREEN) {
                    g->addWidget(screen, c.row, c.col, c.rowspan, c.colspan);
                } else if (c.type == QtLayoutNode::SPACER) {
                    g->addItem(new QSpacerItem(c.size.width(),
                                               c.size.height(),
                                               QSizePolicy::Fixed,
                                               QSizePolicy::Fixed),
                               c.row, c.col, c.rowspan, c.colspan);
                } else if (c.type == QtLayoutNode::STRETCH) {
                    g->addItem(new QSpacerItem(0, 0, QSizePolicy::Expanding,
                                               QSizePolicy::Expanding),
                               c.row, c.col, c.rowspan, c.colspan);
                } else {
                    g->addLayout(layout(c), c.row, c.col, c.rowspan,
                                 c.colspan);
                }
                if (has_screen(c)) {
                    for (int i = 0; i < c.rowspan; i++) {
                        g->setRowStretch(c.row + i, kScreenStretch);
                    }
                    for (int i = 0; i < c.colspan; i++) {
                        g->setColumnStretch(c.col + i, kScreenStretch);
                    }
                }
            }
            return g;
        }

        QBoxLayout *b = new QBoxLayout(n.type == QtLayoutNode::VBOX
                                           ? QBoxLayout::TopToBottom
                                           : QBoxLayout::LeftToRight);
        b->setContentsMargins(n.margin, n.margin, n.margin, n.margin);
        b->setSpacing(n.spacing >= 0 ? n.spacing : 8);
        for (const QtLayoutNode &c : n.children) {
            switch (c.type) {
            case QtLayoutNode::STRETCH:
                b->addStretch(c.stretch);
                break;
            case QtLayoutNode::SPACER:
                b->addSpacerItem(new QSpacerItem(c.size.width(),
                                                 c.size.height(),
                                                 QSizePolicy::Fixed,
                                                 QSizePolicy::Fixed));
                break;
            case QtLayoutNode::SCREEN:
                /* the guest image takes any surplus first */
                b->addWidget(screen, kScreenStretch);
                break;
            case QtLayoutNode::KEY:
            case QtLayoutNode::DPAD:
                b->addWidget(leaf(c, desc.key_size), 0, Qt::AlignCenter);
                break;
            default:
                b->addLayout(layout(c), has_screen(c) ? kScreenStretch : 0);
                break;
            }
        }
        return b;
    }
};

} /* namespace */

QLayout *qt_layout_build(const QtLayoutDesc &desc, QWidget *parent, int idx,
                         QApplication *app, QWidget *screen,
                         QtLayoutWidgets *out)
{
    Builder b{ desc, parent, idx, app, screen, out };

    if (desc.root.type == QtLayoutNode::VBOX ||
        desc.root.type == QtLayoutNode::HBOX ||
        desc.root.type == QtLayoutNode::GRID) {
        return b.layout(desc.root);
    }
    /* a lone leaf: wrap it in a box */
    QtLayoutNode box;
    box.type = QtLayoutNode::HBOX;
    box.children = { desc.root };
    return b.layout(box);
}
