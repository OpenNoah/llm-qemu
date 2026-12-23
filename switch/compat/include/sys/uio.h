/*
 * sys/uio.h for the Nintendo Switch (libnx) target
 *
 * newlib ships no sys/uio.h. libnx provides struct iovec via
 * sys/_iovec.h (pulled in by its sys/socket.h); this header adds the
 * vectored-I/O functions neither libnx nor newlib implements
 * (src/compat.c provides them over read/write).
 *
 * Copyright (c) 2026 OpenNoah
 * SPDX-License-Identifier: MIT
 */

#ifndef _NX_COMPAT_SYS_UIO_H
#define _NX_COMPAT_SYS_UIO_H

#include <stddef.h>
#include <sys/types.h>

/* struct iovec (libnx) */
#include <sys/_iovec.h>

#ifdef __cplusplus
extern "C" {
#endif

ssize_t readv(int fd, const struct iovec *iov, int iovcnt);
ssize_t writev(int fd, const struct iovec *iov, int iovcnt);
ssize_t preadv(int fd, const struct iovec *iov, int iovcnt, off_t offset);
ssize_t pwritev(int fd, const struct iovec *iov, int iovcnt, off_t offset);
ssize_t pread(int fd, void *buf, size_t n, off_t offset);
ssize_t pwrite(int fd, const void *buf, size_t n, off_t offset);

#ifdef __cplusplus
}
#endif

#endif /* _NX_COMPAT_SYS_UIO_H */