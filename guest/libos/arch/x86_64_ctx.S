/* x86_64_ctx.S : cooperative context switch for the 64-bit x86 guest.
 *
 * void ctx_switch(void **oldsp, void *newsp)
 *   rdi = oldsp, rsi = newsp. Save the SysV callee-saved registers, RFLAGS and
 *   the full FP/vector state on the current stack, store the resulting rsp
 *   through oldsp (unless oldsp is NULL), load newsp, and return into the
 *   context stored there.
 *
 * The frame sits directly below the caller's stack pointer at entry (the
 * return address is just above it) and is CTX_FRAME bytes:
 *
 *     [0,   8)    fp_ptr:   the 64-byte-aligned FP save area address
 *     [8,  64)    padding
 *     [64, 1088)  FP save area (1024 bytes, x87 + SSE + AVX when XSAVE is on)
 *     [1088,1144) GP slots: rbx, rbp, r12, r13, r14, r15, rflags
 *
 * Saving the vector state, not only the callee-saved GP registers the ABI
 * requires across a call, is what makes a voluntary switch (a blocking
 * syscall parking its task) transparent to a Linux process: its caller-saved
 * vector registers are live user state across the syscall, and without the
 * full spill they would come back holding another task's values. FXSAVE is
 * used when XSAVE is unavailable, matching the interrupt path in
 * x86_64_isr.S. The aligned area pointer is computed from the frame base and
 * stored in the frame, so the layout is the same whatever the stack top's
 * alignment.
 *
 * A stack from stack_init lays down the same frame with the entry as the
 * return slot just above it and the FP window holding the initial state
 * (zero, or the parent's at fork/clone), so the first switch into a new task
 * rets straight into it with that state live.
 */

#define CTX_FRAME  1144
#define CTX_FP     64
#define CTX_GP     1088

    .text
    .global ctx_switch
ctx_switch:
    sub $CTX_FRAME, %rsp
    /* The GP slots first: the FP save below uses r12 and rax as scratch. */
    mov %rbx, CTX_GP(%rsp)
    mov %rbp, CTX_GP+8(%rsp)
    mov %r12, CTX_GP+16(%rsp)
    mov %r13, CTX_GP+24(%rsp)
    mov %r14, CTX_GP+32(%rsp)
    mov %r15, CTX_GP+40(%rsp)
    pushfq
    pop %rax
    mov %rax, CTX_GP+48(%rsp)       /* RFLAGS: IF travels with the context */
    /* Save the FP state into the aligned window and note where it landed. */
    lea CTX_FP(%rsp), %r12
    and $-64, %r12
    mov %r12, (%rsp)
    cmpb $0, fpu_use_xsave(%rip)
    je 1f
    xorq %rax, %rax                 /* zero the XSAVE header (offset 512) */
    movq %rax, 512(%r12)
    movq %rax, 520(%r12)
    movq %rax, 528(%r12)
    movq %rax, 536(%r12)
    movq %rax, 544(%r12)
    movq %rax, 552(%r12)
    movq %rax, 560(%r12)
    movq %rax, 568(%r12)
    mov $0xffffffff, %eax
    mov $0xffffffff, %edx
    xsave (%r12)
    jmp 2f
1:  fxsave (%r12)
2:
    test %rdi, %rdi
    jz 3f
    mov %rsp, (%rdi)                /* *oldsp = rsp */
3:
    mov %rsi, %rsp                  /* switch to the new stack */
    mov (%rsp), %r12                /* this context's FP save area */
    cmpb $0, fpu_use_xsave(%rip)
    je 4f
    mov $0xffffffff, %eax
    mov $0xffffffff, %edx
    xrstor (%r12)
    jmp 5f
4:  fxrstor (%r12)
5:
    mov CTX_GP(%rsp), %rbx
    mov CTX_GP+8(%rsp), %rbp
    mov CTX_GP+16(%rsp), %r12
    mov CTX_GP+24(%rsp), %r13
    mov CTX_GP+32(%rsp), %r14
    mov CTX_GP+40(%rsp), %r15
    pushq CTX_GP+48(%rsp)
    popfq
    add $CTX_FRAME, %rsp
    ret

/****************************************************************
 * FP state save/restore helpers (declared in arch.h). The buffer is
 * ARCH_FPSTATE_SIZE (1024) bytes and must be 64-byte aligned for XSAVE
 * (the callers that hand one to stack_init_fp align it); with it off the
 * FXSAVE area is the first 512 bytes.
 ****************************************************************/
    .global arch_fpstate_save
arch_fpstate_save:                  /* rdi = dst */
    push %r12
    mov %rdi, %r12
    cmpb $0, fpu_use_xsave(%rip)
    je 1f
    xorq %rax, %rax
    movq %rax, 512(%r12)
    movq %rax, 520(%r12)
    movq %rax, 528(%r12)
    movq %rax, 536(%r12)
    movq %rax, 544(%r12)
    movq %rax, 552(%r12)
    movq %rax, 560(%r12)
    movq %rax, 568(%r12)
    mov $0xffffffff, %eax
    mov $0xffffffff, %edx
    xsave (%r12)
    jmp 2f
1:  fxsave (%r12)
2:  pop %r12
    ret

    .global arch_fpstate_restore
arch_fpstate_restore:               /* rdi = src */
    push %r12
    mov %rdi, %r12
    cmpb $0, fpu_use_xsave(%rip)
    je 1f
    mov $0xffffffff, %eax
    mov $0xffffffff, %edx
    xrstor (%r12)
    jmp 2f
1:  fxrstor (%r12)
2:  pop %r12
    ret

    .global arch_fpstate_zero_current
arch_fpstate_zero_current:
    fninit
    pxor %xmm0, %xmm0
    pxor %xmm1, %xmm1
    pxor %xmm2, %xmm2
    pxor %xmm3, %xmm3
    pxor %xmm4, %xmm4
    pxor %xmm5, %xmm5
    pxor %xmm6, %xmm6
    pxor %xmm7, %xmm7
    pxor %xmm8, %xmm8
    pxor %xmm9, %xmm9
    pxor %xmm10, %xmm10
    pxor %xmm11, %xmm11
    pxor %xmm12, %xmm12
    pxor %xmm13, %xmm13
    pxor %xmm14, %xmm14
    pxor %xmm15, %xmm15
    cmpb $0, fpu_use_avx(%rip)      /* vzeroupper traps without AVX */
    je 1f
    vzeroupper
1:  ret

    .global arch_fpstate_zero
arch_fpstate_zero:                  /* rdi = dst: writes a valid all-zero state */
    push %rbx
    push %r12
    mov %rdi, %rbx                  /* dst */
    sub $1152, %rsp
    lea 64(%rsp), %r12
    and $-64, %r12                  /* temp save area */
    mov %r12, %rdi
    call arch_fpstate_save          /* keep the caller's live state */
    call arch_fpstate_zero_current
    mov %rbx, %rdi
    call arch_fpstate_save          /* dst = the zeroed state */
    mov %r12, %rdi
    call arch_fpstate_restore
    add $1152, %rsp
    pop %r12
    pop %rbx
    ret

    .section .note.GNU-stack, "", @progbits
