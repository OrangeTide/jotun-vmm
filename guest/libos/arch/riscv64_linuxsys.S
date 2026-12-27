/* riscv64_linuxsys.S : the ecall trap, fault handling, and user entry for the
 * Linux guest on RV64. The arm64 counterpart is arch/arm64_linuxsys.S.
 *
 * The Linux process runs in U-mode; the libOS runs in S-mode. Every trap enters
 * stvec (riscv_trap_vector, direct mode) with interrupts masked. The vector
 * tells a user trap from a kernel one through the sscratch convention: while
 * user code runs sscratch holds this hart's per-cpu base, and while the kernel
 * runs sscratch is 0. On a user trap it saves the full user register set into
 * the running process's trapframe (so a blocking syscall can yield and resume,
 * and fork/clone can copy the frame), runs the C dispatcher on the process's
 * kernel stack, then restores the frame and sret's.
 *
 * tp carries the per-cpu base in the kernel; its first field is the current
 * struct lproc, whose first field is the trapframe at the TF_* offsets below,
 * then kstack_top. percpu->scratch (offset 16) is a one-word trap-entry scratch.
 *
 * The C side provides:
 *   long linux_sys_dispatch(long nr, long a1, long a2, long a3, long a4, long a5)
 *   int  pf_handle(uint64_t stval, uint64_t scause, uint64_t sepc, uint64_t sstatus)
 *   uint64_t pf_fixup(uint64_t va, uint64_t pc)                   (vm_fault.c)
 *   void linux_fault_entry(long vec, uint64_t addr)              (no return)
 *   void riscv_fault_report(regs, scause, stval, sepc, sstatus)  (no return)
 *   void arch_fpstate_zero_current(void)
 */

    /* Trapframe field offsets within struct lproc (checked in riscv64_linuxabi.h:
     * regs[0]=pc, regs[i]=x_i, status at 256, kstack_top at 264). */
    .equ TF_PC,     0
    .equ TF_RA,     8           /* x1 */
    .equ TF_SP,     16          /* x2 */
    .equ TF_GP,     24          /* x3 */
    .equ TF_TP,     32          /* x4 */
    .equ TF_T0,     40          /* x5 */
    .equ TF_T1,     48          /* x6 */
    .equ TF_T2,     56          /* x7 */
    .equ TF_S0,     64          /* x8 */
    .equ TF_S1,     72          /* x9 */
    .equ TF_A0,     80          /* x10 */
    .equ TF_A1,     88
    .equ TF_A2,     96
    .equ TF_A3,     104
    .equ TF_A4,     112
    .equ TF_A5,     120
    .equ TF_A6,     128
    .equ TF_A7,     136         /* x17: syscall number */
    .equ TF_S2,     144
    .equ TF_S3,     152
    .equ TF_S4,     160
    .equ TF_S5,     168
    .equ TF_S6,     176
    .equ TF_S7,     184
    .equ TF_S8,     192
    .equ TF_S9,     200
    .equ TF_S10,    208
    .equ TF_S11,    216
    .equ TF_T3,     224
    .equ TF_T4,     232
    .equ TF_T5,     240
    .equ TF_T6,     248
    .equ TF_STATUS, 256
    .equ TF_KSTACK, 264

    .equ PC_LPROC,  0           /* percpu->lproc */
    .equ PC_SCR,    16          /* percpu->scratch */

    .equ SSTATUS_SPP,  (1 << 8)
    .equ SSTATUS_SPIE, (1 << 5)

    .text

/****************************************************************
 * The trap vector (stvec, direct mode). Interrupts are masked on entry.
 ****************************************************************/
    .balign 4
    .global riscv_trap_vector
riscv_trap_vector:
    csrrw   tp, sscratch, tp        /* tp = old sscratch, sscratch = old tp */
    bnez    tp, user_trap           /* old sscratch != 0 -> from user */

    /* From the kernel: old sscratch was 0 (now in tp). Swap back so tp is the
     * per-cpu base again and sscratch is 0, then handle the kernel fault. */
    csrrw   tp, sscratch, tp        /* tp = per-cpu base, sscratch = 0 */
    j       kernel_trap

