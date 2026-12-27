/* riscv64_uaccess.S : copies to and from user memory. See uaccess.h.
 *
 * S-mode cannot touch U pages unless sstatus.SUM is set, so each routine sets
 * SUM around its accesses and clears it on the way out, the way the arm64 side
 * brackets PAN. a2 always holds the bytes still to move and drops only after a
 * step has completed, so the fixup can return it. A user access that faults and
 * that vm_fault declines resumes at uaccess_fixup (pf_fixup, vm_fault.c), which
 * clears SUM and returns the remaining count; the caller turns a nonzero return
 * into EFAULT. Leaf code with no stack frame, so the fixup returns through ra.
 *
 * The SUM bit is sstatus[18]; li into a temporary since csrs/csrc take only a
 * 5-bit immediate. Byte/word at a time: correctness over speed for this cut. */

    .equ SUM, (1 << 18)

    .text
    .global uaccess_start
uaccess_start:

    .global arch_user_read
arch_user_read:                     /* a0 dst, a1 user src, a2 n */
    li      t0, SUM
    csrs    sstatus, t0
1:  beqz    a2, 3f
    lb      t1, 0(a1)               /* user load: may fault */
    sb      t1, 0(a0)
    addi    a0, a0, 1
    addi    a1, a1, 1
    addi    a2, a2, -1
    j       1b
3:  csrc    sstatus, t0
    li      a0, 0
    ret

    .global arch_user_write
arch_user_write:                    /* a0 user dst, a1 src, a2 n */
    li      t0, SUM
    csrs    sstatus, t0
1:  beqz    a2, 3f
    lb      t1, 0(a1)               /* kernel src */
    sb      t1, 0(a0)               /* user store: may fault */
    addi    a0, a0, 1
    addi    a1, a1, 1
    addi    a2, a2, -1
    j       1b
3:  csrc    sstatus, t0
    li      a0, 0
    ret

    .global arch_user_zero
arch_user_zero:                     /* a0 user dst, a1 n */
    mv      a2, a1
    li      t0, SUM
    csrs    sstatus, t0
1:  beqz    a2, 3f
    sb      zero, 0(a0)             /* user store: may fault */
    addi    a0, a0, 1
    addi    a2, a2, -1
    j       1b
3:  csrc    sstatus, t0
    li      a0, 0
    ret

    .global arch_user_load32
arch_user_load32:                   /* a0 dst, a1 user src */
    li      a2, 4
    li      t0, SUM
    csrs    sstatus, t0
    lw      t1, 0(a1)               /* user load: may fault */
    sw      t1, 0(a0)
    csrc    sstatus, t0
    li      a0, 0
    ret

    .global arch_user_store32
arch_user_store32:                  /* a0 user dst, a1 value */
    li      a2, 4
    li      t0, SUM
    csrs    sstatus, t0
    fence   rw, rw
    sw      a1, 0(a0)               /* user store: may fault */
    csrc    sstatus, t0
    li      a0, 0
    ret

    .global uaccess_end
uaccess_end:

    .global uaccess_fixup
uaccess_fixup:
    li      t0, SUM
    csrc    sstatus, t0
    mv      a0, a2
    ret

    /* kprobe stubs (kprobe.c): one access, then 0; the fixup pad, reached when
     * the access faults on an armed address (vm_fault.c), returns 1. Outside the
     * uaccess bracket above, so in_uaccess stays false. These touch kernel probe
     * pages, not user memory, so they do not set SUM. */
    .global arch_kprobe_write
arch_kprobe_write:                  /* a0 ptr, a1 value */
    sb      a1, 0(a0)
    li      a0, 0
    ret

    .global arch_kprobe_read
arch_kprobe_read:                   /* a0 ptr */
    lb      a1, 0(a0)
    li      a0, 0
    ret

    /* jr, not jalr: jalr would overwrite ra (the wrapper's return address) with
     * the stub's continuation, and the fixup pad's ret would loop. With jr, ra
     * still holds the wrapper's address, the target's own ret returns straight to
     * it with a0 = 0, and a fetch fault lands on the pad below with ra intact. */
    .global arch_kprobe_call
arch_kprobe_call:                   /* a0 fn ptr */
    mv      t0, a0
    li      a0, 0
    jr      t0

    .global kprobe_fixup
kprobe_fixup:
    li      a0, 1
    ret

    .section .note.GNU-stack, "", @progbits
