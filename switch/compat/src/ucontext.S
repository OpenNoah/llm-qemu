/*
 * ucontext.S — aarch64 getcontext/setcontext/makecontext/swapcontext
 * for the Switch (libnx) target
 *
 * newlib has no ucontext support; QEMU's coroutine backend
 * (util/coroutine-ucontext.c) needs these four for the block layer.
 *
 * The ucontext_t layout is the one in compat/include/ucontext.h:
 *
 *   uc_flags        +0
 *   uc_link         +8
 *   uc_stack        +16   (ss_sp +16, ss_size +24, ss_flags +32)
 *   uc_mcontext     +40:
 *       regs[31]    +40      (x0..x30; regs[i] at +40+8*i)
 *       sp          +288
 *       pc          +296
 *       fpsr        +304
 *       fpcr        +312
 *       fpregs[64]  +320     (q0..q31; qN at +320+16*N)
 *
 * Copyright (c) 2026 OpenNoah
 * SPDX-License-Identifier: MIT
 */

    .text

/* ------------------------------------------------------------------ */
/* int getcontext(ucontext_t *ucp)                                     */
/*                                                                     */
/* Saves the current context. The captured pc is the instruction after */
/* the call. Returns 0.                                                */
/*                                                                     */
/* x16 is used as the base pointer; the saved regs[16]/regs[17] then   */
/* hold the base value itself — harmless, because a getcontext()       */
/* snapshot is only ever used as a template for makecontext() (QEMU    */
/* never resumes one), and swapcontext() re-saves its own context.     */
/* ------------------------------------------------------------------ */
    .globl getcontext
    .type getcontext, %function
