/* riscv64_vmspace.c : per-process address spaces on RV64 (Sv39). See
 * riscv64_vmspace.h for the layout, and x86_64_vmspace.h for the shared design.
 *
 * Mirrors the other backends: a free-list frame allocator, a per-process root
 * table that identity-maps the kernel, heap band, stacks and device band and
 * keeps a private user window, and a physmap so the kernel can reach any frame
 * by physical address. The first vmspace_switch turns paging on (the guest boots
 * with satp = Bare).
 *
 * Sv39 is a 3-level walk from the level-2 root (1 GiB per entry) through level 1
 * (2 MiB) to level 0 (4 KiB pages). The page-table walker is coherent with the
 * kernel's ordinary stores under RVWMO, so unlike the arm64 backend this needs
 * no cache maintenance on the tables; an sfence.vma orders a table write ahead
 * of the walk that depends on it. ASIDs are not used yet: vmspace_switch does a
 * full sfence.vma, the way the x86 backend reloads CR3.
 *
 * This backend is cross-compiled and structurally complete, but the riscv64
 * guest is not exercised at runtime yet. */
#include "riscv64_vmspace.h"

#include "arch.h"
#include "mem.h"
#include "print.h"
#include "string.h"
#include "uaccess.h"

/* ---- Sv39 PTE format ---------------------------------------------------- */
#define PTE_V   (1ull << 0)
#define PTE_R   (1ull << 1)
#define PTE_W   (1ull << 2)
#define PTE_X   (1ull << 3)
#define PTE_U   (1ull << 4)
#define PTE_G   (1ull << 5)
#define PTE_A   (1ull << 6)
#define PTE_D   (1ull << 7)
#define PTE_NONE (1ull << 8)    /* software (RSW) bit: a PROT_NONE user page.
                                 * RISC-V has no present-but-no-access leaf
                                 * (R=W=X=0 is a table pointer), so a PROT_NONE
                                 * page is left invalid (V=0) with its frame kept
                                 * in the PTE and this bit set, so mprotect back
                                 * to an accessible prot restores the same data,
                                 * and the frame is still found and freed. */
#define PTE_RWX (PTE_R | PTE_W | PTE_X)
#define PTE_PPN_SHIFT 10
#define PPN_MASK 0xFFFFFFFFFFFull        /* 44-bit physical page number */

/* A leaf PTE from a physical address and flag set, and the PA out of a PTE. */
#define pte_make(pa, fl) ((((pa) >> 12) << PTE_PPN_SHIFT) | (fl))
#define pte_pa(pte)      ((((pte) >> PTE_PPN_SHIFT) & PPN_MASK) << 12)

/* A pointer (non-leaf) PTE: V set, R=W=X=0. */
#define pte_table(pa)    (pte_make((pa), PTE_V))
#define is_table(pte)    (((pte) & (PTE_V | PTE_RWX)) == PTE_V)
#define is_leaf(pte)     (((pte) & PTE_V) && ((pte) & PTE_RWX))

/* A user leaf that owns a frame: either a live mapping or a PROT_NONE page whose
 * frame is parked across the protection change. The frame walkers, unmap and
 * clone use this so a PROT_NONE page is not lost or leaked. */
#define pte_owns_frame(pte) (((pte) & PTE_V) || ((pte) & PTE_NONE))

/* Sv39 virtual-page-number indices. */
#define L2I(va) (((va) >> 30) & 0x1ff)
#define L1I(va) (((va) >> 21) & 0x1ff)
#define L0I(va) (((va) >> 12) & 0x1ff)
#define L1_BLK  (1ull << 21)            /* 2 MiB megapage */
#define L2_BLK  (1ull << 30)            /* 1 GiB gigapage */

/* satp for Sv39 with a page-aligned root PA and ASID 0. */
#define MAKE_SATP(root) ((8ull << 60) | ((root) >> 12))

/* Physical frame allocator: a free list threaded through the free frames. */
static uint64_t free_head;
static uint64_t nfree;
static int      physmap_on;

static volatile int mm_lock __attribute__((aligned(64)));

static unsigned long
mm_acquire(void)
{
    unsigned long f = arch_irq_save();
    while (__atomic_exchange_n(&mm_lock, 1, __ATOMIC_ACQUIRE))
        while (__atomic_load_n(&mm_lock, __ATOMIC_RELAXED))
            arch_cpu_relax();
    return f;
}

