/* Qt/Embedded (Qt2) QWS server and framebuffer emulation.
 *
 * See qte-server.h for the overview.  The protocol knowledge encoded
 * here comes from the Qt/Embedded 2.3.10 sources:
 *
 *   src/kernel/qwssocket_qws.cpp    QWSSocket/QWSServerSocket
 *   src/kernel/qwscommand_qws.h     command wire format, command types
 *   src/kernel/qwsevent_qws.h       event types and simpleData layouts
 *   src/kernel/qapplication_qws.cpp QWSDisplayData client handshake
 *                                   (ftok -> connect -> identify ->
 *                                    waitForConnection -> QLock ->
 *                                    shmget/shmat -> qt_get_screen)
 *   src/kernel/qwindowsystem_qws.cpp QWSServer::newConnection()
 *                                   (connected event, max-window-rect
 *                                    event, 20 pre-provisioned object
 *                                    ids), invoke* command handlers
 *   src/kernel/qlock_qws.cpp        QLock: semget + SETVAL(200)
 *   src/kernel/qgfxlinuxfb_qws.cpp  client-side /dev/fb0 usage
 *
 * Wire format of both commands and events (qws_write_command()):
 *
 *   [type:int32][rawLen:int32][simpleData][rawData:rawLen]
 *
 * with native-endian 32-bit integers (little-endian for mipsel).  The
 * simpleData length is not on the wire; it is implied by the type, so
 * a table (qte_cmd_simple_len[]) keeps the stream in sync.
 */

#include "qemu/osdep.h"
#include "qemu/path.h"
#include "qemu/thread.h"
#include "qemu/error-report.h"
#include "qte-server.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <sys/socket.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

/* Forward declaration: the command handler taps the probe socket
 * (defined below, next to the input probe/inject socket code). */
static void qte_sock_broadcast(const char *fmt, ...)
    __attribute__((format(printf, 1, 2)));

/* ------------------------------------------------------------------ */
/* Constants                                                           */
/* ------------------------------------------------------------------ */

/* The server display: 320x240 at 32 bpp ARGB (0xAARRGGBB), matching
 * the real device's framebuffer format.  Qt2's 16 bpp drawing paths
 * are unusable: usePen()/useBrush() store the raw QRgb and the depth-16
 * writers truncate it ((ushort*)l)[x] = pixel & 0xffff, i.e. (G<<8)|B
 * instead of rgb565 — only pixmap blits (clut path) convert properly.
 * At 32 bpp the writers store the QRgb directly: ((QRgb*)l)[x] = pixel. */
#define QTE_FB_BPP        32
/* Default geometry.  The active geometry is mutable at run time: the
 * host Qt GUI window is resizable and reports new sizes through
 * qte_server_fb_resize().  The backing file only ever grows (the
 * guest's existing mmap of the older geometry must stay valid), while
 * the geometry, the ioctl answers and the MaxWindowRect notifications
 * follow the new size. */
#define QTE_FB_WIDTH_DEF  320
#define QTE_FB_HEIGHT_DEF 240
/* QTE_FB_W/QTE_FB_H override the default geometry: the real device is
 * portrait 240x320, and QtPalmtop windows (e.g. rmanager's, 265 px
 * tall) overflow a 240 px height and paint off the end of the
 * framebuffer (QGfxRaster drawLine out of the mapping -> SIGSEGV). */
static int qte_fb_env(const char *name, int dflt)
{
    const char *s = getenv(name);
    int v;

    if (!s || !s[0] || sscanf(s, "%d", &v) != 1 || v < 64 || v > 4096) {
        return dflt;
    }
    return v;
}
static int qte_fb_w    = QTE_FB_WIDTH_DEF;
static int qte_fb_h    = QTE_FB_HEIGHT_DEF;
static int qte_fb_line = QTE_FB_WIDTH_DEF * (QTE_FB_BPP / 8);
static int qte_fb_mem  = QTE_FB_WIDTH_DEF * (QTE_FB_BPP / 8) *
                         QTE_FB_HEIGHT_DEF;
static bool qte_fb_geo_init_done;

/* Compatibility modes, per launched app.  LIVE: the emulated fb
 * follows the window - real geometry at startup, resizes forwarded.
 * FREEZE: real geometry at startup but resizes are not forwarded, the
 * guest keeps its launch layout (embeddedkonsole, rmanager,
 * konqueror: launched at the wanted size, never resized
 * mid-session - rmanager's and konqueror's repaint at a resized
 * geometry garbles the same way: the whole UI repeated in strips
 * across the width, unpainted bottom band).  PIN: the fb is pinned
 * at the device geometry 320x240 whatever -W/-H say, for vendor code
 * that lays out for the device panel and paints islands elsewhere
 * (qpe, programSalon) or never grows past it at all (SciCal keeps a
 * fixed 319x265 device window - pin reproduces the on-device look,
 * its 25px overflow into the fb slack included).  In FREEZE/PIN the
 * host GUI stretches the fb image over
 * whatever window size it is dragged to and maps input through the fb
 * geometry.  The list lives in a file passed as -qte-compat-modes
 * FILE (editing it needs no recompile); the QTE_COMPAT_MODES env
 * overrides it per run; the built-in default is the last resort.
 * QTE_APP_NAME (set by qte-launch.sh) names the launched guest
 * binary; unknown apps are LIVE.  The decision is per instance:
 * every process of the run (server plus execve-trap children)
 * inherits the same argv and env, so they agree on one geometry. */
enum qte_compat_mode {
    QTE_COMPAT_LIVE = 0,
    QTE_COMPAT_FREEZE,
    QTE_COMPAT_PIN,
};

static int qte_compat_mode_cached = -1;

/* Path of the curated mode list, set by -qte-compat-modes FILE (the
 * launcher passes it; execve-trap children inherit it through
 * qemu_reexec_argv).  Precedence: the QTE_COMPAT_MODES env (per-run
 * override) > the file > the built-in default below. */
const char *qte_compat_modes_file;

/* Look @app up in a "app:mode" list separated by commas/whitespace,
 * '#' commenting to end of line; true when found. */
static bool qte_compat_lookup(const char *list, const char *app, int *mode)
{
    size_t alen = strlen(app);
    const char *p = list;

    while (*p) {
        const char *tok;
        const char *sep;
        const char *colon;
        const char *m;
        size_t len, mlen;

        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
            p++;
        }
        if (*p == '#') {
            while (*p && *p != '\n') {
                p++;
            }
            continue;
        }
        if (!*p) {
            break;
        }
        tok = p;
        sep = strpbrk(p, ", \t\r\n");
        len = sep ? (size_t)(sep - tok) : strlen(tok);
        colon = memchr(tok, ':', len);

        if (colon && (size_t)(colon - tok) == alen &&
            strncmp(tok, app, alen) == 0) {
            m = colon + 1;
            mlen = (size_t)((tok + len) - m);

            if (mlen == 3 && memcmp(m, "pin", 3) == 0) {
                *mode = QTE_COMPAT_PIN;
            } else if (mlen == 6 && memcmp(m, "freeze", 6) == 0) {
                *mode = QTE_COMPAT_FREEZE;
            } else if (mlen == 4 && memcmp(m, "live", 4) == 0) {
                *mode = QTE_COMPAT_LIVE;
            } else {
                fprintf(stderr, "qemu: QTE compat: unknown mode "
                        "%.*s for %s, using live\n",
                        (int)mlen, m, app);
                *mode = QTE_COMPAT_LIVE;
            }
            return true;
        }
        p = sep ? sep + 1 : tok + len;
    }
    return false;
}

static int qte_compat_mode(void)
{
    if (qte_compat_mode_cached < 0) {
        const char *list = getenv("QTE_COMPAT_MODES");
        const char *app = getenv("QTE_APP_NAME");
        char *file = NULL;
        int mode = QTE_COMPAT_LIVE;

        if ((!list || !list[0]) && qte_compat_modes_file) {
            if (g_file_get_contents(qte_compat_modes_file, &file, NULL,
                                    NULL)) {
                list = file;
            } else {
                fprintf(stderr, "qemu: QTE compat: cannot read mode file "
                        "'%s': %s\n", qte_compat_modes_file,
                        strerror(errno));
            }
        }
        if (!list || !list[0]) {
            list = "qpe:pin,embeddedkonsole:freeze,programSalon:pin,"
                   "rmanager:freeze,konqueror:freeze,SciCal:pin,VLE:pin,"
                   "dms:pin";
        }
        if (app && app[0]) {
            qte_compat_lookup(list, app, &mode);
        }
        g_free(file);
        qte_compat_mode_cached = mode;
    }
    return qte_compat_mode_cached;
}

/* Apply QTE_FB_W/QTE_FB_H once, before the geometry is used.
 * PIN-mode apps ignore both and stay at the device geometry. */
static void qte_fb_geo_init(void)
{
    if (qte_fb_geo_init_done) {
        return;
    }
    qte_fb_geo_init_done = true;
    if (qte_compat_mode() == QTE_COMPAT_PIN) {
        qte_fb_w = QTE_FB_WIDTH_DEF;
        qte_fb_h = QTE_FB_HEIGHT_DEF;
    } else {
        qte_fb_w = qte_fb_env("QTE_FB_W", QTE_FB_WIDTH_DEF);
        qte_fb_h = qte_fb_env("QTE_FB_H", QTE_FB_HEIGHT_DEF);
    }
    qte_fb_line = qte_fb_w * (QTE_FB_BPP / 8);
    qte_fb_mem = qte_fb_line * qte_fb_h;
}
/* Bumped on every resize; each QWS connection remembers the last
 * sequence it announced so the serving thread can push the new
 * MaxWindowRect to it. */
static unsigned qte_fb_resize_seq;

/* QWSDisplayData::init(): the client attaches to the server's shared
 * segment; the real server creates it with qwsSharedRamSize bytes. */
#define QTE_SHARED_RAM_SIZE (1024 * 1024)

/* QLock::MAX_LOCKS — the display-lock semaphore is initialized to
 * this value by the real server (semctl SETVAL). */
#define QTE_MAX_LOCKS 200

/* QWSRegionManager shared segment (qwsregionmanager_qws.cpp):
 *   | QWSRegionHeader {maxRegions, maxRects} |
 *   | QWSRegionIndex {id, revision, numRects, data} * QT_MAX_REGIONS |
 *   | QRect * maxRects |
 * The server registers windows here (rgnMan->add + commit); clients
 * attach read-only and enumerate via find().  Without registered
 * windows a client drops every expose event and never paints. */
#define QTE_MAX_REGIONS        600
#define QTE_RECTS_PER_REGION   6
#define QTE_REGION_HDR_SIZE    8
#define QTE_REGION_INDEX_SIZE  (QTE_MAX_REGIONS * 16)
#define QTE_REGION_RECTS_SIZE  (QTE_MAX_REGIONS * QTE_RECTS_PER_REGION * 16)
#define QTE_REGION_SIZE        (QTE_REGION_HDR_SIZE + QTE_REGION_INDEX_SIZE + \
                                QTE_REGION_RECTS_SIZE)

/* ftok() key derivation, glibc 2.3.6 mips (verified against the
 * disassembly of libc's ftok and the keys the guest requests):
 *   key = (st_ino & 0xffff) | ((st_dev & 0xff) << 16) | (proj << 24)
 * The three objects the absent server would have keyed off the socket
 * path: 'm' = QWSDisplayData shared ram, 'r' = region manager,
 * 'd' = QLock display semaphore. */
#define QTE_PROJ_SHM   'm'
#define QTE_PROJ_REGION 'r'
#define QTE_PROJ_SEM   'd'

static key_t qte_ftok_key(uint64_t ino, uint64_t dev, int proj)
{
    return (key_t)((ino & 0xffff) | ((dev & 0xff) << 16) |
                   ((uint32_t)(proj & 0xff) << 24));
}

/* QWSServer::newConnection() pre-provides 20 object ids per client
 * (invokeCreate() x 20) so clients can create windows without a
 * round trip; get_object_id() starts counting at 1000. */
#define QTE_PREPROVISION_OBJECTS 20
#define QTE_FIRST_OBJECT_ID      1000

/* Sanity cap for a single protocol frame's raw payload. */
#define QTE_MAX_FRAME_RAW (1024 * 1024)

/* Framebuffer ioctls (linux/fb.h). */
#define QTE_FBIOGET_VSCREENINFO 0x4600
#define QTE_FBIOGET_FSCREENINFO 0x4602

/* QWSEvent types (qwsevent_qws.h). */
#define QTE_EV_CONNECTED      1
#define QTE_EV_MOUSE          2
#define QTE_EV_FOCUS          3
#define QTE_EV_KEY            4
#define QTE_EV_REGION_MODIFIED 5
#define QTE_EV_CREATION       6
#define QTE_EV_PROPERTY_REPLY 8
#define QTE_EV_MAX_WINDOW_RECT 12
#define QTE_EV_QCOP_MESSAGE   13

/* QWSCommand types (qwscommand_qws.h). */
#define QTE_CMD_CREATE            1
#define QTE_CMD_REGION            3
#define QTE_CMD_GET_PROPERTY      9
#define QTE_CMD_REQUEST_FOCUS     12
#define QTE_CMD_PLAY_SOUND        17
#define QTE_CMD_QCOP_REGISTER     18
#define QTE_CMD_QCOP_SEND         19
#define QTE_CMD_IDENTIFY          21

/* QWS protocol endianness: native to the target.  The builds of
 * interest (mipsel) are little-endian. */
#if TARGET_BIG_ENDIAN
#define QTE_PUT32(p, v)                                          \
    do {                                                         \
        uint32_t _v = (v);                                       \
        (p)[0] = _v >> 24;                                       \
        (p)[1] = (_v >> 16) & 0xff;                              \
        (p)[2] = (_v >> 8) & 0xff;                               \
        (p)[3] = _v & 0xff;                                      \
    } while (0)
#define QTE_GET32(p)                                             \
    ((uint32_t)(p)[0] << 24 | ((uint32_t)(p)[1] << 16) |         \
     ((uint32_t)(p)[2] << 8) | (uint32_t)(p)[3])
#else
#define QTE_PUT32(p, v)                                          \
    do {                                                         \
        uint32_t _v = (v);                                       \
        (p)[0] = _v & 0xff;                                      \
        (p)[1] = (_v >> 8) & 0xff;                               \
        (p)[2] = (_v >> 16) & 0xff;                              \
        (p)[3] = _v >> 24;                                       \
    } while (0)
#define QTE_GET32(p)                                             \
    ((uint32_t)(p)[0] | ((uint32_t)(p)[1] << 8) |                \
     ((uint32_t)(p)[2] << 16) | ((uint32_t)(p)[3] << 24))
#endif

/* 16-bit variant for the ushort fields of QWSKeyEvent::SimpleData. */
#if TARGET_BIG_ENDIAN
#define QTE_PUT16(p, v)                                          \
    do {                                                         \
        uint16_t _v = (v);                                       \
        (p)[0] = _v >> 8;                                        \
        (p)[1] = _v & 0xff;                                      \
    } while (0)
#else
#define QTE_PUT16(p, v)                                          \
    do {                                                         \
        uint16_t _v = (v);                                       \
        (p)[0] = _v & 0xff;                                      \
        (p)[1] = _v >> 8;                                        \
    } while (0)
#endif

/* simpleData length per command type (qwscommand_qws.h SimpleData
 * structs; 0 for types that carry none).  Types the client never sends
 * (Destroy, RepaintRegion) are listed as 0. */
