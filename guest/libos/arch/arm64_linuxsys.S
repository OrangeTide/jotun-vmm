/* arm64_linuxsys.S : the SVC trap, abort handling, and user entry for the Linux
 * guest on AArch64. The x86-64 counterpart is arch/x86_64_linuxsys.S.
 *
 * The Linux process runs at EL0t (unprivileged, using SP_EL0 as its stack);
 * the libOS runs at EL1h (privileged, using SP_EL1). Any exception from user
 * mode takes the Lower EL AArch64 vectors (0x400..0x580) and switches to SP_EL1,
 * which linux_jump/linux_resume point at the process's private handler stack.
 * So a fault taken on a bad user stack still has a good stack to run on, the way
 * the x86 side uses an IST.
 *
 * A synchronous exception from the app (vector offset 0x400) is either an SVC
 * (ESR_EL1.EC == 0x15), dispatched as a syscall, or a data/instruction abort,
 * handled by pf_handle (demand-mapping user pages or delivering SIGSEGV on a
 * kernel-only/unmapped fault). A synchronous exception from the kernel (offset
 * 0x200) is a fault the kernel took reaching user memory, also sent to pf_handle.
 *
 * Several processes run as cooperatively scheduled libOS tasks, so the SVC path
 * saves the full user register set into the running process's trapframe (so a
 * blocking syscall can yield and resume, and fork/clone can copy the frame),
 * runs the C dispatcher on SP_EL1, then restores the frame and returns with
 * eret. The running process is lproc_cur (linuxelf.c), whose first field is the
 * trapframe at the TF_* offsets below, then kstack_top.
 *
 * The C side (linuxelf.c) provides:
 *   long linux_sys_dispatch(long nr, long a1, long a2, long a3, long a4, long a5)
 *   int  pf_handle(uint64_t far, uint64_t esr, uint64_t elr, uint64_t spsr)
 *   uint64_t pf_fixup(uint64_t far, uint64_t elr)   (arm64_vmspace.c)
 *   void arm64_fault_report(uint64_t far, uint64_t esr, uint64_t elr)  (no return)
 */

/* Trapframe field offsets within struct lproc (checked in arm64_linuxabi.h). */
#define TF_X0      0
#define TF_X8      64        /* syscall number */
#define TF_X30     240
#define TF_SP      248       /* user stack (SP_EL0) */
#define TF_PC      256       /* ELR_EL1 */
#define TF_PSTATE  264       /* SPSR_EL1 */
#define TF_TPIDR   272       /* TPIDR_EL0 */
#define TF_KSTACK  280       /* top of the handler stack */

    .text

/****************************************************************
 * Exception vector table (VBAR_EL1). Sixteen entries of 0x80 bytes:
 * four groups of four (sync, IRQ, FIQ, SError). The app runs at EL0t,
 * so its exceptions use the "lower EL, AArch64" group (0x400);
 * kernel faults use "current EL with SP_ELx" (0x200).
 ****************************************************************/
    .balign 0x800
    .global arm64_vectors
arm64_vectors:
    /* Current EL with SP_EL0 (unused; kernel uses SP_EL1). */
    .balign 0x80
    b   serror_entry            /* 0x000 */
    .balign 0x80
    b   serror_entry            /* 0x080 */
    .balign 0x80
    b   serror_entry            /* 0x100 */
    .balign 0x80
    b   serror_entry            /* 0x180 */

    /* Current EL with SP_ELx (the kernel, running EL1h). */
    .balign 0x80
    b   abort_entry             /* 0x200 synchronous: kernel fault */
    .balign 0x80
    b   hang                    /* 0x280 IRQ */
    .balign 0x80
    b   hang                    /* 0x300 FIQ */
    .balign 0x80
    b   serror_entry            /* 0x380 SError */

    /* Lower EL, AArch64 (the app, running EL0t). */
    .balign 0x80
    b   el0_sync                /* 0x400 synchronous: SVC or fault */
    .balign 0x80
    b   el0_irq                 /* 0x480 IRQ: a preemption tick in user code */
    .balign 0x80
    b   el0_irq                 /* 0x500 FIQ: KVM's vGICv2 signals the group-0
                                   preemption SPI as an FIQ, so take it here too */
    .balign 0x80
    b   serror_entry            /* 0x580 SError */

    /* Lower EL, AArch32 (unused). */
    .balign 0x80
    b   hang                    /* 0x600 */
    .balign 0x80
    b   hang                    /* 0x680 */
    .balign 0x80
    b   hang                    /* 0x700 */
    .balign 0x80
    b   hang                    /* 0x780 */

