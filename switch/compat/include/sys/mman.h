/*
 * sys/mman.h for the Nintendo Switch (libnx) target
 *
 * newlib (devkitA64 aarch64-none-elf) ships no mmap(2). QEMU needs it
 * for coroutine stacks (qemu_alloc_stack) and possibly RAM regions;
 * src/mmap-shim.c implements it as aligned heap allocation (Switch
 * homebrew runs in a flat address space with RWX memory anyway, so the
 * protection flags are accepted and ignored, and unmapping frees).
 *
 * Copyright (c) 2026 OpenNoah
 * SPDX-License-Identifier: MIT
 */

#ifndef _NX_COMPAT_SYS_MMAN_H
#define _NX_COMPAT_SYS_MMAN_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

/* newlib has off_t (64-bit on aarch64) but no off64_t. */
#ifndef _NX_COMPAT_OFF64
#define _NX_COMPAT_OFF64
typedef off_t off64_t;
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define PROT_NONE   0x0
#define PROT_READ   0x1
#define PROT_WRITE  0x2
#define PROT_EXEC   0x4

#define MAP_SHARED    0x01
#define MAP_PRIVATE   0x02
#define MAP_FIXED     0x10
#define MAP_ANON      0x20
#define MAP_ANONYMOUS MAP_ANON
#define MAP_GROWSDOWN 0x200
#define MAP_STACK     0x20000
#define MAP_NORESERVE 0x4000

#define MAP_FAILED ((void *)-1)

#define MS_SYNC       0x0000
#define MS_ASYNC      0x0001

void *mmap(void *addr, size_t length, int prot, int flags, int fd,
           off_t offset);
void *mmap64(void *addr, size_t length, int prot, int flags, int fd,
             off64_t offset);
int munmap(void *addr, size_t length);
int mprotect(void *addr, size_t len, int prot);
int msync(void *addr, size_t length, int flags);
int madvise(void *addr, size_t length, int advice);

/* POSIX shared memory: not in newlib; stubs in src/compat.c fail. */
int shm_open(const char *name, int oflag, ...);
int shm_unlink(const char *name);

#ifdef __cplusplus
}
#endif

#endif /* _NX_COMPAT_SYS_MMAN_H */