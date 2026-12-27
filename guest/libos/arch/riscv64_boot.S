/* riscv64_boot.S : the library OS entry on RV64.
 *
 * The host (KVM) sets the hart running in S-mode with paging off, PC here, sp at
 * the top of this hart's boot stack, and a0 = the hart (vcpu) id. a0 is already
 * the first argument, so this stub just calls kmain. kmain does not return; park
 * the hart if it ever does.
 *
 * No gp (global pointer) setup is needed: the kernel is built -mcmodel=medany,
 * which addresses globals PC-relative rather than through gp. */

    .text
    .global _start
_start:
    call    kmain                   /* a0 (hart id) is arg0 */
1:
    wfi
    j       1b

    .section .note.GNU-stack, "", @progbits