static const int qte_cmd_simple_len[] = {
    [QTE_CMD_CREATE]        = 0,   /* 1  Create            */
    [3]                     = 8,   /* 3  Region            */
    [4]                     = 12,  /* 4  RegionMove        */
    [5]                     = 4,   /* 5  RegionDestroy     */
    [6]                     = 12,  /* 6  SetProperty       */
    [7]                     = 8,   /* 7  AddProperty       */
    [8]                     = 8,   /* 8  RemoveProperty    */
    [QTE_CMD_GET_PROPERTY]  = 8,   /* 9  GetProperty       */
    [10]                    = 20,  /* 10 SetSelectionOwner */
    [11]                    = 12,  /* 11 ConvertSelection  */
    [QTE_CMD_REQUEST_FOCUS] = 8,   /* 12 RequestFocus      */
    [13]                    = 12,  /* 13 ChangeAltitude    */
    [14]                    = 20,  /* 14 DefineCursor      */
    [15]                    = 8,   /* 15 SelectCursor      */
    [16]                    = 8,   /* 16 GrabMouse         */
    [QTE_CMD_PLAY_SOUND]    = 4,   /* 17 PlaySound         */
    /* QCopRegisterChannel: SimpleData is { bool unused; } — a
     * single _Bool member, so sizeof == 1 (align 1), NOT 4.  Getting
     * this wrong misaligns the whole stream. */
    [QTE_CMD_QCOP_REGISTER] = 1,   /* 18 QCopRegisterChannel */
    [QTE_CMD_QCOP_SEND]     = 12,  /* 19 QCopSend          */
    [20]                    = 12,  /* 20 RegionName        */
    [QTE_CMD_IDENTIFY]      = 4,   /* 21 Identify          */
    [22]                    = 8,   /* 22 GrabKeyboard      */
    [24]                    = 4,   /* 24 SetIMFont         */
    [25]                    = 4,   /* 25 ResetIM           */
    [26]                    = 32,  /* 26 SetIMInfo         */
    [27]                    = 12,  /* 27 IMMouse           */
    [28]                    = 8,   /* 28 MoveCursor        */
};

/* ------------------------------------------------------------------ */
/* Guest-layout framebuffer structs (32-bit target)                    */
/*                                                                     */
/* Mirror of the guest's linux/fb.h with 'unsigned long' narrowed to   */
/* uint32_t so the layout does not depend on the host.  Values are     */
/* stored in target byte order by the fill functions below; this is    */
/* exact for the little-endian targets we build (mipsel).              */
/* ------------------------------------------------------------------ */

typedef struct {
    uint32_t offset;
    uint32_t length;
    uint32_t msb_right;
} qte_fb_bitfield;

typedef struct {
    uint32_t xres, yres;
    uint32_t xres_virtual, yres_virtual;
    uint32_t xoffset, yoffset;
    uint32_t bits_per_pixel, grayscale;
    qte_fb_bitfield red, green, blue, transp;
    uint32_t nonstd;
    uint32_t activate;
    uint32_t height, width;
    uint32_t accel_flags;
    uint32_t pixclock;
    uint32_t left_margin, right_margin;
    uint32_t upper_margin, lower_margin;
    uint32_t hsync_len, vsync_len;
    uint32_t sync, vmode, rotate;
    uint32_t reserved[5];
} qte_fb_var_screeninfo;

typedef struct {
    uint8_t id[16];
    uint32_t smem_start;
    uint32_t smem_len;
    uint32_t type, type_aux, visual;
    uint16_t xpanstep, ypanstep, ywrapstep;
    uint16_t _pad;
    uint32_t line_length;
    uint32_t mmio_start;
    uint32_t mmio_len;
    uint32_t accel;
    uint16_t reserved[3];
    uint16_t _pad2;
} qte_fb_fix_screeninfo;

/* ------------------------------------------------------------------ */
/* State                                                               */
/* ------------------------------------------------------------------ */

static QemuMutex qte_mutex;
static pthread_once_t qte_lock_once = PTHREAD_ONCE_INIT;

static bool qte_active;            /* a server connection was taken over */
static int qte_next_obj_id = QTE_FIRST_OBJECT_ID;

/* Framebuffer emulation backing file (host path), created on demand.
 * In QTE_QWS_MODE=off the backing is shared between all processes
 * (the real server and its clients see one /dev/fb0, like the device's
 * single framebuffer); the process holding qte_fb_lock_fd under flock
 * is the display owner: it (re)initializes the screen and shows the
 * host GUI. */
static char *qte_fb_backing;
static int qte_fb_lock_fd = -1;
/* Server mode with a shared (socket-keyed) backing: this process
 * attached to an existing file instead of creating it - it must not
 * clear the screen, show a second GUI window, or unlink the file on
 * exit (the creator owns all three). */
static bool qte_fb_backing_attacher;

/* The "pretend it exists" marker file for the QWS socket path, and
 * its persistent read-write mapping of the region-manager segment
 * (created with a valid header so clients can enumerate windows). */
static char *qte_marker_path;   /* resolved (prefixed) marker path */
static char *qte_marker_guest;  /* the guest path it was made for */
static bool qte_marker_created;
static void *qte_region_data;

/* SysV objects created on demand, cleaned up by qte_server_preexit(). */
#define QTE_MAX_SYSV_TRACKED 16
struct qte_sysv_tracked {
    key_t key;
    int id;
    bool sem;
};
static struct qte_sysv_tracked qte_sysv[QTE_MAX_SYSV_TRACKED];
static int qte_sysv_count;
static bool qte_atexit_done;

static void qte_server_lock_init(void)
{
    qemu_mutex_init(&qte_mutex);
}

static inline void qte_lock(void)
{
    pthread_once(&qte_lock_once, qte_server_lock_init);
    qemu_mutex_lock(&qte_mutex);
}

static inline void qte_unlock(void)
{
    qemu_mutex_unlock(&qte_mutex);
}

/* QTE_QWS_MODE=off: the qpe-server variant.  Emulate only the
 * framebuffer (and show the host GUI); no QWS server takeover, no
 * marker file, no region manager, no input socket.  The guest runs
 * its real Qt/Embedded server (qpe -qws) instead, which is also the
 * process that initializes the shared pixmap/glyph cache block -
 * without it, client cache code walks zeroed free lists and hangs
 * (the history-dialog spin). */
static bool qte_qws_mode_off(void)
{
    const char *m = getenv("QTE_QWS_MODE");

    return m != NULL && strcmp(m, "off") == 0;
}

/* Server enabled when QEMU_QTE_GUI=1 and framebuffer backing file exists.
 * Actual initialization happens lazily on first client connection or fb open. */
static bool qte_server_enabled(void)
{
    static int state = -1; /* benign race: idempotent computation */

    if (state < 0) {
        const char *env = getenv("QEMU_QTE_SERVER");
        state = !(env && env[0] == '0' && env[1] == '\0');
    }
    return state;
}

/* QTE_SERVER_DEBUG=1: trace protocol traffic on stderr. */
static bool qte_debug(void)
{
    static int state = -1;

    if (state < 0) {
        const char *env = getenv("QTE_SERVER_DEBUG");
        state = (env && env[0] == '1');
    }
    return state;
}

bool qte_server_active(void)
{
    return qte_active || qte_qws_mode_off();
}

/* ------------------------------------------------------------------ */
/* Path patterns                                                       */
/* ------------------------------------------------------------------ */

static bool qte_all_digits(const char *p, const char *end)
{
    if (p >= end) {
        return false; /* need at least one digit */
    }
    while (p < end) {
        if (*p < '0' || *p > '9') {
            return false;
        }
        p++;
    }
    return true;
}

static bool qte_is_qte_pipe(const char *path, size_t pathlen)
{
    /* /tmp/qtembedded-<id>/QtEmbedded-<id>  (QTE_PIPE): digits on
     * both sides of the middle component. */
    static const char prefix[] = "/tmp/qtembedded-";
    static const char middle[] = "/QtEmbedded-";
    size_t plen = sizeof(prefix) - 1, mlen = sizeof(middle) - 1;

    if (pathlen < plen + 1 + mlen + 1 ||
        strncmp(path, prefix, plen) != 0) {
        return false;
    }
    const char *end = path + pathlen;
    const char *p = path + plen;
    const char *digits_end = end - mlen - 1; /* leave room for middle
                                              * and the last digit */
    if (!qte_all_digits(p, digits_end) ||
        strncmp(p + (digits_end - p), middle, mlen) != 0) {
        return false;
    }
    return qte_all_digits(p + (digits_end - p) + mlen, end);
}

static bool qte_is_sound_pipe(const char *path, size_t pathlen)
{
    /* /tmp/.qt_soundserver-<id>  (SOUND_PIPE) */
    static const char prefix[] = "/tmp/.qt_soundserver-";
    size_t plen = sizeof(prefix) - 1;

    return pathlen > plen && strncmp(path, prefix, plen) == 0 &&
           qte_all_digits(path + plen, path + pathlen);
}

bool qte_socket_path(const char *path, size_t maxlen)
{
    if (!path || path[0] != '/') {
        return false;
    }
    /* Bound the scan to what the caller can safely read. */
    size_t len = strnlen(path, maxlen);
    return qte_is_qte_pipe(path, len) || qte_is_sound_pipe(path, len);
}

bool qte_fb_path(const char *path)
{
    static const char prefix[] = "/dev/fb";

    if (!path || strncmp(path, prefix, sizeof(prefix) - 1) != 0) {
        return false;
    }
    const char *p = path + sizeof(prefix) - 1;
    return qte_all_digits(p, p + strlen(p));
}

/* ------------------------------------------------------------------ */
/* QWS wire protocol helpers                                           */
/* ------------------------------------------------------------------ */

/* Input events queued by qte_input_key()/qte_input_mouse() (called
 * from the Qt GUI thread and the injection socket) and drained by
 * each serving thread, which owns every write to its client socket.
 * Each QWS connection has its own ring: input is fanned out to all
 * clients (each hit-tests its own windows), so one shared queue
 * would deliver each event to whichever connection polled first.
 * A full ring drops events: input is transient by nature, and a
 * stuck client must not wedge the producer. */
#define QTE_INPUT_KEY   0
#define QTE_INPUT_MOUSE 1
#define QTE_INPUT_QUEUE 128

struct qte_input_evt {
    uint8_t  kind;    /* QTE_INPUT_KEY / QTE_INPUT_MOUSE */
    uint16_t a, b;    /* key: unicode, keycode | mouse: x, y */
    uint16_t state;   /* Qt2 ButtonState bits (mods for keys) */
    int32_t  c;       /* key: unused | mouse: time (ms) */
    int32_t  d;       /* key: flags (press|autorepeat bits) */
};

struct qte_conn {
    int fd;
    bool qws;    /* false: sound-server pipe (accept and discard) */
    int cid;
    /* Top-level window id the client last showed a region for
     * (QWSRegionCommand's window field); input events are addressed
     * with it so the client's QWidget::find() resolves them. */
    int winid;
    /* Last framebuffer resize sequence announced to this connection
     * (qte_fb_resize_seq): a mismatch means a MaxWindowRect is due. */
    unsigned resize_seq;
    /* Per-connection input ring (fanned out to every QWS client).
     * iq_head is written by qte_input_push() (any thread, under
     * qte_lock), iq_tail by this connection's serving thread. */
    struct qte_input_evt iq[QTE_INPUT_QUEUE];
    unsigned iq_head, iq_tail;
};

/* Write @n bytes, surviving partial writes and EINTR. */
static bool qte_write_all(int fd, const void *buf, size_t n)
{
    const uint8_t *p = buf;

    while (n > 0) {
        ssize_t w = write(fd, p, n);
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (w == 0) {
            return false;
        }
        p += w;
        n -= w;
    }
    return true;
}

/* Read exactly @n bytes; false on EOF or error. */
static bool qte_read_exact(int fd, void *buf, size_t n)
{
    uint8_t *p = buf;

    while (n > 0) {
        ssize_t r = read(fd, p, n);
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (r == 0) {
            return false;
        }
        p += r;
        n -= r;
    }
    return true;
}

static bool qte_read_u32(int fd, uint32_t *v)
{
    uint8_t buf[4];

    if (!qte_read_exact(fd, buf, 4)) {
        return false;
    }
    *v = QTE_GET32(buf);
    return true;
}

/* qws_write_command(): [type][rawLen][simpleData][rawData]. */
static bool qte_send_frame(int fd, uint32_t type, const void *simple,
                           int simple_len, const void *raw, int raw_len)
{
    uint8_t hdr[8];

    if (qte_debug()) {
        fprintf(stderr, "qemu: QTE server >> evt %u (simple %d, raw %d)\n",
                type, simple_len, raw_len < 0 ? 0 : raw_len);
    }
    QTE_PUT32(hdr, type);
    QTE_PUT32(hdr + 4, raw_len < 0 ? 0 : raw_len);
    if (!qte_write_all(fd, hdr, sizeof(hdr))) {
        return false;
    }
    if (simple_len > 0 &&
        !qte_write_all(fd, simple, simple_len)) {
        return false;
    }
    if (raw_len > 0 && !qte_write_all(fd, raw, raw_len)) {
        return false;
    }
    return true;
}

static int qte_next_object_id(void)
{
    qte_lock();
    int id = qte_next_obj_id++;
    qte_unlock();
    return id;
}

/* QWSClient::sendConnectedEvent(): simpleData {window, len, clientId},
 * rawData = NUL-terminated display spec. */
static void qte_send_connected(struct qte_conn *c)
{
    static const char default_spec[] = "LinuxFb:0";
    const char *env = getenv("QEMU_QTE_SERVER_DISPLAY");
    const char *spec = (env && env[0]) ? env : default_spec;
    int len = strlen(spec) + 1;
    uint8_t simple[12];

    QTE_PUT32(simple, 0);        /* window: unused */
    QTE_PUT32(simple + 4, len);  /* len of display spec */
    QTE_PUT32(simple + 8, c->cid);
    qte_send_frame(c->fd, QTE_EV_CONNECTED, simple, sizeof(simple),
                   spec, len);
}

/* QWSClient::sendMaxWindowRectEvent(): simpleData {window, QRect}.
 * QRect on the wire is four ints (x1, y1, x2, y2); Qt2 rectangles use
 * exclusive right/bottom, so the full 320x240 screen is {0,0,320,240}.
 */
static void qte_send_max_window_rect(struct qte_conn *c)
{
    uint8_t simple[20];

    QTE_PUT32(simple, 0);                  /* window: unused */
    QTE_PUT32(simple + 4, 0);              /* x1 */
    QTE_PUT32(simple + 8, 0);              /* y1 */
    QTE_PUT32(simple + 12, qte_fb_w);  /* x2 */
    QTE_PUT32(simple + 16, qte_fb_h);  /* y2 */
    qte_send_frame(c->fd, QTE_EV_MAX_WINDOW_RECT, simple,
                   sizeof(simple), NULL, 0);
}

/* QWSServer::invokeCreate(): QWSCreationEvent {objectid}. */
static void qte_send_creation(struct qte_conn *c, int objectid)
{
    uint8_t simple[4];

    QTE_PUT32(simple, objectid);
    qte_send_frame(c->fd, QTE_EV_CREATION, simple, sizeof(simple),
                   NULL, 0);
}

/* QWSRegionModifiedEvent {window, nrectangles, is_ack:1} plus the
 * rectangles.  The real server answers region-affecting commands with
 * one of these per modified window: the ack bit releases the client's
 * waitForRegionAck(), and — crucially — non-zero nrectangles drive
 * QETWidget::translateRegionModifiedEvent() -> repaintHierarchy(),
 * i.e. they are what makes the client paint. */
