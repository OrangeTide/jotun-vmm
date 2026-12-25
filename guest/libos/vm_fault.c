/* vm_fault.c : the shared page-fault policy. See vmfault.h. */
#include "vmfault.h"

#include "vmspace.h"

#include <stdint.h>

extern char uaccess_start[], uaccess_end[], uaccess_fixup[], kprobe_fixup[];

/* The armed kprobe expectation (vmfault.h), if any. */
static uint64_t kprobe_va;
static int      kprobe_armed;

void
kprobe_arm(uint64_t va)
{
    kprobe_va = va;
    kprobe_armed = 1;
}

void
kprobe_disarm(void)
{
    kprobe_armed = 0;
}

int
in_uaccess(uint64_t pc)
{
    return pc >= (uint64_t)(uintptr_t)uaccess_start &&
           pc < (uint64_t)(uintptr_t)uaccess_end;
}

/* The address to resume at when a user copy faults on va at pc. Called by the
 * fault vectors when vm_fault declined: the copy ends short, which the caller
 * reports as EFAULT. */
uint64_t
pf_fixup(uint64_t va, uint64_t pc)
{
    if (kprobe_armed && va == kprobe_va)
        return (uint64_t)(uintptr_t)kprobe_fixup;
    if (va < VM_USER_LO || va >= VM_USER_HI || !in_uaccess(pc))
        return 0;
    return (uint64_t)(uintptr_t)uaccess_fixup;
}

int
vm_fault(struct vmfault *f)
{
    struct vranges *t = vmspace_ranges(cur_vmspace);
    int in_copy = !f->from_user && in_uaccess(f->pc);

    f->result = VMF_FATAL;
    /* An armed kprobe expects exactly this kernel fault. Decline it here,
     * before the retry logic below can mask it (or loop on it); pf_fixup
     * then lands the probe on its fixup pad. */
    if (kprobe_armed && !f->from_user && f->va == kprobe_va)
        return 0;
    if (!t || f->va < VM_USER_LO || f->va >= VM_USER_HI)
        return 0;
    /* The kernel reaches user pages only through the copy routines, or by
     * address for cache maintenance. Anything else is a kernel bug, however
     * backable the page: report it rather than back it. */
    if (!f->from_user && !in_copy && !f->cache_op)
        return 0;

    int need = f->cache_op ? 0 : f->access;

    vr_lock(t);
    int prot = vr_prot(t, f->va);
    if (prot <= 0 || (prot & need) != need) {
        vr_unlock(t);
        f->result = f->from_user ? VMF_SIGNAL
                                 : in_copy ? VMF_EFAULT : VMF_FATAL;
        return 0;
    }
    /* A page that is already there needs no backing: either it is a COW
     * write fault on a shared private page, or a sibling mapped it / an
     * mprotect on another cpu updated the table. */
    if (f->present || vmspace_lookup(cur_vmspace, f->va)) {
        if ((need & PROT_WRITE) && (prot & PROT_WRITE) &&
            vr_tag_at(t, f->va) != VR_SHARED) {
            int cr = vmspace_cow(cur_vmspace, f->va, prot);
            if (cr > 0) {
                vmspace_fault_tlb(f->va);
                vr_unlock(t);
                f->result = VMF_FILL;
                return 1;
            }
            if (cr < 0) {
                vr_unlock(t);
                f->result = f->from_user ? VMF_SIGNAL
                                         : in_copy ? VMF_EFAULT : VMF_FATAL;
                return 0;
            }
        }
        vr_unlock(t);
        f->result = VMF_RETRY;
        return 1;
    }
    uint64_t frame = phys_alloc();
    if (!frame ||
        vmspace_map(cur_vmspace, f->va & ~(VM_PAGE - 1), frame, prot) != 0) {
        if (frame)
            phys_free(frame);
        vr_unlock(t);
        f->result = f->from_user ? VMF_SIGNAL
                                 : in_copy ? VMF_EFAULT : VMF_FATAL;
        return 0;
    }
    vmspace_fault_tlb(f->va);
    vr_unlock(t);
    f->result = VMF_FILL;
    return 1;
}
