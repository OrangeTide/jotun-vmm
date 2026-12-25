/* vmfault.h : the page-fault policy, shared by both backends.
 *
 * Each backend's vector decodes its own fault registers into a struct
 * vmfault; vm_fault (vm_fault.c) then applies the one policy: back the page
 * if the range table allows the access, retry if it was protected in the
 * meantime, and otherwise say whether the outcome is EFAULT (a kernel user
 * copy), a signal (user code) or fatal (a kernel addressing bug). Keeping the
 * policy here means the two backends cannot drift apart. */
#ifndef LIBOS_VMFAULT_H
#define LIBOS_VMFAULT_H

#include "vmrange.h"

#include <stdint.h>

enum vmfault_result {
    VMF_FATAL = 0,          /* a kernel bug: stop the guest */
    VMF_FILL,               /* backed the page: retry the instruction */
    VMF_RETRY,              /* already mapped: retry the instruction */
    VMF_EFAULT,             /* a user copy hit unusable memory: end the copy */
    VMF_SIGNAL,             /* user code faulted: deliver SIGSEGV */
};

struct vmfault {
    uint64_t va;            /* the faulting address */
    uint64_t pc;            /* the faulting instruction */
    int access;             /* PROT_EXEC, PROT_WRITE, or 0 for a read */
    int from_user;          /* taken from user mode */
    int present;            /* a protection fault on a mapped page (not absent) */
    int cache_op;           /* cache maintenance: read-only, and exempt from
                             * the uaccess bracket (address only, ESR.CM) */
    int result;             /* out: enum vmfault_result */
};

/* Decide and, where the table allows, back the page. Returns 1 when the
 * instruction should simply retry. */
int vm_fault(struct vmfault *f);

/* kprobe: an armed single-address fault expectation for the kprot self-test
 * below. While armed, a kernel fault at the address is declined by vm_fault
 * and pf_fixup lands on the probe stub's fixup pad instead of halting, so
 * the probe can tell "faulted as required" from "completed". */
void kprobe_arm(uint64_t va);
void kprobe_disarm(void);

/* Run the kernel-side kprot probes (kprobe.c) and print one line of
 * results; returns the number of guarantees found missing. */
int kprot_selftest(void);

/* Whether pc is inside the user-copy routines (uaccess.h). */
int in_uaccess(uint64_t pc);

#endif /* LIBOS_VMFAULT_H */