static void qte_send_region_modify(struct qte_conn *c, int window,
                                   const uint8_t *rects, int nrects,
                                   bool ack)
{
    uint8_t simple[12];

    QTE_PUT32(simple, window);
    QTE_PUT32(simple + 4, nrects);
    QTE_PUT32(simple + 8, ack ? 1 : 0); /* is_ack bit 0 */
    qte_send_frame(c->fd, QTE_EV_REGION_MODIFIED, simple, sizeof(simple),
                   nrects > 0 ? rects : NULL, nrects > 0 ? nrects * 16 : 0);
}

static void qte_send_region_ack(struct qte_conn *c, int window)
{
    qte_send_region_modify(c, window, NULL, 0, true);
}

/* Rects stored so far in the region segment's rect area (QRect units;
 * the area holds QTE_MAX_REGIONS * QTE_RECTS_PER_REGION of them). */
static int qte_region_rects_used;

/* Register (or update) a window in the shared region manager so the
 * client's QWSRegionManager::find() succeeds and its alloc_region is
 * non-empty — without a real region the client never repaints.
 * Mirrors the server-side QWSRegionManager::add() + set() + commit():
 * free-slot search then append, the window's rectangles stored in the
 * rect area (index .data = QRect offset), revision bumped like the
 * server's set().  The segment is mapped read-write, so the in-place
 * update is the commit. */
/* ------------------------------------------------------------------ */
/* Window stack and allocation (the server-side region manager role)   */
/* ------------------------------------------------------------------ */

/* The real QWSServer keeps its windows stacked and publishes, for each
 * window, an ALLOCATION = its requested region minus the regions of
 * every window stacked above it; the client polls that allocation from
 * the shared region manager (QETWidget::updateRegion) and uses it to
 * clip paints and mouse hits.  On show/hide the server also notifies
 * the windows whose exposed area changed (RegionModified), which is
 * what repaints the area under a closed dialog.  Publishing a window's
 * requested region verbatim (the old behaviour) let lower windows paint
 * over dialogs (ghost widgets) and left dialogs' pixels behind after
 * they closed (garbled fb after 取消).
 *
 * Dev-grade simplifications: a fixed 8-deep stack in registration
 * order, at most QTE_RECTS_PER_REGION rects per window, allocations
 * clamped to the same bound, RegionModified sent to the single QWS
 * connection (all windows belong to one client in practice). */
#define QTE_WIN_STACK 8

static void qte_region_register(int id, const uint8_t *rects, int nrects);

struct qte_win {
    int id;
    uint8_t rects[QTE_RECTS_PER_REGION][16]; /* requested */
    int nrects;
    uint8_t alloc[QTE_RECTS_PER_REGION][16]; /* last published */
    int nalloc;
    bool published;
    /* The connection that registered the window: its RegionModified
     * publications go there (several clients can be connected - the
     * main app and, relayed through the instance's QWS relay socket,
     * spawned children such as the IDE's konsole). */
    struct qte_conn *owner;
};

static struct qte_win qte_wins[QTE_WIN_STACK];
static int qte_nwins;
static struct qte_conn *qte_qws_conn;

/* All live connections, for input fan-out and disconnect cleanup.
 * Mutated under qte_lock (serving threads add/remove; qte_input_push
 * iterates from the GUI thread). */
#define QTE_MAX_CONNS 8
static struct qte_conn *qte_conns[QTE_MAX_CONNS];
static int qte_nconns;

static void qte_conn_add(struct qte_conn *c)
{
    qte_lock();
    if (qte_nconns < (int)(sizeof(qte_conns) / sizeof(qte_conns[0]))) {
        qte_conns[qte_nconns++] = c;
    }
    qte_unlock();
}

static void qte_conn_remove(struct qte_conn *c)
{
    qte_lock();
    for (int i = 0; i < qte_nconns; i++) {
        if (qte_conns[i] == c) {
            memmove(&qte_conns[i], &qte_conns[i + 1],
                    (size_t)(qte_nconns - i - 1) * sizeof(qte_conns[0]));
            qte_nconns--;
            break;
        }
    }
    qte_unlock();
}

static int qte_win_find(int id)
{
    for (int i = 0; i < qte_nwins; i++) {
        if (qte_wins[i].id == id) {
            return i;
        }
    }
    return -1;
}

/* Add r minus s to @out (up to cap rects); returns new count.
 * Rectangles are protocol QRects {x, y, w, h} everywhere on the wire
 * and in the shared region manager (the client's QRegion::setRects()
 * and QWSRegionManager::region() both read them that way); an
 * earlier {x1, y1, x2, y2} layout made every non-origin or
 * multi-rect allocation read back as garbage, so the client painted
 * with garbage clips (popup menus turned into solid selection blue,
 * terminal surfaces into palette white). */
static int qte_sub_rect(uint8_t (*out)[16], int n, int cap,
                        const uint8_t *r, const uint8_t *s)
{
    int x1 = (int)QTE_GET32(r), y1 = (int)QTE_GET32(r + 4);
    int x2 = x1 + (int)QTE_GET32(r + 8), y2 = y1 + (int)QTE_GET32(r + 12);
    int sx1 = (int)QTE_GET32(s), sy1 = (int)QTE_GET32(s + 4);
    int sx2 = sx1 + (int)QTE_GET32(s + 8), sy2 = sy1 + (int)QTE_GET32(s + 12);

    if (sx2 <= x1 || sx1 >= x2 || sy2 <= y1 || sy1 >= y2) {
        if (n < cap) {
            memcpy(out[n], r, 16);
            n++;
        }
        return n;
    }
    if (sx1 > x1 && n < cap) { /* left */
        QTE_PUT32(out[n], x1); QTE_PUT32(out[n] + 4, y1);
        QTE_PUT32(out[n] + 8, sx1 - x1); QTE_PUT32(out[n] + 12, y2 - y1);
        n++;
    }
    if (sx2 < x2 && n < cap) { /* right */
        QTE_PUT32(out[n], sx2); QTE_PUT32(out[n] + 4, y1);
        QTE_PUT32(out[n] + 8, x2 - sx2); QTE_PUT32(out[n] + 12, y2 - y1);
        n++;
    }
    if (sy1 > y1 && n < cap) { /* top */
        QTE_PUT32(out[n], x1); QTE_PUT32(out[n] + 4, y1);
        QTE_PUT32(out[n] + 8, x2 - x1); QTE_PUT32(out[n] + 12, sy1 - y1);
        n++;
    }
    if (sy2 < y2 && n < cap) { /* bottom */
        QTE_PUT32(out[n], x1); QTE_PUT32(out[n] + 4, sy2);
        QTE_PUT32(out[n] + 8, x2 - x1); QTE_PUT32(out[n] + 12, y2 - sy2);
        n++;
    }
    return n;
}

/* Allocation of window @idx = its requested region minus everything
 * stacked above it. */
static int qte_win_alloc(int idx, uint8_t (*out)[16], int cap)
{
    int n = 0;

    for (int r = 0; r < qte_wins[idx].nrects && n < cap; r++) {
        memcpy(out[n], qte_wins[idx].rects[r], 16);
        n++;
    }
    for (int above = idx + 1; above < qte_nwins; above++) {
        for (int s = 0; s < qte_wins[above].nrects; s++) {
            uint8_t tmp[QTE_RECTS_PER_REGION][16];
            int tn = 0;

            for (int t = 0; t < n; t++) {
                tn = qte_sub_rect(tmp, tn, QTE_RECTS_PER_REGION,
                                  out[t], qte_wins[above].rects[s]);
            }
            /* copy the subtracted set back: the caller paints from
             * out[] (and publishes it), and leaving out[] at the
             * pre-subtraction contents made every stacked window
             * publish [requested, zeros...] instead of its
             * allocation, so the client's clips never stacked
             * (popups painted over each other and over the windows
             * beneath). */
            memcpy(out, tmp, (size_t)tn * 16);
            n = tn;
        }
    }
    return n;
}

static int qte_rects_eq(const uint8_t (*a)[16], int na,
                        const uint8_t (*b)[16], int nb)
{
    if (na != nb) {
        return 0;
    }
    return memcmp(a, b, (size_t)na * 16) == 0;
}

/* Recompute every allocation; publish the changed ones to the region
 * manager and notify their owners with a RegionModified (ack set),
 * which is what repaints grown areas after a hide.  Caller holds
 * qte_lock (several serving threads mutate the stack concurrently). */
static void qte_win_recompute(void)
{
    if (getenv("QTE_NO_PUBLISH")) {
        return;
    }
    for (int i = 0; i < qte_nwins; i++) {
        uint8_t alloc[QTE_RECTS_PER_REGION][16];
        int n = qte_win_alloc(i, alloc, QTE_RECTS_PER_REGION);
        /* Publications go to the connection that owns the window;
         * the first QWS client is the fallback for unowned windows. */
        struct qte_conn *dst = qte_wins[i].owner
                                   ? qte_wins[i].owner : qte_qws_conn;

        if (!dst) {
            continue;
        }

        if (qte_wins[i].published &&
            qte_rects_eq(qte_wins[i].alloc, qte_wins[i].nalloc,
                         alloc, n)) {
            continue;
        }
        memcpy(qte_wins[i].alloc, alloc, sizeof(qte_wins[i].alloc));
        qte_wins[i].nalloc = n;
        qte_wins[i].published = true;
        if (qte_debug()) {
            fprintf(stderr, "qemu: QTE server: alloc win %d n=%d:", qte_wins[i].id, n);
            for (int r = 0; r < n; r++) {
                fprintf(stderr, " (%d,%d,%d,%d)",
                        (int)QTE_GET32(alloc[r]), (int)QTE_GET32(alloc[r] + 4),
                        (int)QTE_GET32(alloc[r] + 8), (int)QTE_GET32(alloc[r] + 12));
            }
            fprintf(stderr, "\n");
            fprintf(stderr, "qemu: QTE server:   stack:");
            for (int w = 0; w < qte_nwins; w++) {
                fprintf(stderr, " [%d n=%d", qte_wins[w].id, qte_wins[w].nrects);
                for (int r = 0; r < qte_wins[w].nrects; r++) {
                    fprintf(stderr, " (%d,%d,%d,%d)",
                            (int)QTE_GET32(qte_wins[w].rects[r]),
                            (int)QTE_GET32(qte_wins[w].rects[r] + 4),
                            (int)QTE_GET32(qte_wins[w].rects[r] + 8),
                            (int)QTE_GET32(qte_wins[w].rects[r] + 12));
                }
                fprintf(stderr, "]");
            }
            fprintf(stderr, "\n");
        }
        qte_region_register(qte_wins[i].id,
                            n > 0 ? (const uint8_t *)alloc : NULL, n);
        /* Non-ack RegionModified: the client only repaints (and
         * re-reads its allocation) for events WITHOUT the ack bit —
         * ack=1 events terminate waitForRegionAck() and are ignored
         * otherwise.  The Region command's echo carries the ack.
         *
         * The event's rectangles are sent as one bounding rect, not
         * the split allocation: the client's repaint path
         * (repaintDecoration()/repaintHierarchy() over the event
         * rects) misrepainted windows whose exposed set had been
         * split by a popup stacking above them (popup menus turned
         * into solid selection blue, terminal surfaces into palette
         * white).  The split allocation stays in the region manager
         * for clip/hit-testing. */
        if (n > 0) {
            uint8_t bound[16];
            int bx1 = INT_MAX, by1 = INT_MAX, bx2 = 0, by2 = 0;

            for (int r = 0; r < n; r++) {
                int x = (int)QTE_GET32(alloc[r]);
                int y = (int)QTE_GET32(alloc[r] + 4);
                int w = (int)QTE_GET32(alloc[r] + 8);
                int h = (int)QTE_GET32(alloc[r] + 12);

                if (x < bx1) bx1 = x;
                if (y < by1) by1 = y;
                if (x + w > bx2) bx2 = x + w;
                if (y + h > by2) by2 = y + h;
            }
            QTE_PUT32(bound, bx1);
            QTE_PUT32(bound + 4, by1);
            QTE_PUT32(bound + 8, bx2 - bx1);
            QTE_PUT32(bound + 12, by2 - by1);
            qte_send_region_modify(dst, qte_wins[i].id,
                                   bound, 1, false);
        } else {
            qte_send_region_modify(dst, qte_wins[i].id,
                                   NULL, 0, false);
        }
    }
}

static void qte_win_stack_add(int id, const uint8_t *rects, int nrects,
                              struct qte_conn *owner)
{
    int idx = qte_win_find(id);
    bool fresh = idx < 0;

    if (idx < 0) {
        if (qte_nwins >= QTE_WIN_STACK) {
            return;
        }
        idx = qte_nwins++;
    }
    /* Re-registration of a known window (the client resizes open
     * windows when a dialog appears, e.g. the main window shrinks to
     * a quadrant while the dialog window is created) updates the
     * region in place: QWS altitude changes arrive as ChangeAltitude,
     * not as Region creates.  Moving such a window to the top of the
     * stack here stacked the resized window above the dialog that
     * caused the resize, and both windows then clipped to disjoint
     * quadrants (the command dialog rendered as split side-by-side
     * panels). */
    qte_wins[idx].id = id;
    qte_wins[idx].owner = owner;
    qte_wins[idx].nrects = nrects < QTE_RECTS_PER_REGION ? nrects
                                                         : QTE_RECTS_PER_REGION;
    for (int r = 0; r < qte_wins[idx].nrects; r++) {
        /* Title-bar decoration band: freshly registered windows
         * (dialogs, message boxes) below the menu bar request only
         * their client rect, but the window manager paints the title
         * bar in a 27px band directly above it.  Without the band in
         * the published allocation, decor_allocated_region = alloc &
         * band comes out empty and the manager never paints the title
         * bar (the 一键运行 dialog and message boxes rendered as
         * bare floating panels).  Extend the top of fresh windows
         * requested below the menu bar (threshold 40: the menus
         * request from y=26-30) up by the band height.  Known windows
         * are left verbatim: the IDE re-registers the main window
         * with quadrant rects while a dialog is open, and those must
         * not be extended.
         *
         * The shift is now opt-in (QTE_BAND_SHIFT=1): the dms
         * notification (注意, requested at y1=44) painted ONLY its OK
         * button with the shift - the client's expose mapping breaks
         * for dialogs that draw their own title bar, leaving the
         * background/message unpainted - while without it the dialog
         * renders perfectly (band, message, button).  The windows
         * 7d196eaa7a targeted (一键运行 dialog, message boxes) have
         * not been re-verified without the shift; if their title bar
         * ever regresses to a bare floating panel, that is the knob
         * to revisit (doc: qemu-user-debugging-notes.md). */
        int y1 = (int)QTE_GET32(rects + r * 16 + 4);
        int shift = (fresh && y1 >= 40 && getenv("QTE_BAND_SHIFT")) ? 27 : 0;

        memcpy(qte_wins[idx].rects[r], rects + r * 16, 16);
        if (shift) {
            QTE_PUT32(qte_wins[idx].rects[r] + 4, y1 - shift);
        }
    }
    qte_win_recompute();
}

/* ChangeAltitude raises a known window to the top of the stack (the
 * QWS signal for "this window now stacks above the others", e.g. a
 * popup menu re-showing or a dialog taking focus). */
static void qte_win_stack_raise(int id)
{
    int idx = qte_win_find(id);

    if (idx < 0 || idx == qte_nwins - 1) {
        return;
    }
    struct qte_win moved = qte_wins[idx];

    memmove(&qte_wins[idx], &qte_wins[idx + 1],
            (size_t)(qte_nwins - 1 - idx) * sizeof(struct qte_win));
    qte_wins[qte_nwins - 1] = moved;
}

