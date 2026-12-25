/* x86_64_vmspace.h : per-process address spaces for the Linux-compat guest.
 *
 * The native libOS runs in one flat, identity-mapped address space. To run
 * several Linux processes that each expect private memory at the same virtual
 * addresses (a non-PIE binary is fixed at 0x400000), each process needs its own
 * page tables. This module is the machinery: a physical frame allocator, a
 * builder for a fresh address space that shares the kernel mappings but has a
 * private user window, and CR3 switching.
 *
 * Layout in every process address space (low RAM is VM_RAM_SIZE, mapped at 0;
 * RAM beyond that sits above the device band, at VM_HIGH_RAM_BASE):
 *   [0, 0x400000)            kernel image: identity, shared
 *   [0x400000, VM_USER_HI)   the user window: private 4 KiB pages per process,
 *                            now crossing 1 GiB, so it spans two page directories
 *   [VM_KHEAP_LO, VM_KHEAP_HI)  the kernel heap bootstrap band: identity, shared
 *   [VM_KHEAP_HI, RAM top)   vcpu stacks: identity, shared
 *   [VM_DEV_LO, VM_DEV_HI)   the device MMIO band: identity, shared, unbacked
 *   [64 GiB, ...)            physmap: all RAM, so the kernel can reach any
 *                            frame by physical address regardless of CR3; its
 *                            first 4 MiB is split so kernel text is read-only there too
 *   [VM_KHEAP_VA, ...)       the kernel heap growth window: shared, demand-grown
 *
 * The kernel heap starts in the bootstrap band above the user window, not in
 * the cramped identity region below it, so kmalloc and the dynamically sized
 * tables are not boxed into the few MiB under the user's load address. The band
 * is identity-mapped like the rest of [0, 1 GiB) outside the user window, so the
 * one base pointer is valid at boot and after every CR3 switch.
 *
 * The band is finite, so once the Linux-compat path is up the heap also grows
 * on demand into the window at VM_KHEAP_VA, backed by frames drawn from the same
 * pool the user pages come from. The window is a separate PDPT entry pointing at
 * one shared page directory (kheap_init installs it in the boot tables and
 * vmspace_new installs it in every process), so a frame mapped into it once is
 * reachable in every address space. See kheap_init in the C file.
 *
 * VM_RAM_SIZE must match GUEST_RAM_SIZE in the host (host/main.c); the window
 * and the physmap are derived from it here. x86-64 only; the Linux-compat path
 * is x86-64 only. */
#ifndef X86_64_VMSPACE_H
#define X86_64_VMSPACE_H

#include "vmrange.h"
#include "vmfault.h"

#include <stdint.h>

#define VM_PAGE      0x1000ULL
#define VM_RAM_SIZE  0xE0000000ULL           /* 3.5 GiB; must match the host */
#define VM_USER_LO   0x400000ULL
#define VM_USER_HI   (VM_RAM_SIZE - 0x1000000ULL)  /* RAM top less 16 MiB */
/* The kernel heap: 8 MiB directly above the user window. The vcpu stacks take
 * what remains up to RAM top (8 MiB, ample for 512 KiB x the cpus). Both are
 * 2 MiB aligned so the identity map covers them with whole large pages. */
#define VM_KHEAP_LO  VM_USER_HI
#define VM_KHEAP_HI  (VM_USER_HI + 0x800000ULL)
/* The device MMIO band: 32 MiB just above RAM, holding the doorbells, console,
 * poweroff, and vGIC (see jotun_abi.h). Unbacked, so stores fault out as MMIO;
 * mapped identity-present in every space so the guest reaches it under any CR3. */
#define VM_DEV_LO    0xE0000000ULL           /* 3.5 GiB, == RAM top */
#define VM_DEV_HI    0xE2000000ULL           /* 3.5 GiB + 32 MiB */
#define VM_PHYSMAP       0x1000000000ULL     /* 64 GiB */
#define VM_HIGH_RAM_BASE 0x100000000ULL      /* high RAM above 3.5-4 GiB MMIO hole */
#define VM_PHYSMAP_PAGES (VM_RAM_SIZE / 0x200000ULL)  /* low RAM in 2 MiB pages */
/* The demand-grown kernel heap window at 128 GiB, well above the physmap (which
 * spans [64 GiB, 64 GiB + max_gpa)). Backed by scattered pool frames mapped
 * contiguously here, so a single large allocation still gets contiguous VA. */
