/* riscv64_vmspace.h : per-process address spaces on RV64 (Sv39). See
 * x86_64_vmspace.h for the shared design; this is the RISC-V Sv39 version.
 *
 * The guest boots with paging off (satp = Bare, flat physical). The first
 * vmspace_switch writes satp with that process's root table (Sv39 mode) and
 * later switches reload satp and fence. The virtual layout matches the other
 * backends:
 *
 *   [0, 0x400000)            kernel image: identity, shared (global)
 *   [0x400000, VM_USER_HI)   the user window: private 4 KiB pages per process
 *   [VM_KHEAP_LO, VM_KHEAP_HI)  the kernel heap bootstrap band: identity, shared
 *   [VM_KHEAP_HI, RAM top)   vcpu stacks: identity, shared
 *   [VM_DEV_LO, VM_DEV_HI)   the device band (MMIO): identity, shared
 *   [4 GiB, ...)             physmap: all RAM by physical address, the kernel
 *                            image's pages split so text stays read-only there
 *   [VM_KHEAP_VA, ...)       the kernel heap growth window: shared, demand-grown
 *
 * Sv39 is a 3-level walk (level 2 -> 1 -> 0), 512 entries a table, 4 KiB pages,
 * 2 MiB megapages at level 1, 1 GiB gigapages at level 2. 39-bit VA, so every
 * VA here is well under the 256 GiB positive half and needs no high-bit
 * sign-extension. The low 1 GiB (kernel image, user window, device band) hangs
 * off the level-2 root's first few entries as level-1/level-0 tables; the
 * physmap is 1 GiB gigapages from 4 GiB up.
 *
 * ASIDs are not used in this first cut: vmspace_switch does a full sfence.vma on
 * every switch, the way the x86 backend reloads CR3. Per-ASID tagging is a later
 * optimization (see TODO "riscv64 guest backend").
 *
 * This backend is cross-compiled and structurally complete, but the riscv64
 * guest is not exercised at runtime yet. */
#ifndef RISCV64_VMSPACE_H
#define RISCV64_VMSPACE_H

#include "vmrange.h"
#include "vmfault.h"

#include <stdint.h>

#define VM_PAGE      0x1000ULL                /* 4 KiB: the Sv39 base page */
#define VM_RAM_SIZE  0xE0000000ULL            /* 3.5 GiB; must match the host */
#define VM_USER_LO   0x400000ULL
#define VM_USER_HI   (VM_RAM_SIZE - 0x1000000ULL)  /* RAM top less 16 MiB */
/* The kernel heap: 8 MiB above the user window, the vcpu stacks taking what
 * remains up to RAM top. Both 2 MiB aligned. */
#define VM_KHEAP_LO  VM_USER_HI
#define VM_KHEAP_HI  (VM_USER_HI + 0x800000ULL)
/* The device MMIO band: 32 MiB just above RAM, holding the doorbells, console,
 * poweroff, and interrupt controller (see jotun_abi.h). Mapped as plain pages
 * with no backing, so stores fault out as MMIO to the host. */
#define VM_DEV_LO    0xE0000000ULL            /* 3.5 GiB, == RAM top */
#define VM_DEV_HI    0xE2000000ULL            /* 3.5 GiB + 32 MiB */
#define VM_PHYSMAP       0x100000000ULL       /* 4 GiB */
#define VM_HIGH_RAM_BASE 0x100000000ULL       /* high RAM above the 3.5-4 GiB hole */
/* The demand-grown kernel heap window at 56 GiB, above the physmap and within
 * the Sv39 positive half (< 256 GiB). */
#define VM_KHEAP_VA      0xE00000000ULL

typedef uint64_t vmspace_t;                 /* physical address of the root (level-2) table */

/* The active address space (the running process), tracked by vmspace_switch
 * and consulted by the page-fault handler. Stored at offset 8 of struct percpu. */
extern void *arch_get_percpu(void);
#define cur_vmspace (((vmspace_t *)arch_get_percpu())[1])

/* The range table of as (vmrange.h), which says what pf_handle may back and with
 * what protection. NULL for the kernel's own space. vmspace_clone copies it and
 * vmspace_destroy frees it. */
struct vranges *vmspace_ranges(vmspace_t as);
void vmspace_set_ranges(vmspace_t as, struct vranges *t);

/* Give the pages already present in [lo, hi) of the running space this PROT_*
 * set. The caller has changed the range table first. */
void vmspace_protect(vmspace_t as, uint64_t lo, uint64_t hi, int prot);
int vmspace_cow(vmspace_t as, uint64_t va, int prot);

/* Make a page vm_fault just mapped visible to the faulting cpu. */
void vmspace_fault_tlb(uint64_t va);

void phys_init(uint64_t lo, uint64_t hi);
void phys_add_range(uint64_t lo, uint64_t hi);
uint64_t phys_alloc(void);
void phys_free(uint64_t frame);
uint64_t phys_free_pages(void);         /* frames left in the pool */
void *phys_to_virt(uint64_t p);

vmspace_t vmspace_new(void);
int vmspace_map(vmspace_t as, uint64_t vaddr, uint64_t frame, int prot);
uint64_t vmspace_lookup(vmspace_t as, uint64_t vaddr);
uint64_t vmspace_resident(vmspace_t as);    /* user frames mapped in as */
int vmspace_unmap(vmspace_t as, uint64_t vaddr);
void vmspace_switch(vmspace_t as);
void vmspace_destroy(vmspace_t as);
vmspace_t vmspace_clone(vmspace_t src);

/* Set up the demand-grown kernel heap window and register it as the allocator's
 * grower. Call once, after phys_init, before the first vmspace_switch. */
void kheap_init(void);

/* The page-fault handler's C half, called from the riscv64 trap vector with the
 * raw CSRs: stval (faulting address), scause (fault cause), sepc (faulting PC),
 * sstatus (to tell a user fault from a kernel one). Demand-maps a user-window
 * page and returns 1, else returns 0. */
int pf_handle(uint64_t stval, uint64_t scause, uint64_t sepc, uint64_t sstatus);

#endif /* RISCV64_VMSPACE_H */