static void
mm_release(unsigned long f)
{
    __atomic_store_n(&mm_lock, 0, __ATOMIC_RELEASE);
    arch_irq_restore(f);
}

/* ---- the kernel heap growth window (shared across address spaces) ------- */
#define KHEAP_WIN    0x18000000ULL          /* 384 MiB */
static uint64_t     kheap_l0[192];          /* L0 tables, one per 2 MiB */
static uint64_t     kheap_l1;               /* the L1 holding the L0 tables */
static int          kheap_nl0;
static uint64_t     kheap_top;
static volatile int kheap_lock;
static int          kheap_live;
#define KHEAP_CHUNK  0x200000ULL

static inline int
in_physmap(uint64_t p)
{
    return (p >= VM_USER_LO && p < VM_USER_HI) || p >= VM_HIGH_RAM_BASE;
}

void *
phys_to_virt(uint64_t p)
{
    /* A process map replaces the identity mapping of [VM_USER_LO, VM_USER_HI)
     * with its private pages, and high RAM has no identity mapping, so frames
     * there are reached through the physmap. Everything else stays identity. */
    if (physmap_on && in_physmap(p))
        return (void *)(uintptr_t)(VM_PHYSMAP + p);
    return (void *)(uintptr_t)p;
}

static uint64_t g_pool_lo, g_pool_hi, g_pool_next;
static uint64_t g_high_lo, g_high_hi, g_high_next;

void
phys_init(uint64_t lo, uint64_t hi)
{
    lo = (lo + VM_PAGE - 1) & ~(VM_PAGE - 1);
    hi &= ~(VM_PAGE - 1);
    g_pool_lo = lo;
    g_pool_hi = hi;
    g_pool_next = lo;           /* a bump cursor: frames are handed out lazily */
    g_high_lo = g_high_hi = g_high_next = 0;
    free_head = 0;
    nfree = hi > lo ? (hi - lo) / VM_PAGE : 0;
    /* The pool is not pre-threaded onto the free list: that would first-touch
     * every frame of RAM at boot, which costs a fault per frame under nested
     * virtualization (hundreds of thousands of them). phys_alloc bumps the
     * cursor instead and zeroes each frame as it is handed out; phys_free
     * threads returned frames onto free_head. */
}

void
phys_add_range(uint64_t lo, uint64_t hi)
{
    lo = (lo + VM_PAGE - 1) & ~(VM_PAGE - 1);
    hi &= ~(VM_PAGE - 1);
    if (hi <= lo)
        return;
    unsigned long lk = mm_acquire();
    g_high_lo = lo;
    g_high_hi = hi;
    g_high_next = lo;
    nfree += (hi - lo) / VM_PAGE;
    mm_release(lk);
}

uint64_t
phys_alloc(void)
{
    unsigned long lk = mm_acquire();
    uint64_t f = free_head;
    if (f == 0) {
        /* Nothing returned to the free list: bump the main pool, then the high
         * range, each lazily first-touched and zeroed below. */
        if (g_pool_next < g_pool_hi) {
            f = g_pool_next;
            g_pool_next += VM_PAGE;
            nfree--;
            mm_release(lk);
            goto zero_frame;
        }
        if (g_high_next < g_high_hi) {
            f = g_high_next;
            g_high_next += VM_PAGE;
            nfree--;
            mm_release(lk);
            goto zero_frame;
        }
        mm_release(lk);
        return 0;
    }
    uint64_t next = *(uint64_t *)phys_to_virt(f);
    int ok = ((f >= g_pool_lo && f < g_pool_hi) ||
              (f >= g_high_lo && f < g_high_hi)) && (f & (VM_PAGE - 1)) == 0;
    if (!ok) {
        mm_release(lk);
        con_puts("\n*** phys_alloc: out-of-pool frame ***\n  f=");
        con_puthex(f);
        con_puts("\nhalted\n");
        arch_halt();
    }
    free_head = next;
    nfree--;
    mm_release(lk);
zero_frame:;
    memset(phys_to_virt(f), 0, VM_PAGE);
    return f;
}