static void qte_win_stack_remove(int id)
{
    int idx = qte_win_find(id);

    if (idx < 0) {
        return;
    }
    memmove(&qte_wins[idx], &qte_wins[idx + 1],
            (size_t)(qte_nwins - 1 - idx) * sizeof(struct qte_win));
    qte_nwins--;
    /* mark the shifted tail unpublished so it republishes */
    if (qte_nwins > 0) {
        qte_wins[qte_nwins - 1].published = false;
    }
    qte_win_recompute();
}

/* A QWS client went away: drop its windows from the stack and
 * recompute, so the areas they covered are re-exposed to the windows
 * underneath - the server redraws what was beneath an exiting app,
 * like the device's window server does.  Caller holds qte_lock. */
static void qte_wins_drop_owner(struct qte_conn *c)
{
    bool dropped = false;

    for (int i = 0; i < qte_nwins; ) {
        if (qte_wins[i].owner == c) {
            memmove(&qte_wins[i], &qte_wins[i + 1],
                    (size_t)(qte_nwins - i - 1) * sizeof(struct qte_win));
            qte_nwins--;
            dropped = true;
        } else {
            i++;
        }
    }
    if (!dropped) {
        return;
    }
    if (qte_nwins > 0) {
        qte_wins[qte_nwins - 1].published = false;
    }
    /* Surviving connections whose winid named a dropped window fall
     * back to the top of the remaining stack (same rule as the
     * hide/destroy paths). */
    for (int j = 0; j < qte_nconns; j++) {
        struct qte_conn *o = qte_conns[j];

        if (!o->qws || qte_win_find(o->winid) >= 0) {
            continue;
        }
        o->winid = qte_nwins > 0 ? qte_wins[qte_nwins - 1].id : 0;
    }
    qte_win_recompute();
}

static void qte_region_register(int id, const uint8_t *rects, int nrects)
{
    uint8_t *data = qte_region_data;
    uint8_t *rectbase;
    int max_regions, i, slot = -1, revision = 0, rect_off = 0;

    if (!data) {
        return;
    }
    rectbase = data + QTE_REGION_HDR_SIZE + QTE_REGION_INDEX_SIZE;

    max_regions = (int)QTE_GET32(data); /* hdr->maxRegions */
    for (i = 0; i < max_regions; i++) {
        int wid = (int)QTE_GET32(data + QTE_REGION_HDR_SIZE + i * 16);

        if (wid == id) {
            slot = i;
            break;
        }
        if (slot < 0 && wid == -1) {
            slot = i;
        }
    }
    if (slot < 0) {
        if (max_regions >= QTE_MAX_REGIONS) {
            return; /* region manager full */
        }
        slot = max_regions;
        QTE_PUT32(data, max_regions + 1); /* hdr->maxRegions++ */
    } else {
        /* Existing window: bump its revision like the server's set(). */
        revision = (int)QTE_GET32(data + QTE_REGION_HDR_SIZE + slot * 16 + 4) + 1;
    }

    if (nrects > 0) {
        rect_off = qte_region_rects_used;
        if (rect_off + nrects > QTE_MAX_REGIONS * QTE_RECTS_PER_REGION) {
            rect_off = 0; /* wrap; dev-grade reuse */
        }
        memcpy(rectbase + rect_off * 16, rects, nrects * 16);
        qte_region_rects_used = rect_off + nrects;
        revision = revision ? revision : 1; /* add() + set() => >= 1 */
    }

    uint8_t *ent = data + QTE_REGION_HDR_SIZE + slot * 16;

    QTE_PUT32(ent + 0, id);
    QTE_PUT32(ent + 4, revision);
    QTE_PUT32(ent + 8, nrects);
    QTE_PUT32(ent + 12, rect_off);

    if (qte_debug()) {
        fprintf(stderr,
                "qemu: QTE server: region slot %d: window %d, %d rects "
                "(rev %d, off %d)\n", slot, id, nrects, revision, rect_off);
    }
}

/* QWSFocusEvent {window, get_focus:1}: released when the client's
 * pending focusWin matches the event window (waitForGetFocus). */
static void qte_send_focus(struct qte_conn *c, int window, bool get)
{
    uint8_t simple[8];

    QTE_PUT32(simple, window);
    QTE_PUT32(simple + 4, get ? 1 : 0);
    qte_send_frame(c->fd, QTE_EV_FOCUS, simple, sizeof(simple),
                   NULL, 0);
}

/* QWSPropertyReplyEvent {window, property, len}; len -1 means "no
 * such property", which is what an empty server knows.  Clients
 * spin in QWSDisplay::getProperty() until a reply arrives. */
static void qte_send_property_reply(struct qte_conn *c, int property)
{
    uint8_t simple[12];

    QTE_PUT32(simple, 0);                 /* window: unused */
    QTE_PUT32(simple + 4, property);
    QTE_PUT32(simple + 8, (uint32_t)-1);  /* len: not found */
    qte_send_frame(c->fd, QTE_EV_PROPERTY_REPLY, simple,
                   sizeof(simple), NULL, 0);
}

/* QCopChannel::isRegistered() blocks in waitForQCopResponse() until a
 * QCopMessage event flagged is_response arrives.  The real server
 * answers the internal "isRegistered()" command with "unkown"
 * (sic — Trolltech's spelling) for unregistered channels.  simpleData
 * {is_response, lchannel, lmessage, ldata} (bool occupies a full int
 * slot); rawData = channel||message||data.  One NUL pad byte is
 * appended because the client's setData() reads lmessage+1 bytes. */
static void qte_send_qcop_unknown_response(struct qte_conn *c)
{
    static const uint8_t raw[] = { 'u', 'n', 'k', 'o', 'w', 'n', 0 };
    uint8_t simple[16];

    QTE_PUT32(simple, 1);       /* is_response */
    QTE_PUT32(simple + 4, 0);   /* lchannel */
    QTE_PUT32(simple + 8, 6);   /* lmessage: "unkown" */
    QTE_PUT32(simple + 12, 0);  /* ldata */
    qte_send_frame(c->fd, QTE_EV_QCOP_MESSAGE, simple, sizeof(simple),
                   raw, sizeof(raw));
}

/* Best-effort UTF-16 -> ASCII extraction for the identify log line.
 * QWSIdentifyCommand carries QString::unicode(), which on the wire is
 * UTF-16 big-endian (QDataStream's default byte order), not native. */
static void qte_describe_app_name(const uint8_t *raw, int raw_len,
                                  char *out, size_t out_size)
{
    size_t o = 0;

    out[0] = '\0';
    if (!raw) {
        return;
    }
    for (int i = 0; i + 1 < raw_len && o + 1 < out_size; i += 2) {
        uint8_t hi = raw[i], lo = raw[i + 1];
        if (hi == 0 && lo >= 0x20 && lo < 0x7f) {
            out[o++] = lo;
        }
    }
    out[o] = '\0';
}

/* ------------------------------------------------------------------ */
/* Command handling (QWSServer::doClient dispatch)                     */
/* ------------------------------------------------------------------ */

static void qte_handle_command(struct qte_conn *c, uint32_t type,
                               const uint8_t *simple, int simple_len,
                               const uint8_t *raw, int raw_len)
{
    if (qte_debug()) {
        fprintf(stderr, "qemu: QTE server << cmd %u (raw %d",
                type, raw_len);
        if (simple_len >= 4 && simple) {
            fprintf(stderr, ", simple[0]=%u", QTE_GET32(simple));
        }
        fprintf(stderr, ")\n");
        if (raw_len > 0) {
            fprintf(stderr, "qemu: QTE server << raw:");
            for (int i = 0; i < raw_len && i < 32; i++) {
                fprintf(stderr, " %02x", raw[i]);
            }
            fprintf(stderr, "\n");
        }
    }
    if (simple_len >= 4 && simple) {
        qte_sock_broadcast("C %u %u", type, (unsigned)QTE_GET32(simple));
    } else {
        qte_sock_broadcast("C %u", type);
    }
    switch (type) {
    case QTE_CMD_CREATE:
        /* invokeCreate(): hand out the next object id. */
        qte_send_creation(c, qte_next_object_id());
        break;

    case 3: /* Region */
        /* invokeRegion(): register the window in the shared region
         * manager, then answer with the requested region echoed back
         * as an expose — the ack bit releases the client's
         * waitForRegionAck(), and the echoed rectangles are what the
         * client repaints from. */
        if (simple_len >= 8) {
            int window = (int)QTE_GET32(simple);
            int nrects = (int)QTE_GET32(simple + 4);

            if (nrects > 0 && raw) {
                int max_rects = raw_len / 16; /* QRect is 4 ints */

                if (nrects > max_rects) {
                    nrects = max_rects;
                }
            } else {
                nrects = 0;
            }
            qte_lock();
            if (nrects > 0) {
                qte_win_stack_add(window, raw, nrects, c);
                /* Remember the shown window: input events (which the
                 * client resolves via QWidget::find()) address it. */
                c->winid = window;
            } else {
                /* nrects == 0 hides the window (popup menus close
                 * this way, not via RegionDestroy): same winid
                 * fallback as on destroy, or every later mouse event
                 * would be stamped with the hidden window and
                 * dropped by the client. */
                qte_win_stack_remove(window);
                if (c->winid == window && qte_nwins > 0) {
                    c->winid = qte_wins[qte_nwins - 1].id;
                }
            }
            qte_unlock();
            /* The ack bit releases the client's waitForRegionAck() on
             * every region operation — hides included (the real server
             * acks them; ack=0 here left the client spinning and the
             * dialog unclosable). */
            qte_send_region_modify(c, window,
                                   nrects > 0 ? raw : NULL, nrects,
                                   true);
        }
        break;

    case 5: /* RegionDestroy */
        if (simple_len >= 4) {
            int win = (int)QTE_GET32(simple);

            qte_lock();
            qte_win_stack_remove(win);
            /* Mouse events are stamped with the last registered
             * window (the client dispatches them by it).  When that
             * window closes - a popup menu closing, say - the stamp
             * would name a dead window and the client would drop
             * every subsequent event; fall back to the top of the
             * remaining stack. */
            if (c->winid == win && qte_nwins > 0) {
                c->winid = qte_wins[qte_nwins - 1].id;
            }
            qte_unlock();
        }
        break;

    case 4: /* RegionMove */
        /* QWSDisplay::moveRegion() also waits for the ack. */
        if (simple_len >= 4) {
            qte_send_region_ack(c, (int)QTE_GET32(simple));
        }
        break;

    case 13: /* ChangeAltitude */
        /* invokeSetAltitude() sets needAck and raises the window;
         * QWSDisplay::setAltitude() blocks in waitForRegionAck().
         * Answer with the same empty-region ack the real server sends
         * (its unknown-window path acks immediately; a tracked window
         * gets the ack via updateAllocation()). */
        if (simple_len >= 4) {
            qte_lock();
            qte_win_stack_raise((int)QTE_GET32(simple));
            qte_win_recompute();
            qte_unlock();
            qte_send_region_ack(c, (int)QTE_GET32(simple));
        }
        break;

    case QTE_CMD_REQUEST_FOCUS:
        /* invokeSetFocus() -> the server echoes a Focus event so the
         * client's waitForGetFocus() can complete. */
        if (simple_len >= 8) {
            qte_send_focus(c, (int)QTE_GET32(simple),
                           QTE_GET32(simple + 4) != 0);
        }
        break;

    case QTE_CMD_GET_PROPERTY:
        if (simple_len >= 8) {
            qte_send_property_reply(c, (int)QTE_GET32(simple + 4));
        }
        break;

    case QTE_CMD_QCOP_SEND: {
        /* QCopChannel::answer(): only the internal "isRegistered()"
         * command expects a response; "detach()" and channel
         * messages (no subscribers) are silent. */
        if (simple_len < 12 || !raw) {
            break;
        }
        int clen = (int)QTE_GET32(simple);
        int mlen = (int)QTE_GET32(simple + 4);
        if (clen < 0 || mlen < 0 || clen + mlen > raw_len) {
            break;
        }
        if (mlen == 14 && memcmp(raw + clen, "isRegistered()", 14) == 0) {
            qte_send_qcop_unknown_response(c);
        }
        break;
    }

    case QTE_CMD_IDENTIFY:
        /* invokeIdentify() just records the name; log it. */
        if (simple_len >= 4 && raw) {
            int id_len = (int)QTE_GET32(simple);
            char name[48];
            if (id_len > 0 && id_len <= raw_len) {
                qte_describe_app_name(raw, id_len, name, sizeof(name));
            } else {
                name[0] = '\0';
            }
            fprintf(stderr,
                    "qemu: QTE server: client '%s' identified "
                    "(cid %d)\n", name, c->cid);
        }
        break;

    default:
        /* Destroy, RegionDestroy, SetProperty family, selection,
         * cursors, grabs, PlaySound (fire-and-forget), QCop channel
         * registration/sending (no subscribers), IM commands,
         * MoveCursor: the real server sends no reply for these
         * either. */
        break;
    }
}

/* ------------------------------------------------------------------ */
/* Input event injection (Qt GUI thread -> QWS client)                 */
/* ------------------------------------------------------------------ */

/* The per-connection input rings live in struct qte_conn (fanned out
 * by qte_input_push, drained by qte_pump_input). */

/* QTE_QWS_MODE=off: the host GUI's mouse events have no server
 * thread to consume them, so route them into the emulated /dev/jz_ts
 * device instead: the guest's TPanel mouse handler reads struct
 * ts_event (jz_ts.h: {u16 status, x, y, pressure, pad}; status
 * 0=PENUP 1=PENDOWN) from that FIFO.  The device node is opened
 * write-only and non-blocking; while the guest server has not opened
 * its read end yet the events are dropped (ENXIO), which is fine
 * because there is no server to talk to anyway. */
static int qte_jz_ts_fd = -1;

/* Resolved host path for the emulated /dev/jz_ts device node (the
 * rootfs-relative name when running with -L); process-lifetime
 * cache.  Also used by the Qt GUI's jz_ts feed daemon (qte-gui.cpp). */
const char *qte_jz_ts_path(void)
{
    return path_create("/dev/jz_ts");
}

static void qte_jz_ts_mouse(int x, int y, uint16_t state)
{
    struct {
        uint16_t status;
        uint16_t x;
        uint16_t y;
        uint16_t pressure;
        uint16_t pad;
    } ev;
    bool down = (state & 0x0007) != 0; /* Qt2 Left/Right/MidButton */

    if (qte_jz_ts_fd < 0) {
        const char *resolved = qte_jz_ts_path();

        qte_jz_ts_fd = open(resolved, O_WRONLY | O_NONBLOCK | O_CLOEXEC);
        if (qte_jz_ts_fd < 0) {
            if (qte_debug()) {
                fprintf(stderr, "qemu: QTE: jz_ts open failed: %s\n",
                        strerror(errno));
            }
            return; /* no reader yet: drop the event */
        }
    }
    ev.status = down ? 1 : 0;
    ev.x = (uint16_t)x;
    ev.y = (uint16_t)y;
    ev.pressure = down ? 1000 : 0;
    ev.pad = 0;
    if (qte_debug()) {
        fprintf(stderr, "qemu: QTE: jz_ts %s (%d,%d)\n",
                down ? "down" : "up", x, y);
    }
    /* The TPanel handler averages QT_QWS_TP_MINIMUM_SAMPLES pressed
     * samples before emitting mouseChanged, so a single press record
     * (one Qt mouse-press event) would never register; send the
     * pressed position as a burst, like the real driver's sampling
     * rate does.  Releases are single records. */
    int reps = down ? 8 : 1;

    for (int i = 0; i < reps; i++) {
        if (write(qte_jz_ts_fd, &ev, sizeof(ev)) != (ssize_t)sizeof(ev)) {
            close(qte_jz_ts_fd);
            qte_jz_ts_fd = -1;
            break;
        }
    }
}

