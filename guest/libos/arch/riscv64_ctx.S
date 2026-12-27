/* riscv64_ctx.S : cooperative context switch for the RV64 guest.
 *
 * void ctx_switch(void **oldsp, void *newsp)
 *   a0 = oldsp, a1 = newsp. Save the callee-saved integer registers (ra, s0-s11)
 *   and the full FP state (f0-f31, fcsr) on the current stack, store the
 *   resulting sp through oldsp (unless oldsp is NULL), load newsp, and return
 *   into the context stored there. The frame is 624 bytes so sp keeps its
 *   16-byte alignment.
 *
 * Saving every FP register, not only the callee-saved fs0-fs11 the ABI requires
 * across a call, keeps a voluntary switch (a blocking syscall parking its task)
 * transparent to a Linux process whose caller-saved FP registers are live user
 * state across the syscall.
 *
 * A stack from stack_init lays down the same frame with the entry in the ra slot
 * (word 0) and the FP area holding the initial state (zero, or the parent's at
 * fork/clone), so the first switch into a new task rets straight into it with
 * that state live. Must stay in step with stack_init_fp in riscv64.c.
 *
 * The kernel is built rv64imac (no F/D), so the FP save/restore blocks turn the
 * D extension on for the assembler with .option arch; this only lets it emit the
 * encodings, and the FPU is enabled at runtime by arch_fpu_init (sstatus.FS). */

    .text
    .global ctx_switch
ctx_switch:
    addi    sp, sp, -624
    sd      ra, 0(sp)
    sd      s0, 8(sp)
    sd      s1, 16(sp)
    sd      s2, 24(sp)
    sd      s3, 32(sp)
    sd      s4, 40(sp)
    sd      s5, 48(sp)
    sd      s6, 56(sp)
    sd      s7, 64(sp)
    sd      s8, 72(sp)
    sd      s9, 80(sp)
    sd      s10, 88(sp)
    sd      s11, 96(sp)
    .option push
    .option arch, +d
    fsd     f0, 104(sp)
    fsd     f1, 112(sp)
    fsd     f2, 120(sp)
    fsd     f3, 128(sp)
    fsd     f4, 136(sp)
    fsd     f5, 144(sp)
    fsd     f6, 152(sp)
    fsd     f7, 160(sp)
    fsd     f8, 168(sp)
    fsd     f9, 176(sp)
    fsd     f10, 184(sp)
    fsd     f11, 192(sp)
    fsd     f12, 200(sp)
    fsd     f13, 208(sp)
    fsd     f14, 216(sp)
    fsd     f15, 224(sp)
    fsd     f16, 232(sp)
    fsd     f17, 240(sp)
    fsd     f18, 248(sp)
    fsd     f19, 256(sp)
    fsd     f20, 264(sp)
    fsd     f21, 272(sp)
    fsd     f22, 280(sp)
    fsd     f23, 288(sp)
    fsd     f24, 296(sp)
    fsd     f25, 304(sp)
    fsd     f26, 312(sp)
    fsd     f27, 320(sp)
    fsd     f28, 328(sp)
    fsd     f29, 336(sp)
    fsd     f30, 344(sp)
    fsd     f31, 352(sp)
    csrr    t0, fcsr
    .option pop
    sd      t0, 360(sp)
    beqz    a0, 1f
    sd      sp, 0(a0)               /* *oldsp = sp */
1:
    mv      sp, a1                  /* switch to the new stack */
    ld      t0, 360(sp)
    .option push
    .option arch, +d
    csrw    fcsr, t0
    fld     f0, 104(sp)
    fld     f1, 112(sp)
    fld     f2, 120(sp)
    fld     f3, 128(sp)
    fld     f4, 136(sp)
    fld     f5, 144(sp)
    fld     f6, 152(sp)
    fld     f7, 160(sp)
    fld     f8, 168(sp)
    fld     f9, 176(sp)
    fld     f10, 184(sp)
    fld     f11, 192(sp)
    fld     f12, 200(sp)
    fld     f13, 208(sp)
    fld     f14, 216(sp)
    fld     f15, 224(sp)
    fld     f16, 232(sp)
    fld     f17, 240(sp)
    fld     f18, 248(sp)
    fld     f19, 256(sp)
    fld     f20, 264(sp)
    fld     f21, 272(sp)
    fld     f22, 280(sp)
    fld     f23, 288(sp)
    fld     f24, 296(sp)
    fld     f25, 304(sp)
    fld     f26, 312(sp)
    fld     f27, 320(sp)
    fld     f28, 328(sp)
    fld     f29, 336(sp)
    fld     f30, 344(sp)
    fld     f31, 352(sp)
    .option pop
    ld      ra, 0(sp)
    ld      s0, 8(sp)
    ld      s1, 16(sp)
    ld      s2, 24(sp)
    ld      s3, 32(sp)
    ld      s4, 40(sp)
    ld      s5, 48(sp)
    ld      s6, 56(sp)
    ld      s7, 64(sp)
    ld      s8, 72(sp)
    ld      s9, 80(sp)
    ld      s10, 88(sp)
    ld      s11, 96(sp)
    addi    sp, sp, 624
    ret

