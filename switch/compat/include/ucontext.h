/*
 * ucontext.h for the Nintendo Switch (libnx) target
 *
 * newlib (devkitA64 aarch64-none-elf) ships no ucontext support at all.
 * QEMU's coroutine backend (util/coroutine-ucontext.c) needs
 * getcontext/setcontext/makecontext/swapcontext for the block layer's
 * coroutines; the implementations live in src/ucontext.S.
 *
 * The layout below is private to this port: only QEMU's ucontext
 * coroutine backend and src/ucontext.S agree on it (uc_link, uc_stack
 * and the register save area). QEMU never resumes a context captured by
 * getcontext() — it only uses getcontext() to initialize a ucontext_t,
 * then makecontext() points it at a fresh stack.
 *
 * Copyright (c) 2026 OpenNoah
 * SPDX-License-Identifier: MIT
 */

#ifndef _NX_COMPAT_UCONTEXT_H
#define _NX_COMPAT_UCONTEXT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Register save area (aarch64). Offsets are fixed by src/ucontext.S:
 *   regs[31]  x0-x30        at +0   (regs[i] at +8*i)
 *   sp                             at +248
 *   pc                             at +256
 *   fpsr                           at +264
 *   fpcr                           at +272
 *   fpregs[64] q0-q31 (2x u64)     at +280
 */
typedef struct aarch64_mcontext_t {
    uint64_t regs[31];       /* x0 - x30 */
    uint64_t sp;
    uint64_t pc;
    uint64_t fpsr;
    uint64_t fpcr;
    uint64_t fpregs[64];     /* q0 - q31 */
} aarch64_mcontext_t;

typedef struct ucontext_stack_t {
    void *ss_sp;
    size_t ss_size;
    int ss_flags;
} ucontext_stack_t;

typedef struct ucontext_t {
    uint64_t uc_flags;
    struct ucontext_t *uc_link;
    ucontext_stack_t uc_stack;
    aarch64_mcontext_t uc_mcontext;
    void *uc_priv[8];
} ucontext_t;

/* Save the current context into ucp. Returns 0 (never fails here).
 * The captured pc is the instruction after the getcontext() call. */
int getcontext(ucontext_t *ucp);

/* Restore a context captured by getcontext()/makecontext(). Does not
 * return to the caller. */
void setcontext(const ucontext_t *ucp);

/* Set up ucp (whose uc_stack must be filled in) so that swapping into
 * it calls fn(argc, ...) and, if fn returns, follows uc_link.
 * Supports up to 8 integer arguments (the first 5 in registers, the
 * rest taken from the caller's stack). QEMU passes 2. */
void makecontext(ucontext_t *ucp, void (*fn)(void), int argc, ...);

/* Save the current context into oucp and switch to ucp. When oucp is
 * restored later, execution resumes as if swapcontext() returned. */
int swapcontext(ucontext_t *oucp, const ucontext_t *ucp);

/*
 * sigsetjmp/siglongjmp: newlib's setjmp.h has setjmp/longjmp but not the
 * sig* variants (it only defines them for Cygwin/RTEMS). QEMU always
 * calls sigsetjmp(buf, 0) (no signal-mask save), which is exactly
 * setjmp(); map the sig* names onto them. newlib's jmp_buf on aarch64 is
 * long long[22] (_JBLEN 22, _JBTYPE long long); sigjmp_buf is one slot
 * larger so the (unused) mask slot would fit.
 */
#ifndef sigsetjmp
typedef long long sigjmp_buf[23];

#define sigsetjmp(env, savesigs)  setjmp(env)
#define siglongjmp(env, val)      longjmp(env, val)
#endif

#ifdef __cplusplus
}
#endif

#endif /* _NX_COMPAT_UCONTEXT_H */