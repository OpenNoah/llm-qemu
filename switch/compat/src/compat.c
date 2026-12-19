/*
 * compat.c — POSIX shims for the Switch (libnx) target
 *
 * Division of labor on this target:
 *
 *   libnx (linked as -lnx, its include/ ahead of everything) provides
 *   the real thing: the BSD socket stack (socket/bind/listen/accept/
 *   connect/send/recv/sendmsg/recvmsg/setsockopt/getaddrinfo/...),
 *   poll()/select() (over the bsd service), fcntl()/ioctl(), and the
 *   netdb/inet headers. The app calls socketInitializeDefault() before
 *   anything else; socket fds are newlib handles wired into the device
 *   layer, so read()/write()/close() work on them too.
 *
 *   newlib provides: stdio, opendir/readdir, stat, fork-adjacent bits,
 *   clock_gettime/nanosleep, pthreads (hooked to libnx's svc threads).
 *
 *   This library provides what neither has:
 *     - pipe(): no pipe service exists; emulated with a TCP loopback
 *       pair (real libnx socket fds, so libnx's poll() sees them —
 *       glib's main-context wakeup pipe and QEMU's event-notifier pipe
 *       both need this)
 *     - mmap family: aligned heap allocation (flat RWX address space)
 *     - sysconf/getpagesize
 *     - uname/gethostname: fixed identity
 *     - ucontext: coroutines (block layer) — newlib has none
 *     - iconv: identity UTF-8/ASCII converter (glib requires it)
 *     - termios: types + failing stubs (no terminals here)
 *     - readv/writev/preadv/pwritev/pread/pwrite: lseek+rw loops
 *     - process/user stubs glib links in (getuid family, getpwnam*,
 *       execv*, waitpid, pthread_getname_np, pthread_sigmask)
 *     - sigaction/nftw/creat/shm_open/shm_unlink declared-but-missing
 *     - sysmacros major/minor
 *
 * Copyright (c) 2026 OpenNoah
 * SPDX-License-Identifier: MIT
 */

#include <stdlib.h>
#include <string.h>
#include <malloc.h>
#include <errno.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>
#include <sys/unistd.h>
#include <sys/types.h>
#include <fcntl.h>
#include <pwd.h>

/* libnx's socket stack (real; the app initializes it at startup) */
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include <sys/mman.h>
#include <sys/uio.h>
#include <sys/termios.h>
#include <sys/sysmacros.h>
#include <sys/resource.h>
#include <netdb.h>
#include <signal.h>
#include <dirent.h>
#include <ftw.h>
#include <pthread.h>
#include <iconv.h>
#include <strings.h>

#include <nx-compat.h>

/* ------------------------------------------------------------------ */
/* pipe() — TCP loopback pair                                          */
/*                                                                     */
/* No pipe service on Switch homebrew. glib's main-context wakeup pipe */
/* and QEMU's event notifier (CONFIG_EVENTFD is off, so it takes the  */
/* g_unix_open_pipe path) both need pipe(). Emulate it with a          */
/* loopback TCP connection: fds[1] is the client end (writes arrive    */
/* at fds[0], the accepted server end). The fds are real libnx socket */
/* fds, so libnx's poll()/select()/fcntl() handle them — wakeup        */
/* notifications actually wake the main loop.                          */
/* ------------------------------------------------------------------ */

int pipe(int fds[2])
{
    struct sockaddr_in addr;
    socklen_t addrlen = sizeof(addr);
    int srv, cli, acc;

    if (fds == NULL) {
        errno = EFAULT;
        return -1;
    }

    srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) {
        return -1;
    }

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = 0;                              /* ephemeral */
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
        listen(srv, 1) < 0 ||
        getsockname(srv, (struct sockaddr *)&addr, &addrlen) < 0) {
        close(srv);
        return -1;
    }

    cli = socket(AF_INET, SOCK_STREAM, 0);
    if (cli < 0) {
        close(srv);
        return -1;
    }
    if (connect(cli, (struct sockaddr *)&addr, addrlen) < 0) {
        close(srv);
        close(cli);
        return -1;
    }

    acc = accept(srv, NULL, NULL);
    close(srv);                                     /* done with it */
    if (acc < 0) {
        close(cli);
        return -1;
    }

    fds[0] = acc;   /* read end */
    fds[1] = cli;   /* write end */
    return 0;
}

