/*
 * os-switch.c — Nintendo Switch (libnx) osdep implementation
 *
 * Implements the system/os-switch.h API (forked from os-posix.h). The
 * app is a single-purpose emulator frontend: no daemonizing, no
 * signal-handler games beyond what newlib supports, no scheduling
 * tweaks. stdout/stderr on Switch homebrew go wherever libnx's console
 * retarget puts them (the app initializes the console in
 * switch/app/nx-main.c); line buffering keeps the serial-style logs
 * flowing.
 *
 * Copyright (c) 2026 OpenNoah
 * SPDX-License-Identifier: MIT
 */

#include "qemu/osdep.h"
#include "qemu/thread.h"

#include <signal.h>
#include <stdio.h>
/*
 * libnx JIT API — include the minimal headers, NOT <switch.h>:
 * switch.h pulls in thread_context.h / svc.h whose ThreadContext and
 * MemoryRegion names collide with QEMU's (osdep.h is included above).
 */
#include <switch/types.h>      /* Result, Handle, u32/u64 */
#include <switch/result.h>     /* R_SUCCEEDED / R_FAILED */
#include <switch/kernel/jit.h> /* Jit, jitCreate, jitTransition*, jitGet*Addr */

/*
 * qmp_stop() lives in monitor/qmp-cmds.c and qemu_set_blocking() /
 * qemu_alloc_stack() / qemu_free_stack() in util/oslib-posix.c — both
 * files are part of the curated build, so no local copies are needed.
 */

void os_set_line_buffering(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    setvbuf(stderr, NULL, _IOLBF, 0);
}

void os_setup_early_signal_handling(void)
{
    /*
     * Nothing to do: Switch homebrew runs in a flat address space with
     * no fork/exec, and TCG runs single-threaded (tcg,thread=single),
     * so no signal-based self-modifying-code machinery is needed.
     */
}

void os_set_proc_name(const char *s)
{
    /* No process table on homebrew; the app name is fixed by the NRO. */
}

void os_setup_signal_handling(void)
{
    /*
     * QEMU installs handlers for the usual suspects on posix hosts
     * (SIGPIPE, SIGALRM, ...). On Switch: ignore SIGPIPE (nothing
     * writes to pipes), leave the rest to the app's own fatal-error
     * screen (nx-main.c installs what it needs via nx_init).
     */
    signal(SIGPIPE, SIG_IGN);
}

/* ------------------------------------------------------------------ */
/* per-thread TLS setup                                                 */

/*
 * QEMU's __thread variables (the BQL ownership flag, the coroutine
 * leader/current contexts, tcg_ctx, current_cpu, ...) need a real
 * per-thread TLS block: the app runs a vCPU thread ("ALL CPUs/TCG",
 * created by tcg,thread=single's rr accelerator ops) concurrently
 * with the main thread, and collapsing __thread (the old -D__thread=
 * build) made every thread share one copy — the vCPU thread's
 * coroutine/BQL bookkeeping then corrupted the main thread's state.
 *
 * The toolchain builds with -mtp=soft: every local-exec TLS access
 * compiles to "bl __aarch64_read_tp" + a tprel offset, and libnx's
 * __aarch64_read_tp (readtp.o) returns the pointer stored at
 * [tpidrro_el0 + 504] — the kernel sets tpidrro_el0 to each thread's
 * scratch area, and libnx's _EntryWrap maintains that per-thread
 * struct (offsets 480-504).  Nothing reads tpidr_el0 itself, so the
 * shim points the 504 slot at a freshly zeroed block: block + tprel
 * offset then lands on the thread's own copy of every variable.  The
 * block is sized generously (0x10000 vs a ~1.7 KB .tbss); no
 * __thread variable in the tree has an initializer, so zeroing is the
 * correct per-thread initialization.
 *
 * Called on the main thread at the top of main(), and on every QEMU
 * thread from qemu_thread_start() before the start routine runs (the
 * kernel-created entry path — libnx _EntryWrap + newlib — contains no
 * TLS accesses of its own, so this is the latest safe point).
 */
#define NX_TLS_BLOCK_SIZE 0x10000
#define NX_TLS_SLOT_OFFSET 504