void
phys_free(uint64_t frame)
{
    if (frame == 0 || phys_unref(frame))
        return;
    unsigned long lk = mm_acquire();
    *(uint64_t *)phys_to_virt(frame) = free_head;
    free_head = frame;
    nfree++;
    mm_release(lk);
}

/* A vmspace handle is the bare page-aligned root PA (no ASID bits), so this
 * accepts a frame or a handle alike. */
static uint64_t *
tbl(uint64_t frame)
{
    return (uint64_t *)phys_to_virt(frame & ~(VM_PAGE - 1));
}

/* Order a just-written translation table ahead of the walk that uses it, and
 * flush the current hart's TLB for the current address space. */
static inline void
local_sfence(void)
{
    __asm__ volatile ("sfence.vma" ::: "memory");
}

/* ---- walking the user window -------------------------------------------- */
/* The level-1 table covering va in as, allocating it under the root if asked. */
static uint64_t *
user_l1(vmspace_t as, uint64_t va, int create)
{
    uint64_t *r = tbl(as);
    uint64_t i = L2I(va);
    if (!(r[i] & PTE_V)) {
        if (!create)
            return NULL;
        uint64_t l1 = phys_alloc();
        if (!l1)
            return NULL;
        r[i] = pte_table(l1);
    }
    if (is_leaf(r[i]))
        return NULL;                    /* a gigapage sits here */
    return tbl(pte_pa(r[i]));
}

/* Walk to the level-0 entry for a page-aligned user VA, allocating tables. */
static uint64_t *
walk(vmspace_t as, uint64_t va, int create)
{
    uint64_t *l1 = user_l1(as, va, create);
    if (!l1)
        return NULL;
    uint64_t bi = L1I(va);
    if (l1[bi] & PTE_V) {
        if (is_leaf(l1[bi]))
            return NULL;                /* a megapage sits here */
    } else {
        if (!create)
            return NULL;
        uint64_t l0 = phys_alloc();
        if (!l0)
            return NULL;
        l1[bi] = pte_table(l0);
    }
    uint64_t *l0 = tbl(pte_pa(l1[bi]));
    return &l0[L0I(va)];
}

/* Descriptor flags for a PROT_* set on a user page. Any present mapping is at
 * least readable (RISC-V reserves W-without-R); PROT_NONE is left unmapped and
 * the range table records it, so this is only called for an accessible page. */
static uint64_t
user_attr(int prot)
{
    uint64_t a = PTE_V | PTE_U | PTE_A | PTE_D | PTE_R;
    if (prot & PROT_WRITE)
        a |= PTE_W;
    if (prot & PROT_EXEC)
        a |= PTE_X;
    return a;
}

static int
map_attr(vmspace_t as, uint64_t vaddr, uint64_t frame, uint64_t attr)
{
    if (vaddr < VM_USER_LO || vaddr >= VM_USER_HI)
        return -1;
    uint64_t *e = walk(as, vaddr, 1);
    if (!e)
        return -1;
    *e = pte_make(frame, attr);
    return 0;
}

int
vmspace_map(vmspace_t as, uint64_t vaddr, uint64_t frame, int prot)
{
    return map_attr(as, vaddr, frame, user_attr(prot));
}

/* The last root entry (never a user/kernel VA) stashes the range-table pointer.
 * It is an even value, so it reads as an invalid PTE (V=0). */
struct vranges *
vmspace_ranges(vmspace_t as)
{
    return as ? (struct vranges *)(uintptr_t)tbl(as)[511] : NULL;
}

void
vmspace_set_ranges(vmspace_t as, struct vranges *t)
{
    tbl(as)[511] = (uint64_t)(uintptr_t)t;
}

