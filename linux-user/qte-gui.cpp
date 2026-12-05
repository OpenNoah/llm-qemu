/* Host-side Qt GUI for the emulated Qt/Embedded framebuffer.
 *
 * The guest application draws into the framebuffer backing file the
 * dummy server maintains (see qte-dummy.c).  This GUI shows that file
 * in a window and forwards mouse and keyboard input back to the guest
 * over the QWS connection, so the emulated screen is interactive.
 *
 * It runs in its own thread with its own QApplication event loop: the
 * emulator's main thread runs the guest cpu_loop() and must not be
 * interrupted to pump Qt events.  Input is handed to the QWS serving
 * thread through qte_input_key()/qte_input_mouse() (qte-dummy.c),
 * which owns every write to the client socket.
 *
 * Wire/semantic knowledge comes from the Qt/Embedded 2.3.10 sources:
 *
 *   src/kernel/qwsevent_qws.h       QWSKeyEvent/QWSMouseEvent simpleData
 *   src/kernel/qnamespace.h         Qt2 Key values, ButtonState bits
 *   src/kernel/qapplication_qws.cpp client-side event dispatch:
 *                                   mouse events resolve the window via
 *                                   QWidget::find(event->window()) and
 *                                   require the point inside the
 *                                   window's allocated region; keys go
 *                                   to the keyboard grabber or focus
 *                                   widget; QKeyEvent state is a ushort
 *                                   carrying ButtonState bits.
 *
 * Key codes: Qt2's ASCII-range Key values are identical to Qt6's;
 * Qt2's 0x1000-range special keys (Escape 0x1000 ... F35 0x1052) map
 * to Qt6's 0x01000000-range ones with the same low byte.  Modifiers
 * are re-expressed as Qt2 ButtonState bits (ShiftButton 0x0008,
 * ControlButton 0x0010, AltButton 0x0020, Keypad 0x4000).
 *
 * Enable with QEMU_QTE_GUI=1 (the window only appears for runs that
 * actually stand up the dummy QWS server).  QEMU_QTE_GUI_SCALE
 * selects the pixel scale factor (default 2).
 */

#include <QApplication>
#include <QImage>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QRect>
#include <QTimer>
#include <string>
#include <QWidget>

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <fcntl.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>

extern "C" {
#include "qte-dummy.h"
}

/* Qt2 ButtonState / modifier bits (qnamespace.h ButtonState). */
#define QTE2_LEFT_BUTTON    0x0001
#define QTE2_RIGHT_BUTTON   0x0002
#define QTE2_MID_BUTTON     0x0004
#define QTE2_SHIFT_BUTTON   0x0008
#define QTE2_CONTROL_BUTTON 0x0010
#define QTE2_ALT_BUTTON     0x0020
#define QTE2_KEYPAD         0x4000

/* Arguments handed to the GUI thread (freed by it). */
struct qte_gui_args {
    const char *path;
    int w, h;
};

static std::atomic<bool> qte_gui_stop_flag;
static std::atomic<bool> qte_gui_started;

static int qte_env_int(const char *name, int dflt)
{
    const char *s = getenv(name);
    int v;

    if (!s || !s[0] || sscanf(s, "%d", &v) != 1 || v < 1) {
        return dflt;
    }
    return v;
}

static int qte_now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int)(ts.tv_sec % 100000) * 1000 + ts.tv_nsec / 1000000;
}

/* Qt6 key -> Qt2 Key value; -1 when Qt2 has no equivalent. */
static int qte2_keycode(int qt6_key)
{
    if (qt6_key >= 0x20 && qt6_key <= 0x7e) {
        return qt6_key;
    }
    if ((qt6_key & 0xff000000) == 0x01000000) {
        return 0x1000 + (qt6_key & 0xff);
    }
    return -1;
}

static uint16_t qte2_mods(Qt::KeyboardModifiers m)
{
    uint16_t s = 0;

    if (m & Qt::ShiftModifier) {
        s |= QTE2_SHIFT_BUTTON;
    }
    if (m & Qt::ControlModifier) {
        s |= QTE2_CONTROL_BUTTON;
    }
    if (m & Qt::AltModifier) {
        s |= QTE2_ALT_BUTTON;
    }
    if (m & Qt::KeypadModifier) {
        s |= QTE2_KEYPAD;
    }
    return s;
}

static uint16_t qte2_buttons(Qt::MouseButtons b)
{
    uint16_t s = 0;

    if (b & Qt::LeftButton) {
        s |= QTE2_LEFT_BUTTON;
    }
    if (b & Qt::RightButton) {
        s |= QTE2_RIGHT_BUTTON;
    }
    if (b & Qt::MiddleButton) {
        s |= QTE2_MID_BUTTON;
    }
    return s;
}