int pipe2(int fds[2], int flags)
{
    (void)flags;
    return pipe(fds);
}

/* ------------------------------------------------------------------ */
/* mmap family                                                         */
/*                                                                     */
/* Flat RWX address space: mmap is aligned heap allocation, munmap     */
/* frees (tracked in a small table), mprotect/msync/madvise succeed    */
/* as no-ops.                                                          */
/* ------------------------------------------------------------------ */

#define COMPAT_MMAP_MAX 512

static struct {
    void *ptr;
    size_t size;
} compat_mmap_table[COMPAT_MMAP_MAX];
static int compat_mmap_count;

void *mmap(void *addr, size_t length, int prot, int flags, int fd,
           off_t offset)
{
    void *p;

    (void)addr;
    (void)prot;
    (void)flags;
    (void)fd;
    (void)offset;

    if (length == 0) {
        errno = EINVAL;
        return MAP_FAILED;
    }

    p = memalign(NX_COMPAT_PAGESIZE, length);
    if (p == NULL) {
        return MAP_FAILED;
    }
    memset(p, 0, length);

    if (compat_mmap_count >= COMPAT_MMAP_MAX) {
        free(p);
        errno = ENOMEM;
        return MAP_FAILED;
    }
    compat_mmap_table[compat_mmap_count].ptr = p;
    compat_mmap_table[compat_mmap_count].size = length;
    compat_mmap_count++;

    return p;
}

void *mmap64(void *addr, size_t length, int prot, int flags, int fd,
             off64_t offset)
{
    return mmap(addr, length, prot, flags, fd, (off_t)offset);
}

int munmap(void *addr, size_t length)
{
    int i;

    (void)length;
    for (i = 0; i < compat_mmap_count; i++) {
        if (compat_mmap_table[i].ptr == addr) {
            free(addr);
            compat_mmap_table[i] =
                compat_mmap_table[--compat_mmap_count];
            return 0;
        }
    }
    errno = EINVAL;
    return -1;
}

int mprotect(void *addr, size_t len, int prot)
{
    (void)addr;
    (void)len;
    (void)prot;
    return 0; /* RWX anyway */
}

int msync(void *addr, size_t length, int flags)
{
    (void)addr;
    (void)length;
    (void)flags;
    return 0;
}

int madvise(void *addr, size_t length, int advice)
{
    (void)addr;
    (void)length;
    (void)advice;
    return 0;
}

/* ------------------------------------------------------------------ */
/* vectored I/O                                                        */
/*                                                                     */
/* Not in newlib or libnx; implement over read/write (which work on    */
/* every fd type here, sockets included via the device layer).         */
/* ------------------------------------------------------------------ */

static ssize_t compat_iov_rw(int fd, const struct iovec *iov, int iovcnt,
                             off_t offset, bool is_write)
{
    ssize_t total = 0;
    int i;

    if (offset >= 0) {
        if (lseek(fd, offset, SEEK_SET) == -1) {
            return -1;
        }
    }
    for (i = 0; i < iovcnt; i++) {
        size_t done = 0;
        while (done < iov[i].iov_len) {
            ssize_t n = is_write
                ? write(fd, (char *)iov[i].iov_base + done,
                        iov[i].iov_len - done)
                : read(fd, (char *)iov[i].iov_base + done,
                       iov[i].iov_len - done);
            if (n < 0) {
                if (errno == EINTR && total > 0) {
                    break; /* partial success, stop on interrupt */
                }
                return total > 0 ? total : -1;
            }
            if (n == 0) {
                break; /* EOF */
            }
            done += (size_t)n;
            total += n;
        }
        if (done < iov[i].iov_len) {
            break; /* EOF or interrupt mid-vector */
        }
    }
    return total;
}