user_trap:
    /* tp = per-cpu base, sscratch = user tp. Park user t0 in percpu->scratch,
     * then reach the trapframe through percpu->lproc. */
    sd      t0, PC_SCR(tp)
    ld      t0, PC_LPROC(tp)        /* t0 = lproc (trapframe base) */

    sd      ra, TF_RA(t0)
    sd      sp, TF_SP(t0)
    sd      gp, TF_GP(t0)
    sd      t1, TF_T1(t0)
    sd      t2, TF_T2(t0)
    sd      s0, TF_S0(t0)
    sd      s1, TF_S1(t0)
    sd      a0, TF_A0(t0)
    sd      a1, TF_A1(t0)
    sd      a2, TF_A2(t0)
    sd      a3, TF_A3(t0)
    sd      a4, TF_A4(t0)
    sd      a5, TF_A5(t0)
    sd      a6, TF_A6(t0)
    sd      a7, TF_A7(t0)
    sd      s2, TF_S2(t0)
    sd      s3, TF_S3(t0)
    sd      s4, TF_S4(t0)
    sd      s5, TF_S5(t0)
    sd      s6, TF_S6(t0)
    sd      s7, TF_S7(t0)
    sd      s8, TF_S8(t0)
    sd      s9, TF_S9(t0)
    sd      s10, TF_S10(t0)
    sd      s11, TF_S11(t0)
    sd      t3, TF_T3(t0)
    sd      t4, TF_T4(t0)
    sd      t5, TF_T5(t0)
    sd      t6, TF_T6(t0)

    ld      t1, PC_SCR(tp)          /* user t0, parked above */
    sd      t1, TF_T0(t0)
    csrr    t1, sscratch            /* user tp */
    sd      t1, TF_TP(t0)
    csrw    sscratch, zero          /* kernel convention: sscratch = 0 */

    csrr    t1, sepc
    sd      t1, TF_PC(t0)
    csrr    t1, sstatus
    sd      t1, TF_STATUS(t0)

    ld      sp, TF_KSTACK(t0)       /* run the handler on the kernel stack */

    csrr    t1, scause
    bltz    t1, user_irq            /* interrupt: scause msb set */
    li      t2, 8                   /* ecall from U-mode */
    beq     t1, t2, user_syscall
    j       user_fault

/* ---- syscall ------------------------------------------------------------ */
user_syscall:
    /* Advance the saved pc past the 4-byte ecall so the return resumes after it;
     * a restarting signal frame winds it back (riscv64_linuxabi.h). */
    ld      t1, TF_PC(t0)
    addi    t1, t1, 4
    sd      t1, TF_PC(t0)

    /* linux_sys_dispatch(nr, a1..a5): nr = user a7, args = user a0..a4. */
    ld      a0, TF_A7(t0)
    ld      a1, TF_A0(t0)
    ld      a2, TF_A1(t0)
    ld      a3, TF_A2(t0)
    ld      a4, TF_A3(t0)
    ld      a5, TF_A4(t0)
    call    linux_sys_dispatch

    /* A blocking syscall may have switched tasks and back, so reload lproc from
     * the per-cpu base (tp is per-cpu and unchanged), store the return value in
     * user a0, and resume. */
    ld      t0, PC_LPROC(tp)
    sd      a0, TF_A0(t0)
    j       restore_tf

/* ---- fault from user ---------------------------------------------------- */
user_fault:
    /* Try to back the faulting page. pf_handle may switch tasks (it does not
     * here, but keep lproc in a callee-saved register across the call). */
    mv      s0, t0                  /* s0 = lproc (saved in the trapframe already) */
    csrr    a0, stval
    csrr    a1, scause
    ld      a2, TF_PC(s0)
    ld      a3, TF_STATUS(s0)
    call    pf_handle
    bnez    a0, 2f                  /* backed: retry with pc unchanged */

    /* Not backed: deliver a signal. Map scause to the x86-style fault vector
     * linux_fault_entry expects: illegal instruction (2) -> SIGILL (#UD, 6),
     * breakpoint (3) -> SIGILL, everything else (page faults) -> SIGSEGV
     * (#PF, 14). */
    csrr    t1, scause
    li      a0, 14
    li      t2, 2
    beq     t1, t2, 1f
    li      t2, 3
    bne     t1, t2, 3f
1:  li      a0, 6
3:  csrr    a1, stval
    call    linux_fault_entry       /* noreturn */
    j       .
2:
    mv      t0, s0
    j       restore_tf

