/* x86_64_uaccess.S : copies to and from user memory. See uaccess.h.
 *
 * With SMAP on, a supervisor access to a user page faults unless EFLAGS.AC is
 * set, so each routine sets it (STAC) only around its own access. rcx holds the
 * bytes still to move, which REP keeps exact at a fault. The kernel runs with
 * interrupts off, so nothing else executes with AC set but the fault path. */

    .macro USER_OPEN
    cmpb    $0, x86_smap(%rip)
    je      77f
    stac
77:
    .endm

    .macro USER_CLOSE
    cmpb    $0, x86_smap(%rip)
    je      78f
    clac
78:
    .endm

    .text
    .global arch_user_read
    .global arch_user_write
arch_user_read:                     /* rdi dst, rsi user src, rdx n */
arch_user_write:                    /* rdi user dst, rsi src, rdx n */
    movq    %rdx, %rcx
    USER_OPEN
    .global uaccess_start
uaccess_start:
    rep movsb
    jmp     uaccess_done

    .global arch_user_zero
arch_user_zero:                     /* rdi user dst, rsi n */
    movq    %rsi, %rcx
    xorl    %eax, %eax
    USER_OPEN
    rep stosb
    jmp     uaccess_done

    .global arch_user_load32
arch_user_load32:                   /* rdi dst, rsi user src */
    movl    $4, %ecx
    USER_OPEN
    movl    (%rsi), %eax
    movl    %eax, (%rdi)
    jmp     uaccess_ok

    .global arch_user_store32
arch_user_store32:                  /* rdi user dst, esi value */
    movl    $4, %ecx
    USER_OPEN
    movl    %esi, (%rdi)
uaccess_ok:
    xorl    %ecx, %ecx
    .global uaccess_end
uaccess_end:
    .global uaccess_fixup
uaccess_fixup:
uaccess_done:
    USER_CLOSE
    movq    %rcx, %rax
    ret

    /* kprobe stubs (kprobe.c): one access, then 0; the fixup pad, reached
     * when the access faults on an armed address (vm_fault.c), returns 1.
     * Outside the uaccess bracket above, so in_uaccess stays false. */
    .global arch_kprobe_write
arch_kprobe_write:                  /* rdi ptr, sil value */
    movb    %sil, (%rdi)
    xorl    %eax, %eax
    ret

    .global arch_kprobe_read
arch_kprobe_read:                   /* rdi ptr */
    movb    (%rdi), %cl
    xorl    %eax, %eax
    ret

    /* Jump, not call: call would push the stub's continuation, and the
     * fixup pad's ret would pop it and run the success path over the pad's
     * result. With jmp, the stack top is still the wrapper's return
     * address, the target's own ret returns straight to it with eax = 0,
     * and a fetch fault lands on the pad below. */
    .global arch_kprobe_call
arch_kprobe_call:                   /* rdi fn ptr */
    xorl    %eax, %eax
    jmp     *%rdi

    .global kprobe_fixup
kprobe_fixup:
    movl    $1, %eax
    ret

    .section .note.GNU-stack, "", @progbits