ssize_t readv(int fd, const struct iovec *iov, int iovcnt)
{
    return compat_iov_rw(fd, iov, iovcnt, -1, false);
}

ssize_t writev(int fd, const struct iovec *iov, int iovcnt)
{
    return compat_iov_rw(fd, iov, iovcnt, -1, true);
}

ssize_t preadv(int fd, const struct iovec *iov, int iovcnt, off_t offset)
{
    return compat_iov_rw(fd, iov, iovcnt, offset, false);
}

ssize_t pwritev(int fd, const struct iovec *iov, int iovcnt, off_t offset)
{
    return compat_iov_rw(fd, iov, iovcnt, offset, true);
}

/* pread/pwrite: declared by newlib but not implemented; lseek + rw. */
ssize_t pread(int fd, void *buf, size_t n, off_t offset)
{
    if (lseek(fd, offset, SEEK_SET) == -1) {
        return -1;
    }
    return read(fd, buf, n);
}

ssize_t pwrite(int fd, const void *buf, size_t n, off_t offset)
{
    if (lseek(fd, offset, SEEK_SET) == -1) {
        return -1;
    }
    return write(fd, buf, n);
}

/* ------------------------------------------------------------------ */
/* iconv                                                               */
/*                                                                     */
/* newlib declares iconv() but never implements it; glib requires an   */
/* iconv dependency (gconvert.c). Provide an identity converter that   */
/* accepts UTF-8/ASCII as both source and target — enough for QEMU's   */
/* glib string handling. Anything else fails at iconv_open() so        */
/* callers take their error paths.                                     */
/* ------------------------------------------------------------------ */

static bool compat_iconv_charset_ok(const char *cs)
{
    static const char *ok[] = {
        "UTF-8", "UTF8", "CP65001", "ASCII", "US-ASCII", "ANSI_X3.4-1968",
        "ISO646.US", "ISO-8859-1", "ISO8859-1", "LATIN1",
    };
    size_t i;
    for (i = 0; i < sizeof(ok) / sizeof(ok[0]); i++) {
        if (strcasecmp(cs, ok[i]) == 0) {
            return true;
        }
    }
    return false;
}

iconv_t iconv_open(const char *tocode, const char *fromcode)
{
    if (compat_iconv_charset_ok(tocode) &&
        compat_iconv_charset_ok(fromcode)) {
        return (iconv_t)1; /* any non-null, non-(iconv_t)-1 descriptor */
    }
    errno = EINVAL;
    return (iconv_t)-1;
}

size_t iconv(iconv_t cd, char **inbuf, size_t *inbytesleft,
             char **outbuf, size_t *outbytesleft)
{
    size_t n;

    (void)cd;
    if (inbuf == NULL || inbytesleft == NULL ||
        outbuf == NULL || outbytesleft == NULL) {
        errno = EINVAL;
        return (size_t)-1;
    }
    n = (*inbytesleft < *outbytesleft) ? *inbytesleft : *outbytesleft;
    if (n > 0) {
        memcpy(*outbuf, *inbuf, n);
        *outbuf += n;
        *inbuf += n;
        *outbytesleft -= n;
        *inbytesleft -= n;
    }
    return 0;
}

int iconv_close(iconv_t cd)
{
    (void)cd;
    return 0;
}

/* ------------------------------------------------------------------ */
/* uname                                                               */
/*                                                                     */
/* Fixed identity: Switch homebrew has no hostname service.            */
/* gethostname() comes from libnx's resolver.o.                        */
/* ------------------------------------------------------------------ */

int uname(struct utsname *buf)
{
    if (buf == NULL) {
        errno = EFAULT;
        return -1;
    }
    strcpy(buf->sysname, "Switch");
    strcpy(buf->nodename, "localhost");
    strcpy(buf->release, "1.0");
    strcpy(buf->version, "#1 nx-compat");
    strcpy(buf->machine, "aarch64");
    strcpy(buf->domainname, "(none)");
    return 0;
}

