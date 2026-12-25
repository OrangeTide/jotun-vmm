/* kprot.h : the kernel/user memory guarantees, named portably.
 *
 * Portable code asks for guarantees, not CPU features. Each backend turns its
 * own facilities into them: PAN or SMAP for KPROT_USER_NOACCESS, PXN or SMEP
 * for KPROT_USER_NOEXEC, and so on. arch_cpu_harden enables what the cpu has
 * and returns the set in force here; arch_kprot reads it back. A cpu without a
 * facility simply lacks the bit, and boot reports the gap (and can be told, by
 * the kprot=require cmdline token, to refuse to run without every guarantee).
 *
 *   KPROT_USER_NOACCESS  The kernel cannot touch user memory outside the
 *                        bracketed copy routines (uaccess.h): PAN, SMAP.
 *   KPROT_USER_NOEXEC    The kernel cannot execute a user page: PXN, SMEP.
 *   KPROT_USER_PROT      User page protections are enforced by the hardware:
 *                        UXN and the AP bits, or NX and the W bit.
 *   KPROT_KERNEL_NOEXEC  No kernel data page is executable.
 *   KPROT_KERNEL_NOWRITE No kernel text page is writable. */
#ifndef LIBOS_KPROT_H
#define LIBOS_KPROT_H

#include <stdint.h>

#define KPROT_USER_NOACCESS  0x01u
#define KPROT_USER_NOEXEC    0x02u
#define KPROT_USER_PROT      0x04u
#define KPROT_KERNEL_NOEXEC  0x08u
#define KPROT_KERNEL_NOWRITE 0x10u
#define KPROT_ALL            0x1fu

static inline const char *
kprot_name(uint32_t bit)
{
    switch (bit) {
    case KPROT_USER_NOACCESS:  return "user-noaccess";
    case KPROT_USER_NOEXEC:    return "user-noexec";
    case KPROT_USER_PROT:      return "user-prot";
    case KPROT_KERNEL_NOEXEC:  return "kernel-noexec";
    case KPROT_KERNEL_NOWRITE: return "kernel-nowrite";
    default:                   return "?";
    }
}

/* The guarantees in force on this cpu, as arch_cpu_harden left them. */
uint32_t arch_kprot(void);

#endif /* LIBOS_KPROT_H */