static void qte_input_push(const struct qte_input_evt *e)
{
    if (e->kind == QTE_INPUT_MOUSE && qte_qws_mode_off()) {
        qte_jz_ts_mouse(e->a, e->b, e->state);
    }
    /* Fan out to every QWS connection's ring: each client receives
     * every event and hit-tests it against its own windows (the
     * vendor clients drop events outside their allocation). */
    qte_lock();
    for (int i = 0; i < qte_nconns; i++) {
        struct qte_conn *c = qte_conns[i];
        unsigned next;

        if (!c->qws) {
            continue;
        }
        next = (c->iq_head + 1) % QTE_INPUT_QUEUE;

        if (next != c->iq_tail) {
            c->iq[c->iq_head] = *e;
            c->iq_head = next;
        }
    }
    qte_unlock();
    if (e->kind == QTE_INPUT_KEY) {
        qte_sock_broadcast("M %u %u %u %d", e->a, e->b, e->state, e->d);
    } else {
        qte_sock_broadcast("M %u %u %u %d", e->a, e->b, e->state, e->c);
    }
}

void qte_input_key(uint16_t unicode, uint16_t keycode, uint16_t mods,
                   bool is_press, bool auto_repeat)
{
    struct qte_input_evt e = {
        .kind  = QTE_INPUT_KEY,
        .a     = unicode,
        .b     = keycode,
        .state = mods,
        .c     = 0,
        .d     = (is_press ? 1 : 0) | (auto_repeat ? 2 : 0),
    };

    qte_input_push(&e);
}

void qte_input_mouse(int x, int y, uint16_t state, int time_ms)
{
    struct qte_input_evt e = {
        .kind  = QTE_INPUT_MOUSE,
        .a     = (uint16_t)x,
        .b     = (uint16_t)y,
        .state = state,
        .c     = time_ms,
        .d     = 0,
    };

    qte_input_push(&e);
}

/* ------------------------------------------------------------------ */
/* Input probe/inject socket (QEMU_QTE_SOCK=<path>)                    */
/* ------------------------------------------------------------------ */

/* Some desktop sessions swallow synthetic button events (XTEST and
 * RDP alike) while real mouse input works, which makes scripted
 * interaction hard to validate.  This socket gives both directions
 * without leaving the process: connected clients get one line per
 * input event and QWS command the serving thread processes (the
 * probe), and can inject events with "M x y state" /
 * "K uni key mods press repeat" lines (the injector), which land in
 * the same queue the GUI's window events use. */
#include <stdarg.h>
#include <sys/un.h>

static int qte_sock_listen_fd = -1;
static int qte_sock_clients[8];
static int qte_sock_nclients;

static int qte_sock_now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int)(ts.tv_sec % 100000) * 1000 + (int)(ts.tv_nsec / 1000000);
}

static void qte_sock_broadcast(const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n <= 0) {
        return;
    }
    qte_lock();
    for (int i = 0; i < qte_sock_nclients; i++) {
        if (send(qte_sock_clients[i], buf, (size_t)n, MSG_DONTWAIT) < 0 &&
            errno != EAGAIN && errno != EWOULDBLOCK) {
            close(qte_sock_clients[i]);
            memmove(&qte_sock_clients[i], &qte_sock_clients[i + 1],
                    (size_t)(qte_sock_nclients - i - 1) * sizeof(int));
            qte_sock_nclients--;
            i--;
        }
    }
    qte_unlock();
}

static void qte_sock_handle_line(char *line)
{
    unsigned x, y, s, u, k, m, p, r;

    if (sscanf(line, "M %u %u %u", &x, &y, &s) == 3) {
        qte_input_mouse((int)x, (int)y, (uint16_t)s, qte_sock_now_ms());
        qte_sock_broadcast("I M %u %u %u", x, y, s);
    } else if (sscanf(line, "K %u %u %u %u %u", &u, &k, &m, &p, &r) == 5) {
        qte_input_key((uint16_t)u, (uint16_t)k, (uint16_t)m,
                      p != 0, r != 0);
        qte_sock_broadcast("I K %u %u %u %u %u", u, k, m, p, r);
    }
}

static void *qte_sock_serve(void *opaque)
{
    int fd = (int)(long)opaque;
    char buf[256];
    char acc[512];
    size_t acclen = 0;

    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf));

        if (n <= 0) {
            break;
        }
        for (ssize_t i = 0; i < n; i++) {
            if (acclen < sizeof(acc) - 1) {
                acc[acclen++] = buf[i];
            }
            if (buf[i] == '\n' || acclen == sizeof(acc) - 1) {
                acc[acclen] = '\0';
                qte_sock_handle_line(acc);
                acclen = 0;
            }
        }
    }
    qte_lock();
    for (int i = 0; i < qte_sock_nclients; i++) {
        if (qte_sock_clients[i] == fd) {
            close(fd);
            memmove(&qte_sock_clients[i], &qte_sock_clients[i + 1],
                    (size_t)(qte_sock_nclients - i - 1) * sizeof(int));
            qte_sock_nclients--;
            break;
        }
    }
    qte_unlock();
    return NULL;
}

static void *qte_sock_accept_loop(void *opaque)
{
    (void)opaque;
    for (;;) {
        int cfd = accept(qte_sock_listen_fd, NULL, NULL);
        QemuThread th;

        if (cfd < 0) {
            /* Host signals (SIGCHLD from reaped guest children, timer
             * signals) interrupt accept() with EINTR; only a real
             * error ends the loop, or the input socket would go dead
             * after the first signal-race. */
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        qte_lock();
        if (qte_sock_nclients < (int)(sizeof(qte_sock_clients) /
                                      sizeof(qte_sock_clients[0]))) {
            qte_sock_clients[qte_sock_nclients++] = cfd;
            qte_unlock();
            qemu_thread_create(&th, "qte-sock-cl", qte_sock_serve,
                               (void *)(long)cfd, QEMU_THREAD_DETACHED);
            continue;
        }
        qte_unlock();
        close(cfd);
    }
    return NULL;
}

static void qte_sock_setup(void)
{
    const char *path = getenv("QEMU_QTE_SOCK");
    struct sockaddr_un addr;
    QemuThread th;
    int fd;

    if (!path || !path[0] || qte_sock_listen_fd >= 0) {
        return;
    }
    fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        return;
    }
    unlink(path);
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    g_strlcpy(addr.sun_path, path, sizeof(addr.sun_path));
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
        listen(fd, 4) < 0) {
        close(fd);
        return;
    }
    qte_sock_listen_fd = fd;
    qemu_thread_create(&th, "qte-sock", qte_sock_accept_loop, NULL,
                       QEMU_THREAD_DETACHED);
    fprintf(stderr, "qemu: QTE server: input socket '%s'\n", path);
}

/* QWSKeyEvent::SimpleData {window, unicode, keycode, modifiers,
 * is_press:1, is_auto_repeat:1}: 16 bytes; the two flag bits share
 * one uint32 on the wire (bit 0 press, bit 1 autorepeat). */
static void qte_send_key(struct qte_conn *c, uint16_t unicode,
                         uint16_t keycode, uint16_t mods, uint32_t flags)
{
    uint8_t simple[16];

    QTE_PUT32(simple, c->winid);
    QTE_PUT16(simple + 4, unicode);
    QTE_PUT16(simple + 6, keycode);
    QTE_PUT32(simple + 8, mods);
    QTE_PUT32(simple + 12, flags);
    qte_send_frame(c->fd, QTE_EV_KEY, simple, sizeof(simple), NULL, 0);
}

/* QWSMouseEvent::SimpleData {window, x_root, y_root, state, time}. */
static void qte_send_mouse(struct qte_conn *c, int x, int y,
                           uint16_t state, int time_ms)
{
    uint8_t simple[20];

    QTE_PUT32(simple, c->winid);
    QTE_PUT32(simple + 4, x);
    QTE_PUT32(simple + 8, y);
    QTE_PUT32(simple + 12, state);
    QTE_PUT32(simple + 16, time_ms);
    qte_send_frame(c->fd, QTE_EV_MOUSE, simple, sizeof(simple), NULL, 0);
}

/* Multi-client routing: with several QWS connections, an event goes
 * only to the client whose window is on top there - mouse: the
 * topmost window whose allocation contains the point; key: the
 * topmost window (the active one).  The real server hit-tests like
 * this; fanning every event to every client let the IDE's toolbar X
 * close the IDE while a fullscreen konsole was on top.  A single
 * client keeps the old behaviour (everything delivered, stamped with
 * the connection's last window).  Caller holds qte_lock. */
static bool qte_route_ok(struct qte_conn *c, const struct qte_input_evt *e)
{
    int nqws = 0;

    for (int i = 0; i < qte_nconns; i++) {
        if (qte_conns[i]->qws) {
            nqws++;
        }
    }
    if (nqws <= 1) {
        return true;
    }
    if (e->kind == QTE_INPUT_KEY) {
        /* The topmost window is the active one. */
        return qte_nwins > 0 && qte_wins[qte_nwins - 1].owner == c;
    }
    /* Mouse: the topmost window whose allocation ({x, y, w, h})
     * contains the point wins. */
    for (int i = qte_nwins - 1; i >= 0; i--) {
        for (int r = 0; r < qte_wins[i].nalloc; r++) {
            int x = (int)QTE_GET32(qte_wins[i].alloc[r]);
            int y = (int)QTE_GET32(qte_wins[i].alloc[r] + 4);
            int w = (int)QTE_GET32(qte_wins[i].alloc[r] + 8);
            int h = (int)QTE_GET32(qte_wins[i].alloc[r] + 12);

            if (e->a >= (uint16_t)x && e->a < (uint16_t)(x + w) &&
                e->b >= (uint16_t)y && e->b < (uint16_t)(y + h)) {
                return qte_wins[i].owner == c;
            }
        }
    }
    return false; /* outside every window */
}

/* Deliver queued input to this connection.  Only QWS connections
 * receive events; the window id is resolved here (the client tracks
 * its own top-level window by it). */
static void qte_pump_input(struct qte_conn *c)
{
    if (!c->qws) {
        return;
    }
    /* A framebuffer resize (host window drag) is announced as a new
     * MaxWindowRect, the one event the client uses to re-measure the
     * display after start-up. */
    if (c->resize_seq != qte_fb_resize_seq) {
        c->resize_seq = qte_fb_resize_seq;
        qte_send_max_window_rect(c);
    }
    for (;;) {
        struct qte_input_evt e;
        bool route;

        qte_lock();
        if (c->iq_tail == c->iq_head) {
            qte_unlock();
            return;
        }
        e = c->iq[c->iq_tail];
        c->iq_tail = (c->iq_tail + 1) % QTE_INPUT_QUEUE;
        route = qte_route_ok(c, &e);
        qte_unlock();

        if (!route) {
            continue; /* another client's window is on top here */
        }
        if (e.kind == QTE_INPUT_KEY) {
            qte_send_key(c, e.a, e.b, e.state, (uint32_t)e.d);
        } else {
            if (qte_debug()) {
                fprintf(stderr, "qemu: QTE: pump mouse conn %d winid %d "
                        "(%u,%u) state %x t %d\n", c->fd, c->winid,
                        e.a, e.b, e.state, e.c);
            }
            qte_send_mouse(c, e.a, e.b, e.state, e.c);
        }
    }
}

/* ------------------------------------------------------------------ */
/* Serving thread                                                      */
/* ------------------------------------------------------------------ */

/* Idle poll timeout: bounds the latency between an input event being
 * queued by the GUI thread and reaching the client. */
#define QTE_IO_POLL_MS 25

static void qte_command_loop(struct qte_conn *c)
{
    for (;;) {
        uint32_t type, raw_len;
        struct pollfd pfd;
        int pr;

        qte_pump_input(c);
        pfd.fd = c->fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        pr = poll(&pfd, 1, QTE_IO_POLL_MS);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (pr == 0) {
            continue; /* idle tick; input pumped above */
        }
        if (!qte_read_u32(c->fd, &type)) {
            break;
        }
        if (!qte_read_u32(c->fd, &raw_len)) {
            break;
        }
        if (raw_len > QTE_MAX_FRAME_RAW) {
            break; /* runaway frame: drop the client */
        }

        size_t idx = type < G_N_ELEMENTS(qte_cmd_simple_len)
                   ? type : 0;
        int simple_len = qte_cmd_simple_len[idx];
        uint8_t *simple = NULL;
        uint8_t *raw = NULL;

        if (simple_len > 0) {
            simple = g_malloc(simple_len);
            if (!qte_read_exact(c->fd, simple, simple_len)) {
                g_free(simple);
                break;
            }
        }
        if (raw_len > 0) {
            raw = g_malloc(raw_len);
            if (!qte_read_exact(c->fd, raw, raw_len)) {
                g_free(simple);
                g_free(raw);
                break;
            }
        }

        if (c->qws) {
            qte_handle_command(c, type, simple, simple_len, raw,
                               raw_len);
        }
        /* Sound-server connections: commands are discarded (the
         * client never blocks waiting for a sound reply). */

        g_free(simple);
        g_free(raw);
    }
}

static void *qte_server_serve(void *opaque)
{
    struct qte_conn *c = opaque;

    if (c->qws) {
        /* QWSServer::newConnection(): connected event, max-window-rect
         * event, then 20 pre-provisioned object ids. */
        qte_send_connected(c);
        qte_send_max_window_rect(c);
        for (int i = 0; i < QTE_PREPROVISION_OBJECTS; i++) {
            qte_send_creation(c, qte_next_object_id());
        }
        c->resize_seq = qte_fb_resize_seq; /* handshake covered it */
    }
    qte_command_loop(c);
    if (c->qws) {
        qte_conn_remove(c);
        qte_lock();
        qte_wins_drop_owner(c);
        qte_unlock();
    }
    close(c->fd);
    free(c);
    return NULL;
}

static void qte_server_install_signal_handlers(void);

/* A guest fork() is a real fork() of the qemu process: the child
 * inherits this module's state (SysV tracking list, backing-file
 * path), but the host objects belong to the forking parent.  When
 * the child exits — e.g. after a failed execve() of a /bin/sh helper,
 * which QtPalmtop apps spawn — its preexit cleanup must not IPC_RMID
 * the live display lock / region manager segments or unlink the
 * backing file out from under the parent's guest (the parent's QLock
 * then spins on a removed semid and the guest crashes).  The child
 * handler below forbids cleanup in the fork; the parent keeps
 * ownership of the host objects. */
static bool qte_cleanup_forbidden;

static void qte_server_atfork_child(void)
{
    qte_cleanup_forbidden = true;
}

static void qte_server_install_atfork(void)
{
    static bool installed;

    if (installed) {
        return;
    }
    installed = true;
    pthread_atfork(NULL, NULL, qte_server_atfork_child);
}

/* Relay socket for processes spawned from this instance.  The server
 * is in-process, so a guest child re-launched through the execve trap
 * (the IDE's 一键运行 chain: sh -> embeddedkonsole) would otherwise
 * take over the QWS connect into an isolated second server: its
 * client registered windows nobody published to, and it hijacked the
 * input socket.  The owning process listens on a socket whose name is
 * derived from QEMU_QTE_SOCK (sibling instances stay separate); a
 * spawned process joins it instead of serving locally, so every
 * client of the instance shares one window stack - and when a spawned
 * app exits, the server re-exposes the windows underneath. */