void
vmspace_protect(vmspace_t as, uint64_t lo, uint64_t hi, int prot)
{
    uint64_t attr = user_attr(prot);
    struct vranges *r = vmspace_ranges(as);

    for (uint64_t va = lo; va < hi; va += VM_PAGE) {
        uint64_t *e = walk(as, va, 0);
        if (!e || !pte_owns_frame(*e))
            continue;
        /* PROT_NONE has no access bits, and RISC-V has no present-but-no-access
         * leaf, so park the page invalid with its frame kept (PTE_NONE). The
         * range table records PROT_NONE, so a later access faults and is
         * refused; a later mprotect to an accessible prot restores this frame. */
        if (!(prot & (PROT_READ | PROT_WRITE | PROT_EXEC))) {
            *e = pte_make(pte_pa(*e), PTE_NONE);
            continue;
        }
        if ((prot & PROT_EXEC) && !(*e & PTE_X))
            arch_sync_icache((void *)(uintptr_t)va, VM_PAGE);
        uint64_t f = pte_pa(*e);
        uint64_t a = attr;
        if ((prot & PROT_WRITE) && (!r || vr_tag_at(r, va) != VR_SHARED) &&
            phys_refcount(f) > 1)
            a &= ~PTE_W;                /* keep COW until the next write fault */
        *e = pte_make(f, a);
    }
    local_sfence();
}

int
vmspace_cow(vmspace_t as, uint64_t va, int prot)
{
    va &= ~(VM_PAGE - 1);
    uint64_t *e = walk(as, va, 0);
    if (!e || !(*e & PTE_V) || (*e & PTE_W))
        return 0;
    uint64_t old = pte_pa(*e);
    if (phys_refcount(old) <= 1) {
        *e = pte_make(old, user_attr(prot));
        local_sfence();
        return 1;
    }
    uint64_t nf = phys_alloc();
    if (!nf)
        return -1;
    arch_user_copy_page(phys_to_virt(nf), va, phys_to_virt(old));
    if (prot & PROT_EXEC)
        arch_sync_icache(phys_to_virt(nf), VM_PAGE);
    if (map_attr(as, va, nf, user_attr(prot)) != 0) {
        phys_free(nf);
        return -1;
    }
    local_sfence();
    phys_free(old);
    return 1;
}

uint64_t
vmspace_lookup(vmspace_t as, uint64_t vaddr)
{
    if (vaddr < VM_USER_LO || vaddr >= VM_USER_HI)
        return 0;
    uint64_t *e = walk(as, vaddr, 0);
    if (!e || !(*e & PTE_V))
        return 0;
    return pte_pa(*e);
}

int
vmspace_unmap(vmspace_t as, uint64_t vaddr)
{
    if (vaddr < VM_USER_LO || vaddr >= VM_USER_HI)
        return 0;
    uint64_t *e = walk(as, vaddr, 0);
    if (!e || !pte_owns_frame(*e))
        return 0;
    uint64_t victim = pte_pa(*e);
    *e = 0;
    if ((as & ~(VM_PAGE - 1)) == (cur_vmspace & ~(VM_PAGE - 1)))
        local_sfence();
    phys_free(victim);
    return 1;
}

void
vmspace_fault_tlb(uint64_t va)
{
    (void)va;
    local_sfence();
}

/* Copy one whole user page (va, the parent's user VA) into the kernel page kdst.
 * RISC-V caches are coherent, so this reads the kernel alias (ksrc) with no
 * cache dance; the page is pinned present, so it cannot fault. */
void
arch_user_copy_page(void *kdst, uint64_t usrc, const void *ksrc)
{
    (void)usrc;
    memcpy(kdst, ksrc, VM_PAGE);
}

/* ---- kernel-image identity and boot tables ------------------------------ */
extern char __ktext_start[], __ktext_end[], __kdata_start[];

static int
kernel_page_prot(uint64_t va)
{
    uint64_t m = VM_PAGE - 1;
    uint64_t t0 = (uint64_t)(uintptr_t)__ktext_start & ~m;
    uint64_t t1 = ((uint64_t)(uintptr_t)__ktext_end + m) & ~m;
    uint64_t d0 = (uint64_t)(uintptr_t)__kdata_start & ~m;

    if (d0 < t1)
        t1 = d0;
    return va >= t0 && va < t1 ? PROT_READ | PROT_EXEC
                               : PROT_READ | PROT_WRITE;
}

static uint64_t
kern_leaf(uint64_t va, uint64_t pa, int prot)
{
    uint64_t a = PTE_V | PTE_G | PTE_A | PTE_D | PTE_R;
    if (prot & PROT_WRITE)
        a |= PTE_W;
    if (prot & PROT_EXEC)
        a |= PTE_X;
    (void)va;
    return pte_make(pa, a);
}

/* Fill an L0 table with identity kernel pages over [va_lo, va_hi), each page
 * taking the protection its section dictates. */