/****************************************************************
 * FP state save/restore helpers (declared in arch.h). The buffer is
 * ARCH_FPSTATE_SIZE (512) bytes: f0-f31 (256 bytes) then fcsr, the rest unused.
 ****************************************************************/
    .global arch_fpstate_save
arch_fpstate_save:                  /* a0 = dst */
    .option push
    .option arch, +d
    fsd     f0, 0(a0)
    fsd     f1, 8(a0)
    fsd     f2, 16(a0)
    fsd     f3, 24(a0)
    fsd     f4, 32(a0)
    fsd     f5, 40(a0)
    fsd     f6, 48(a0)
    fsd     f7, 56(a0)
    fsd     f8, 64(a0)
    fsd     f9, 72(a0)
    fsd     f10, 80(a0)
    fsd     f11, 88(a0)
    fsd     f12, 96(a0)
    fsd     f13, 104(a0)
    fsd     f14, 112(a0)
    fsd     f15, 120(a0)
    fsd     f16, 128(a0)
    fsd     f17, 136(a0)
    fsd     f18, 144(a0)
    fsd     f19, 152(a0)
    fsd     f20, 160(a0)
    fsd     f21, 168(a0)
    fsd     f22, 176(a0)
    fsd     f23, 184(a0)
    fsd     f24, 192(a0)
    fsd     f25, 200(a0)
    fsd     f26, 208(a0)
    fsd     f27, 216(a0)
    fsd     f28, 224(a0)
    fsd     f29, 232(a0)
    fsd     f30, 240(a0)
    fsd     f31, 248(a0)
    csrr    t0, fcsr
    .option pop
    sd      t0, 256(a0)
    ret

    .global arch_fpstate_restore
arch_fpstate_restore:               /* a0 = src */
    ld      t0, 256(a0)
    .option push
    .option arch, +d
    csrw    fcsr, t0
    fld     f0, 0(a0)
    fld     f1, 8(a0)
    fld     f2, 16(a0)
    fld     f3, 24(a0)
    fld     f4, 32(a0)
    fld     f5, 40(a0)
    fld     f6, 48(a0)
    fld     f7, 56(a0)
    fld     f8, 64(a0)
    fld     f9, 72(a0)
    fld     f10, 80(a0)
    fld     f11, 88(a0)
    fld     f12, 96(a0)
    fld     f13, 104(a0)
    fld     f14, 112(a0)
    fld     f15, 120(a0)
    fld     f16, 128(a0)
    fld     f17, 136(a0)
    fld     f18, 144(a0)
    fld     f19, 152(a0)
    fld     f20, 160(a0)
    fld     f21, 168(a0)
    fld     f22, 176(a0)
    fld     f23, 184(a0)
    fld     f24, 192(a0)
    fld     f25, 200(a0)
    fld     f26, 208(a0)
    fld     f27, 216(a0)
    fld     f28, 224(a0)
    fld     f29, 232(a0)
    fld     f30, 240(a0)
    fld     f31, 248(a0)
    .option pop
    ret

    .global arch_fpstate_zero_current
arch_fpstate_zero_current:
    .option push
    .option arch, +d
    fmv.d.x f0, zero
    fmv.d.x f1, zero
    fmv.d.x f2, zero
    fmv.d.x f3, zero
    fmv.d.x f4, zero
    fmv.d.x f5, zero
    fmv.d.x f6, zero
    fmv.d.x f7, zero
    fmv.d.x f8, zero
    fmv.d.x f9, zero
    fmv.d.x f10, zero
    fmv.d.x f11, zero
    fmv.d.x f12, zero
    fmv.d.x f13, zero
    fmv.d.x f14, zero
    fmv.d.x f15, zero
    fmv.d.x f16, zero
    fmv.d.x f17, zero
    fmv.d.x f18, zero
    fmv.d.x f19, zero
    fmv.d.x f20, zero
    fmv.d.x f21, zero
    fmv.d.x f22, zero
    fmv.d.x f23, zero
    fmv.d.x f24, zero
    fmv.d.x f25, zero
    fmv.d.x f26, zero
    fmv.d.x f27, zero
    fmv.d.x f28, zero
    fmv.d.x f29, zero
    fmv.d.x f30, zero
    fmv.d.x f31, zero
    csrw    fcsr, zero
    .option pop
    ret

    .global arch_fpstate_zero
arch_fpstate_zero:                  /* a0 = dst: writes a valid all-zero state */
    addi    sp, sp, -528
    sd      ra, 520(sp)
    mv      t1, a0                  /* dst (t1 is caller-saved, no FP call clobbers it) */
    mv      a0, sp
    call    arch_fpstate_save       /* keep the caller's live state on the stack */
    call    arch_fpstate_zero_current
    mv      a0, t1
    call    arch_fpstate_save       /* dst = the zeroed state */
    mv      a0, sp
    call    arch_fpstate_restore    /* restore the caller's live state */
    ld      ra, 520(sp)
    addi    sp, sp, 528
    ret

    .section .note.GNU-stack, "", @progbits