static char *qte_qws_relay_path(void)
{
    const char *sock = g_getenv("QEMU_QTE_SOCK");
    char *hash, *path;

    if (!sock || !sock[0]) {
        return NULL;
    }
    hash = g_compute_checksum_for_string(G_CHECKSUM_MD5, sock, -1);
    path = g_strdup_printf("%s/qemu-qte-qws-%.12s.sock",
                           g_get_tmp_dir(), hash);
    g_free(hash);
    return path;
}

static char *qte_relay_path; /* set by the owning process only */

/* Is an instance QWS relay listening? */
bool qte_relay_available(void)
{
    char *path = qte_qws_relay_path();
    struct stat st;
    bool yes;

    if (!path) {
        return false;
    }
    yes = stat(path, &st) == 0 && S_ISSOCK(st.st_mode);
    g_free(path);
    return yes;
}

/* The child-environment policy belongs to the QWS server, not to the
 * generic execve trap: with this instance's server up, spawned GUI
 * children must join it (via the relay) instead of inheriting the
 * main app's QWS_DISPLAY=LinuxFb:0, which the vendor libqte reads as
 * "standalone direct-fb, no window-server connection".  The main app
 * itself keeps the variable (its dialogs render with the
 * window-manager decoration only on that path). */
char **qte_child_envp(char **envp)
{
    int n = 0, j = 0, k;
    char **out;

    if (!qte_relay_available()) {
        return envp;
    }
    for (k = 0; envp[k]; k++) {
        n++;
    }
    out = g_new0(char *, n + 1);
    for (k = 0; envp[k]; k++) {
        if (!strncmp(envp[k], "QWS_DISPLAY=", 12)) {
            continue;
        }
        out[j++] = envp[k];
    }
    return out;
}

static void *qte_relay_accept_loop(void *opaque)
{
    int lfd = (int)(intptr_t)opaque;

    for (;;) {
        int fd = accept(lfd, NULL, NULL);
        QemuThread thread;
        struct qte_conn *c;

        if (fd < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        c = g_new0(struct qte_conn, 1);
        c->fd = fd;
        c->qws = true;
        c->cid = qte_next_object_id();
        qte_conn_add(c);
        qemu_thread_create(&thread, "qte-relay", qte_server_serve, c,
                           QEMU_THREAD_DETACHED);
    }
    close(lfd);
    return NULL;
}

/* Own the relay socket: unlink any stale file (a previous instance's
 * dead listener), bind, and accept. */
static void qte_relay_setup(void)
{
    char *path = qte_qws_relay_path();
    struct sockaddr_un addr;
    QemuThread thread;
    int fd;

    if (!path || qte_relay_path) {
        g_free(path);
        return;
    }
    fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        g_free(path);
        return;
    }
    unlink(path);
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    g_strlcpy(addr.sun_path, path, sizeof(addr.sun_path));
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
        listen(fd, 4) < 0) {
        int e = errno;
        close(fd);
        g_free(path);
        if (qte_debug()) {
            fprintf(stderr, "qemu: QTE server: relay bind failed: %s\n",
                    strerror(e));
        }
        return;
    }
    qte_relay_path = path; /* ownership transferred */
    qemu_thread_create(&thread, "qte-relay-acc", qte_relay_accept_loop,
                       (void *)(intptr_t)fd, QEMU_THREAD_DETACHED);
    if (qte_debug()) {
        fprintf(stderr, "qemu: QTE server: QWS relay listening on '%s'\n",
                path);
    }
}

/* Join an already-running instance's server (a spawned process).
 * True when the guest's fd is now a connection to it. */
static bool qte_relay_join(int sockfd)
{
    char *path = qte_qws_relay_path();
    struct sockaddr_un addr;
    int rfd;

    if (!path) {
        return false;
    }
    rfd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (rfd < 0) {
        g_free(path);
        return false;
    }
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    g_strlcpy(addr.sun_path, path, sizeof(addr.sun_path));
    if (connect(rfd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(rfd);
        g_free(path);
        return false; /* no instance server: serve locally below */
    }
    g_free(path);
    if (dup2(rfd, sockfd) < 0) {
        int e = errno;
        close(rfd);
        errno = e;
        return false;
    }
    if (rfd != sockfd) {
        close(rfd);
    }
    /* The guest now talks to the owning process's server.  This
     * process still emulates the device side (fb backing attach,
     * SysV attach - same keys, same host objects) but owns none of
     * it: no local server, no input socket, no host-object cleanup
     * (they belong to the owning process). */
    qte_lock();
    qte_active = true;
    qte_unlock();
    qte_cleanup_forbidden = true;
    if (qte_debug()) {
        fprintf(stderr, "qemu: QTE server: joined the instance QWS relay\n");
    }
    return true;
}

int qte_server_takeover_connect(int sockfd, const char *sun_path,
                               size_t pathlen)
{
    struct qte_conn *c;

    if (qte_qws_mode_off()) {
        return 0; /* the guest's real server owns the socket */
    }
    QemuThread thread;
    int sv[2];

    if (!qte_server_enabled()) {
        return -1;
    }
    qte_fb_geo_init();

    bool is_qte = qte_is_qte_pipe(sun_path, pathlen);
    if (!is_qte && !qte_is_sound_pipe(sun_path, pathlen)) {
        return -1;
    }
    if (is_qte && qte_relay_join(sockfd)) {
        return 0;
    }

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0) {
        return -1;
    }
    if (dup2(sv[1], sockfd) < 0) {
        int e = errno;
        close(sv[0]);
        close(sv[1]);
        errno = e;
        return -1;
    }
    if (sv[1] != sockfd) {
        close(sv[1]);
    }

    c = g_new0(struct qte_conn, 1);
    c->fd = sv[0];
    c->qws = is_qte;
    c->cid = qte_next_object_id();
    qte_conn_add(c);
    if (is_qte && !qte_qws_conn) {
        qte_qws_conn = c; /* fallback publication target */
    }

    qte_lock();
    qte_active = true;
    qte_unlock();

    qte_server_install_signal_handlers();
    qte_server_install_atfork();
    qte_sock_setup();
    if (is_qte) {
        qte_relay_setup();
    }

    qemu_thread_create(&thread, "qte-server", qte_server_serve, c,
                       QEMU_THREAD_DETACHED);

    fprintf(stderr,
            "qemu: QTE server: took over connect to '%s' (%s)\n",
            sun_path, is_qte ? "QWS" : "sound");
    return 0;
}

/* ------------------------------------------------------------------ */
/* SysV create-on-demand                                               */
/* ------------------------------------------------------------------ */

/* Best-effort copy of the framebuffer backing file to @dest, so a
 * run's final screen can be inspected after the backing file goes
 * away.  Called from the cleanup path, which may run in signal
 * context; the copy is small and only used for debugging, so the
 * non-async-signal-safe I/O is acceptable here. */
static void qte_dump_backing(const char *dest)
{
    int src = -1, out = -1;
    char *buf = NULL;
    ssize_t n;

    src = open(qte_fb_backing, O_RDONLY);
    if (src < 0) {
        return;
    }
    out = open(dest, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out < 0) {
        fprintf(stderr,
                "qemu: QTE server: cannot open framebuffer dump '%s': %s\n",
                dest, strerror(errno));
        goto out;
    }
    int mem = qte_fb_mem; /* snapshot: a concurrent resize must not
                           * outgrow the allocation */
    ssize_t left = mem;   /* the backing file only grows; dump exactly
                           * the active geometry, not the whole file */
    buf = g_malloc(mem);
    while (left > 0 && (n = read(src, buf, left)) > 0) {
        left -= n;
        ssize_t written = 0;
        ssize_t i;

        /* The framebuffer is an opaque display surface: an LCD has
         * no transparency, so regions the application never painted
         * (left as transparent black in the backing file) must not
         * reach image viewers as alpha holes — viewers composite
         * them over a grey/white background and they show up as
         * grey blobs.  Force the alpha channel (byte 3 of each
         * little-endian ARGB pixel) to opaque on the way out. */
        for (i = 3; i < n; i += 4) {
            buf[i] = 0xff;
        }
        while (written < n) {
            ssize_t w = write(out, buf + written, n - written);
            if (w <= 0) {
                break;
            }
            written += w;
        }
        if (written < n) {
            break;
        }
    }
    fprintf(stderr, "qemu: QTE server: framebuffer dumped to '%s'\n", dest);

out:
    g_free(buf);
    if (out >= 0) {
        close(out);
    }
    close(src);
}

static void qte_server_cleanup(void)
{
    static bool done;

    if (qte_cleanup_forbidden) {
        return; /* forked child: the parent owns the host objects */
    }
    if (done) {
        return;
    }
    done = true;

    /* Tell the Qt GUI thread to retire before the backing file goes
     * away underneath it. */
    qte_gui_stop();

    for (int i = 0; i < qte_sysv_count; i++) {
        if (qte_sysv[i].sem) {
            semctl(qte_sysv[i].id, 0, IPC_RMID);
        } else {
            shmctl(qte_sysv[i].id, IPC_RMID, NULL);
        }
    }
    if (qte_relay_path) {
        /* The owning process removes its relay socket; spawned
         * processes never set it (they joined instead). */
        unlink(qte_relay_path);
    }
    if (qte_fb_backing) {
        /* QEMU_QTE_FB_DUMP=<path>: keep a copy of the final screen.
         * QEMU_QTE_FB_DUMP=1: use a pid-suffixed file in $TMPDIR. */
        const char *dump = getenv("QEMU_QTE_FB_DUMP");

        if (dump && dump[0] && strcmp(dump, "0") != 0) {
            if (strcmp(dump, "1") == 0) {
                char *auto_path = g_strdup_printf(
                    "%s/qemu-qte-fb-dump-%d.raw", g_get_tmp_dir(),
                    (int)getpid());
                qte_dump_backing(auto_path);
                g_free(auto_path);
            } else {
                qte_dump_backing(dump);
            }
        }
        if (!qte_fb_backing_attacher
            && (qte_fb_lock_fd < 0 || !qte_qws_mode_off())) {
            /* Private (server-mode) backings are always removed; a
             * shared backing only by its display owner (mode-off) or
             * its creator (server mode's socket-keyed name), so live
             * attachers keep their mapping and the next run starts
             * from a clean file. */
            unlink(qte_fb_backing);
        }
    }
    if (qte_fb_lock_fd >= 0) {
        close(qte_fb_lock_fd);
        qte_fb_lock_fd = -1;
    }
    if (qte_marker_path && qte_marker_created) {
        /* Only unlink what this process created; a marker left by
         * another process may still be in use. */
        unlink(qte_marker_path);
    }
}

void qte_server_preexit(void)
{
    qte_server_cleanup();
}

/* Die quietly on SIGTERM/SIGINT (e.g. `timeout`): release the host
 * resources first, then re-raise so the process exits with the
 * expected signal status.  SA_RESETHAND puts the default disposition
 * back before the raise. */
static void qte_server_signal_handler(int sig)
{
    qte_server_cleanup();
    raise(sig);
}

static void qte_server_install_signal_handlers(void)
{
    static bool installed;
    struct sigaction sa;

    if (installed) {
        return;
    }
    installed = true;

    sigemptyset(&sa.sa_mask);
    sa.sa_handler = qte_server_signal_handler;
    sa.sa_flags = SA_RESETHAND;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
}

static void qte_track_sysv(key_t key, int id, bool sem)
{
    qte_lock();
    if (!qte_atexit_done) {
        qte_atexit_done = true;
        atexit(qte_server_preexit);
    }
    if (qte_sysv_count < QTE_MAX_SYSV_TRACKED) {
        qte_sysv[qte_sysv_count].key = key;
        qte_sysv[qte_sysv_count].id = id;
        qte_sysv[qte_sysv_count].sem = sem;
        qte_sysv_count++;
    }
    qte_unlock();
}

/* Pre-create the SysV objects the absent QWS server would have keyed
 * off ftok() of the socket path.  Called when the marker file appears,
 * so the guest's ftok()s succeed and derive distinct keys (with the
 * marker absent, ftok() fails and every key collapses to -1, which
 * collides between the shared-ram and region-manager segments). */
static void qte_precreate_sysv(uint64_t ino, uint64_t dev)
{
    key_t key_m = qte_ftok_key(ino, dev, QTE_PROJ_SHM);
    key_t key_r = qte_ftok_key(ino, dev, QTE_PROJ_REGION);
    key_t key_d = qte_ftok_key(ino, dev, QTE_PROJ_SEM);
    int id;

    /* QWSDisplayData::init(): the main shared ram segment. */
    id = shmget(key_m, QTE_SHARED_RAM_SIZE, IPC_CREAT | 0600);
    if (id >= 0) {
        qte_track_sysv(key_m, id, false);
    }

    /* QWSRegionManager: header {maxRegions, maxRects} + index + rects.
     * Keep the segment attached for window registration. */
    id = shmget(key_r, QTE_REGION_SIZE, IPC_CREAT | 0600);
    if (id >= 0) {
        qte_track_sysv(key_r, id, false);
        if (!qte_region_data) {
            uint8_t *data = shmat(id, NULL, 0);

            if (data != (void *)-1) {
                QTE_PUT32(data, 0);  /* maxRegions */
                QTE_PUT32(data + 4, QTE_MAX_REGIONS * QTE_RECTS_PER_REGION);
                qte_region_data = data;
            }
        }
    }

    /* QLock: the display-lock semaphore, initialized like the real
     * server's (SETVAL to QLock::MAX_LOCKS). */
    {
        union {
            int val;
        } arg;

        id = semget(key_d, 1, IPC_CREAT | 0600);
        if (id >= 0) {
            arg.val = QTE_MAX_LOCKS;
            semctl(id, 0, SETVAL, arg);
            qte_track_sysv(key_d, id, true);
        }
    }
}

/* Ensure the marker file for a QTE socket path exists and return the
 * path stat-family callers should use; for every other name this is
 * just the normal path() redirection.  See qte-server.h. */