#define VM_KHEAP_VA      0x2000000000ULL

/* Page-table entry flags. */
#define VM_P   0x1ULL                       /* present */
#define VM_W   0x2ULL                       /* writable */
#define VM_U   0x4ULL                       /* user-accessible */
#define VM_PS  0x80ULL                      /* 2 MiB page (in a PD entry) */
#define VM_NONE 0x200ULL                    /* software: a PROT_NONE page. It keeps
                                             * its frame but is not present, since
                                             * ring 0 could still reach it */
#define VM_NX  (1ULL << 63)                 /* no execute (needs EFER.NXE) */

typedef uint64_t vmspace_t;                 /* physical address of the PML4 */

/* The active address space (the running process), tracked by vmspace_switch
 * and consulted by the page-fault handler. */
/* The running process's address space, stored at offset 8 of struct percpu. */
extern void *arch_get_percpu(void);
#define cur_vmspace (((vmspace_t *)arch_get_percpu())[1])

/* The range table of as (vmrange.h), which says what pf_handle may back and with
 * what protection. NULL for the kernel's own space. vmspace_clone copies it and
 * vmspace_destroy frees it. */
struct vranges *vmspace_ranges(vmspace_t as);
void vmspace_set_ranges(vmspace_t as, struct vranges *t);

/* Give the pages already present in [lo, hi) of the running space this PROT_*
 * set, on every cpu. The caller has changed the range table first. */
void vmspace_protect(vmspace_t as, uint64_t lo, uint64_t hi, int prot);
int vmspace_cow(vmspace_t as, uint64_t va, int prot);

/* Make a page vm_fault just mapped visible to the faulting cpu. */
void vmspace_fault_tlb(uint64_t va);

/* Thread the physical frames in [lo, hi) onto the free list. Called once. */
void phys_init(uint64_t lo, uint64_t hi);
void phys_add_range(uint64_t lo, uint64_t hi);

/* Allocate a zeroed 4 KiB frame (physical address), or 0 if none are free. */
uint64_t phys_alloc(void);

/* Return a frame to the free list. */
void phys_free(uint64_t frame);
uint64_t phys_free_pages(void);         /* frames left in the pool */

/* The kernel virtual address for a physical address: identity before the first
 * vmspace_switch, the physmap afterwards. Lets the kernel touch any frame. */
void *phys_to_virt(uint64_t p);

/* Build a fresh address space: the shared kernel mappings and physmap, with an
 * empty user window. Returns the PML4 physical address, or 0 on failure. */
vmspace_t vmspace_new(void);

/* Map one 4 KiB user-window page to frame with a PROT_* set.
 * Allocates intermediate tables as needed. Returns 0 or -1. */
int vmspace_map(vmspace_t as, uint64_t vaddr, uint64_t frame, int prot);

/* The frame backing vaddr in as, or 0 if unmapped. */
uint64_t vmspace_lookup(vmspace_t as, uint64_t vaddr);
uint64_t vmspace_resident(vmspace_t as);    /* user frames mapped in as */

/* Unmap one user-window page, free its frame, and flush the TLB entry if as is
 * the active space. Returns 1 if a mapping was present, 0 otherwise. Used by
 * munmap to reclaim both the frame and (via the caller) the address range. */
int vmspace_unmap(vmspace_t as, uint64_t vaddr);

/* Make as the active address space (load CR3) and enable the physmap. */
void vmspace_switch(vmspace_t as);

/* Set up the demand-grown kernel heap window and register it as the allocator's
 * grower. Call once, after phys_init, before the first vmspace_switch. */
void kheap_init(void);

/* Free every user-window frame and page table of as (not the shared kernel
 * tables, which are shared by reference). */
void vmspace_destroy(vmspace_t as);

/* Copy every mapped user-window page of src into a fresh address space,
 * allocating a new frame for each and copying its contents. Returns the new
 * PML4, or 0 on failure. Used by fork. */
vmspace_t vmspace_clone(vmspace_t src);

/* The page-fault handler's C half (called from pf_isr). */
int pf_handle(uint64_t cr2, uint64_t err, uint64_t rip);

#endif /* X86_64_VMSPACE_H */
