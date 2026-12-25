/* arm64_ctx.S : cooperative context switch for the AArch64 guest.
 *
 * void ctx_switch(void **oldsp, void *newsp)
 *   x0 = oldsp, x1 = newsp. Save the AAPCS64 callee-saved registers (x19-x28,
 *   x29, x30) and the full FP/SIMD state (q0-q31, FPSR, FPCR) on the current
 *   stack, store the resulting sp through oldsp (unless oldsp is NULL), load
 *   newsp, and return into the context stored there. The frame is 624 bytes
 *   so sp keeps its 16-byte alignment.
 *
 * Saving every vector register, not only the callee-saved d8-d15 the ABI
 * requires across a call, is what makes a voluntary switch (a blocking
 * syscall parking its task) transparent to a Linux process: its caller-saved
 * vector registers are live user state across the syscall, and without the
 * full spill they would come back holding another task's values.
 *
 * A stack from stack_init lays down the same frame with the entry in the
 * x30 slot and the FP slots holding the initial state (zero, or the parent's
 * at fork/clone), so the first switch into a new task rets straight into it
 * with that state live.
 */

    /* Enable FP/SIMD for the assembler: the frame touches q registers, but the
     * guest is built -mgeneral-regs-only, which otherwise rejects them here. */
    .arch armv8-a+fp
    .arch_extension simd

    .text
    .global ctx_switch
