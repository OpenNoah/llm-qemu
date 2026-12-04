/*
 * QEMU Qt display driver (Qt side)
 *
 * See qt-bridge.h for the C/C++ split. This file implements:
 *  - the GUI app: a QApplication created on the QEMU main thread and
 *    pumped from the main loop (doc/qt-display.md, "Design"), so the
 *    window and its input run alongside the guest;
 *  - one window per guest display head (QtDisplayWindow): window
 *    lifecycle, exit button and event routing. The (lock-protected)
 *    guest framebuffer is drawn by a dedicated child widget,
 *    QtGuestFrame (qt-guest-frame.{h,cpp}), letterboxed and scaled by
 *    QEMU_QT_SCALE (default 2), capped to the screen height on first
 *    show; the window is user-resizable, the image stays letterboxed
 *    and mouse coordinates are mapped through the letterbox.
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

#include <glib.h>

#include "qt-bridge.h"

#include "qt-guest-frame.h"

#include <QApplication>
#include <QByteArray>
#include <QCloseEvent>
#include <QColor>
#include <QEvent>
#include <QGuiApplication>
#include <QImage>
#include <QMap>
#include <QObject>
#include <QPainter>
#include <QPixmap>
#include <QScreen>
#include <QPushButton>
#include <QResizeEvent>
#include <QSurfaceFormat>
#include <QTimer>
#include <QWidget>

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

class QtDisplayWindow;

class QtGuiController : public QObject
{
public:
    explicit QtGuiController(int scale)
        : scale(scale),
          selftest_taps(0)
    {
        selftest_timer.setInterval(15 * 1000);
        QObject::connect(&selftest_timer, &QTimer::timeout,
                         this, &QtGuiController::selftest_timeout);
    }

protected:
    bool event(QEvent *e) override;

private:
    QtDisplayWindow *window_for(int idx, int w, int h);
    void selftest_timeout();

    QMap<int, QtDisplayWindow *> windows;
    int scale;
    QTimer selftest_timer;
    int selftest_taps;
};

class QtDisplayWindow : public QWidget
{
public:
    QtDisplayWindow(int idx, int scale, int w, int h);

    /*
     * Guest framebuffer region changed (guest coordinates). Schedules
     * a full repaint of the window — see updateRegion() for why the
     * update is not per-row partial.
     */
    void updateRegion(int gw, int gh, int x, int y);

    /*
     * Diagnostic (QEMU_QT_EXIT_TEST): programmatically click the
     * Exit QEMU button — same signal path as a real mouse click.
     */
    void exit_test_click();

    /*
     * The guest-frame child widget (painting and all guest input live
     * there); the controller's selftest reaches it through this.
     */
    QtGuestFrame *guest_frame() const { return guest; }

protected:
    void paintEvent(QPaintEvent *ev) override;
    void closeEvent(QCloseEvent *) override;
    void resizeEvent(QResizeEvent *) override;

private:
    /* Reposition the exit button (bottom-right corner). */
    void layout_exit_btn();

    int idx;
    QtGuestFrame *guest;
    QPushButton *exit_btn;
};

/* ------------------------------------------------------------------ */
/* Window implementation                                               */

QtDisplayWindow::QtDisplayWindow(int idx, int scale, int w, int h)
    : idx(idx)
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
    resize(w * scale, h * scale);

    /*
     * Child that draws the guest's framebuffer and receives all guest
     * input (see qt-guest-frame.h). Created before exit_btn so the
     * button stays on top of it.
     */
    guest = new QtGuestFrame(idx, this);
    guest->setGeometry(0, 0, width(), height());

    /*
     * Small overlay button (bottom-right corner) that requests a
     * guest poweroff — same path as closing the window
     * (qt_bridge_shutdown -> SHUTDOWN_CAUSE_HOST_UI). NoFocus keeps
     * the keyboard going to the guest; as a child widget it also
     * naturally swallows its own mouse events (no guest input while
     * over the button).
     */
    exit_btn = new QPushButton("Exit QEMU", this);
    exit_btn->setFocusPolicy(Qt::NoFocus);
    exit_btn->setFixedSize(76, 22);
    layout_exit_btn();
    QObject::connect(exit_btn, &QPushButton::clicked, this,
                     []() { qt_bridge_shutdown(); });
}

void QtDisplayWindow::layout_exit_btn()
{
    int inset = QtGuestFrame::kImageBorder + 4;
    exit_btn->move(width() - exit_btn->width() - inset,
                   height() - exit_btn->height() - inset);
}

void QtDisplayWindow::resizeEvent(QResizeEvent *e)
{
    QWidget::resizeEvent(e);
    guest->setGeometry(0, 0, width(), height());
    layout_exit_btn();
}