/* ---- interrupt from user ------------------------------------------------ */
user_irq:
    /* The full integer trapframe is already saved (user_trap). Only the
     * supervisor timer interrupt drives preemption; anything else is
     * unexpected. scause has its high (interrupt) bit set, so mask it to compare
     * the cause code. */
    csrr    t1, scause
    slli    t1, t1, 1
    srli    t1, t1, 1
    li      t2, 5                   /* supervisor timer interrupt */
    bne     t1, t2, user_irq_bad

    /* The preempted user's full FP state is live. Save it on this thread's
     * kernel stack across the handler so neither the handler's C code nor a task
     * it switches to can clobber it; restore it before the return. The area is
     * ARCH_FPSTATE_SIZE (512) bytes and keeps sp 16-byte aligned. It stays below
     * sp across the reschedule, so parking and resuming this stack finds it
     * intact, mirroring the arm64 el0_irq path. */
    addi    sp, sp, -512
    mv      a0, sp
    call    arch_fpstate_save

    call    riscv_timer_ack         /* rearm stimecmp; acknowledges this tick */

    li      a0, 3                   /* cpl = user: irq_event may reschedule */
    call    irq_event

    mv      a0, sp
    call    arch_fpstate_restore
    addi    sp, sp, 512

    ld      t0, PC_LPROC(tp)        /* a reschedule may have changed the process */
    j       restore_tf

user_irq_bad:
    mv      a0, t0                  /* regs: trapframe base (regs[0]=pc, regs[i]=xi) */
    csrr    a1, scause
    csrr    a2, stval
    ld      a3, TF_PC(t0)
    ld      a4, TF_STATUS(t0)
    call    riscv_fault_report      /* noreturn */
    j       .

/****************************************************************
 * Restore the user register set from the trapframe at t0 and sret. Shared by
 * the syscall return, the fault retry, and linux_resume.
 ****************************************************************/
restore_tf:
    csrw    sscratch, tp            /* arm the next user trap's swap (per-cpu base) */
    ld      t1, TF_PC(t0)
    csrw    sepc, t1
    ld      t1, TF_STATUS(t0)
    csrw    sstatus, t1

    ld      ra, TF_RA(t0)
    ld      sp, TF_SP(t0)
    ld      gp, TF_GP(t0)
    ld      t1, TF_T1(t0)
    ld      t2, TF_T2(t0)
    ld      s0, TF_S0(t0)
    ld      s1, TF_S1(t0)
    ld      a0, TF_A0(t0)
    ld      a1, TF_A1(t0)
    ld      a2, TF_A2(t0)
    ld      a3, TF_A3(t0)
    ld      a4, TF_A4(t0)
    ld      a5, TF_A5(t0)
    ld      a6, TF_A6(t0)
    ld      a7, TF_A7(t0)
    ld      s2, TF_S2(t0)
    ld      s3, TF_S3(t0)
    ld      s4, TF_S4(t0)
    ld      s5, TF_S5(t0)
    ld      s6, TF_S6(t0)
    ld      s7, TF_S7(t0)
    ld      s8, TF_S8(t0)
    ld      s9, TF_S9(t0)
    ld      s10, TF_S10(t0)
    ld      s11, TF_S11(t0)
    ld      t3, TF_T3(t0)
    ld      t4, TF_T4(t0)
    ld      t5, TF_T5(t0)
    ld      t6, TF_T6(t0)
    ld      tp, TF_TP(t0)           /* user tp (per-cpu base now only in sscratch) */
    ld      t0, TF_T0(t0)           /* user t0 last: frees the trapframe pointer */
    sret

/****************************************************************
 * Kernel-mode trap (fault taken while the libOS runs). tp = per-cpu base,
 * sscratch = 0. Save the full register set on the current kernel stack, try to
 * back the page or apply a uaccess/kprobe fixup, then retry; otherwise report.
 ****************************************************************/
kernel_trap:
    addi    sp, sp, -256
    sd      ra, 8(sp)
    sd      gp, 24(sp)
    sd      t0, 40(sp)
    sd      t1, 48(sp)
    sd      t2, 56(sp)
    sd      s0, 64(sp)
    sd      s1, 72(sp)
    sd      a0, 80(sp)
    sd      a1, 88(sp)
    sd      a2, 96(sp)
    sd      a3, 104(sp)
    sd      a4, 112(sp)
    sd      a5, 120(sp)
    sd      a6, 128(sp)
    sd      a7, 136(sp)
    sd      s2, 144(sp)
    sd      s3, 152(sp)
    sd      s4, 160(sp)
    sd      s5, 168(sp)
    sd      s6, 176(sp)
    sd      s7, 184(sp)
    sd      s8, 192(sp)
    sd      s9, 200(sp)
    sd      s10, 208(sp)
    sd      s11, 216(sp)
    sd      t3, 224(sp)
    sd      t4, 232(sp)
    sd      t5, 240(sp)
    sd      t6, 248(sp)

    csrr    t1, scause
    bltz    t1, kirq                /* an unexpected kernel interrupt */

    /* Demand-map a kernel access to a user page (a copy routine), else apply a
     * uaccess/kprobe fixup, else report. */
    csrr    a0, stval
    csrr    a1, scause
    csrr    a2, sepc
    csrr    a3, sstatus
    call    pf_handle
    bnez    a0, kretry

    csrr    a0, stval
    csrr    a1, sepc
    call    pf_fixup
    beqz    a0, kreport
    csrw    sepc, a0                /* resume at the fixup pad */

