/*
 * config-host.h — hand-written for the Nintendo Switch (libnx) target
 *
 * The host meson build generates this from hundreds of configure
 * checks; the curated Switch build (switch/app/Makefile) supplies it
 * directly. Rules:
 *
 *   - CONFIG_POSIX stays defined (generic posix code paths), but
 *     qemu/osdep.h routes to system/os-switch.h instead of
 *     os-posix.h (newlib has no socket/net headers) — same pattern as
 *     the Emscripten port.
 *   - CONFIG_LINUX and every Linux-only feature stays undefined.
 *   - No display/audio/net/migration backends: the NX-native ones in
 *     switch/app/ are the only ones.
 *   - Feature macros that newlib does not implement are only defined
 *     when switch/compat provides them (poll, mmap, iconv, readv/
 *     writev/preadv/pwritev, sysconf, ucontext, memalign...).
 *   - -D__thread= is passed on the command line (see switch/README.md):
 *     single-threaded app, __thread is a no-op keyword.
 *
 * Regenerate nothing from the host build — this file is the source of
 * truth for the Switch target.
 */

#pragma once

/* --- base ------------------------------------------------------------ */

#define CONFIG_ATTR
/* CONFIG_COROUTINE_POOL deliberately NOT defined: the coroutine pool
 * locks a bare BSS-static QemuMutex (global_pool_lock) that is never
 * qemu_mutex_init()'d; qemu_mutex_lock_impl() asserts
 * mutex->initialized, which faults the app inside
 * monitor_init_globals() on the first coroutine creation. The pool is
 * only a creation cache — the app is single-threaded and creates few
 * coroutines, so running without it costs nothing. */
#define CONFIG_IOVEC              /* switch/compat sys/uio.h */
#define CONFIG_MEMALIGN           /* newlib memalign() (util/memalign.c) */
#define CONFIG_PREADV             /* switch/compat shims */
#define CONFIG_PWRITEV
#define CONFIG_POSIX              /* generic posix paths; osdep.h picks
                                     system/os-switch.h for CONFIG_SWITCH */
#define CONFIG_PIXMAN             /* the display core's surface container
                                     (cross-built; ui/qemu-pixman.h picks
                                     the real pixman.h over the minimal
                                     stub when this is defined) */
#define CONFIG_REPLICATION        /* block/replication + the ReplicationMode
                                     qapi type (snapshot/stream/throttle
                                     include replication.h) */
#define CONFIG_STRCHRNUL          /* newlib provides strchrnul */
#define CONFIG_SWITCH 1

/* --- target ------------------------------------------------------------ */

#define CONFIG_TCG 1

/* --- version ------------------------------------------------------------ */

#define QEMU_VERSION "11.0.0"
#define QEMU_VERSION_MAJOR 11
#define QEMU_VERSION_MINOR 0
#define QEMU_VERSION_MICRO 0

/* --- paths (the app runs from the SD card; nothing is installed) -------- */

#define CONFIG_PREFIX "/sdmc"
#define CONFIG_BINDIR "/sdmc"
#define CONFIG_QEMU_DATADIR "/sdmc/qemu"
#define CONFIG_QEMU_CONFDIR "/sdmc/qemu"
#define CONFIG_QEMU_MODDIR "/sdmc/qemu/modules"
#define CONFIG_QEMU_LOCALSTATEDIR "/sdmc/var"
#define CONFIG_SYSCONFDIR "/sdmc/etc"

/* datadir.c builds the firmware-path list from this (trailing comma,
 * like the generated one); net.h's DEFAULT_BRIDGE_HELPER concatenates
 * CONFIG_QEMU_HELPERDIR into a string literal. */
#define CONFIG_QEMU_FIRMWAREPATH "/sdmc/qemu-firmware",
#define CONFIG_QEMU_HELPERDIR "/sdmc/libexec"

/* audio.c seeds the driver priority list with this (empty: the NX
 * audio backend registers itself; until then the noaudio backend). */
#define CONFIG_AUDIO_DRIVERS

/* tlscreds.c's default TLS priority string. */
#define CONFIG_TLS_PRIORITY "NORMAL"

/* --- block layer whitelists (empty: anything goes) ---------------------- */

#define CONFIG_BDRV_RW_WHITELIST
#define CONFIG_BDRV_RO_WHITELIST

/*
 * Everything else from the generated config-host.h is deliberately
 * absent: CONFIG_LINUX, CONFIG_EPOLL, CONFIG_EVENTFD, CONFIG_SIGNALFD,
 * CONFIG_TIMERFD, CONFIG_INOTIFY1, CONFIG_PPOLL, CONFIG_DUP3,
 * CONFIG_FALLOCATE*, CONFIG_POSIX_FALLOCATE, CONFIG_POSIX_MADVISE,
 * CONFIG_MADVISE, CONFIG_MEMFD, CONFIG_GETRANDOM, CONFIG_GETTID,
 * CONFIG_GETCPU, CONFIG_GETLOADAVG, CONFIG_CLOCK_ADJTIME,
 * CONFIG_SELINUX, CONFIG_SECRET_KEYRING, CONFIG_VNC, CONFIG_SPICE,
 * CONFIG_QT, CONFIG_X11, CONFIG_DBUS*, CONFIG_SLIRP, CONFIG_VHOST*,
 * CONFIG_TPM, CONFIG_VIRTFS, CONFIG_PLUGIN, CONFIG_REPLICATION,
 * CONFIG_PASST, CONFIG_L2TPV3, CONFIG_BLKZONED, CONFIG_TRACE_LOG,
 * CONFIG_TRACE_FILE, CONFIG_VALGRIND_H, CONFIG_QOM_CAST_DEBUG,
 * CONFIG_AVX2_OPT, CONFIG_AVX512BW_OPT, CONFIG_CMPXCHG128,
 * CONFIG_CPUID_H, CONFIG_KVM*, CONFIG_HOST_DSOSUF, CONFIG_LIBCAP_NG,
 * CONFIG_OPEN_BY_HANDLE, CONFIG_ASM_HWPROBE_H, CONFIG_GIO, CONFIG_FDT,
 * CONFIG_SMBD_COMMAND, CONFIG_TLS_PRIORITY, CONFIG_SYSMACROS,
 * CONFIG_POSIX_MEMALIGN, CONFIG_VALLOC, CONFIG_ALIGNED_MALLOC,
 * CONFIG_AUDIO_* (the NX audio backend registers itself),
 * CONFIG_DEBUG_* ...
 *
 * If a source file fails to compile because it expects one of these,
 * the fix is almost always: define it here only if switch/compat or
 * newlib really provides the feature, otherwise adapt the source with
 * an #ifdef __SWITCH__ branch (see switch/README.md).
 */