/* The framebuffer display: paints the backing file, forwards input. */
class FbView : public QWidget
{
public:
    FbView(const char *fb_path, int w, int h, int scale);
    bool refresh();

protected:
    void paintEvent(QPaintEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;
    void keyReleaseEvent(QKeyEvent *event) override;

private:
    void sync_geometry();
    void send_key(QKeyEvent *event, bool press);
    void send_mouse(QPoint pos, uint16_t state);
    int fb_x(int px) const;
    int fb_y(int py) const;

    int fd;
    int scale;
    int w, h;
    QByteArray fb;
    QImage img;
};

FbView::FbView(const char *fb_path, int width, int height, int scale_)
    : fd(-1), scale(scale_), w(width), h(height),
      fb(width * height * 4, '\0'), img(width, height, QImage::Format_ARGB32)
{
    fd = open(fb_path, O_RDONLY | O_CLOEXEC);
    /* Resizable on purpose: dragging the window resizes the emulated
     * framebuffer (resizeEvent() -> qte_dummy_fb_resize()).  The guest
     * app was not designed for a changing screen, so expect glitches. */
    setMinimumSize(80 * scale_, 60 * scale_);
    resize(width * scale_, height * scale_);
    setFocusPolicy(Qt::StrongFocus);
    sync_geometry();
    /* Opaque until the first refresh: alpha=1 everywhere, so a paint
     * before the first poll cannot show transparent holes. */
    for (int i = 3; i < fb.size(); i += 4) {
        fb[i] = 0xff;
    }
    img = QImage(reinterpret_cast<const uchar *>(fb.constData()), w, h,
                 QImage::Format_ARGB32);
}

/* Adopt the current emulated geometry (the dummy server owns it). */
void FbView::sync_geometry()
{
    int gw, gh, gl;

    if (!qte_dummy_fb_geometry(&gw, &gh, &gl)) {
        return;
    }
    w = gw;
    h = gh;
    fb.resize(gl * h);
    setWindowTitle(QStringLiteral("qemu-mipsel Qt/Embedded framebuffer "
                                  "(%1x%2)").arg(w).arg(h));
}

/* Window resized: tell the emulated display, then repaint.  The
 * logical size maps 1:1 to framebuffer pixels at the GUI scale. */
void FbView::resizeEvent(QResizeEvent *event)
{
    QWidget::resizeEvent(event);
    qte_dummy_fb_resize(qMax(64, event->size().width() / scale),
                        qMax(48, event->size().height() / scale));
    sync_geometry();
    update();
}

/* Pull the current backing file into img; false once it is gone. */
bool FbView::refresh()
{
    ssize_t off = 0;

    sync_geometry();
    if (fd < 0) {
        return false;
    }
    while (off < fb.size()) {
        ssize_t n = pread(fd, fb.data() + off, fb.size() - off, off);

        if (n <= 0) {
            if (n < 0 && errno == EINTR) {
                continue;
            }
            return false;
        }
        off += n;
    }
    /* The LCD surface is opaque: regions the guest never painted are
     * transparent black in the file and would composite as holes. */
    for (int i = 3; i < fb.size(); i += 4) {
        fb[i] = 0xff;
    }
    img = QImage(reinterpret_cast<const uchar *>(fb.constData()), w, h,
                 QImage::Format_ARGB32).copy();
    update();
    return true;
}

void FbView::paintEvent(QPaintEvent *event)
{
    QPainter p(this);

    Q_UNUSED(event);
    p.setRenderHint(QPainter::SmoothPixmapTransform, false);
    p.drawImage(QRect(0, 0, width(), height()), img);
}

int FbView::fb_x(int px) const
{
    int x = px * w / width();

    return x < 0 ? 0 : (x >= w ? w - 1 : x);
}

int FbView::fb_y(int py) const
{
    int y = py * h / height();

    return y < 0 ? 0 : (y >= h ? h - 1 : y);
}

void FbView::send_mouse(QPoint pos, uint16_t state)
{
    qte_input_mouse(fb_x(pos.x()), fb_y(pos.y()), state, qte_now_ms());
}

void FbView::mousePressEvent(QMouseEvent *event)
{
    send_mouse(event->position().toPoint(), qte2_buttons(event->buttons()));
}

void FbView::mouseMoveEvent(QMouseEvent *event)
{
    send_mouse(event->position().toPoint(), qte2_buttons(event->buttons()));
}

void FbView::mouseReleaseEvent(QMouseEvent *event)
{
    send_mouse(event->position().toPoint(), 0);
}

void FbView::send_key(QKeyEvent *event, bool press)
{
    int kc = qte2_keycode(static_cast<int>(event->key()));

    if (kc < 0) {
        return; /* no Qt2 equivalent: drop it */
    }
    uint16_t uni = 0;
    QString t = event->text();

    if (!t.isEmpty()) {
        ushort u = t.at(0).unicode();

        if (u >= 0x20 && u < 0x7f) {
            uni = u;
        }
    }
    qte_input_key(uni, static_cast<uint16_t>(kc),
                  qte2_mods(event->modifiers()), press,
                  event->isAutoRepeat());
}

void FbView::keyPressEvent(QKeyEvent *event)
{
    send_key(event, true);
}

void FbView::keyReleaseEvent(QKeyEvent *event)
{
    send_key(event, false);
}

/* QEMU_QTE_CLICK="x,y@ms;x,y@ms;..." injects synthetic clicks at
 * framebuffer coordinates into the same input queue the real window
 * events use (ms = delay from startup, default 0; the release follows
 * 120 ms after the press).  For environments where XTEST button
 * events are swallowed (only keys/motion get through), so scripted
 * interaction stays possible: the clicks never leave the process. */
static void qte_schedule_internal_clicks()
{
    const char *seq = getenv("QEMU_QTE_CLICK");

    if (!seq || !seq[0]) {
        return;
    }
    const char *p = seq;

    for (;;) {
        while (*p == ';' || *p == ' ') {
            p++;
        }
        if (!*p) {
            break;
        }
        const char *semi = strchr(p, ';');
        size_t len = semi ? (size_t)(semi - p) : strlen(p);
        std::string tok(p, len);
        int x = 0, y = 0, ms = 0;

        if (sscanf(tok.c_str(), "%d,%d@%d", &x, &y, &ms) == 2 ||
            sscanf(tok.c_str(), "%d,%d", &x, &y) == 2) {
            if (sscanf(tok.c_str(), "%d,%d@%d", &x, &y, &ms) != 3) {
                ms = 0;
            }
            QTimer::singleShot(ms, [x, y]() {
                qte_input_mouse(x, y, QTE2_LEFT_BUTTON, qte_now_ms());
                QTimer::singleShot(120, [x, y]() {
                    qte_input_mouse(x, y, 0, qte_now_ms());
                });
            });
        } else {
            fprintf(stderr, "qemu: QTE GUI: bad QEMU_QTE_CLICK token '%s'\n",
                    tok.c_str());
        }
        p = semi ? semi + 1 : p + len;
    }
}

static void *qte_gui_thread(void *opaque)
{
    struct qte_gui_args *args = static_cast<struct qte_gui_args *>(opaque);
    const int w = args->w, h = args->h;
    int argc = 1;
    char prog[] = "qemu-qte-gui";
    char *argv[] = { prog, nullptr };

    QApplication app(argc, argv);
    int scale = qte_env_int("QEMU_QTE_GUI_SCALE", 2);
    FbView view(args->path, w, h, scale);

    free(args);
    fprintf(stderr, "qemu: QTE GUI: framebuffer window up (%dx%d, scale %d)\n",
            w, h, scale);
    qte_schedule_internal_clicks();

    view.show();
    view.raise();
    view.activateWindow();

    QTimer timer;
    QObject::connect(&timer, &QTimer::timeout, [&app, &view]() {
        if (qte_gui_stop_flag.load() || !view.refresh()) {
            app.quit();
        }
    });
    timer.start(60);

    app.exec();
    return nullptr;
}

extern "C" void qte_gui_start(const char *fb_path, int width, int height)
{
    bool expected = false;

    if (!qte_gui_started.compare_exchange_strong(expected, true)) {
        return; /* already running */
    }
    if (!getenv("DISPLAY") && !getenv("WAYLAND_DISPLAY")) {
        fprintf(stderr, "qemu: QTE GUI: no DISPLAY/WAYLAND_DISPLAY, "
                        "window not started\n");
        return;
    }
    qte_gui_stop_flag = false;

    struct qte_gui_args *a =
        static_cast<struct qte_gui_args *>(malloc(sizeof(*a)));

    if (!a) {
        return;
    }
    a->path = fb_path;
    a->w = width;
    a->h = height;

    pthread_t th;
    pthread_attr_t attr;

    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&th, &attr, qte_gui_thread, a) != 0) {
        pthread_attr_destroy(&attr);
        free(a);
        fprintf(stderr, "qemu: QTE GUI: thread creation failed\n");
        return;
    }
    pthread_attr_destroy(&attr);
}

extern "C" void qte_gui_stop(void)
{
    qte_gui_stop_flag = true;
}