static void
l0_kernel_identity(uint64_t l0, uint64_t va_lo, uint64_t va_hi)
{
    uint64_t *p = tbl(l0);
    for (uint64_t va = va_lo; va < va_hi; va += VM_PAGE)
        p[L0I(va)] = kern_leaf(va, va, kernel_page_prot(va));
}

/* Boot-time translation tables, built like a process map but with no user
 * window. They live in the kernel image (identity-mapped by themselves). Sized
 * for the worst case: the low-GiB L1 plus its kernel-image L0s, the high-GiB L1
 * with megapage identity for the heap/stack/device bands. */
static uint64_t boot_root[512] __attribute__((aligned(0x1000)));
static uint64_t boot_l1_lo[512] __attribute__((aligned(0x1000)));  /* L2[0]: [0,1GiB) */
static uint64_t boot_l0_kern[2][512] __attribute__((aligned(0x1000))); /* kernel image L0s */
static uint64_t boot_l1_hi[512] __attribute__((aligned(0x1000)));  /* L2[3]: [3,4GiB) */

/* The first physmap gigapage [VM_PHYSMAP, VM_PHYSMAP + 1 GiB) aliases physical
 * [0, 1 GiB), which holds the kernel image. Split it down to 4 KiB pages over
 * the image so kernel text keeps its read-execute protection through the alias
 * (the kprot physmap-nowrite self-test writes kernel text through the physmap
 * and must fault); the rest of the gigapage stays read-write 2 MiB megapages.
 * These tables are global: kernel memory is identical in every address space,
 * so they are filled once and shared by the boot map and every process root. */
static uint64_t physmap_lo_l1[512] __attribute__((aligned(0x1000)));
static uint64_t physmap_lo_l0[VM_USER_LO / L1_BLK][512]
    __attribute__((aligned(0x1000)));
static int      physmap_lo_ready;

static void
physmap_lo_build(void)
{
    if (physmap_lo_ready)
        return;
    int bi = 0;
    /* Kernel image frames [0, VM_USER_LO): 4 KiB pages, each at the protection
     * its section dictates (text read-execute, the rest read-write). */
    for (uint64_t pa = 0; pa < VM_USER_LO; pa += L1_BLK, bi++) {
        uint64_t *p = physmap_lo_l0[bi];
        for (uint64_t off = 0; off < L1_BLK; off += VM_PAGE)
            p[L0I(VM_PHYSMAP + pa + off)] =
                kern_leaf(0, pa + off, kernel_page_prot(pa + off));
        physmap_lo_l1[L1I(VM_PHYSMAP + pa)] =
            pte_table((uint64_t)(uintptr_t)p);
    }
    /* The rest of the gigapage [VM_USER_LO, 1 GiB): read-write 2 MiB megapages. */
    for (uint64_t pa = VM_USER_LO; pa < L2_BLK; pa += L1_BLK)
        physmap_lo_l1[L1I(VM_PHYSMAP + pa)] =
            kern_leaf(0, pa, PROT_READ | PROT_WRITE);
    physmap_lo_ready = 1;
}

/* Build the shared, global part of a root table: the kernel image identity
 * (through an L1 and its L0s), the heap band + stacks + device band as 2 MiB
 * megapages, the physmap as 1 GiB gigapages, and the kernel-heap window's L1.
 * Used by both the boot map and every process map, so it is written once per
 * table set. l1_lo/l0a/l0b/l1_hi are the four fixed tables this set owns. */
