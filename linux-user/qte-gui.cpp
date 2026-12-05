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
 * selects the pixel scale factor (default 2).  The same process also
 * hosts the jz_ts FIFO feed daemon (see below), which replaces the
 * former standalone ts-feed.py.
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
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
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

/* Signals on threads that are not vCPU threads: host_signal_handler()
 * dereferences the thread_cpu/task-state thread locals, which are
 * NULL here, so any guest-delivered host signal (e.g. SIGCHLD when a
 * forked helper script exits) crashes the process.  Follow the qemu
 * convention (util/qemu-thread-posix.c): block everything except the
 * synchronous traps, in the creating thread around pthread_create so
 * the new thread inherits the mask. */
static void qte_thread_sigmask_begin(sigset_t *oldset)
{
    sigset_t set;

    sigfillset(&set);
    sigdelset(&set, SIGSEGV);
    sigdelset(&set, SIGFPE);
    sigdelset(&set, SIGILL);
    pthread_sigmask(SIG_SETMASK, &set, oldset);
}

static void qte_thread_sigmask_end(const sigset_t *oldset)
{
    pthread_sigmask(SIG_SETMASK, oldset, NULL);
}

/* ------------------------------------------------------------------ */
/* Built-in jz_ts FIFO feed daemon                                      */
/* ------------------------------------------------------------------ */

/* Replaces the former standalone ts-feed.py daemon.  This thread holds
 * the emulated /dev/jz_ts FIFO open from both ends (so the guest
 * TPanel's blocking reader-open never stalls and our writes never see
 * ENXPIPE) and injects TS_EVENT samples on commands from a unix
 * socket.  Commands (one line each):
 *
 *   P <x> <y> <fmt> [n]   press: write n samples at (x, y) (default 8)
 *   R [fmt]               release: one sub-threshold sample
 *   M <x> <y> [n] [fmt]   move while pressed: n samples (default 4)
 *   quit                  shut the daemon down
 *
 * Formats:
 *   A  8 bytes:  u16 pressure, u16 x, u16 y, u16 pad   (IPAQ/K2 TS_EVENT)
 *   B  24 bytes: i32 y, i32 x, i32 pressure, i64 ms    (SL5XXX TS_EVENT)
 *   J  10 bytes: u16 status, u16 x, u16 y, u16 pressure, u16 pad
 *               (jz_ts.h struct ts_event; status 1=PENDOWN 0=PENUP;
 *               the np1380 device format)
 *
 * Socket path: QEMU_QTE_TS_SOCK (default /tmp/qemu-qte-tsfeed.sock).
 * FIFO path:   QEMU_QTE_TS_FIFO, else the guest's /dev/jz_ts resolved
 * through the -L rootfs.  Started by qte_gui_start(); runs with or
 * without a display so scripted taps work headless too. */

static std::atomic<bool> qte_tsfeed_started;
static std::atomic<bool> qte_tsfeed_stop;
static int qte_tsfeed_fd = -1;

static void qte_tsfeed_log(const char *fmt, ...)
{
    char buf[512];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    fprintf(stderr, "qemu: QTE ts-feed: %s\n", buf);
}

