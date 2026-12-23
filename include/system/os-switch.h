/*
 * Nintendo Switch (libnx) specific declarations
 *
 * Forked from os-posix.h: newlib (devkitA64 aarch64-none-elf) has no
 * socket/net headers (sys/socket.h, netinet/*, arpa/inet.h, netdb.h,
 * sys/un.h) and no daemon/setresuid/chroot support, so everything that
 * needs them is dropped. The functions QEMU's core still calls are
 * declared here and implemented in switch/os/os-switch.c (mostly
 * no-ops — the app is a single-purpose emulator frontend, not a
 * daemon).
 *
 * CONFIG_SWITCH selects this header from qemu/osdep.h (CONFIG_POSIX
 * stays defined for the generic posix code paths, exactly like the
 * Emscripten port keeps CONFIG_POSIX while using os-wasm.h).
 *
 * Copyright (c) 2003-2008 Fabrice Bellard
 * Copyright (c) 2010 Jes Sorensen <Jes.Sorensen@redhat.com>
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

#ifndef QEMU_OS_SWITCH_H
#define QEMU_OS_SWITCH_H

#include <sys/mman.h>

#ifdef __cplusplus
extern "C" {
#endif

void os_set_line_buffering(void);
void os_setup_early_signal_handling(void);
void os_set_proc_name(const char *s);
void os_setup_signal_handling(void);
static inline int os_set_daemonize(bool d)
{
    return -1;
}
static inline bool is_daemonized(void)
{
    return false;
}
static inline void os_daemonize(void)
{
}
static inline bool os_set_runas(const char *user_id)
{
    return false;
}
static inline void os_set_chroot(const char *path)
{
}
static inline void os_setup_limits(void)
{
}
static inline void os_setup_post(void)
{
}
static inline int os_mlock(bool on_fault)
{
    return 0;
}

/**
 * qemu_alloc_stack:
 * @sz: pointer to a size_t holding the requested usable stack size
 *
 * Allocate memory that can be used as a stack, for instance for
 * coroutines (the compat mmap() is aligned heap allocation; there is
 * no guard page on this target). Aborts on failure, like g_malloc().
 * Increases *sz as needed; free with qemu_free_stack().
 */
void *qemu_alloc_stack(size_t *sz);

/**
 * qemu_free_stack:
 * @stack: stack to free
 * @sz: size of stack in bytes
 */
void qemu_free_stack(void *stack, size_t sz);

/* stdio locking: newlib provides flockfile/funlockfile. */

static inline void qemu_flockfile(FILE *f)
{
    flockfile(f);
}

static inline void qemu_funlockfile(FILE *f)
{
    funlockfile(f);
}

/*
 * Per-thread TLS setup — implemented in switch/os/os-switch.c.
 *
 * The build uses -mtp=soft: __thread accesses compile to
 * "bl __aarch64_read_tp" + tprel offset, and libnx's
 * __aarch64_read_tp returns the pointer at [tpidrro_el0 + 504] (the
 * kernel sets tpidrro_el0 to each thread's scratch area).  This shim
 * points that slot at a fresh zeroed block per thread, so every TLS
 * access lands on the thread's own copy.  Called at the top of main()
 * and from qemu_thread_start() before any start routine runs.
 */
void nx_tls_init_current_thread(void);

#ifdef __cplusplus
}
#endif

#endif