static void
build_shared(uint64_t *root, uint64_t l1_lo, uint64_t *l0k, uint64_t l1_hi)
{
    /* L2[0] -> low-GiB L1; map the kernel image [0, VM_USER_LO) as 4 KiB pages
     * via L0 tables (so text and data get their own protections). The rest of
     * [0,1GiB) is user window, left unmapped for demand paging. */
    uint64_t *lo = tbl(l1_lo);
    int bi = 0;
    for (uint64_t base = 0; base < VM_USER_LO; base += L1_BLK, bi++) {
        lo[L1I(base)] = pte_table(l0k[bi]);
        l0_kernel_identity(l0k[bi], base, base + L1_BLK);
    }
    root[L2I(0)] = pte_table(l1_lo);

    /* L2[3] -> high-GiB L1: the heap band + stacks [VM_KHEAP_LO, RAM top) and
     * the device band [VM_DEV_LO, VM_DEV_HI) as identity megapages. The lower
     * part of this GiB is user window, left unmapped. */
    uint64_t *hi = tbl(l1_hi);
    for (uint64_t va = VM_KHEAP_LO; va < VM_RAM_SIZE; va += L1_BLK)
        hi[L1I(va)] = kern_leaf(va, va, PROT_READ | PROT_WRITE);
    for (uint64_t va = VM_DEV_LO; va < VM_DEV_HI; va += L1_BLK)
        hi[L1I(va)] = kern_leaf(va, va, PROT_READ | PROT_WRITE);
    root[L2I(VM_KHEAP_LO)] = pte_table(l1_hi);

    /* The physmap: 1 GiB gigapages from VM_PHYSMAP up, covering all RAM, mapped
     * read-write so the kernel can reach any frame. The first gigapage aliases
     * the kernel image, so it points at the split tables (physmap_lo_build)
     * that keep kernel text read-only through the alias. */
    physmap_lo_build();
    root[L2I(VM_PHYSMAP)] = pte_table((uint64_t)(uintptr_t)physmap_lo_l1);
    for (uint64_t off = L2_BLK; off < VM_RAM_SIZE; off += L2_BLK)
        root[L2I(VM_PHYSMAP + off)] = kern_leaf(0, off,
                                                PROT_READ | PROT_WRITE);
    for (uint64_t gpa = g_high_lo; gpa < g_high_hi; gpa += L2_BLK)
        root[L2I(VM_PHYSMAP + gpa)] = kern_leaf(0, gpa, PROT_READ | PROT_WRITE);

    /* The kernel-heap growth window's L1, shared by every process. */
    if (kheap_l1)
        root[L2I(VM_KHEAP_VA)] = pte_table(kheap_l1);
}

vmspace_t
vmspace_new(void)
{
    uint64_t root = phys_alloc();
    uint64_t l1_lo = phys_alloc();
    uint64_t l1_hi = phys_alloc();
    uint64_t l0k[2] = { phys_alloc(), phys_alloc() };
    if (!root || !l1_lo || !l1_hi || !l0k[0] || !l0k[1]) {
        phys_free(root); phys_free(l1_lo); phys_free(l1_hi);
        phys_free(l0k[0]); phys_free(l0k[1]);
        return 0;
    }
    build_shared(tbl(root), l1_lo, l0k, l1_hi);
    return root;
}

void
arch_mmu_init(void)
{
    build_shared(boot_root, (uint64_t)(uintptr_t)boot_l1_lo, (uint64_t[2]){
        (uint64_t)(uintptr_t)boot_l0_kern[0],
        (uint64_t)(uintptr_t)boot_l0_kern[1] }, (uint64_t)(uintptr_t)boot_l1_hi);
    __asm__ volatile ("sfence.vma" ::: "memory");
    __asm__ volatile ("csrw satp, %0" : : "r"(MAKE_SATP((uint64_t)(uintptr_t)boot_root)));
    __asm__ volatile ("sfence.vma" ::: "memory");
    physmap_on = 1;
}

void
vmspace_switch(vmspace_t as)
{
    __asm__ volatile ("csrw satp, %0; sfence.vma"
                      : : "r"(MAKE_SATP(as & ~(VM_PAGE - 1))) : "memory");
    kheap_live = 1;
    cur_vmspace = as;
}

/* ---- kernel heap window ------------------------------------------------- */
static int
kheap_map_page(uint64_t va)
{
    uint64_t idx = (va - VM_KHEAP_VA) >> 21;
    if (idx >= (uint64_t)kheap_nl0)
        return -1;
    uint64_t *l0 = tbl(kheap_l0[idx]);
    uint64_t f = phys_alloc();
    if (!f)
        return -1;
    l0[L0I(va)] = kern_leaf(va, f, PROT_READ | PROT_WRITE);
    return 0;
}