void nx_tls_init_current_thread(void)
{
    uintptr_t scratch;
    void **slot;
    void *block;

    __asm__ volatile("mrs %0, tpidrro_el0" : "=r"(scratch));
    slot = (void **)(scratch + NX_TLS_SLOT_OFFSET);

    block = calloc(1, NX_TLS_BLOCK_SIZE);
    if (!block) {
        fprintf(stderr, "tls: failed to allocate %d-byte TLS block\n",
                NX_TLS_BLOCK_SIZE);
        abort();
    }
    fprintf(stderr, "tls: init scratch=%p existing=%p new=%p\n",
            (void *)scratch, (void *)*slot, block);
    fflush(stderr);
    *slot = block;
}

/*
 * Horizon JIT buffer (libnx jit.h): jitCreate reserves a region and
 * hands back RW + RX aliases of the same physical pages; the kernel
 * toggles which view is writable / executable (JitType_CodeMemory on
 * 4.0.0+, or svcSetProcessMemoryPermission).  QEMU calls
 * qemu_thread_jit_write/execute (osdep.h) around every emit/execute
 * phase; below: state-tracked (the syscall only runs when the state
 * actually changes) and mutexed (vCPU and main threads can both ask).
 * Verified on hardware 2026-12-05: 1MiB and 64MiB jitCreate +
 * write-via-rw + execute-via-rx + dc cvau/ic ivau — see
 * switch/DEBUG-NOTES.md.
 */
static Jit g_qemu_jit;
static QemuMutex g_jit_lock;
static bool g_jit_lock_ready;

int nx_jit_alloc_code_buffer(size_t size, void **rw_addr,
                             uintptr_t *rx_diff)
{
    Result rc;

    qemu_mutex_init(&g_jit_lock);
    g_jit_lock_ready = true;

    rc = jitCreate(&g_qemu_jit, size);
    if (R_FAILED(rc)) {
        fprintf(stderr, "jit: jitCreate(%#zx) failed rc=%#x\n",
                size, (unsigned)rc);
        fflush(stderr);
        return -1;
    }
    /* deterministic starting state: executable */
    rc = jitTransitionToExecutable(&g_qemu_jit);
    if (R_FAILED(rc)) {
        fprintf(stderr, "jit: initial jitTransitionToExecutable"
                        " failed rc=%#x\n", (unsigned)rc);
        fflush(stderr);
    }
    *rw_addr = jitGetRwAddr(&g_qemu_jit);
    *rx_diff = (uintptr_t)jitGetRxAddr(&g_qemu_jit) - (uintptr_t)*rw_addr;
    fprintf(stderr, "jit: buffer rw=%p rx=%p diff=%#zx type=%d"
                    " size=%#zx\n",
            *rw_addr, jitGetRxAddr(&g_qemu_jit), *rx_diff,
            (int)g_qemu_jit.type, size);
    fflush(stderr);
    return 0;
}

void nx_jit_transition_writable(void)
{
    if (!g_jit_lock_ready) {
        return; /* buffer not allocated yet — nothing to toggle */
    }
    qemu_mutex_lock(&g_jit_lock);
    if (g_qemu_jit.is_executable) {
        Result rc = jitTransitionToWritable(&g_qemu_jit);
        if (R_FAILED(rc)) {
            fprintf(stderr, "jit: jitTransitionToWritable"
                            " failed rc=%#x\n", (unsigned)rc);
            fflush(stderr);
        }
    }
    qemu_mutex_unlock(&g_jit_lock);
}

void nx_jit_transition_executable(void)
{
    if (!g_jit_lock_ready) {
        return;
    }
    qemu_mutex_lock(&g_jit_lock);
    if (!g_qemu_jit.is_executable) {
        Result rc = jitTransitionToExecutable(&g_qemu_jit);
        if (R_FAILED(rc)) {
            fprintf(stderr, "jit: jitTransitionToExecutable"
                            " failed rc=%#x\n", (unsigned)rc);
            fflush(stderr);
        }
    }
    qemu_mutex_unlock(&g_jit_lock);
}