ctx_switch:
    sub sp, sp, #624
    stp x19, x20, [sp, #0]
    stp x21, x22, [sp, #16]
    stp x23, x24, [sp, #32]
    stp x25, x26, [sp, #48]
    stp x27, x28, [sp, #64]
    stp x29, x30, [sp, #80]
    stp q0, q1, [sp, #96]
    stp q2, q3, [sp, #128]
    stp q4, q5, [sp, #160]
    stp q6, q7, [sp, #192]
    stp q8, q9, [sp, #224]
    stp q10, q11, [sp, #256]
    stp q12, q13, [sp, #288]
    stp q14, q15, [sp, #320]
    stp q16, q17, [sp, #352]
    stp q18, q19, [sp, #384]
    stp q20, q21, [sp, #416]
    stp q22, q23, [sp, #448]
    stp q24, q25, [sp, #480]
    stp q26, q27, [sp, #512]
    stp q28, q29, [sp, #544]
    stp q30, q31, [sp, #576]
    mrs x2, fpsr
    str x2, [sp, #608]
    mrs x2, fpcr
    str x2, [sp, #616]
    cbz x0, 1f
    mov x2, sp
    str x2, [x0]              /* *oldsp = sp */
1:
    mov sp, x1               /* switch to the new stack */
    /* Restore FPSR/FPCR first, using x2 as scratch before the GP restore */
    /* overwrites it with the saved value. */
    ldr x2, [sp, #608]
    msr fpsr, x2
    ldr x2, [sp, #616]
    msr fpcr, x2
    ldp q0, q1, [sp, #96]
    ldp q2, q3, [sp, #128]
    ldp q4, q5, [sp, #160]
    ldp q6, q7, [sp, #192]
    ldp q8, q9, [sp, #224]
    ldp q10, q11, [sp, #256]
    ldp q12, q13, [sp, #288]
    ldp q14, q15, [sp, #320]
    ldp q16, q17, [sp, #352]
    ldp q18, q19, [sp, #384]
    ldp q20, q21, [sp, #416]
    ldp q22, q23, [sp, #448]
    ldp q24, q25, [sp, #480]
    ldp q26, q27, [sp, #512]
    ldp q28, q29, [sp, #544]
    ldp q30, q31, [sp, #576]
    ldp x19, x20, [sp, #0]
    ldp x21, x22, [sp, #16]
    ldp x23, x24, [sp, #32]
    ldp x25, x26, [sp, #48]
    ldp x27, x28, [sp, #64]
    ldp x29, x30, [sp, #80]
    add sp, sp, #624
    ret

/****************************************************************
 * FP state save/restore helpers (declared in arch.h). The buffer is
 * ARCH_FPSTATE_SIZE (528) bytes: q0-q31, then FPSR and FPCR as u64s.
 ****************************************************************/
    .global arch_fpstate_save
arch_fpstate_save:          /* x0 = dst */
    stp q0, q1, [x0, #0]
    stp q2, q3, [x0, #32]
    stp q4, q5, [x0, #64]
    stp q6, q7, [x0, #96]
    stp q8, q9, [x0, #128]
    stp q10, q11, [x0, #160]
    stp q12, q13, [x0, #192]
    stp q14, q15, [x0, #224]
    stp q16, q17, [x0, #256]
    stp q18, q19, [x0, #288]
    stp q20, q21, [x0, #320]
    stp q22, q23, [x0, #352]
    stp q24, q25, [x0, #384]
    stp q26, q27, [x0, #416]
    stp q28, q29, [x0, #448]
    stp q30, q31, [x0, #480]
    mrs x1, fpsr
    str x1, [x0, #512]
    mrs x1, fpcr
    str x1, [x0, #520]
    ret

    .global arch_fpstate_restore
arch_fpstate_restore:       /* x0 = src */
    ldp q0, q1, [x0, #0]
    ldp q2, q3, [x0, #32]
    ldp q4, q5, [x0, #64]
    ldp q6, q7, [x0, #96]
    ldp q8, q9, [x0, #128]
    ldp q10, q11, [x0, #160]
    ldp q12, q13, [x0, #192]
    ldp q14, q15, [x0, #224]
    ldp q16, q17, [x0, #256]
    ldp q18, q19, [x0, #288]
    ldp q20, q21, [x0, #320]
    ldp q22, q23, [x0, #352]
    ldp q24, q25, [x0, #384]
    ldp q26, q27, [x0, #416]
    ldp q28, q29, [x0, #448]
    ldp q30, q31, [x0, #480]
    ldr x1, [x0, #512]
    msr fpsr, x1
    ldr x1, [x0, #520]
    msr fpcr, x1
    ret

    .global arch_fpstate_zero_current
arch_fpstate_zero_current:
    movi v0.16b, #0
    movi v1.16b, #0
    movi v2.16b, #0
    movi v3.16b, #0
    movi v4.16b, #0
    movi v5.16b, #0
    movi v6.16b, #0
    movi v7.16b, #0
    movi v8.16b, #0
    movi v9.16b, #0
    movi v10.16b, #0
    movi v11.16b, #0
    movi v12.16b, #0
    movi v13.16b, #0
    movi v14.16b, #0
    movi v15.16b, #0
    movi v16.16b, #0
    movi v17.16b, #0
    movi v18.16b, #0
    movi v19.16b, #0
    movi v20.16b, #0
    movi v21.16b, #0
    movi v22.16b, #0
    movi v23.16b, #0
    movi v24.16b, #0
    movi v25.16b, #0
    movi v26.16b, #0
    movi v27.16b, #0
    movi v28.16b, #0
    movi v29.16b, #0
    movi v30.16b, #0
    movi v31.16b, #0
    msr fpsr, xzr
    msr fpcr, xzr
    ret

    .global arch_fpstate_zero
arch_fpstate_zero:          /* x0 = dst: writes a valid all-zero state */
    stp x19, x20, [sp, #-32]!
    mov x19, x0              /* dst */
    sub sp, sp, #528
    mov x0, sp
    bl arch_fpstate_save     /* keep the caller's live state */
    bl arch_fpstate_zero_current
    mov x0, x19
    bl arch_fpstate_save     /* dst = the zeroed state */
    mov x0, sp
    bl arch_fpstate_restore
    add sp, sp, #528
    ldp x19, x20, [sp], #32
    ret

    .section .note.GNU-stack, "", %progbits