static size_t
kheap_grow(size_t need)
{
    if (!kheap_live)
        return 0;
    size_t want = need < KHEAP_CHUNK ? KHEAP_CHUNK : need;
    want = (want + VM_PAGE - 1) & ~(VM_PAGE - 1);

    unsigned long irq = arch_irq_save();
    while (__atomic_exchange_n(&kheap_lock, 1, __ATOMIC_ACQUIRE))
        arch_cpu_relax();

    uint64_t base = kheap_top;
    size_t done = 0;
    while (done < want) {
        if (kheap_map_page(kheap_top) != 0)
            break;
        kheap_top += VM_PAGE;
        done += VM_PAGE;
    }
    if (done)
        __asm__ volatile ("sfence.vma" ::: "memory");

    __atomic_store_n(&kheap_lock, 0, __ATOMIC_RELEASE);
    arch_irq_restore(irq);

    if (done == 0)
        return 0;
    memadd((void *)(uintptr_t)base, done);
    return done < need ? 0 : done;
}

void
kheap_init(void)
{
    kheap_l1 = phys_alloc();
    if (!kheap_l1)
        return;
    uint64_t *l1 = tbl(kheap_l1);
    int want = (int)(KHEAP_WIN / L1_BLK);
    if (want > (int)(sizeof kheap_l0 / sizeof kheap_l0[0]))
        want = (int)(sizeof kheap_l0 / sizeof kheap_l0[0]);
    for (int k = 0; k < want; k++) {
        uint64_t l0 = phys_alloc();
        if (!l0)
            break;
        kheap_l0[k] = l0;
        l1[L1I(VM_KHEAP_VA) + k] = pte_table(l0);
        kheap_nl0++;
    }
    if (!kheap_nl0)
        return;
    kheap_top = VM_KHEAP_VA;
    mem_set_grower(kheap_grow);
    /* The window's L1 is installed in every process by vmspace_new (build_shared
     * reads kheap_l1). The guest boots with paging off, so the window comes
     * alive at the first switch; the grower stays idle until then. */
}

/* ---- faults ------------------------------------------------------------- */
/* RISC-V exception causes for page faults. */
#define CAUSE_IFETCH_PAGE 12
#define CAUSE_LOAD_PAGE   13
#define CAUSE_STORE_PAGE  15
#define SSTATUS_SPP       (1ull << 8)

int
pf_handle(uint64_t stval, uint64_t scause, uint64_t sepc, uint64_t sstatus)
{
    /* Only a genuine page fault is backable here. Other traps (illegal
     * instruction, breakpoint, misaligned access) must fall through to signal
     * delivery: backing stval for them would re-run the faulting instruction in
     * a loop, since the real cause is not a missing page. */
    if (scause != CAUSE_IFETCH_PAGE && scause != CAUSE_LOAD_PAGE &&
        scause != CAUSE_STORE_PAGE)
        return 0;
    int access = scause == CAUSE_IFETCH_PAGE ? PROT_EXEC
               : scause == CAUSE_STORE_PAGE  ? PROT_WRITE
               : 0;
    struct vmfault f = {
        .va = stval,
        .pc = sepc,
        .access = access,
        .from_user = (sstatus & SSTATUS_SPP) == 0,
        .present = 0,
        .cache_op = 0,
        .result = VMF_FATAL,
    };
    return vm_fault(&f);
}

/* ---- walk every present user page, for destroy/clone/resident ----------- */
static void
user_walk(vmspace_t as, void (*fn)(uint64_t, uint64_t *, void *), void *arg)
{
    uint64_t *r = tbl(as);
    for (uint64_t vl2 = VM_USER_LO & ~(L2_BLK - 1); vl2 < VM_USER_HI;
         vl2 += L2_BLK) {
        uint64_t e2 = r[L2I(vl2)];
        if (!(e2 & PTE_V) || is_leaf(e2))
            continue;
        uint64_t *l1 = tbl(pte_pa(e2));
        uint64_t b1 = (vl2 < VM_USER_LO) ? L1I(VM_USER_LO) : 0;
        for (uint64_t i1 = b1; i1 < 512; i1++) {
            uint64_t e1 = l1[i1];
            if (!(e1 & PTE_V) || is_leaf(e1))
                continue;
            uint64_t base = vl2 + i1 * L1_BLK;
            if (base >= VM_USER_HI)
                break;
            uint64_t *l0 = tbl(pte_pa(e1));
            for (uint64_t i0 = 0; i0 < 512; i0++) {
                if (!pte_owns_frame(l0[i0]))
                    continue;
                uint64_t va = base + i0 * VM_PAGE;
                if (va < VM_USER_LO || va >= VM_USER_HI)
                    continue;
                fn(va, &l0[i0], arg);
            }
        }
    }
}