/* ------------------------------------------------------------------ */
/* process/user stubs (glib's gspawn/gutils/glib-unix link them in)    */
/* ------------------------------------------------------------------ */

uid_t getuid(void)  { return 0; }
gid_t getgid(void)  { return 0; }
uid_t geteuid(void) { return 0; }
gid_t getegid(void) { return 0; }
pid_t getppid(void) { return 1; }

struct passwd *getpwuid(uid_t uid)
{
    (void)uid;
    return NULL; /* no user database on homebrew */
}

struct passwd *getpwnam(const char *name)
{
    (void)name;
    return NULL;
}

int getpwnam_r(const char *name, struct passwd *pwd, char *buf,
               size_t buflen, struct passwd **result)
{
    (void)name; (void)pwd; (void)buf; (void)buflen;
    if (result) {
        *result = NULL;
    }
    return ENOENT;
}

int getpwuid_r(uid_t uid, struct passwd *pwd, char *buf,
               size_t buflen, struct passwd **result)
{
    (void)uid; (void)pwd; (void)buf; (void)buflen;
    if (result) {
        *result = NULL;
    }
    return ENOENT;
}

/* pthread_getname_np: GNU extension, not in newlib; glib's thread
 * naming uses it. Report "not supported". */
int pthread_getname_np(pthread_t thread, char *buf, size_t buflen)
{
    (void)thread;
    if (buf && buflen > 0) {
        buf[0] = '\0';
    }
    errno = ENOSYS;
    return -1;
}

/*
 * pthread_sigmask: not in newlib; glib's main loop uses it around
 * signal-mask sections. The app is single-threaded and drives no
 * signal-based wakeups — a no-op that reports success is enough.
 */
int pthread_sigmask(int how, const sigset_t *set, sigset_t *oldset)
{
    (void)how;
    (void)set;
    if (oldset) {
        memset(oldset, 0, sizeof(*oldset));
    }
    return 0;
}

pid_t waitpid(pid_t pid, int *status, int options)
{
    (void)pid; (void)options;
    if (status) {
        *status = 0;
    }
    errno = ECHILD;
    return -1;
}

int execv(const char *path, char *const argv[])
{
    (void)path; (void)argv;
    errno = ENOEXEC;
    return -1;
}

int execve(const char *path, char *const argv[], char *const envp[])
{
    (void)path; (void)argv; (void)envp;
    errno = ENOEXEC;
    return -1;
}

int execvp(const char *file, char *const argv[])
{
    (void)file; (void)argv;
    errno = ENOEXEC;
    return -1;
}

int creat(const char *path, mode_t mode)
{
    return open(path, O_CREAT | O_TRUNC | O_WRONLY, mode);
}

/*
 * sigaction: declared by newlib but not implemented. glib's main loop
 * uses it for child/signal watch setup; the Switch app spawns no
 * children and QEMU's wakeups go through the event notifier (pipe),
 * not signals — a no-op that reports success is enough.
 */
int sigaction(int sig, const struct sigaction *act, struct sigaction *oldact)
{
    (void)sig;
    (void)act;
    if (oldact) {
        memset(oldact, 0, sizeof(*oldact));
    }
    return 0;
}

/*
 * nftw: declared by newlib's ftw.h but not implemented; glib's test
 * utilities use it for temp-dir cleanup. Nothing walks here.
 */
int nftw(const char *dirpath,
         int (*fn)(const char *, const struct stat *, int, struct FTW *),
         int nopenfd, int flags)
{
    (void)dirpath;
    (void)fn;
    (void)nopenfd;
    (void)flags;
    return 0;
}

/* POSIX shared memory: not available; fail cleanly. */
int shm_open(const char *name, int oflag, ...)
{
    (void)name; (void)oflag;
    errno = ENOSYS;
    return -1;
}

int shm_unlink(const char *name)
{
    (void)name;
    errno = ENOSYS;
    return -1;
}