const char *qte_stat_resolve(const char *pathname)
{
    if (!qte_server_enabled() || !pathname || pathname[0] != '/') {
        return path(pathname);
    }
    if (!qte_is_qte_pipe(pathname, strlen(pathname))) {
        return path(pathname); /* sound pipes are never ftok()'d */
    }
    if (qte_qws_mode_off()) {
        /* qpe (-qws) creates the socket file itself via bind() (the
         * redirected do_bind puts it under the emulated root); a
         * marker here would make its bind() fail with EEXIST.  The
         * file only appears once the server has bound it, and
         * path()'s miss-cache would pin the pre-bind state for the
         * life of the process — probe freshly instead: the real
         * socket file when it is there, plain ENOENT otherwise. */
        const char *resolved = path_create(pathname);
        struct stat st;

        if (lstat(resolved, &st) == 0) {
            return resolved;
        }
        return path(pathname);
    }

    qte_lock();
    if (qte_marker_path && qte_marker_guest &&
        strcmp(qte_marker_guest, pathname) == 0) {
        const char *ret = qte_marker_path;

        qte_unlock();
        return ret;
    }
    qte_unlock();

    /* Creation-style resolution: the data directory normally exists
     * already (qws_dataDir() made it via the redirected mkdir). */
    const char *resolved = path_create(pathname);
    char *parent = g_path_get_dirname(resolved);
    int fd;

    mkdir(parent, 0700); /* EEXIST fine */
    fd = open(resolved, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    if (fd >= 0) {
        qte_marker_created = true; /* this process created it */
    } else if (errno == EEXIST) {
        /* Another process (or an earlier run) left it behind. */
        fd = open(resolved, O_WRONLY | O_CLOEXEC, 0600);
    }
    g_free(parent);
    if (fd < 0) {
        return path(pathname); /* let the normal resolution report it */
    }

    struct stat st;

    if (fstat(fd, &st) == 0) {
        qte_precreate_sysv(st.st_ino, st.st_dev);
    }
    close(fd);

    qte_lock();
    g_free(qte_marker_path);
    g_free(qte_marker_guest);
    qte_marker_path = g_strdup(resolved);
    qte_marker_guest = g_strdup(pathname);
    qte_unlock();

    fprintf(stderr, "qemu: QTE server: socket marker '%s' in place\n",
            resolved);
    return qte_marker_path;
}

bool qte_server_create_shm(key_t key)
{
    if (!qte_active || !qte_server_enabled()) {
        return false;
    }
    /* The real server creates the segment with qwsSharedRamSize and
     * 0600; a fresh segment is zero-filled, which is exactly what the
     * server's memset() leaves behind.  The pixmap-cache block riding
     * in it is initialised at attach time instead (see
     * qte_shm_cache_init_at): the segment's creator here does not know
     * the address the client will attach at, and the allocator nodes
     * inside store absolute pointers. */
    int id = shmget(key, QTE_SHARED_RAM_SIZE, IPC_CREAT | 0600);
    if (id < 0) {
        return false;
    }
    qte_track_sysv(key, id, false);
    fprintf(stderr,
            "qemu: QTE server: created shared memory segment (key %u)\n",
            (unsigned)key);
    return true;
}

/* Layout of the guest's shared pixmap cache (Qt/Embedded 2.3.10
 * qpixmapcache.cpp): QSharedMemoryCacheData carries a 64-byte header
 * (16 ints), then 1537 hash buckets, then the free-item list; the
 * three allocator nodes (head/first/tail) follow the struct. */
#define QTE_SM_OFFSETS_OFF    64
#define QTE_SM_OFFSETS_N      1537
#define QTE_SM_FREE_OFF       6212    /* 64 + 1537 * 4 */
#define QTE_SM_FREE_N         101     /* MAX_SHM_FREE_ITEMS + 1 */
#define QTE_SM_CACHE_DATA     6616    /* sizeof(QSharedMemoryCacheData) */
#define QTE_SM_NODE           16      /* sizeof(QSMemNode) */
#define QTE_SM_VERSION        100
#define QTE_SM_NODE_SIG       0x0F00C0DE /* low 31 bits; bit 31 = freeFlag */

/* The pixmap-cache hash table lives in a SysV segment keyed by
 * ftok(qtePipeFilename(), 0xEEDDCCC2).  On the device the GuiServer
 * process initialises it (version, every bucket -1, allocator nodes
 * linked); QSharedMemoryCache::findItem() probes *while the bucket is
 * not -1*, so a zero-filled block spins every client forever in
 * pure userland (100% CPU, no syscalls, QWS socket left unread: all
 * input dead).  In-process server mode has no GuiServer process and
 * qte_server_create_shm() creates the segment zero-filled, so
 * initialise it here - at the address the attaching client will use,
 * because the allocator nodes store absolute pointers.  Segments a
 * real qpe server initialises itself are left alone (version set). */
void qte_shm_cache_init_at(void *base, int shmid)
{
    struct shmid_ds ds;
    int *h, *offs, *nd;
    char *head, *first, *tail;

    if (!qte_server_enabled() || !base || shmid < 0) {
        return;
    }
    if (shmctl(shmid, IPC_STAT, &ds) < 0) {
        return;
    }
    /* Only the pixmap-cache segment, never another SysV segment (the
     * region manager's is smaller and may be attached read-only):
     * qte_server_create_shm() makes QTE_SHARED_RAM_SIZE, a real qpe
     * server sizeof(QSharedMemoryData) = 1006664. */
    if (ds.shm_segsz != QTE_SHARED_RAM_SIZE && ds.shm_segsz != 1006664) {
        return;
    }
    h = (int *)base;
    if (h[0] != 0) {
        return; /* version set: initialised (by us or by qpe) */
    }
    h[0]  = QTE_SM_VERSION;
    h[1]  = QTE_SM_CACHE_DATA + 2 * QTE_SM_NODE;      /* dataOffset */
    h[2]  = (int)(ds.shm_segsz - (QTE_SM_CACHE_DATA + 3 * QTE_SM_NODE));
    h[3]  = QTE_SM_OFFSETS_OFF;
    h[4]  = QTE_SM_OFFSETS_N;
    h[5]  = QTE_SM_FREE_OFF;
    h[6]  = QTE_SM_FREE_N - 1;
    h[7]  = 1200;   /* maxItems */
    h[8]  = 0;      /* items */
    h[9]  = 0;      /* freeItemCount */
    memset(h + 10, 0, 6 * sizeof(int));  /* profiling counters */
    offs = (int *)((char *)base + QTE_SM_OFFSETS_OFF);
    for (int i = 0; i < QTE_SM_OFFSETS_N; i++) {
        offs[i] = -1;
    }
    memset((char *)base + QTE_SM_FREE_OFF, 0, QTE_SM_FREE_N * sizeof(int));
    head = (char *)base + QTE_SM_CACHE_DATA;
    first = head + QTE_SM_NODE;
    tail = (char *)base + ds.shm_segsz - QTE_SM_NODE;
    /* Allocator nodes as QSharedMemoryManager's server branch builds
     * them: head(free)->first, first->tail, tail(prev=first). */
    nd = (int *)head;
    nd[0] = QTE_SM_NODE_SIG | 0x80000000;
    nd[1] = 0;
    nd[2] = (int)(intptr_t)first;
    nd[3] = (int)(intptr_t)first;
    nd = (int *)first;
    nd[0] = QTE_SM_NODE_SIG | 0x80000000;
    nd[1] = (int)(intptr_t)head;
    nd[2] = (int)(intptr_t)tail;
    nd[3] = 0;
    nd = (int *)tail;
    nd[0] = QTE_SM_NODE_SIG;
    nd[1] = (int)(intptr_t)first;
    nd[2] = 0;
    nd[3] = 0;
    if (qte_debug()) {
        fprintf(stderr, "qemu: QTE server: initialised pixmap cache "
                "segment (shmid %d, %ld bytes at %p)\n", shmid,
                (long)ds.shm_segsz, base);
    }
}

bool qte_server_create_sem(key_t key)
{
    if (!qte_active || !qte_server_enabled()) {
        return false;
    }
    union {
        int val;
    } arg;

    int id = semget(key, 1, IPC_CREAT | 0600);
    if (id < 0) {
        return false;
    }
    arg.val = QTE_MAX_LOCKS;
    if (semctl(id, 0, SETVAL, arg) < 0) {
        /* Leave it created; QLock tolerates a missing SETVAL only by
         * blocking, but a failed SETVAL here would be a host problem. */
        semctl(id, 0, IPC_RMID);
        return false;
    }
    qte_track_sysv(key, id, true);
    fprintf(stderr,
            "qemu: QTE server: created display-lock semaphore (key %u)\n",
            (unsigned)key);
    return true;
}

/* ------------------------------------------------------------------ */
/* Framebuffer emulation                                               */
/* ------------------------------------------------------------------ */

/* Write opaque alpha (0xFF) across [off, off+len): the LCD surface has
 * no transparency, so every byte of the backing file that the guest has
 * not painted yet must still read as alpha=1.  (Readers - the Qt GUI
 * and the dump - force alpha again, which also covers pixels the guest
 * itself writes as transparent.) */
static void qte_fb_alpha_fill(const char *path, int off, int len)
{
    if (len <= 0) {
        return;
    }
    int fd = open(path, O_RDWR);

    if (fd < 0) {
        return;
    }
    uint8_t *buf = g_malloc(4096);

    for (unsigned i = 0; i < sizeof(buf); i += 4) {
        QTE_PUT32(buf + i, 0xFF000000);
    }
    while (len > 0) {
        ssize_t n = len < (ssize_t)sizeof(buf) ? len : (ssize_t)sizeof(buf);

        if (pwrite(fd, buf, n, off) != n) {
            break;
        }
        off += n;
        len -= n;
    }
    g_free(buf);
    close(fd);
}

/* Create the backing file once: a regular file of framebuffer size
 * that stands in for /dev/fb<digits>.  All opens of the device share
 * it, like a real framebuffer shared between clients. */
static bool qte_fb_backing_ensure(void)
{
    if (qte_fb_backing) {
        return true;
    }
    /* Geometry must be applied before either branch uses it; the
     * mode-off variant never goes through the takeover path that
     * used to call this, so QTE_FB_W/H were ignored there. */
    qte_fb_geo_init();

    if (qte_qws_mode_off()) {
        /* Shared-screen variant: every process that opens
         * /dev/fb<digits> (the real qpe -qws server and its clients)
         * maps one backing file, like the device's single framebuffer
         * hardware.  Ownership — which process shows the host GUI and
         * (re)initializes the screen — is arbitrated by an flock on a
         * dedicated lock file: the owner holds it until it exits, and
         * a dead owner releases it, so the next attacher takes over
         * and clears the previous run's pixels. */
        char *path = g_strdup_printf("%s/qemu-qte-fb0.img",
                                     g_get_tmp_dir());
        char *lock = g_strdup_printf("%s/qemu-qte-fb0.lock",
                                     g_get_tmp_dir());
        off_t need = (off_t)qte_fb_mem + 256 * qte_fb_line;
        int fd = open(path, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
        int own = -1;
        bool owner = false;

        if (fd < 0) {
            g_free(path);
            g_free(lock);
            return false;
        }
        {
            struct stat st;

            if (fstat(fd, &st) != 0 || st.st_size < need) {
                /* Grow only: shrinking could SIGBUS a live mapping. */
                if (ftruncate(fd, need) < 0) {
                    int e = errno;

                    close(fd);
                    g_free(path);
                    g_free(lock);
                    errno = e;
                    return false;
                }
            }
        }
        close(fd);

        own = open(lock, O_CREAT | O_RDWR | O_CLOEXEC, 0600);

        if (own >= 0 && flock(own, LOCK_EX | LOCK_NB) == 0) {
            owner = true;
            qte_fb_lock_fd = own; /* held for the process lifetime */
        } else if (own >= 0) {
            close(own);
        }

        if (owner) {
            /* Unpainted bytes must read alpha=1; clear whatever a
             * previous (dead) owner left behind. */
            qte_fb_alpha_fill(path, 0, need);
            /* QTE_FB_PATTERN=1: pre-fill with opaque magenta so dumps
             * can distinguish "painted black" from "never painted". */
            if (g_getenv("QTE_FB_PATTERN")) {
                uint32_t pat = 0xFFFF00FF;
                uint8_t buf[4096];
                int pfd = open(path, O_RDWR | O_CLOEXEC);

                for (unsigned i = 0; i < sizeof(buf); i += 4) {
                    QTE_PUT32(buf + i, pat);
                }
                if (pfd >= 0) {
                    ssize_t left = need;
                    off_t pos = 0;

                    while (left > 0) {
                        ssize_t n = left < (ssize_t)sizeof(buf)
                                   ? left : (ssize_t)sizeof(buf);

                        if (pwrite(pfd, buf, n, pos) != n) {
                            break;
                        }
                        pos += n;
                        left -= n;
                    }
                    close(pfd);
                }
            }
        }

        qte_lock();
        if (!qte_atexit_done) {
            qte_atexit_done = true;
            atexit(qte_server_preexit);
        }
        qte_fb_backing = path; /* ownership transferred */
        g_free(lock);
        qte_unlock();

        if (owner) {
            /* QEMU_QTE_GUI=1: show the emulated screen in a Qt window
             * (qte-gui.cpp; a no-op unless the build linked Qt). */
            const char *gui = g_getenv("QEMU_QTE_GUI");

            if (gui && gui[0] && strcmp(gui, "0") != 0) {
                qte_gui_start(qte_fb_backing, qte_fb_w, qte_fb_h);
            }
            /* Scripted-input channel for headless verification: the
             * injection socket feeds the same qte_input_* funnel the
             * GUI window uses (and thus the jz_ts device in this
             * mode). */
            qte_sock_setup();
        }
        return true;
    }

    /* Deterministic per-instance name: processes spawned from this
     * instance must share its framebuffer.  The execve trap relaunches
     * qemu for guest children (the IDE's 一键运行 chain: sh ->
     * embeddedkonsole), and those inherit QEMU_QTE_SOCK; a child that
     * draws /dev/fb0 directly (konsole runs with QWS_DISPLAY=LinuxFb
     * like on the device, where every client paints the same physical
     * screen) has to paint this instance's screen, not an invisible
     * private one.  The first process to create the file owns it (GUI,
     * exit cleanup); later processes with the same socket only attach.
     * Without QEMU_QTE_SOCK, fall back to a private name. */
    const char *sock = g_getenv("QEMU_QTE_SOCK");
    char *tmpl = NULL;
    bool creator = false;
    int fd = -1;

    if (sock && sock[0]) {
        char *hash = g_compute_checksum_for_string(G_CHECKSUM_MD5,
                                                   sock, -1);

        tmpl = g_strdup_printf("%s/qemu-qte-fb-%.12s.img",
                               g_get_tmp_dir(), hash);
        g_free(hash);
        fd = open(tmpl, O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600);
        creator = fd >= 0;
        if (fd < 0 && errno != EEXIST) {
            g_free(tmpl);
            return false;
        }
        if (!creator) {
            fd = open(tmpl, O_RDWR | O_CLOEXEC);
            if (fd < 0) {
                g_free(tmpl);
                return false;
            }
            qte_fb_backing_attacher = true;
        }
    }
    if (fd < 0) {
        tmpl = g_strdup_printf("%s/qemu-qte-fb-XXXXXX",
                               g_get_tmp_dir());
        fd = mkstemp(tmpl);
        if (fd < 0) {
            g_free(tmpl);
            return false;
        }
        creator = true;
    }
    /* Slack rows past the active geometry: QtPalmtop windows can be
     * taller than the screen (rmanager's is 265 px on a 240 px panel)
     * and Qt2's raster driver paints them without clipping; on the
     * real device those writes land in fb memory slack.  Give the
     * backing file (and the smem_len the client mmaps) the same slack
     * so an out-of-range paint cannot fault.  Grow only: shrinking
     * could SIGBUS the owner's live mapping. */
    {
        off_t need = (off_t)qte_fb_mem + 256 * qte_fb_line;
        struct stat st;

        if (fstat(fd, &st) != 0 || st.st_size < need) {
            if (ftruncate(fd, need) < 0) {
                int e = errno;
                close(fd);
                if (creator) {
                    unlink(tmpl);
                }
                g_free(tmpl);
                errno = e;
                return false;
            }
        }
    }
    /* Bytes the guest has not painted yet must still read alpha=1
     * (before any QTE_FB_PATTERN pre-fill, which is opaque anyway).
     * Only the creator clears: an attacher must not wipe the live
     * screen the owner is showing. */
    if (creator) {
        qte_fb_alpha_fill(tmpl, 0, qte_fb_mem + 256 * qte_fb_line);
    }
    /* QTE_FB_PATTERN=1: pre-fill with opaque magenta so dumps can
     * distinguish "painted black" from "never painted" (a zeroed
     * 32bpp pixel is transparent black). */
    if (creator && g_getenv("QTE_FB_PATTERN")) {
        uint32_t pat = 0xFFFF00FF;
        uint8_t buf[4096];

        for (unsigned i = 0; i < sizeof(buf); i += 4) {
            QTE_PUT32(buf + i, pat);
        }
        ssize_t left = qte_fb_mem;
        uint8_t *p = buf;

        while (left > 0) {
            ssize_t n = left < (ssize_t)sizeof(buf) ? left
                                                    : (ssize_t)sizeof(buf);
            if (write(fd, p, n) != n) {
                break;
            }
            left -= n;
        }
    }
    close(fd);

    qte_lock();
    if (!qte_atexit_done) {
        qte_atexit_done = true;
        atexit(qte_server_preexit);
    }
    qte_fb_backing = tmpl; /* ownership transferred */
    qte_unlock();

    /* QEMU_QTE_GUI=1: show the emulated screen in a Qt window and
     * forward its mouse/keyboard input to the client (qte-gui.cpp;
     * a no-op unless the build linked Qt).  Only the backing's
     * creator shows it: an attacher (a spawned guest child sharing
     * the instance's screen) must not open a second window or fight
     * over input. */
    const char *gui = g_getenv("QEMU_QTE_GUI");

    if (creator && gui && gui[0] && strcmp(gui, "0") != 0) {
        qte_gui_start(qte_fb_backing, qte_fb_w, qte_fb_h);
    }
    return true;
}

int qte_server_fb_open(int flags, mode_t mode)
{
    /* qte_server_active() covers both variants: the in-process server
     * server (qte_active) and QTE_QWS_MODE=off, where the guest's
     * real server (qpe -qws) opens /dev/fb0 for its display. */
    if (!qte_server_active() || !qte_server_enabled()) {
        return -1;
    }
    if (!qte_fb_backing_ensure()) {
        return -1;
    }

    int fd = open(qte_fb_backing, flags, mode);
    if (fd < 0) {
        return -1;
    }
    fprintf(stderr,
            "qemu: QTE server framebuffer: /dev/fb<digits> backed by "
            "'%s' (%dx%dx%d)\n", qte_fb_backing, qte_fb_w,
            qte_fb_h, QTE_FB_BPP);
    return fd;
}

/* Recognize fds that refer to the backing file.  Identity is checked
 * by (st_dev, st_ino) rather than by tracking fd numbers, so the
 * answer stays correct after the guest closes and reuses the fd. */
bool qte_server_fb_is(int fd)
{
    struct stat fst, bst;

    if (!qte_server_active() || !qte_server_enabled() || !qte_fb_backing) {
        return false;
    }
    if (fstat(fd, &fst) < 0) {
        return false;
    }
    if (stat(qte_fb_backing, &bst) < 0) {
        return false;
    }
    return fst.st_dev == bst.st_dev && fst.st_ino == bst.st_ino;
}

/* Fill the guest-layout variable-screen info: the current geometry,
 * 32 bpp ARGB (the device's format), no margins or timing (nothing
 * reads them on the client side; the values mirror a plausible
 * packed-pixel panel). */
static void qte_fb_fill_var(void *buf)
{
    qte_fb_var_screeninfo v;

    memset(&v, 0, sizeof(v));
    v.xres = qte_fb_w;
    v.yres = qte_fb_h;
    v.xres_virtual = qte_fb_w;
    v.yres_virtual = qte_fb_h;
    v.xoffset = 0;
    v.yoffset = 0;
    v.bits_per_pixel = QTE_FB_BPP;
    v.grayscale = 0;
    /* ARGB: pixels are 0xAARRGGBB (Qt2 stores QRgb directly). */
    v.red.offset = 16;   v.red.length = 8;
    v.green.offset = 8;  v.green.length = 8;
    v.blue.offset = 0;   v.blue.length = 8;
    v.transp.offset = 0; v.transp.length = 0;
    v.nonstd = 0;
    v.activate = 0;
    v.height = 0;
    v.width = 0;
    v.pixclock = 0;
    memcpy(buf, &v, sizeof(v));
}

/* Fill the guest-layout fixed-screen info.  line_length and smem_len
 * are the two fields the Qt client actually consumes. */
static void qte_fb_fill_fix(void *buf)
{
    qte_fb_fix_screeninfo f;

    memset(&f, 0, sizeof(f));
    memcpy(f.id, "QEMU QTE FB", 11);
    f.smem_start = 0;
    f.smem_len = qte_fb_mem + 256 * qte_fb_line; /* incl. slack */
    f.type = 0;            /* FB_TYPE_PACKED_PIXELS */
    f.type_aux = 0;
    f.visual = 2;          /* FB_VISUAL_TRUECOLOR */
    f.xpanstep = 0;
    f.ypanstep = 0;
    f.ywrapstep = 0;
    f.line_length = qte_fb_line;
    f.mmio_start = 0;
    f.mmio_len = 0;
    f.accel = 0;
    memcpy(buf, &f, sizeof(f));
}

/* Resize the emulated framebuffer, driven by the host Qt GUI window
 * (resizable since the window stopped being fixed-size).  The active
 * geometry, the ioctl answers and the MaxWindowRect notifications
 * follow; the backing file only ever grows, because the guest holds an
 * mmap of the geometry it opened at and shrinking the file under it
 * would SIGBUS the guest.  Called from the GUI thread. */
void qte_server_fb_resize(int width, int height)
{
    if (width < 64 || height < 48 || width > 4096 || height > 4096) {
        return;
    }
    if (qte_compat_mode() != QTE_COMPAT_LIVE) {
        /* PIN/FREEZE: the window may grow freely and the GUI
         * stretches the fb image over it, but the guest keeps the
         * geometry it launched at and gets no resize notification. */
        return;
    }
    qte_lock();
    if (width == qte_fb_w && height == qte_fb_h) {
        qte_unlock();
        return;
    }
    qte_fb_w = width;
    qte_fb_h = height;
    qte_fb_line = width * QTE_FB_BPP / 8;
    qte_fb_mem = qte_fb_line * height;
    unsigned seq = ++qte_fb_resize_seq;
    qte_unlock();

    /* Grow the backing file to cover the new geometry. */
    if (qte_fb_backing) {
        struct stat fst;

        if (stat(qte_fb_backing, &fst) == 0 &&
            fst.st_size < qte_fb_mem + 256 * qte_fb_line) {
            int fd = open(qte_fb_backing, O_RDWR);

            if (fd >= 0) {
                off_t old_size = fst.st_size;
                int new_size = qte_fb_mem + 256 * qte_fb_line;

                if (ftruncate(fd, new_size) < 0) {
                    /* The guest keeps its old mapping; the active
                     * geometry may outrun the file until the next
                     * growth succeeds. */
                    fprintf(stderr, "qemu: QTE server: fb grow failed: %s\n",
                            strerror(errno));
                } else {
                    /* The grown range must also read alpha=1. */
                    qte_fb_alpha_fill(qte_fb_backing, old_size,
                                      new_size - old_size);
                }
                close(fd);
            }
        }
    }
    fprintf(stderr,
            "qemu: QTE server: framebuffer resized to %dx%d (stride %d, "
            "notify seq %u)\n", width, height, qte_fb_line, seq);
}

/* Current geometry for the GUI (display + input mapping). */
bool qte_server_fb_geometry(int *width, int *height, int *line_len)
{
    qte_lock();
    if (width) {
        *width = qte_fb_w;
    }
    if (height) {
        *height = qte_fb_h;
    }
    if (line_len) {
        *line_len = qte_fb_line;
    }
    qte_unlock();
    return true;
}

size_t qte_server_fb_ioctl_bufsize(unsigned long cmd)
{
    switch (cmd) {
    case QTE_FBIOGET_VSCREENINFO:
        return sizeof(qte_fb_var_screeninfo);
    case QTE_FBIOGET_FSCREENINFO:
        return sizeof(qte_fb_fix_screeninfo);
    default:
        return 0;
    }
}

bool qte_server_fb_ioctl(unsigned long cmd, void *buf)
{
    switch (cmd) {
    case QTE_FBIOGET_VSCREENINFO:
        qte_fb_fill_var(buf);
        return true;
    case QTE_FBIOGET_FSCREENINFO:
        qte_fb_fill_fix(buf);
        return true;
    default:
        /* Anything else on the emulated device (FBIOPUT_VSCREENINFO,
         * pan/blank, FBIOGETCMAP at 16 bpp which never comes, ...):
         * accept silently. */
        return true;
    }
}

/* ------------------------------------------------------------------ */
/* Emulated OSS audio device (/dev/dsp, /dev/dsp<digits>)              */
/* ------------------------------------------------------------------ */

/* The device's media libraries (libplayer, librecorder, libTTS, ...)
 * talk to the vendor kernel's OSS layer through /dev/dsp and
 * /dev/dsp0; with no such node they fail their open retries and spam
 * "/dev/dsp: No such file or directory".  Emulate the node as a
 * silent sink: writes go to the host's /dev/null, reads see EOF,
 * and the SNDCTL_DSP_* ioctls are answered with plausible values so
 * the audio stacks initialize and "play" silence. */

bool qte_dsp_path(const char *path)
{
    if (strncmp(path, "/dev/dsp", 8) != 0) {
        return false;
    }
    for (const char *p = path + 8; *p; p++) {
        if (*p < '0' || *p > '9') {
            return false;
        }
    }
    return true;
}

int qte_dsp_open(int flags, mode_t mode)
{
    (void)mode;
    if (!qte_server_active() || !qte_server_enabled()) {
        return -1;
    }
    int fd = open("/dev/null", flags, 0);

    if (fd < 0) {
        return -1;
    }
    if (qte_debug()) {
        fprintf(stderr, "qemu: QTE: /dev/dsp emulated as a silent sink (fd %d, flags 0x%x)\n",
                fd, flags);
    }
    return fd;
}

/* Recognize fds that refer to the silent sink by (st_dev, st_ino),
 * the same identity scheme qte_server_fb_is() uses, so the answer
 * stays correct across fd reuse. */
bool qte_dsp_is(int fd)
{
    struct stat fst, bst;

    if (!qte_server_enabled()) {
        return false;
    }
    if (fstat(fd, &fst) < 0 || stat("/dev/null", &bst) < 0) {
        return false;
    }
    return fst.st_dev == bst.st_dev && fst.st_ino == bst.st_ino;
}

/* SNDCTL_DSP_* ioctl numbers, from include/linux/soundcard.h
 * (_SIOWR/_SIOR/_SIOW encodings of 'P' = 0x50). */
#define QTE_DSP_RESET       0x5000
#define QTE_DSP_SYNC        0x5001
#define QTE_DSP_SPEED       0xC0045002
#define QTE_DSP_STEREO      0xC0045003
#define QTE_DSP_GETBLKSIZE  0xC0045004
#define QTE_DSP_SETFMT      0xC0045005
#define QTE_DSP_CHANNELS    0xC0045006
#define QTE_DSP_POST        0x5008
#define QTE_DSP_SUBDIVIDE   0xC0045009
#define QTE_DSP_SETFRAG     0xC004500A
#define QTE_DSP_GETFMTS     0x8004500B
#define QTE_DSP_GETOSPACE   0x8010500C
#define QTE_DSP_GETISPACE   0x8010500D
#define QTE_DSP_NONBLOCK    0x500E
#define QTE_DSP_GETCAPS     0x8004500F
#define QTE_DSP_GETTRIGGER  0x80045010
#define QTE_DSP_SETTRIGGER  0x40045010
#define QTE_DSP_GETIPTR     0x800C5011
#define QTE_DSP_GETOPTR     0x800C5012
#define QTE_DSP_SETSYNCRO   0x5015
#define QTE_DSP_SETDUPLEX   0x5016
#define QTE_DSP_GETODELAY   0x80045017

size_t qte_dsp_ioctl_bufsize(unsigned long cmd)
{
    switch (cmd) {
    case QTE_DSP_SPEED:
    case QTE_DSP_STEREO:
    case QTE_DSP_GETBLKSIZE:
    case QTE_DSP_SETFMT:
    case QTE_DSP_CHANNELS:
    case QTE_DSP_SUBDIVIDE:
    case QTE_DSP_SETFRAG:
    case QTE_DSP_GETFMTS:
    case QTE_DSP_GETCAPS:
    case QTE_DSP_GETTRIGGER:
    case QTE_DSP_GETODELAY:
        return sizeof(int);
    case QTE_DSP_GETOSPACE:
    case QTE_DSP_GETISPACE:
        return 16;  /* audio_buf_info */
    case QTE_DSP_GETIPTR:
    case QTE_DSP_GETOPTR:
        return 12;  /* count_info */
    default:
        return 0;
    }
}

bool qte_dsp_ioctl(unsigned long cmd, void *buf)
{
    int *i = buf;

    if (qte_debug()) {
        fprintf(stderr, "qemu: QTE: dsp ioctl 0x%08lx%s\n", cmd,
                qte_dsp_ioctl_bufsize(cmd) ? " (buf)" : "");
    }
    switch (cmd) {
    /* fire-and-forget controls and format/rate negotiation: the
     * sink accepts anything, echoing the request back where the
     * protocol returns it. */
    case QTE_DSP_RESET:
    case QTE_DSP_SYNC:
    case QTE_DSP_POST:
    case QTE_DSP_NONBLOCK:
    case QTE_DSP_SETSYNCRO:
    case QTE_DSP_SETDUPLEX:
    case QTE_DSP_SETTRIGGER:
    case QTE_DSP_STEREO:
    case QTE_DSP_CHANNELS:
    case QTE_DSP_SUBDIVIDE:
    case QTE_DSP_SETFRAG:
    case QTE_DSP_SETFMT:
        return true;
    case QTE_DSP_SPEED:
        if (i) {
            if (*i < 8000) {
                *i = 8000;
            } else if (*i > 48000) {
                *i = 48000;
            }
        }
        return true;
    case QTE_DSP_GETBLKSIZE:
        if (i) {
            *i = 1024;
        }
        return true;
    case QTE_DSP_GETFMTS:
        if (i) {
            /* AFMT_S8 | AFMT_S16_LE */
            *i = 0x00000050;
        }
        return true;
    case QTE_DSP_GETOSPACE:
    case QTE_DSP_GETISPACE:
        if (buf) {
            int *a = buf;  /* audio_buf_info */

            a[0] = 16;        /* fragments available */
            a[1] = 16;        /* fragstotal */
            a[2] = 4096;      /* fragsize */
            a[3] = 16 * 4096; /* bytes available */
        }
        return true;
    case QTE_DSP_GETCAPS:
    case QTE_DSP_GETTRIGGER:
    case QTE_DSP_GETODELAY:
        if (i) {
            *i = 0;
        }
        return true;
    case QTE_DSP_GETIPTR:
    case QTE_DSP_GETOPTR:
        if (buf) {
            memset(buf, 0, 12); /* count_info: bytes, blocks, ptr */
        }
        return true;
    default:
        if (qte_debug()) {
            fprintf(stderr, "qemu: QTE: dsp ioctl 0x%08lx NOT handled\n",
                    cmd);
        }
        return false;
    }
}
/* ------------------------------------------------------------------ */
/* Qt GUI fallbacks                                                    */
/* ------------------------------------------------------------------ */

/* Weak no-ops for the Qt GUI hooks: when the build links Qt, the
 * strong definitions in qte-gui.cpp override these. */
__attribute__((weak)) void qte_gui_start(const char *fb_path, int width,
                                         int height)
{
    (void)fb_path;
    (void)width;
    (void)height;
}

__attribute__((weak)) void qte_gui_stop(void)
{
}