static void
free_one(uint64_t va, uint64_t *e, void *arg)
{
    (void)va;
    (void)arg;
    phys_free(pte_pa(*e));
    *e = 0;
}

void
vmspace_destroy(vmspace_t as)
{
    if (!as)
        return;
    vr_free(vmspace_ranges(as));
    user_walk(as, free_one, NULL);

    /* Free the per-process page tables: the user-window L0 and L1 tables, then
     * the fixed low/high L1s and their kernel-image L0s, then the root. The
     * physmap gigapages and the kernel-heap L1 own no per-process frames (shared
     * or identity), so they are not freed here. */
    uint64_t *r = tbl(as);
    for (uint64_t vl2 = 0; vl2 < VM_USER_HI; vl2 += L2_BLK) {
        uint64_t e2 = r[L2I(vl2)];
        if (!(e2 & PTE_V) || is_leaf(e2))
            continue;
        uint64_t *l1 = tbl(pte_pa(e2));
        for (uint64_t i1 = 0; i1 < 512; i1++) {
            uint64_t base = vl2 + i1 * L1_BLK;
            uint64_t e1 = l1[i1];
            if (!(e1 & PTE_V) || is_leaf(e1))
                continue;
            /* Keep the kernel-image L0s (base < VM_USER_LO) and the shared heap
             * window; free user-window L0 tables. */
            if (base >= VM_USER_LO && base < VM_USER_HI)
                phys_free(pte_pa(e1));
        }
        phys_free(pte_pa(e2));          /* the L1 table itself */
    }
    phys_free(as & ~(VM_PAGE - 1));     /* the root table */
}

struct clone_ctx {
    vmspace_t       dst;
    struct vranges *src_ranges;
    int             failed;
    vmspace_t       src;
};

static void
clone_one(uint64_t va, uint64_t *e, void *arg)
{
    struct clone_ctx *c = arg;

    if (c->failed)
        return;
    uint64_t f = pte_pa(*e);
    uint64_t attr = *e & ~(PPN_MASK << PTE_PPN_SHIFT);
    if (c->src_ranges && vr_tag_at(c->src_ranges, va) == VR_SHARED) {
        if (phys_ref(f) != 0) {
            c->failed = 1;
            return;
        }
        if (map_attr(c->dst, va, f, attr) != 0) {
            phys_free(f);
            c->failed = 1;
        }
        return;
    }
    /* Copy-on-write: share the frame read-only in both parent and child; the
     * first write by either traps into vmspace_cow. */
    if (phys_ref(f) != 0) {
        c->failed = 1;
        return;
    }
    uint64_t ro = attr & ~PTE_W;
    if (ro != attr)
        *e = pte_make(f, ro);           /* drop write in the parent too */
    if (map_attr(c->dst, va, f, ro) != 0) {
        phys_free(f);
        c->failed = 1;
    }
}

vmspace_t
vmspace_clone(vmspace_t src)
{
    struct clone_ctx c = { vmspace_new(), vmspace_ranges(src), 0, src };

    if (!c.dst)
        return 0;
    struct vranges *t = vmspace_ranges(src);
    if (t)
        vr_lock(t);
    user_walk(src, clone_one, &c);
    if (t && !c.failed) {
        struct vranges *nt = vr_clone(t);
        vmspace_set_ranges(c.dst, nt);
        c.failed = !nt;
    }
    local_sfence();                     /* parent lost write on shared frames */
    if (t)
        vr_unlock(t);
    if (c.failed) {
        vmspace_destroy(c.dst);
        return 0;
    }
    return c.dst;
}

uint64_t
phys_free_pages(void)
{
    return nfree;
}

static void
count_one(uint64_t va, uint64_t *pte, void *arg)
{
    (void)va;
    (void)pte;
    ++*(uint64_t *)arg;
}

uint64_t
vmspace_resident(vmspace_t as)
{
    uint64_t n = 0;

    if (as)
        user_walk(as, count_one, &n);
    return n;
}