/* (Re)open the FIFO write end, retrying while it is not there yet. */
static bool qte_tsfeed_writer(const char *fifo)
{
    while (qte_tsfeed_fd < 0) {
        qte_tsfeed_fd = open(fifo, O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (qte_tsfeed_fd >= 0) {
            break;
        }
        if (errno != ENOENT) {
            qte_tsfeed_log("open %s: %s (retry)\n", fifo, strerror(errno));
        }
        usleep(300 * 1000);
    }
    return qte_tsfeed_fd >= 0;
}

/* Pack and write one sample; false on a write error (the caller then
 * reopens the FIFO, like the old daemon did). */
static bool qte_tsfeed_sample(int fd, char fmt, int x, int y, int pressure)
{
    unsigned char b[32];
    size_t n;

    if (fmt == 'A') {
        uint16_t f[4] = { (uint16_t)pressure, (uint16_t)x,
                          (uint16_t)y, 0 };

        memcpy(b, f, sizeof(f));
        n = sizeof(f);
    } else if (fmt == 'J') {
        uint16_t f[5] = { (uint16_t)(pressure ? 1 : 0), (uint16_t)x,
                          (uint16_t)y, (uint16_t)pressure, 0 };

        memcpy(b, f, sizeof(f));
        n = sizeof(f);
    } else { /* B: i32 y, i32 x, i32 pressure, i64 ms */
        int32_t i[3] = { y, x, pressure };
        int64_t ms = 0;

        memcpy(b, i, sizeof(i));
        memcpy(b + sizeof(i), &ms, sizeof(ms));
        n = sizeof(i) + sizeof(ms);
    }
    return write(fd, b, n) == (ssize_t)n;
}

/* Write a paced burst of `n` samples; returns false when the FIFO went
 * away for good. */
static bool qte_tsfeed_burst(const char *fifo, char fmt,
                             int x, int y, int pressure, int n)
{
    for (int i = 0; i < n; i++) {
        if (!qte_tsfeed_writer(fifo) ||
            !qte_tsfeed_sample(qte_tsfeed_fd, fmt, x, y, pressure)) {
            if (qte_tsfeed_fd >= 0) {
                close(qte_tsfeed_fd);
                qte_tsfeed_fd = -1;
            }
            return false;
        }
        usleep(10 * 1000); /* the real driver's sampling cadence */
    }
    /* The guest handler consumes exactly 10-byte records (jz_ts.h
     * struct ts_event); an A (8-byte) or B (24-byte) record would
     * shift its parse alignment and desynchronize it for the rest of
     * the process's life (the surplus bytes are kept in its internal
     * buffer and every later record then parses misaligned).  Pad
     * non-J bursts with zero bytes up to a 10-byte boundary so the
     * alignment always recovers. */
    if (fmt != 'J' && n > 0) {
        size_t total = (size_t)n * (fmt == 'A' ? 8 : 24);
        unsigned char zeros[10];

        memset(zeros, 0, sizeof(zeros));
        size_t pad = (10 - total % 10) % 10;

        if (pad > 0 && qte_tsfeed_writer(fifo)) {
            if (write(qte_tsfeed_fd, zeros, pad) != (ssize_t)pad) {
                close(qte_tsfeed_fd);
                qte_tsfeed_fd = -1;
                return false;
            }
        }
    }
    return true;
}

/* One command line; returns false when the daemon should stop. */
static bool qte_tsfeed_cmd(char *line, const char *fifo, int cfd)
{
    char *p = line;
    int x = 0, y = 0, n = 0;
    char fmt = 'A';

    while (*p == ' ' || *p == '\t') {
        p++;
    }
    size_t l = strlen(p);
    while (l > 0 && (p[l - 1] == '\n' || p[l - 1] == '\r' ||
                     p[l - 1] == ' ' || p[l - 1] == '\t')) {
        p[--l] = '\0';
    }
    if (!*p) {
        return true;
    }
    if (!strcmp(p, "quit")) {
        qte_tsfeed_log("bye\n");
        return false;
    }

    char cmd = p[0];
    char *rest = p + 1;

    switch (cmd) {
    case 'P':
        if (sscanf(rest, " %d %d %c", &x, &y, &fmt) < 3) {
            break;
        }
        n = (sscanf(rest, " %d %d %c %d", &x, &y, &fmt, &n) == 4) ? n : 8;
        if (qte_tsfeed_burst(fifo, fmt, x, y, 1000, n)) {
            qte_tsfeed_log("press %c (%d,%d) x%d\n", fmt, x, y, n);
        } else {
            send(cfd, "!\n", 2, MSG_DONTWAIT);
        }
        break;
    case 'M':
        if (sscanf(rest, " %d %d", &x, &y) < 2) {
            break;
        }
        n = 4;
        {
            char f;

            if (sscanf(rest, " %d %d %d %c", &x, &y, &n, &f) == 4) {
                fmt = f;
            }
        }
        if (qte_tsfeed_burst(fifo, fmt, x, y, 1000, n)) {
            qte_tsfeed_log("move (%d,%d) x%d\n", x, y, n);
        } else {
            send(cfd, "!\n", 2, MSG_DONTWAIT);
        }
        break;
    case 'R':
        if (sscanf(rest, " %c", &fmt) != 1) {
            fmt = 'A';
        }
        if (qte_tsfeed_burst(fifo, fmt, 0, 0, 0, 1)) {
            qte_tsfeed_log("release (%c)\n", fmt);
        } else {
            send(cfd, "!\n", 2, MSG_DONTWAIT);
        }
        break;
    default:
        send(cfd, "?\n", 2, MSG_DONTWAIT);
        break;
    }
    return true;
}

static void *qte_tsfeed_thread(void *opaque)
{
    const char *fifo = static_cast<char *>(opaque);
    const char *sock = getenv("QEMU_QTE_TS_SOCK");

    if (!sock || !sock[0]) {
        sock = "/tmp/qemu-qte-tsfeed.sock";
    }
    unlink(sock);
    int sfd = socket(AF_UNIX, SOCK_STREAM, 0);

    if (sfd < 0) {
        qte_tsfeed_log("socket: %s\n", strerror(errno));
        free((void *)fifo);
        return nullptr;
    }
    struct sockaddr_un addr;

    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(sock) >= sizeof(addr.sun_path)) {
        qte_tsfeed_log("socket path too long: %s\n", sock);
        close(sfd);
        free((void *)fifo);
        return nullptr;
    }
    strncpy(addr.sun_path, sock, sizeof(addr.sun_path) - 1);
    if (bind(sfd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        qte_tsfeed_log("bind %s: %s\n", sock, strerror(errno));
        close(sfd);
        free((void *)fifo);
        return nullptr;
    }
    listen(sfd, 4);
    qte_tsfeed_log("listening on %s, fifo %s\n", sock, fifo);

    while (!qte_tsfeed_stop.load()) {
        int cfd = accept(sfd, nullptr, nullptr);

        if (cfd < 0) {
            if (errno == EINTR && !qte_tsfeed_stop.load()) {
                continue;
            }
            break;
        }
        FILE *cf = fdopen(cfd, "r");

        if (!cf) {
            close(cfd);
            continue;
        }
        char ln[256];

        while (fgets(ln, sizeof(ln), cf)) {
            if (!qte_tsfeed_cmd(ln, fifo, cfd)) {
                goto done;
            }
        }
        fclose(cf);
    }
done:
    close(sfd);
    if (qte_tsfeed_fd >= 0) {
        close(qte_tsfeed_fd);
        qte_tsfeed_fd = -1;
    }
    free((void *)fifo);
    return nullptr;
}

static void qte_tsfeed_start(void)
{
    bool expected = false;

    if (!qte_tsfeed_started.compare_exchange_strong(expected, true)) {
        return; /* already running */
    }
    const char *fifo = getenv("QEMU_QTE_TS_FIFO");

    if (!fifo || !fifo[0]) {
        fifo = qte_jz_ts_path();
    }
    char *copy = fifo ? strdup(fifo) : strdup("/dev/jz_ts");

    if (!copy) {
        return;
    }
    qte_tsfeed_stop = false;
    pthread_t th;
    pthread_attr_t attr;

    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    sigset_t sigold;

    qte_thread_sigmask_begin(&sigold);
    int rc = pthread_create(&th, &attr, qte_tsfeed_thread, copy);

    qte_thread_sigmask_end(&sigold);
    if (rc != 0) {
        pthread_attr_destroy(&attr);
        free(copy);
        qte_tsfeed_log("thread creation failed\n");
        return;
    }
    pthread_attr_destroy(&attr);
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
    /* The jz_ts feed daemon does not need the window: start it first
     * so scripted input works even without a display. */
    qte_tsfeed_start();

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
    sigset_t sigold;

    qte_thread_sigmask_begin(&sigold);
    int rc = pthread_create(&th, &attr, qte_gui_thread, a);

    qte_thread_sigmask_end(&sigold);
    if (rc != 0) {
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