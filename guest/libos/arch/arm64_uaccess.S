/* arm64_uaccess.S : copies to and from user memory. See uaccess.h.
 *
 * The user side uses the unprivileged loads and stores (LDTR, STTR), which are
 * checked as EL0 would be and are exempt from PAN. x2 always holds the bytes
 * still to move, and only drops after a step has completed, so the fixup can
 * return it. Leaf code with no stack, so the fixup returns through x30. */

    .text
    .global uaccess_start
uaccess_start:

    .global arch_user_read
arch_user_read:                     /* x0 dst, x1 user src, x2 n */
1:  cmp     x2, #32
    b.lo    2f
    ldtr    x3, [x1]
    ldtr    x4, [x1, #8]
    ldtr    x5, [x1, #16]
    ldtr    x6, [x1, #24]
    stp     x3, x4, [x0], #16
    stp     x5, x6, [x0], #16
    add     x1, x1, #32
    sub     x2, x2, #32
    b       1b
2:  cbz     x2, 3f
    ldtrb   w3, [x1]
    strb    w3, [x0], #1
    add     x1, x1, #1
    sub     x2, x2, #1
    b       2b
3:  mov     x0, #0
    ret

    .global arch_user_write
arch_user_write:                    /* x0 user dst, x1 src, x2 n */
1:  cmp     x2, #32
    b.lo    2f
    ldp     x3, x4, [x1], #16
    ldp     x5, x6, [x1], #16
    sttr    x3, [x0]
    sttr    x4, [x0, #8]
    sttr    x5, [x0, #16]
    sttr    x6, [x0, #24]
    add     x0, x0, #32
    sub     x2, x2, #32
    b       1b
2:  cbz     x2, 3f
    ldrb    w3, [x1], #1
    sttrb   w3, [x0]
    add     x0, x0, #1
    sub     x2, x2, #1
    b       2b
3:  mov     x0, #0
    ret

    .global arch_user_zero
arch_user_zero:                     /* x0 user dst, x1 n */
    mov     x2, x1
1:  cmp     x2, #32
    b.lo    2f
    sttr    xzr, [x0]
    sttr    xzr, [x0, #8]
    sttr    xzr, [x0, #16]
    sttr    xzr, [x0, #24]
    add     x0, x0, #32
    sub     x2, x2, #32
    b       1b
2:  cbz     x2, 3f
    sttrb   wzr, [x0]
    add     x0, x0, #1
    sub     x2, x2, #1
    b       2b
3:  mov     x0, #0
    ret

    .global arch_user_load32
arch_user_load32:                   /* x0 dst, x1 user src */
    mov     x2, #4
    ldtr    w3, [x1]
    str     w3, [x0]
    mov     x0, #0
    ret

    .global arch_user_store32
arch_user_store32:                  /* x0 user dst, w1 value */
    mov     x2, #4
    dmb     ish
    sttr    w1, [x0]
    mov     x0, #0
    ret

    .global uaccess_end
uaccess_end:

    .global uaccess_fixup
uaccess_fixup:
    mov     x0, x2
    ret

    /* kprobe stubs (kprobe.c): one access, then 0; the fixup pad, reached
     * when the access faults on an armed address (vm_fault.c), returns 1.
     * Outside the uaccess bracket above, so in_uaccess stays false. */
    .global arch_kprobe_write
arch_kprobe_write:                  /* x0 ptr, w1 value */
    strb    w1, [x0]
    mov     x0, #0
    ret

    .global arch_kprobe_read
arch_kprobe_read:                   /* x0 ptr */
    ldrb    w1, [x0]
    mov     x0, #0
    ret

    /* Branch, not blr: blr would overwrite x30 (the wrapper's return
     * address) with the stub's continuation, and the fixup pad's ret would
     * land there and loop. With br, x30 still holds the wrapper's address,
     * the target's own ret returns straight to it with x0 = 0, and a fetch
     * fault lands on the pad below with x30 intact. */
    .global arch_kprobe_call
arch_kprobe_call:                   /* x0 fn ptr */
    mov     x1, x0
    mov     x0, #0
    br      x1

    .global kprobe_fixup
kprobe_fixup:
    mov     x0, #1
    ret

    .section .note.GNU-stack, "", %progbits
