/* uaccess.h : the only routines that touch user memory.
 *
 * Each runs with the user page's own permissions and returns how many bytes it
 * did not move: 0 on success. A fault on the user side that pf_handle cannot
 * satisfy ends the copy instead of the guest (pf_fixup), so a caller turns a
 * nonzero return into EFAULT. The caller checks that the range lies in the user
 * window first; a fault on the kernel side is still fatal.
 *
 * Any other kernel access to user memory is a bug: the fault policy refuses
 * it, and PAN (arm64) or SMAP (x86-64) faults it where the cpu has them
 * (KPROT_USER_NOACCESS, kprot.h). */
#ifndef LIBOS_UACCESS_H
#define LIBOS_UACCESS_H

#include <stdint.h>

uint64_t arch_user_read(void *dst, uint64_t usrc, uint64_t n);
uint64_t arch_user_write(uint64_t udst, const void *src, uint64_t n);
uint64_t arch_user_zero(uint64_t udst, uint64_t n);

/* One aligned 32-bit word in a single access, for futex and tid words. */
uint64_t arch_user_load32(uint32_t *dst, uint64_t usrc);
uint64_t arch_user_store32(uint64_t udst, uint32_t v);

/* Copy one whole user page into a kernel page. usrc is the page's user VA and
 * ksrc the same frame's kernel VA: arm64 reads the user VA, because the physmap
 * is non-cacheable and would miss the parent's dirty cache lines; x86-64 reads
 * ksrc, because SMAP bars the kernel at the user VA. The caller has pinned the
 * page present, so this cannot fault. */
void arch_user_copy_page(void *kdst, uint64_t usrc, const void *ksrc);

/* The address to resume at when the access at pc faulted on user address va,
 * or 0 if it was not one of the routines above. Called by the fault vectors. */
uint64_t pf_fixup(uint64_t va, uint64_t pc);

/* Single-access probes for the kprot self-test (kprobe.c, vmfault.h). Each
 * returns 1 when its access faulted (the probe was armed for that address,
 * so the fault lands on the stub's fixup pad) and 0 when it completed. */
int arch_kprobe_write(void *p, unsigned char v);
int arch_kprobe_read(void *p);
int arch_kprobe_call(void *fn);

#endif /* LIBOS_UACCESS_H */