/*
 * termios: libnx/newlib have no terminal layer (sys/termios.h is this
 * port's); chardev-stdio/char-serial compile against the types and
 * fail cleanly here (the app uses a telnet serial, not a terminal).
 */
int tcgetattr(int fd, struct termios *termios_p)
{
    (void)fd;
    (void)termios_p;
    errno = ENOTTY;
    return -1;
}

int tcsetattr(int fd, int optional_actions, const struct termios *termios_p)
{
    (void)fd;
    (void)optional_actions;
    (void)termios_p;
    errno = ENOTTY;
    return -1;
}

int tcflow(int fd, int action)
{
    (void)fd;
    (void)action;
    errno = ENOTTY;
    return -1;
}

int tcdrain(int fd)
{
    (void)fd;
    errno = ENOTTY;
    return -1;
}

int tcsendbreak(int fd, int duration)
{
    (void)fd;
    (void)duration;
    errno = ENOTTY;
    return -1;
}

speed_t cfgetispeed(const struct termios *termios_p)
{
    return termios_p ? termios_p->c_ispeed : 0;
}

speed_t cfgetospeed(const struct termios *termios_p)
{
    return termios_p ? termios_p->c_ospeed : 0;
}

int cfsetispeed(struct termios *termios_p, speed_t speed)
{
    if (termios_p) {
        termios_p->c_ispeed = speed;
    }
    return 0;
}

int cfsetospeed(struct termios *termios_p, speed_t speed)
{
    if (termios_p) {
        termios_p->c_ospeed = speed;
    }
    return 0;
}

void cfmakeraw(struct termios *termios_p)
{
    if (!termios_p) {
        return;
    }
    termios_p->c_iflag &= (tcflag_t)~(IGNBRK | BRKINT | PARMRK | ISTRIP
                                      | INLCR | IGNCR | ICRNL | IXON);
    termios_p->c_oflag &= (tcflag_t)~OPOST;
    termios_p->c_lflag &= (tcflag_t)~(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
    termios_p->c_cflag &= (tcflag_t)~(CSIZE | PARENB);
    termios_p->c_cflag |= CS8;
}

/*
 * Misc declared-but-missing bits:
 *   pthread_kill — newlib lacks it; the app is single-threaded and
 *                  never signals other threads (no-op).
 *   dirfd        — newlib's DIR does not expose the fd; fail.
 *   fdopendir    — same; fail (dev-mtp's directory scan errors out).
 *   getrusage    — zero the structure and report success.
 *   daemon       — the app never daemonizes; fail.
 */
int pthread_kill(pthread_t thread, int sig)
{
    (void)thread;
    (void)sig;
    return 0;
}

int dirfd(DIR *dir)
{
    (void)dir;
    errno = EBADF;
    return -1;
}

DIR *fdopendir(int fd)
{
    (void)fd;
    errno = EBADF;
    return NULL;
}

int getrusage(int who, struct rusage *usage)
{
    (void)who;
    if (usage) {
        memset(usage, 0, sizeof(*usage));
    }
    return 0;
}

int daemon(int nochdir, int noclose)
{
    (void)nochdir;
    (void)noclose;
    errno = ENOSYS;
    return -1;
}

/* ------------------------------------------------------------------ */
/* sysconf / getpagesize                                               */
/* ------------------------------------------------------------------ */

long sysconf(int name)
{
    switch (name) {
    case _SC_PAGESIZE:
        return NX_COMPAT_PAGESIZE;
    case _SC_NPROCESSORS_ONLN:
    case _SC_NPROCESSORS_CONF:
        return 4; /* Switch: 4x Cortex-A57 */
    case _SC_THREAD_STACK_MIN:
        return 16384;
    case _SC_HOST_NAME_MAX:
        return 255;
    case _SC_PHYS_PAGES:
    case _SC_AVPHYS_PAGES:
        return -1; /* unknown — callers fall back */
    default:
        return -1;
    }
}

int getpagesize(void)
{
    return NX_COMPAT_PAGESIZE;
}