getcontext:
    mov   x16, x0                 /* base = ucp */
    stp   x0, x1, [x16, #40]
    stp   x2, x3, [x16, #56]
    stp   x4, x5, [x16, #72]
    stp   x6, x7, [x16, #88]
    stp   x8, x9, [x16, #104]
    stp   x10, x11, [x16, #120]
    stp   x12, x13, [x16, #136]
    stp   x14, x15, [x16, #152]
    stp   x16, x17, [x16, #168]   /* base value — see note above */
    stp   x18, x19, [x16, #184]
    stp   x20, x21, [x16, #200]
    stp   x22, x23, [x16, #216]
    stp   x24, x25, [x16, #232]
    stp   x26, x27, [x16, #248]
    stp   x28, x29, [x16, #264]
    str   x30, [x16, #280]        /* regs[30] = lr */
    mov   x9, sp
    str   x9, [x16, #288]         /* sp */
    str   x30, [x16, #296]        /* pc = lr */
    mrs   x9, fpsr
    str   x9, [x16, #304]
    mrs   x9, fpcr
    str   x9, [x16, #312]
    stp   q0, q1, [x16, #320]
    stp   q2, q3, [x16, #352]
    stp   q4, q5, [x16, #384]
    stp   q6, q7, [x16, #416]
    stp   q8, q9, [x16, #448]
    stp   q10, q11, [x16, #480]
    stp   q12, q13, [x16, #512]
    stp   q14, q15, [x16, #544]
    stp   q16, q17, [x16, #576]
    stp   q18, q19, [x16, #608]
    stp   q20, q21, [x16, #640]
    stp   q22, q23, [x16, #672]
    stp   q24, q25, [x16, #704]
    stp   q26, q27, [x16, #736]
    stp   q28, q29, [x16, #768]
    stp   q30, q31, [x16, #800]
    mov   w0, #0
    ret
    .size getcontext, .-getcontext

/* ------------------------------------------------------------------ */
/* void setcontext(const ucontext_t *ucp)                              */
/*                                                                     */
/* Restores the context and switches to it; does not return.           */
/*                                                                     */
/* The ucp pointer (x0) is the base for every load and is only         */
/* overwritten by the very last GPR restore (regs[0]); pc/sp are       */
/* stashed on the current stack in between and popped right before     */
/* the switch, while sp is still the pre-switch stack.                 */
/* ------------------------------------------------------------------ */
    .globl setcontext
    .type setcontext, %function
setcontext:
    ldr   x16, [x0, #296]         /* pc */
    ldr   x17, [x0, #288]         /* sp */
    stp   x16, x17, [sp, #-16]!   /* stash */
    ldp   q0, q1, [x0, #320]
    ldp   q2, q3, [x0, #352]
    ldp   q4, q5, [x0, #384]
    ldp   q6, q7, [x0, #416]
    ldp   q8, q9, [x0, #448]
    ldp   q10, q11, [x0, #480]
    ldp   q12, q13, [x0, #512]
    ldp   q14, q15, [x0, #544]
    ldp   q16, q17, [x0, #576]
    ldp   q18, q19, [x0, #608]
    ldp   q20, q21, [x0, #640]
    ldp   q22, q23, [x0, #672]
    ldp   q24, q25, [x0, #704]
    ldp   q26, q27, [x0, #736]
    ldp   q28, q29, [x0, #768]
    ldp   q30, q31, [x0, #800]
    ldr   x9, [x0, #304]
    msr   fpsr, x9
    ldr   x9, [x0, #312]
    msr   fpcr, x9
    ldp   x1, x2, [x0, #48]
    ldp   x3, x4, [x0, #64]
    ldp   x5, x6, [x0, #80]
    ldp   x7, x8, [x0, #96]
    ldp   x9, x10, [x0, #112]
    ldp   x11, x12, [x0, #128]
    ldp   x13, x14, [x0, #144]
    ldr   x15, [x0, #160]
    ldp   x16, x17, [x0, #168]
    ldp   x18, x19, [x0, #184]
    ldp   x20, x21, [x0, #200]
    ldp   x22, x23, [x0, #216]
    ldp   x24, x25, [x0, #232]
    ldp   x26, x27, [x0, #248]
    ldp   x28, x29, [x0, #264]
    ldr   x30, [x0, #280]
    ldr   x0, [x0, #40]           /* regs[0] — base dies here */
    ldp   x16, x17, [sp], #16     /* pop pc/sp (sp still pre-switch) */
    mov   sp, x17
    ret   x16
    .size setcontext, .-setcontext

/* ------------------------------------------------------------------ */
/* void makecontext(ucontext_t *ucp, void (*fn)(void), int argc, ...)  */
/*                                                                     */
/* Points ucp at the top of its uc_stack so that swapping into it      */
/* calls fn with up to 8 integer arguments (the first 5 from the       */
/* register args x3-x7, any rest from the caller's stack). If fn       */
/* returns, control goes to .Lmakecontext_exit (QEMU's coroutine       */
/* trampoline never returns, so this is a safety net).                 */
/* ------------------------------------------------------------------ */
    .globl makecontext
    .type makecontext, %function
makecontext:
    /* zero regs[0..4] so the 32-bit arg stores below are
     * zero-extended into the 64-bit save slots */
    stp   xzr, xzr, [x0, #40]
    stp   xzr, xzr, [x0, #56]
    stp   xzr, xzr, [x0, #72]
    /* new sp = top of the stack area, 16-byte aligned */
    ldr   x9, [x0, #16]           /* ss_sp */
    ldr   x10, [x0, #24]          /* ss_size */
    add   x9, x9, x10
    bic   x9, x9, #0xF
    str   x9, [x0, #288]          /* mcontext.sp */
    str   x1, [x0, #296]          /* mcontext.pc = fn */
    adr   x9, .Lmakecontext_exit
    str   x9, [x0, #280]          /* regs[30] = exit stub */
    /* register arguments: x3..x7 -> regs[0..4]. Argument N is stored
     * when argc >= N, i.e. skip with "blt" (argc < N). An earlier
     * version used "ble" after comparing against N-1, which dropped
     * the LAST register argument for every argc — with QEMU's fixed
     * argc=2 (the cc_arg pair carrying the CoroutineUContext pointer)
     * that zeroed the pointer's high half and faulted the trampoline. */
    mov   w11, w2                 /* argc */
    cmp   w11, #0
    ble   .Lmakecontext_done
    cmp   w11, #5
    ble   1f
    mov   w11, #5
1:
    cmp   w11, #1
    blt   .Lmakecontext_stack
    str   w3, [x0, #40]
    cmp   w11, #2
    blt   .Lmakecontext_stack
    str   w4, [x0, #48]
    cmp   w11, #3
    blt   .Lmakecontext_stack
    str   w5, [x0, #56]
    cmp   w11, #4
    blt   .Lmakecontext_stack
    str   w6, [x0, #64]
    cmp   w11, #5
    blt   .Lmakecontext_stack
    str   w7, [x0, #72]
    /* stack arguments: [sp+8*i] at entry -> regs[5..7] */
.Lmakecontext_stack:
    mov   w11, w2
    cmp   w11, #6
    blt   .Lmakecontext_done
    ldr   w9, [sp, #0]
    str   w9, [x0, #80]
    cmp   w11, #7
    blt   .Lmakecontext_done
    ldr   w9, [sp, #8]
    str   w9, [x0, #88]
    cmp   w11, #8
    blt   .Lmakecontext_done
    ldr   w9, [sp, #16]
    str   w9, [x0, #96]
.Lmakecontext_done:
    ret
.Lmakecontext_exit:
    /* fn returned and no uc_link handling is required by QEMU:
     * stop loudly rather than run off into garbage. */
    stp   x29, x30, [sp, #-16]!
    bl    abort
    brk   #0
    .size makecontext, .-makecontext

/* ------------------------------------------------------------------ */
/* int swapcontext(ucontext_t *oucp, const ucontext_t *ucp)            */
/*                                                                     */
/* Saves the current context into oucp — with its pc pointing at       */
/* .Lswapcontext_ret, so restoring oucp later resumes here and         */
/* returns from swapcontext() — then switches to ucp (tail).           */
/* ------------------------------------------------------------------ */
    .globl swapcontext
    .type swapcontext, %function
swapcontext:
    mov   x16, x0                 /* base = oucp */
    stp   x0, x1, [x16, #40]      /* x0/x1 are caller-saved: whatever
                                    ends up here is fine on resume */
    stp   x2, x3, [x16, #56]
    stp   x4, x5, [x16, #72]
    stp   x6, x7, [x16, #88]
    stp   x8, x9, [x16, #104]
    stp   x10, x11, [x16, #120]
    stp   x12, x13, [x16, #136]
    stp   x14, x15, [x16, #152]
    stp   x16, x17, [x16, #168]
    stp   x18, x19, [x16, #184]
    stp   x20, x21, [x16, #200]
    stp   x22, x23, [x16, #216]
    stp   x24, x25, [x16, #232]
    stp   x26, x27, [x16, #248]
    stp   x28, x29, [x16, #264]
    str   x30, [x16, #280]
    mov   x9, sp
    str   x9, [x16, #288]
    adr   x9, .Lswapcontext_ret
    str   x9, [x16, #296]         /* pc = resume-and-return point */
    mrs   x9, fpsr
    str   x9, [x16, #304]
    mrs   x9, fpcr
    str   x9, [x16, #312]
    stp   q0, q1, [x16, #320]
    stp   q2, q3, [x16, #352]
    stp   q4, q5, [x16, #384]
    stp   q6, q7, [x16, #416]
    stp   q8, q9, [x16, #448]
    stp   q10, q11, [x16, #480]
    stp   q12, q13, [x16, #512]
    stp   q14, q15, [x16, #544]
    stp   q16, q17, [x16, #576]
    stp   q18, q19, [x16, #608]
    stp   q20, q21, [x16, #640]
    stp   q22, q23, [x16, #672]
    stp   q24, q25, [x16, #704]
    stp   q26, q27, [x16, #736]
    stp   q28, q29, [x16, #768]
    stp   q30, q31, [x16, #800]
    mov   x0, x1                  /* ucp */
    b     setcontext              /* never comes back here */
.Lswapcontext_ret:
    ret                           /* resumed: return from swapcontext */
    .size swapcontext, .-swapcontext

    .section .note.GNU-stack,"",%progbits