void QtDisplayWindow::exit_test_click()
{
    /*
     * click() emits clicked() exactly as a real mouse press/release
     * would, so this exercises the whole chain: button ->
     * qt_bridge_shutdown() -> SHUTDOWN_CAUSE_HOST_UI.
     */
    fprintf(stderr, "QEMU_QT: exit-test: clicking Exit QEMU button\n");
    exit_btn->click();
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
     * window is being dragged or resized). The guest framebuffer is
     * only 320x240, so a full repaint is cheap.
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
    int eff = scale;
    /* do not start with a window taller than the screen */
    if (QScreen *scr = QGuiApplication::primaryScreen()) {
        int fit = h > 0 ? scr->availableGeometry().height() / h : 0;
        if (fit > 0 && fit < eff) {
            eff = fit;
        }
    }
    if (!win) {
        win = new QtDisplayWindow(idx, eff, w, h);
        windows.insert(idx, win);
        win->show();
    } else {
        win->resize(w * eff, h * eff);
    }
    if (idx == 0 && getenv("QEMU_QT_SELFTEST") &&
        !selftest_timer.isActive()) {
        selftest_timer.start();
    }
    if (idx == 0 && getenv("QEMU_QT_EXIT_TEST")) {
        /*
         * Diagnostic: verify the Exit QEMU button end to end without
         * a host pointer — click it 10 s after the window is shown
         * (the desktop must be up first for the exit to be visible).
         */
        QTimer::singleShot(10000, win, [win]() {
            win->exit_test_click();
        });
    }
    if (getenv("QEMU_QT_DEBUG")) {
        fprintf(stderr, "QEMU_QT: window %d %dx%d (eff scale %d)\n",
                idx, win->width(), win->height(), eff);
    }
    return win;
}

void QtGuiController::selftest_timeout()
{
    if (++selftest_taps > 12) {
        selftest_timer.stop();
        return;
    }
    if (QtDisplayWindow *win = windows.value(0)) {
        win->guest_frame()->selftest_tap();
    }
}

/* ------------------------------------------------------------------ */
/* GUI thread                                                          */

static QApplication *qt_app = nullptr;
static QtGuiController *qt_controller = nullptr;

/*
 * The QApplication is created on the QEMU main-loop thread and its events
 * are pumped from the main loop (see qt_bridge_pump()), instead of running
 * a blocking exec() on a second thread.
 *
 * This Qt build dispatches events through GLib (QPAEventDispatcherGlib),
 * and in this environment every thread sees the same default GMainContext
 * (g_main_context_default() is not per-thread here). Running Qt's event
 * loop on a second thread would therefore drive that context concurrently
 * with QEMU's own main-loop GLib dispatch, corrupting the shared source
 * list. Keeping Qt on the main thread makes all GLib access single-threaded
 * (the same arrangement as QEMU's GTK backend).
 */
void qt_bridge_gui_start(void)
{
    int scale = 2;
    const char *env = getenv("QEMU_QT_SCALE");

    if (env) {
        scale = atoi(env);
    }
    if (scale < 1) {
        scale = 1;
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
    qt_app = new QApplication(argc, argv);
    qt_controller = new QtGuiController(scale);

    if (getenv("QEMU_QT_DEBUG")) {
        if (QScreen *scr = QGuiApplication::primaryScreen()) {
            fprintf(stderr,
                "QEMU_QT: screen %dx%d dpr=%.2f available %dx%d\n",
                scr->geometry().width(), scr->geometry().height(),
                scr->devicePixelRatio(),
                scr->availableGeometry().width(),
                scr->availableGeometry().height());
        }
    }
}

/*
 * Pump pending Qt events. Called from the QEMU main loop (with the BQL
 * held) after each poll, so the display repaints and input handlers run
 * on the main thread.
 */
void qt_bridge_pump(void)
{
    if (qt_app) {
        qt_app->processEvents();
    }
}

void qt_bridge_gui_stop(void)
{
    delete qt_controller;
    qt_controller = nullptr;
    delete qt_app;
    qt_app = nullptr;
}

void qt_bridge_post_event(void *ev)
{
    QEvent *qev = static_cast<QEvent *>(ev);

    /*
     * Ownership of the event passes to Qt's event dispatcher (Qt
     * deletes it after the receiver's QObject::event() has run).
     * Everything runs on the main thread, so a plain pointer check is
     * enough; the event is picked up by the next qt_bridge_pump().
     */
    if (qt_controller) {
        QCoreApplication::postEvent(qt_controller, qev);
        return;
    }
    delete qev;
}