/****************************************************************
 * App synchronous exception: SVC -> syscall, else -> abort.
 ****************************************************************/
el0_sync:
    /* On SP_EL1 (the process handler stack). Peek at ESR without disturbing the
     * app registers: stash x0, read the exception class, branch. */
    str     x0, [sp, #-16]!
    mrs     x0, esr_el1
    lsr     x0, x0, #26             /* EC in bits [31:26] */
    cmp     x0, #0x15               /* SVC from AArch64 */
    b.ne    1f
    ldr     x0, [sp], #16           /* restore x0 */
    b       svc_entry
1:
    ldr     x0, [sp], #16           /* restore x0 */
    b       abort_entry

/****************************************************************
 * SVC: save the user frame, dispatch, restore, eret.
 ****************************************************************/
svc_entry:
    /* Free x0,x1 by parking them on SP_EL1, then reach the trapframe via
     * lproc_cur (its first field is the trapframe). */
    stp     x0, x1, [sp, #-16]!
    mrs     x0, tpidr_el1
    ldr     x0, [x0]

    stp     x2,  x3,  [x0, #16]
    stp     x4,  x5,  [x0, #32]
    stp     x6,  x7,  [x0, #48]
    stp     x8,  x9,  [x0, #64]
    stp     x10, x11, [x0, #80]
    stp     x12, x13, [x0, #96]
    stp     x14, x15, [x0, #112]
    stp     x16, x17, [x0, #128]
    stp     x18, x19, [x0, #144]
    stp     x20, x21, [x0, #160]
    stp     x22, x23, [x0, #176]
    stp     x24, x25, [x0, #192]
    stp     x26, x27, [x0, #208]
    stp     x28, x29, [x0, #224]
    str     x30,      [x0, #240]

    ldp     x2, x3, [sp], #16       /* the parked x0, x1 */
    stp     x2, x3, [x0, #0]

    mrs     x2, sp_el0
    str     x2, [x0, #TF_SP]
    mrs     x2, elr_el1
    str     x2, [x0, #TF_PC]
    mrs     x2, spsr_el1
    str     x2, [x0, #TF_PSTATE]
    mrs     x2, tpidr_el0
    str     x2, [x0, #TF_TPIDR]

    /* linux_sys_dispatch(nr, a1..a5): nr is x8, args are x0..x4. x19 is
     * callee-saved, so the trapframe pointer survives the call. */
    mov     x19, x0
    ldr     x0, [x19, #TF_X8]       /* nr */
    ldr     x1, [x19, #0]           /* a1 (user x0) */
    ldr     x2, [x19, #8]           /* a2 (user x1) */
    ldr     x3, [x19, #16]          /* a3 (user x2) */
    ldr     x4, [x19, #24]          /* a4 (user x3) */
    ldr     x5, [x19, #32]          /* a5 (user x4) */
    bl      linux_sys_dispatch

    /* A blocking syscall may have switched tasks and back, so reload lproc_cur,
     * store the return value, and resume. */
    mrs     x19, tpidr_el1
    ldr     x19, [x19]
    str     x0, [x19, #TF_X0]
    b       restore_tf

/* Restore the user register set from the trapframe at x19 and eret. Shared by
 * the syscall return and linux_resume. SP_EL1 is already the handler stack. */
restore_tf:
    ldr     x0, [x19, #TF_SP]
    msr     sp_el0, x0
    ldr     x0, [x19, #TF_PC]
    msr     elr_el1, x0
    ldr     x0, [x19, #TF_PSTATE]
    msr     spsr_el1, x0
    ldr     x0, [x19, #TF_TPIDR]
    msr     tpidr_el0, x0

    ldp     x0,  x1,  [x19, #0]
    ldp     x2,  x3,  [x19, #16]
    ldp     x4,  x5,  [x19, #32]
    ldp     x6,  x7,  [x19, #48]
    ldp     x8,  x9,  [x19, #64]
    ldp     x10, x11, [x19, #80]
    ldp     x12, x13, [x19, #96]
    ldp     x14, x15, [x19, #112]
    ldp     x16, x17, [x19, #128]
    ldr     x18,      [x19, #144]
    ldp     x20, x21, [x19, #160]
    ldp     x22, x23, [x19, #176]
    ldp     x24, x25, [x19, #192]
    ldp     x26, x27, [x19, #208]
    ldp     x28, x29, [x19, #224]
    ldr     x30,      [x19, #240]
    ldr     x19,      [x19, #152]   /* finally the user x19 */
    eret

/****************************************************************
 * App IRQ (vector 0x480, taken from EL0t): a preemption tick delivered while a
 * Linux user thread runs. Save the full user register set into the running
 * process's trapframe exactly as svc_entry does, run the C event handler on
 * SP_EL1 (it acknowledges the host IRQ line and may reschedule to another task),
 * then restore the frame and eret. Taking the IRQ masked DAIF, so the handler
 * runs without nesting; the kernel itself always runs with IRQs masked, so this
 * vector only ever fires from user mode.
 ****************************************************************/
el0_irq:
    stp     x0, x1, [sp, #-16]!
    mrs     x0, tpidr_el1
    ldr     x0, [x0]

    stp     x2,  x3,  [x0, #16]
    stp     x4,  x5,  [x0, #32]
    stp     x6,  x7,  [x0, #48]
    stp     x8,  x9,  [x0, #64]
    stp     x10, x11, [x0, #80]
    stp     x12, x13, [x0, #96]
    stp     x14, x15, [x0, #112]
    stp     x16, x17, [x0, #128]
    stp     x18, x19, [x0, #144]
    stp     x20, x21, [x0, #160]
    stp     x22, x23, [x0, #176]
    stp     x24, x25, [x0, #192]
    stp     x26, x27, [x0, #208]
    stp     x28, x29, [x0, #224]
    str     x30,      [x0, #240]

    ldp     x2, x3, [sp], #16       /* the parked x0, x1 */
    stp     x2, x3, [x0, #0]

    mrs     x2, sp_el0
    str     x2, [x0, #TF_SP]
    mrs     x2, elr_el1
    str     x2, [x0, #TF_PC]
    mrs     x2, spsr_el1
    str     x2, [x0, #TF_PSTATE]
    mrs     x2, tpidr_el0
    str     x2, [x0, #TF_TPIDR]

    /* Save the full FP/SIMD state around the handler. This is an asynchronous
     * preemption, so every vector register is live user state; the handler may
     * switch to another task that uses NEON, which would otherwise clobber it.
     * (ctx_switch now spills the full state too, so this area is belt and
     * braces for the handler's own C code.) Carve a 528-byte area
     * on the kernel handler stack (SP_EL1), 16-byte aligned, holding q0-q31 and
     * FPSR/FPCR. SP stays on the area across the call, so a reschedule that
     * parks and resumes this stack finds it intact, mirroring the x86 ISR. */
    /* The kernel is assembled -mgeneral-regs-only, so enable FP+SIMD encodings
     * for the save/restore here; this only lets the assembler emit them. */
    .arch_extension fp
    .arch_extension simd
    sub     sp, sp, #528
    stp     q0,  q1,  [sp, #0]
    stp     q2,  q3,  [sp, #32]
    stp     q4,  q5,  [sp, #64]
    stp     q6,  q7,  [sp, #96]
    stp     q8,  q9,  [sp, #128]
    stp     q10, q11, [sp, #160]
    stp     q12, q13, [sp, #192]
    stp     q14, q15, [sp, #224]
    stp     q16, q17, [sp, #256]
    stp     q18, q19, [sp, #288]
    stp     q20, q21, [sp, #320]
    stp     q22, q23, [sp, #352]
    stp     q24, q25, [sp, #384]
    stp     q26, q27, [sp, #416]
    stp     q28, q29, [sp, #448]
    stp     q30, q31, [sp, #480]
    mrs     x1, fpsr
    mrs     x2, fpcr
    add     x3, sp, #512            /* GP stp cannot reach a 512 offset directly */
    stp     x1, x2, [x3]

    bl      arm64_irq_entry         /* ack the host line; may switch tasks */

    /* Restore the FP/SIMD state (SP still points at the save area). */
    ldp     q0,  q1,  [sp, #0]
    ldp     q2,  q3,  [sp, #32]
    ldp     q4,  q5,  [sp, #64]
    ldp     q6,  q7,  [sp, #96]
    ldp     q8,  q9,  [sp, #128]
    ldp     q10, q11, [sp, #160]
    ldp     q12, q13, [sp, #192]
    ldp     q14, q15, [sp, #224]
    ldp     q16, q17, [sp, #256]
    ldp     q18, q19, [sp, #288]
    ldp     q20, q21, [sp, #320]
    ldp     q22, q23, [sp, #352]
    ldp     q24, q25, [sp, #384]
    ldp     q26, q27, [sp, #416]
    ldp     q28, q29, [sp, #448]
    ldp     q30, q31, [sp, #480]
    add     x3, sp, #512
    ldp     x1, x2, [x3]
    msr     fpsr, x1
    msr     fpcr, x2
    add     sp, sp, #528

    /* A reschedule may have run other tasks and returned here, so reload
     * lproc_cur before restoring this process's frame. */
    mrs     x19, tpidr_el1
    ldr     x19, [x19]
    b       restore_tf

/****************************************************************
 * Abort: demand-map the faulting page, then retry. The faulting PC is left in
 * ELR_EL1 unchanged, so eret re-executes the access. Runs on SP_EL1 (the app's
 * handler stack for an app fault, the kernel's own stack for a kernel fault).
 * Save every register so the retry sees exactly the pre-fault state.
 ****************************************************************/
abort_entry:
    sub     sp, sp, #256
    stp     x0,  x1,  [sp, #0]
    stp     x2,  x3,  [sp, #16]
    stp     x4,  x5,  [sp, #32]
    stp     x6,  x7,  [sp, #48]
    stp     x8,  x9,  [sp, #64]
    stp     x10, x11, [sp, #80]
    stp     x12, x13, [sp, #96]
    stp     x14, x15, [sp, #112]
    stp     x16, x17, [sp, #128]
    stp     x18, x19, [sp, #144]
    stp     x20, x21, [sp, #160]
    stp     x22, x23, [sp, #176]
    stp     x24, x25, [sp, #192]
    stp     x26, x27, [sp, #208]
    stp     x28, x29, [sp, #224]
    str     x30,      [sp, #240]

    /* A wild kernel branch: an instruction-fetch abort (EC 0x21, same EL) taken
     * from EL1h is the kernel executing in unmapped memory. pf_handle would mask
     * it by mapping the page, so catch it here and report the saved frame, which
     * names the bad target register and the call site (x30). */
    mrs     x2, esr_el1
    lsr     x3, x2, #26
    cmp     x3, #0x21
    b.ne    .Labort_pf
    mrs     x3, spsr_el1
    and     x3, x3, #0xf
    cmp     x3, #0x5                /* EL1h: kernel, not an EL1t app fetch */
    b.ne    .Labort_pf
    /* An armed kprobe (vm_fault.c) may expect this fetch to fault: pf_fixup
     * gives its landing pad. Only the kprobe returns nonzero here -- a
     * uaccess fixup needs a user-window VA, and this VA is not one. */
    mrs     x0, far_el1
    mrs     x1, elr_el1
    bl      pf_fixup
    cbz     x0, .Lwild_report
    msr     elr_el1, x0
    b       .Labort_retry
.Lwild_report:
    mov     x0, sp                  /* saved x0..x30 */
    mrs     x1, far_el1
    mrs     x2, elr_el1
    add     x3, sp, #256            /* live SP_EL1 at the faulting fetch */
    bl      arm64_wild_branch_report
    b       .
.Labort_pf:
    mrs     x0, far_el1
    mrs     x1, esr_el1
    mrs     x2, elr_el1
    mrs     x3, spsr_el1
    bl      pf_handle
    cbz     w0, 9f                  /* 0: not a page we can fill */

.Labort_retry:
    ldp     x0,  x1,  [sp, #0]
    ldp     x2,  x3,  [sp, #16]
    ldp     x4,  x5,  [sp, #32]
    ldp     x6,  x7,  [sp, #48]
    ldp     x8,  x9,  [sp, #64]
    ldp     x10, x11, [sp, #80]
    ldp     x12, x13, [sp, #96]
    ldp     x14, x15, [sp, #112]
    ldp     x16, x17, [sp, #128]
    ldp     x18, x19, [sp, #144]
    ldp     x20, x21, [sp, #160]
    ldp     x22, x23, [sp, #176]
    ldp     x24, x25, [sp, #192]
    ldp     x26, x27, [sp, #208]
    ldp     x28, x29, [sp, #224]
    ldr     x30,      [sp, #240]
    add     sp, sp, #256
    eret

9:
    /* pf_handle declined to back the page. If the fault came from the app (it
     * runs at EL0t, so SPSR_EL1.M[3:0] == 0b0000), deliver a signal to it; a
     * fault from the kernel itself (EL1h) is unrecoverable. */
    mrs     x0, spsr_el1
    and     x0, x0, #0xf
    cbnz    x0, 7f                  /* not EL0t */

    /* Save the faulting app context into lproc_cur->tf (its first field), the
     * way svc_entry does, so linux_fault_entry can run a handler against it. The
     * app's x0..x30 are on the abort stack at sp+0..240. */
    mrs     x1, tpidr_el1
    ldr     x1, [x1]
    ldp     x2, x3, [sp, #0]
    stp     x2, x3, [x1, #0]
    ldp     x2, x3, [sp, #16]
    stp     x2, x3, [x1, #16]
    ldp     x2, x3, [sp, #32]
    stp     x2, x3, [x1, #32]
    ldp     x2, x3, [sp, #48]
    stp     x2, x3, [x1, #48]
    ldp     x2, x3, [sp, #64]
    stp     x2, x3, [x1, #64]
    ldp     x2, x3, [sp, #80]
    stp     x2, x3, [x1, #80]
    ldp     x2, x3, [sp, #96]
    stp     x2, x3, [x1, #96]
    ldp     x2, x3, [sp, #112]
    stp     x2, x3, [x1, #112]
    ldp     x2, x3, [sp, #128]
    stp     x2, x3, [x1, #128]
    ldp     x2, x3, [sp, #144]
    stp     x2, x3, [x1, #144]
    ldp     x2, x3, [sp, #160]
    stp     x2, x3, [x1, #160]
    ldp     x2, x3, [sp, #176]
    stp     x2, x3, [x1, #176]
    ldp     x2, x3, [sp, #192]
    stp     x2, x3, [x1, #192]
    ldp     x2, x3, [sp, #208]
    stp     x2, x3, [x1, #208]
    ldp     x2, x3, [sp, #224]
    stp     x2, x3, [x1, #224]
    ldr     x2, [sp, #240]
    str     x2, [x1, #240]
    mrs     x2, sp_el0
    str     x2, [x1, #TF_SP]
    mrs     x2, elr_el1
    str     x2, [x1, #TF_PC]
    mrs     x2, spsr_el1
    str     x2, [x1, #TF_PSTATE]
    mrs     x2, tpidr_el0
    str     x2, [x1, #TF_TPIDR]

    /* Map the ESR exception class to the x86-style fault vector that
     * fault_signal expects: an undefined instruction or a software breakpoint
     * (BRK, what __builtin_trap emits) -> SIGILL (#UD, vec 6), a trapped
     * floating-point exception -> SIGFPE (#DE, vec 0), everything else (data and
     * instruction aborts) -> SIGSEGV (#PF, vec 14). Note an integer divide by
     * zero does not trap on AArch64, so it raises no signal here. */
    mrs     x3, esr_el1
    lsr     x3, x3, #26
    mov     x0, #14
    cmp     x3, #0x00               /* unknown / undefined instruction */
    b.eq    1f
    cmp     x3, #0x3c               /* BRK (software breakpoint) */
    b.eq    1f
    cmp     x3, #0x2c               /* trapped floating-point exception */
    b.ne    2f
    mov     x0, #0
    b       2f
1:  mov     x0, #6
2:  mrs     x1, far_el1
    bl      linux_fault_entry       /* noreturn: runs the handler or kills */
    b       .

7:
    /* The kernel faulted. A user copy ends early (uaccess.h); anything else is
     * fatal. x29 and x30 are reloaded for the backtrace. */
    mrs     x0, far_el1
    mrs     x1, elr_el1
    bl      pf_fixup
    cbz     x0, 6f
    msr     elr_el1, x0
    b       .Labort_retry
6:  ldp     x28, x29, [sp, #224]
    ldr     x30,      [sp, #240]

    /* Unrecoverable: report and halt. arm64_fault_report does not return. x29/x30
     * hold the fault-time frame pointer and link register, so pass them to dump
     * the kernel call chain. */
    mov     x4, x29
    mov     x5, x30
    mrs     x0, far_el1
    mrs     x1, esr_el1
    mrs     x2, elr_el1
    mrs     x3, spsr_el1
    bl      arm64_fault_report
    b       .

serror_entry:
    mov     x4, x29
    mov     x5, x30
    mrs     x0, far_el1
    mrs     x1, esr_el1
    mrs     x2, elr_el1
    mrs     x3, spsr_el1
    bl      arm64_fault_report
    b       .

hang:
    b       .

/****************************************************************
 * linux_jump / linux_resume: enter user code at EL0t.
 ****************************************************************/
    .global linux_jump
linux_jump:
    /* x0 = entry, x1 = user sp. Enter EL0t (unprivileged, SP_EL0) with IRQ
     * unmasked so the preemption timer can interrupt a user compute loop; FIQ,
     * SError and Debug stay masked. The kernel runs with all interrupts masked,
     * so only user code is preemptible. SP_EL1 is the handler stack for the
     * first exception. */
    msr     daifset, #0xf
    bl      arch_fpstate_zero_current   /* a fresh image starts with clean FP state */
    msr     sp_el0, x1
    msr     elr_el1, x0
    mov     x2, #0x300             /* SPSR: EL0t (M=0b0000), DAIF=0b1100 (I and F clear) */
    msr     spsr_el1, x2

    mrs     x2, tpidr_el1
    ldr     x2, [x2]
    ldr     x2, [x2, #TF_KSTACK]
    mov     sp, x2                  /* SP_EL1 = handler stack */

    mov     x0, #0
    mov     x1, #0
    mov     x2, #0
    mov     x3, #0                  /* SysV: no atexit function to register */
    mov     x29, #0
    mov     x30, #0
    eret

    .global linux_resume
linux_resume:
    /* x0 = struct lproc * (its trapframe is the first field). Resume from the
     * frame: a forked child (x0 = 0), or a freshly spawned thread. */
    msr     daifset, #0xf
    mov     x19, x0
    ldr     x2, [x19, #TF_KSTACK]
    mov     sp, x2                  /* SP_EL1 = handler stack */
    b       restore_tf

    .section .note.GNU-stack, "", %progbits
