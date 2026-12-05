/*
 * QEMU Qt display driver: guest-frame child widget
 *
 * QtGuestFrame is the dedicated child widget that draws the guest's
 * framebuffer inside the display window and owns all guest input:
 * keyboard, mouse and wheel events are mapped here and delivered to
 * QEMU through the bridge (see qt-guest-frame.cpp and
 * doc/qt-display.md). Keeping painting and input together in this
 * widget leaves the main window (QtDisplayWindow) a plain window:
 * lifecycle, exit button, event routing.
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

#ifndef QEMU_QT_GUEST_FRAME_H
#define QEMU_QT_GUEST_FRAME_H

#include <QKeyEvent>
#include <QMouseEvent>
#include <QPoint>
#include <QRect>
#include <QSize>
#include <QWheelEvent>
#include <QWidget>

class QtGuestFrame : public QWidget
{
public:
    /*
     * Inset between the window edge and the guest image. 0: the window
     * frame is drawn by the compositor, not by us (native mutter frame
     * on X11, CSD on Wayland — doc/qt-display.md, "Window frame /
     * native Wayland CSD"); a self-painted ring would sit inside that
     * frame and read as a doubled border.
     */
    static constexpr int kImageBorder = 0;

    QtGuestFrame(int idx, QWidget *parent);

    /*
     * The frame's layout size, in one call (size policy + sizeHint
     * + updateGeometry(); the minimum/maximum sizes are never
     * touched; the display window's keypad layout adds the frame to
     * the middle HBox with the only stretch factor, flanked by
     * stretches).
     *
     * set_pinned_size(s): Fixed size policy, hint = s — the frame
     * exactly matches the lit scale factor's nominal guest area: it
     * cannot shrink or expand, and the stretches on either side of
     * it take the surplus, centering it between the side columns.
     *
     * set_free_size(s): MinimumExpanding size policy, hint = s (the
     * caller passes the nominal 1x guest area) — the frame changes
     * freely, growing to fill the space available in its cell,
     * never below the 1x size. Used when all scale factors are
     * deactivated (the lit factor was re-clicked); a scale button
     * click re-pins it.
     */
    void set_pinned_size(const QSize &s);
    void set_free_size(const QSize &s);

    /*
     * The frame's current layout size (set_pinned_size()/
     * set_free_size()): the display window reads it to restore the
     * frame's previous policy across a two-commit scale transition
     * (see QtDisplayWindow::apply_scale()).
     */
    QSize layout_size() const { return size_hint; }

    /*
     * Letterboxed image rectangle for a @img_size image in a window of
     * @win_size (single definition, shared with the input mapping).
     */
    static QRect image_rect(const QSize &win_size, const QSize &img_size);

    /*
     * Diagnostic (QEMU_QT_SELFTEST): tap the center of the image
     * through the real input bridge, to exercise the Qt -> QEMU
     * pointer path end to end.
     */
    void selftest_tap();

protected:
    /* The frame's layout size (set_pinned_size()/set_free_size()). */
    QSize sizeHint() const override;

    void paintEvent(QPaintEvent *ev) override;
    void keyPressEvent(QKeyEvent *ev) override;
    void keyReleaseEvent(QKeyEvent *ev) override;
    void mousePressEvent(QMouseEvent *ev) override;
    void mouseReleaseEvent(QMouseEvent *ev) override;
    void mouseMoveEvent(QMouseEvent *ev) override;
    void wheelEvent(QWheelEvent *ev) override;

private:
    /*
     * Widget coordinates -> guest coordinates. Returns false outside
     * the (letterboxed) image.
     */
    bool to_guest_point(const QPoint &p, int *gx, int *gy) const;

    int idx;
    QPoint last_pos;
    /* The frame's sizeHint (set_pinned_size()/set_free_size()). */
    QSize size_hint;
};

#endif /* QEMU_QT_GUEST_FRAME_H */
