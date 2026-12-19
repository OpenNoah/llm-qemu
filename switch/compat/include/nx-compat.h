/*
 * nx-compat.h — umbrella compatibility header for the Switch target
 *
 * Included from qemu/osdep.h when __SWITCH__ is defined (the libnx
 * build passes -D__SWITCH__). The include path puts libnx's include/
 * ahead of this directory, so the socket/net/poll/ioctl includes below
 * resolve to libnx's real BSD-socket headers (libnx implements the
 * whole stack; the app calls socketInitializeDefault() at startup).
 *
 * What this header adds on top:
 *
 *   - <ucontext.h>:  coroutines (block layer) + sigsetjmp/siglongjmp
 *                    mapping (newlib only defines the sig* variants
 *                    for Cygwin/RTEMS; QEMU calls sigsetjmp(buf, 0)
 *                    all over TCG and the thread layer)
 *   - <sys/mman.h>:  mmap family (compat shim: aligned heap)
 *   - <sys/uio.h>:   vectored I/O (compat shim over read/write)
 *   - <sys/termios.h>, <sys/sysmacros.h>, <sys/un.h>, <sys/utsname.h>:
 *                    not in libnx or newlib
 *   - the Linux _IOC_READ/_IOC_WRITE/_IOC_NONE names + the Linux block
 *                    and modem ioctl constants QEMU's sources reference
 *                    (libnx's sys/ioctl.h is FreeBSD-flavored: IOC_IN/
 *                    IOC_OUT, no BLK- or TIOCM- constants), plus the
 *                    POSIX ioctl() declaration (libnx implements
 *                    ioctl() but does not declare it)
 *
 * Copyright (c) 2026 OpenNoah
 * SPDX-License-Identifier: MIT
 */

#ifndef QEMU_NX_COMPAT_H
#define QEMU_NX_COMPAT_H

#include <ucontext.h>
#include <sys/mman.h>

/* libnx's stack (its include/ precedes this directory) */
#include <poll.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <sys/un.h>
#include <netdb.h>
#include <sys/ioctl.h>

/* libnx/newlib do not provide these */
#include <sys/termios.h>
#include <sys/sysmacros.h>
#include <sys/uio.h>
#include <sys/utsname.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Linux ioctl encoding names. libnx's sys/ioccom.h (pulled in by its
 * sys/ioctl.h) is FreeBSD-flavored: IOC_VOID/IOC_OUT/IOC_IN and
 * _IOC/_IO/_IOR/_IOW with that encoding, but no _IOC_NONE/_IOC_WRITE/
 * _IOC_READ. QEMU's standard-headers/linux/input.h and friends use the
 * Linux names; the values only matter for compilation here (no ioctl
 * is ever issued with them in this build).
 */
#ifndef _IOC_NONE
#define _IOC_NONE 0U
#endif
#ifndef _IOC_WRITE
#define _IOC_WRITE 1U
#endif
#ifndef _IOC_READ
#define _IOC_READ 2U
#endif

/* Linux block/modem/misc ioctl constants QEMU references (file-posix
 * probes BLKSSZGET/BLKBSZGET behind #ifdef; char-serial uses TIOCM*). */
#ifndef BLKSSZGET
#define BLKSSZGET   0x00001268
#endif
#ifndef BLKBSZGET
#define BLKBSZGET   0x00001270
#endif
#ifndef BLKSECTGET
#define BLKSECTGET  0x00001267
#endif
#ifndef BLKROGET
#define BLKROGET    0x0000125E
#endif
#ifndef TIOCMGET
#define TIOCMGET    0x00005415
#endif
#ifndef TIOCMSET
#define TIOCMSET    0x00005418
#endif
#ifndef TIOCSRS485
#define TIOCSRS485  0x0000542F
#endif
#ifndef FIOCLEX
#define FIOCLEX     0x00005451
#endif
#ifndef FIONCLEX
#define FIONCLEX    0x00005450
#endif
#ifndef FIONREAD
#define FIONREAD    0x0000541B
#endif
#ifndef FIONBIO
#define FIONBIO     0x00005421
#endif

/*
 * POSIX ioctl: libnx implements it (routing through its bsd device)
 * and declares it in sys/ioccom.h (int ioctl(int, int, ...)) — every
 * ioctl command QEMU uses fits in an int.
 */

/*
 * sysconf(3): newlib declares sysconf() in <sys/unistd.h> (pulled in by
 * <unistd.h>) with the POSIX _SC_* constants, but libc.a never
 * implements it — src/compat.c provides the function. QEMU queries
 * _SC_PAGESIZE, _SC_THREAD_STACK_MIN and a few others; the shim answers
 * those and reports -1 for everything else so callers take their
 * fallback paths.
 */

/* Page size the compat mmap() and QEMU's page accounting use. */
#define NX_COMPAT_PAGESIZE 4096

/* newlib has no getpagesize(); QEMU's qemu_real_host_page_size()
 * (osdep.h) calls it. */
int getpagesize(void);

#ifdef __cplusplus
}
#endif

#endif /* QEMU_NX_COMPAT_H */