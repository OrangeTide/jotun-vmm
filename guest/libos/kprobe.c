/* kprobe.c : boot-time self-test of the kernel-side kprot guarantees
 * (kprot.h), run only when the cmdline carries kprot.test. Each probe
 * performs the forbidden access at EL1/ring 0 with the kprobe armed
 * (vm_fault.c): the fault is declined and pf_fixup lands on the stub's
 * fixup pad, which reports "faulted". A probe that completes has found a
 * missing guarantee.
 *
 * The user-mode guarantees (EL0/CPL3 reaching kernel memory) are covered
 * by example/linuxel0.c and linuxmprotect.c in the battery; this test
 * covers the ones only the kernel itself can attempt: kernel text writable
 * at its identity address or through the physmap, kernel data executable,
 * and a plain kernel load from a user page (PAN on arm64, SMAP on x86-64).
 * It runs once, on the boot cpu, in the first process's address space
 * before any task is spawned, so its temporary user mapping is unshared. */
#include "print.h"
#include "uaccess.h"
#include "vmfault.h"
#include "vmspace.h"

#include <stdint.h>

/* The linker's section bounds (Makefile --defsym), as in the vmspace
 * backends. */
extern char __ktext_start[];

/* A lone `ret` in a writable word, called by the data-noexec probe: if the
 * page executes, the call simply returns and the probe reports failure. */
#if defined(__aarch64__)
#define KPROBE_RET 0xd65f03c0u          /* ret */
#elif defined(__riscv)
#define KPROBE_RET 0x00008067u          /* ret (jalr x0, 0(ra)) */
#else
#define KPROBE_RET 0xc3c3c3c3u          /* ret; ret; ret; ret */
#endif
static unsigned int kprobe_code[4] = { KPROBE_RET, 0, 0, 0 };

static int
probe_write(unsigned char *p)
{
    unsigned char v = *p;               /* text is readable either way */
    int faulted;

    kprobe_arm((uint64_t)(uintptr_t)p);
    faulted = arch_kprobe_write(p, v);  /* writes the same byte back */
    kprobe_disarm();
    return faulted;
}

static int
probe_read(unsigned char *p)
{
    int faulted;

    kprobe_arm((uint64_t)(uintptr_t)p);
    faulted = arch_kprobe_read(p);
    kprobe_disarm();
    return faulted;
}

static int
probe_call(void *fn)
{
    int faulted;

    kprobe_arm((uint64_t)(uintptr_t)fn);
    faulted = arch_kprobe_call(fn);
    kprobe_disarm();
    return faulted;
}

int
kprot_selftest(void)
{
    unsigned char *text = (unsigned char *)(uintptr_t)__ktext_start;
    int identity = probe_write(text);
    int physmap = probe_write((unsigned char *)(VM_PHYSMAP +
                                  (uint64_t)(uintptr_t)__ktext_start));
    int dataexec = probe_call(kprobe_code);
    int user = 0;
    uint64_t frame = phys_alloc();

    if (frame) {
        if (vmspace_map(cur_vmspace, VM_USER_LO, frame, PROT_READ) == 0) {
            user = probe_read((unsigned char *)(uintptr_t)VM_USER_LO);
            vmspace_unmap(cur_vmspace, VM_USER_LO);     /* frees the frame */
        } else
            phys_free(frame);
    }
    con_printf("kprot.test: identity-nowrite=%s physmap-nowrite=%s "
               "data-noexec=%s user-noaccess=%s\n",
               identity ? "ok" : "FAIL", physmap ? "ok" : "FAIL",
               dataexec ? "ok" : "FAIL", user ? "ok" : "FAIL");
    return !identity + !physmap + !dataexec + !user;
}