kretry:
    ld      ra, 8(sp)
    ld      gp, 24(sp)
    ld      t0, 40(sp)
    ld      t1, 48(sp)
    ld      t2, 56(sp)
    ld      s0, 64(sp)
    ld      s1, 72(sp)
    ld      a0, 80(sp)
    ld      a1, 88(sp)
    ld      a2, 96(sp)
    ld      a3, 104(sp)
    ld      a4, 112(sp)
    ld      a5, 120(sp)
    ld      a6, 128(sp)
    ld      a7, 136(sp)
    ld      s2, 144(sp)
    ld      s3, 152(sp)
    ld      s4, 160(sp)
    ld      s5, 168(sp)
    ld      s6, 176(sp)
    ld      s7, 184(sp)
    ld      s8, 192(sp)
    ld      s9, 200(sp)
    ld      s10, 208(sp)
    ld      s11, 216(sp)
    ld      t3, 224(sp)
    ld      t4, 232(sp)
    ld      t5, 240(sp)
    ld      t6, 248(sp)
    addi    sp, sp, 256
    sret

kirq:
    /* The kernel runs with sstatus.SIE clear, so a timer tick is never expected
     * here, but a stray supervisor timer interrupt must be acknowledged rather
     * than reported fatal: ack it and return without rescheduling (the kernel is
     * cooperative). Anything else falls through to the report. The kernel-trap
     * frame is intact on sp across the C call, and kretry restores it. */
    csrr    t1, scause
    slli    t1, t1, 1
    srli    t1, t1, 1
    li      t2, 5                   /* supervisor timer interrupt */
    bne     t1, t2, kreport
    call    riscv_timer_ack
    j       kretry
kreport:
    /* Unrecoverable kernel fault (or unexpected interrupt): report the saved
     * frame. riscv_fault_report wants regs[1..31] at regs+8.., so pass sp-8 so
     * that offset 8 (TF_RA) lands on the saved ra. */
    addi    a0, sp, -8
    csrr    a1, scause
    csrr    a2, stval
    csrr    a3, sepc
    csrr    a4, sstatus
    call    riscv_fault_report      /* noreturn */
    j       .

/****************************************************************
 * linux_jump / linux_resume: enter user code in U-mode.
 ****************************************************************/
    .global linux_jump
linux_jump:
    /* a0 = entry, a1 = user sp. Return to U-mode (SPP=0) with interrupts enabled
     * after sret (SPIE=1), so a future preemption timer can interrupt a user
     * loop; the kernel always runs with interrupts masked. */
    li      t0, SSTATUS_SPP
    csrc    sstatus, t0             /* SPP = 0: sret returns to U-mode */
    li      t0, SSTATUS_SPIE
    csrs    sstatus, t0             /* SPIE = 1: SIE set after sret */
    csrw    sepc, a0
    csrw    sscratch, tp            /* arm the first user trap's swap */

    mv      s1, a1                  /* preserve the user sp across the FP zero */
    call    arch_fpstate_zero_current   /* a fresh image starts with clean FP */
    mv      sp, s1                  /* user sp */

    li      ra, 0
    li      gp, 0
    li      tp, 0                   /* user TLS starts null */
    li      t0, 0
    li      t1, 0
    li      t2, 0
    li      s0, 0
    li      s1, 0
    li      a0, 0
    li      a1, 0
    li      a2, 0
    li      a3, 0
    li      a4, 0
    li      a5, 0
    li      a6, 0
    li      a7, 0
    li      s2, 0
    li      s3, 0
    li      s4, 0
    li      s5, 0
    li      s6, 0
    li      s7, 0
    li      s8, 0
    li      s9, 0
    li      s10, 0
    li      s11, 0
    li      t3, 0
    li      t4, 0
    li      t5, 0
    li      t6, 0
    sret

    .global linux_resume
linux_resume:
    /* a0 = struct lproc * (its trapframe is the first field). Resume from the
     * frame: a forked child (a0 = 0), or a freshly spawned thread. */
    mv      t0, a0
    j       restore_tf

    .section .note.GNU-stack, "", @progbits
