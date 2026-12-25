/* x86_64_vmspace.c : per-process address spaces. See x86_64_vmspace.h. */
#include "x86_64_vmspace.h"

#include "arch.h"
#include "mem.h"
#include "string.h"
#include "uaccess.h"

/* Physical frame allocator: a free list whose link lives in each free frame,
 * reached through phys_to_virt. Guarded by mm_lock for SMP. */
static uint64_t free_head;              /* 0 means empty */
static uint64_t nfree;                  /* frames on the free list */
static int      physmap_on;             /* phys_to_virt uses the physmap once set */
static volatile int mm_lock __attribute__((aligned(64)));

extern void x86_tlb_shootdown(void);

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

/* cur_vmspace lives in struct percpu (offset 8, reached via %gs:8). */

/* The demand-grown kernel heap window (see the header). One shared page
 * directory maps it in every address space; kheap_top is the next unmapped
 * window VA. kheap_pd is 0 until kheap_init runs, which keeps vmspace_new and
 * the grower inert on the native boot path that never sets the window up. */
static uint64_t     kheap_pd;
static uint64_t     kheap_top;
static volatile int kheap_lock;

#define KHEAP_CHUNK  0x200000ULL        /* map at least 2 MiB per growth */

void *
phys_to_virt(uint64_t p)
{
    return (void *)(uintptr_t)(physmap_on ? (VM_PHYSMAP + p) : p);
}

#define HIGH_PHYS_MAX_GIB 32
static uint64_t high_phys_pd[HIGH_PHYS_MAX_GIB];
static int      high_phys_ngib;
static uint64_t high_next, high_end;

void
phys_init(uint64_t lo, uint64_t hi)
{
    lo = (lo + VM_PAGE - 1) & ~(VM_PAGE - 1);
    hi &= ~(VM_PAGE - 1);
    free_head = 0;
    high_next = high_end = 0;
    high_phys_ngib = 0;
    /* Thread high-to-low so low frames are handed out first (tidier dumps). */
    for (uint64_t f = hi; f >= lo + VM_PAGE; ) {
        f -= VM_PAGE;
        *(uint64_t *)phys_to_virt(f) = free_head;
        free_head = f;
        nfree++;
    }
}

void
phys_add_range(uint64_t lo, uint64_t hi)
{
    lo = (lo + VM_PAGE - 1) & ~(VM_PAGE - 1);
    hi &= ~(VM_PAGE - 1);
    if (hi <= lo || lo < VM_HIGH_RAM_BASE)
        return;
    /* Pre-build shared 2 MiB physmap page directories for each GiB of high RAM
     * (allocated from low RAM, which is identity-mapped at boot). */
    int ngib = 0;
    for (uint64_t base = lo; base < hi && ngib < HIGH_PHYS_MAX_GIB;
         base += 0x40000000ULL, ngib++) {
        uint64_t pd = phys_alloc();
        if (!pd)
            break;
        uint64_t *pp = (uint64_t *)phys_to_virt(pd);
        for (uint64_t i = 0; i < 512; i++) {
            uint64_t gpa = base + (i << 21);
            if (gpa < hi)
                pp[i] = gpa | VM_P | VM_W | VM_PS | VM_NX;
        }
        high_phys_pd[ngib] = pd;
    }
    uint64_t mapped_hi = lo + ((uint64_t)ngib << 30);
    if (mapped_hi > hi)
        mapped_hi = hi;
    unsigned long lk = mm_acquire();
    high_phys_ngib = ngib;
    high_next = lo;
    high_end = mapped_hi;
    nfree += (mapped_hi - lo) / VM_PAGE;
    mm_release(lk);
}

uint64_t
phys_alloc(void)
{
    unsigned long lk = mm_acquire();
    uint64_t f = free_head;
    if (f == 0) {
        if (high_next < high_end) {
            f = high_next;
            high_next += VM_PAGE;
            nfree--;
            mm_release(lk);
            memset(phys_to_virt(f), 0, VM_PAGE);
            return f;
        }
        mm_release(lk);
        return 0;
    }
    free_head = *(uint64_t *)phys_to_virt(f);
    nfree--;
    mm_release(lk);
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

/* Table-entry accessors over physmap. Each table is 512 uint64_t. */
static uint64_t *
tbl(uint64_t frame)
{
    return (uint64_t *)phys_to_virt(frame & ~0xFFFULL);
}

static uint64_t
pte_frame(uint64_t e)
{
    return e & 0x000FFFFFFFFFF000ULL;
}

extern uint8_t x86_nx;                  /* set by arch_cpu_harden */

/* Entry bits for a kernel page (2 MiB block if block, else a 4 KiB PT entry)
 * with a PROT_* set: supervisor-only, writable only if asked, and
 * non-executable (NX) unless asked. Text is therefore read-only under
 * CR0.WP, and every data mapping -- heap band, stacks, physmap, heap window
 * -- cannot be executed, where the cpu has NX. */
static uint64_t
kern_flags(int prot, int block)
{
    uint64_t f = VM_P | (block ? VM_PS : 0);

    if (prot & PROT_WRITE)
        f |= VM_W;
    if (x86_nx && !(prot & PROT_EXEC))
        f |= VM_NX;
    return f;
}

/* The linker's section bounds (Makefile --defsym). The page holding the first
 * data byte is data even if read-only bytes share it. */
extern char __ktext_start[], __ktext_end[], __kdata_start[];

static int
kernel_page_prot(uint64_t va)
{
    uint64_t t0 = (uint64_t)(uintptr_t)__ktext_start & ~(VM_PAGE - 1);
    uint64_t t1 = ((uint64_t)(uintptr_t)__ktext_end + VM_PAGE - 1) &
                  ~(VM_PAGE - 1);
    uint64_t d0 = (uint64_t)(uintptr_t)__kdata_start & ~(VM_PAGE - 1);

    if (d0 < t1)
        t1 = d0;
    return va >= t0 && va < t1 ? PROT_READ | PROT_EXEC
                               : PROT_READ | PROT_WRITE;
}

vmspace_t
vmspace_new(void)
{
    /* The 3.5 GiB user window crosses 1, 2 and 3 GiB, so it spans four page
     * directories (pdpt[0..3], one per GiB). The device MMIO band sits at RAM top
     * (3.5 GiB), inside the fourth GiB, so pd_user[3] carries both the top of the
     * user window and, above it, the identity map of the kernel-heap band, vcpu
     * stacks and device band. The physmap (3.5 GiB) is four PDs at pdpt[4..7]; the
     * heap window (pdpt[8]) is a shared directory installed below. */
    uint64_t pml4 = phys_alloc();
    uint64_t pdpt = phys_alloc();
    uint64_t pd_user[4], pd_phys[4], pt_lo[2], pt_phys[2];
    int ok = pml4 && pdpt;

    for (int i = 0; i < 4; i++) {
        pd_user[i] = phys_alloc();
        pd_phys[i] = phys_alloc();
        ok = ok && pd_user[i] && pd_phys[i];
    }
    /* Page tables splitting the kernel image's first 4 MiB into 4 KiB pages,
     * so text can be read-only and data non-executable (see below): one pair
     * for the identity map, one for the physmap's first 4 MiB. */
    for (int i = 0; i < 2; i++) {
        pt_lo[i] = phys_alloc();
        pt_phys[i] = phys_alloc();
        ok = ok && pt_lo[i] && pt_phys[i];
    }
    if (!ok) {
        phys_free(pml4); phys_free(pdpt);
        for (int i = 0; i < 4; i++) { phys_free(pd_user[i]); phys_free(pd_phys[i]); }
        for (int i = 0; i < 2; i++) { phys_free(pt_lo[i]); phys_free(pt_phys[i]); }
        return 0;
    }

    tbl(pml4)[0] = pdpt | VM_P | VM_W | VM_U;
    uint64_t pbase = VM_PHYSMAP >> 30;
    for (int g = 0; g < 4; g++) {
        tbl(pdpt)[g]         = pd_user[g] | VM_P | VM_W | VM_U;  /* [g GiB, g+1 GiB) */
        tbl(pdpt)[pbase + g] = pd_phys[g] | VM_P | VM_W;         /* physmap GPA g GiB */
    }
    for (int g = 0; g < high_phys_ngib; g++)
        tbl(pdpt)[pbase + 4 + g] = high_phys_pd[g] | VM_P | VM_W;
    if (kheap_pd)
        tbl(pdpt)[VM_KHEAP_VA >> 30] = kheap_pd | VM_P | VM_W;   /* [128 GiB, ...) */

    /* The kernel image's own blocks ([0, VM_USER_LO), two of them) are not
     * 2 MiB blocks but page tables of 4 KiB pages, split between text
     * (read-only, executable) and data (read-write, non-executable). The
     * pages below .text (boot block, ELF headers) are data. */
    for (int b = 0; b < 2; b++) {
        uint64_t base = (uint64_t)b << 21;
        uint64_t *pt = tbl(pt_lo[b]);
        tbl(pd_user[0])[(base >> 21) & 0x1FF] = pt_lo[b] | VM_P | VM_W;
        for (uint64_t va = base; va < base + 0x200000ULL; va += VM_PAGE)
            pt[(va >> 12) & 0x1FF] = va | kern_flags(kernel_page_prot(va), 0);
    }
    /* The remaining identity blocks outside the user window -- the heap band,
     * vcpu stacks and the unbacked device band above it -- stay 2 MiB blocks,
     * now non-executable data. [VM_USER_LO, VM_USER_HI) is left unmapped for
     * per-process demand paging. */
    for (int g = 0; g < 4; g++) {
        uint64_t *pd = tbl(pd_user[g]);
        for (int i = 0; i < 512; i++) {
            uint64_t base = ((uint64_t)g << 30) + (uint64_t)i * 0x200000ULL;
            if (base >= VM_USER_HI && base < VM_DEV_HI)
                pd[i] = base | kern_flags(PROT_READ | PROT_WRITE, 1);
        }
    }

    /* physmap: all of backed RAM as 2 MiB pages at VM_PHYSMAP, so the kernel
     * reaches any frame by physical address regardless of the active CR3. 3.5 GiB
     * fills pd_phys[0..2] whole and the first 256 entries of pd_phys[3]. The
     * first 4 MiB is split into 4 KiB page tables instead, as in the identity
     * above but with execute stripped -- nothing runs through the physmap --
     * so kernel text is read-only through the physmap too and no alias of it
     * is writable. */
    for (int b = 0; b < 2; b++) {
        uint64_t base = (uint64_t)b << 21;
        uint64_t *pt = tbl(pt_phys[b]);
        tbl(pd_phys[0])[(base >> 21) & 0x1FF] = pt_phys[b] | VM_P | VM_W;
        for (uint64_t va = base; va < base + 0x200000ULL; va += VM_PAGE)
            pt[(va >> 12) & 0x1FF] =
                va | kern_flags(kernel_page_prot(va) & ~PROT_EXEC, 0);
    }
    for (int g = 0; g < 4; g++) {
        uint64_t *pp = tbl(pd_phys[g]);
        for (uint64_t i = 0; i < 512; i++) {
            uint64_t gpa = ((uint64_t)g << 30) + (i << 21);
            if (gpa < VM_RAM_SIZE && !(g == 0 && i < 2))
                pp[i] = gpa | kern_flags(PROT_READ | PROT_WRITE, 1);
        }
    }

    return pml4;
}

/* The page directory covering vaddr's GiB. The user window spans pdpt[0..3]
 * (one per GiB up to RAM top), so select by the GiB index bits [31:30]. */
static uint64_t *
user_pd(vmspace_t as, uint64_t vaddr)
{
    uint64_t *pdpt = tbl(pte_frame(tbl(as)[0]));
    return tbl(pte_frame(pdpt[(vaddr >> 30) & 0x1FF]));
}

/* Walk to the PT entry for a user-window vaddr, allocating a PT if needed.
 * Returns a pointer to the entry, or NULL on allocation failure. */
static uint64_t *
walk_user(vmspace_t as, uint64_t vaddr, int create)
{
    uint64_t *pd = user_pd(as, vaddr);
    uint64_t pdi = (vaddr >> 21) & 0x1FF;
    uint64_t e = pd[pdi];

    if (e & VM_PS)
        return NULL;                    /* a 2 MiB mapping sits here */
    if (!(e & VM_P)) {
        if (!create)
            return NULL;
        uint64_t pt = phys_alloc();
        if (!pt)
            return NULL;
        pd[pdi] = pt | VM_P | VM_W | VM_U;
        e = pd[pdi];
    }
    uint64_t *pt = tbl(pte_frame(e));
    return &pt[(vaddr >> 12) & 0x1FF];
}

/* A user page's entry holds a frame if either bit is set. */
#define VM_HELD (VM_P | VM_NONE)

/* Entry bits for a PROT_* set. Write or execute implies read. */
static uint64_t
user_flags(int prot)
{
    if (!prot)
        return VM_NONE;
    return VM_P | VM_U | (prot & PROT_WRITE ? VM_W : 0) |
           (x86_nx && !(prot & PROT_EXEC) ? VM_NX : 0);
}

static int
map_flags(vmspace_t as, uint64_t vaddr, uint64_t frame, uint64_t flags)
{
    if (vaddr < VM_USER_LO || vaddr >= VM_USER_HI)
        return -1;
    uint64_t *e = walk_user(as, vaddr, 1);
    if (!e)
        return -1;
    *e = pte_frame(frame) | flags;
    return 0;
}

int
vmspace_map(vmspace_t as, uint64_t vaddr, uint64_t frame, int prot)
{
    return map_flags(as, vaddr, frame, user_flags(prot));
}

/* The last PML4 entry covers addresses nothing uses. It holds the range table's
 * address, which is even and so reads as not present. */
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
    struct vranges *r = vmspace_ranges(as);
    for (uint64_t va = lo; va < hi; va += VM_PAGE) {
        uint64_t *e = walk_user(as, va, 0);
        if (!e || !(*e & VM_HELD))
            continue;
        uint64_t f = pte_frame(*e);
        uint64_t fl = user_flags(prot);
        if ((prot & PROT_WRITE) && (!r || vr_tag_at(r, va) != VR_SHARED) &&
            phys_refcount(f) > 1)
            fl &= ~VM_W;
        *e = f | fl;
        __asm__ volatile ("invlpg (%0)" : : "r"(va) : "memory");
    }
    x86_tlb_shootdown();
}

int
vmspace_cow(vmspace_t as, uint64_t va, int prot)
{
    va &= ~(VM_PAGE - 1);
    uint64_t *e = walk_user(as, va, 0);
    if (!e || !(*e & VM_HELD) || (*e & VM_W))
        return 0;
    uint64_t old = pte_frame(*e);
    if (phys_refcount(old) <= 1) {
        *e = old | user_flags(prot);
        __asm__ volatile ("invlpg (%0)" : : "r"(va) : "memory");
        return 1;
    }
    uint64_t nf = phys_alloc();
    if (!nf)
        return -1;
    arch_user_copy_page(phys_to_virt(nf), va, phys_to_virt(old));
    *e = nf | user_flags(prot);
    __asm__ volatile ("invlpg (%0)" : : "r"(va) : "memory");
    x86_tlb_shootdown();
    phys_free(old);                     /* drops our reference; the last one frees */
    return 1;
}

uint64_t
vmspace_lookup(vmspace_t as, uint64_t vaddr)
{
    if (vaddr < VM_USER_LO || vaddr >= VM_USER_HI)
        return 0;
    uint64_t *e = walk_user(as, vaddr, 0);
    if (!e || !(*e & VM_HELD))
        return 0;
    return pte_frame(*e);
}

void
vmspace_switch(vmspace_t as)
{
    __asm__ volatile ("mov %0, %%cr3" : : "r"(as) : "memory");
    physmap_on = 1;
    cur_vmspace = as;
}

static uint64_t
read_cr3(void)
{
    uint64_t v;
    __asm__ volatile ("mov %%cr3, %0" : "=r"(v));
    return v;
}

/* Map one zeroed pool frame at window VA va (4 KiB aligned, >= VM_KHEAP_VA),
 * allocating the page table first if va opens a new 2 MiB span. Returns 0, or
 * -1 if the pool is empty. The caller holds kheap_lock. */
static int
kheap_map_page(uint64_t va)
{
    uint64_t *pd = tbl(kheap_pd);
    uint64_t pdi = (va >> 21) & 0x1FF;
    uint64_t e = pd[pdi];

    if (!(e & VM_P)) {
        uint64_t pt = phys_alloc();
        if (!pt)
            return -1;
        pd[pdi] = pt | VM_P | VM_W;
        e = pd[pdi];
    }
    uint64_t f = phys_alloc();
    if (!f)
        return -1;
    uint64_t *pt = tbl(pte_frame(e));
    pt[(va >> 12) & 0x1FF] = f | kern_flags(PROT_READ | PROT_WRITE, 0);
    return 0;
}

/* The allocator's grower: map at least need bytes of fresh pool frames into the
 * window, contiguous with what is already mapped, and hand the span to the
 * allocator. Returns the bytes added, or 0 when it cannot satisfy need (the
 * window is unreachable before the first switch, or the pool is empty). The new
 * pages were not-present, so no TLB flush is needed before they are touched. */
static size_t
kheap_grow(size_t need)
{
    if (!physmap_on)            /* the window is mapped only once a vmspace runs */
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

    __atomic_store_n(&kheap_lock, 0, __ATOMIC_RELEASE);
    arch_irq_restore(irq);

    if (done == 0)
        return 0;
    memadd((void *)(uintptr_t)base, done);
    return done < need ? 0 : done;      /* mapped, but short of the request */
}

void
kheap_init(void)
{
    kheap_pd = phys_alloc();
    if (!kheap_pd)
        return;                 /* no window; the bootstrap band stands alone */

    /* Install the window's page directory in the current (boot) tables, so it
     * is reachable from any cpu still running on them; vmspace_new installs the
     * same shared directory in every process. physmap_on is still 0 here, so
     * phys_to_virt is the identity map and the walk reads the boot tables. */
    uint64_t *pdpt = tbl(pte_frame(tbl(read_cr3())[0]));
    pdpt[VM_KHEAP_VA >> 30] = kheap_pd | VM_P | VM_W;
    kheap_top = VM_KHEAP_VA;
    mem_set_grower(kheap_grow);
}

/* The page-fault handler's C half (called from pf_isr). A not-present fault in
 * the running process's user window is demand-paged: allocate a zeroed frame,
 * map it, and report success so the instruction retries. Anything else is
 * fatal and reported by the caller. */
void
vmspace_fault_tlb(uint64_t va)
{
    __asm__ volatile ("invlpg (%0)" : : "r"(va) : "memory");
}

/* Copy the frame at ksrc into the kernel page kdst. The user VA is not used:
 * SMAP bars ring 0 there, and the physmap reaches the same frame as a kernel
 * address. */
void
arch_user_copy_page(void *kdst, uint64_t usrc, const void *ksrc)
{
    (void)usrc;
    memcpy(kdst, ksrc, VM_PAGE);
}

#define PF_FETCH 0x10ULL            /* error code: an instruction fetch (with NX) */

/* Decode a page fault into the shared fault policy (vm_fault.c). */
int
pf_handle(uint64_t cr2, uint64_t err, uint64_t rip)
{
    struct vmfault f = { cr2, rip,
                         err & PF_FETCH ? PROT_EXEC
                         : err & VM_W ? PROT_WRITE : 0,
                         (err & VM_U) != 0, (err & VM_P) != 0, 0, VMF_FATAL };
    return vm_fault(&f);
}

int
vmspace_unmap(vmspace_t as, uint64_t vaddr)
{
    if (vaddr < VM_USER_LO || vaddr >= VM_USER_HI)
        return 0;
    uint64_t *e = walk_user(as, vaddr, 0);
    if (!e || !(*e & VM_HELD))
        return 0;
    uint64_t victim = pte_frame(*e);
    *e = 0;
    if (as == cur_vmspace)
        __asm__ volatile ("invlpg (%0)" : : "r"(vaddr) : "memory");
    x86_tlb_shootdown();
    phys_free(victim);
    return 1;
}

/* Visit every present user-window PT entry, calling fn(vaddr, entry-ptr). The
 * window spans four page directories, so step by 2 MiB block over the whole VA
 * range and select the directory per block. */
static void
user_walk(vmspace_t as, void (*fn)(uint64_t, uint64_t *, void *), void *arg)
{
    uint64_t *pdpt = tbl(pte_frame(tbl(as)[0]));

    for (uint64_t base = VM_USER_LO; base < VM_USER_HI; base += 0x200000ULL) {
        uint64_t *pd = tbl(pte_frame(pdpt[(base >> 30) & 0x1FF]));
        uint64_t e = pd[(base >> 21) & 0x1FF];
        if (!(e & VM_P) || (e & VM_PS))
            continue;
        uint64_t *pt = tbl(pte_frame(e));
        for (uint64_t pti = 0; pti < 512; pti++) {
            if (pt[pti] & VM_HELD) {
                uint64_t va = base | (pti << 12);
                fn(va, &pt[pti], arg);
            }
        }
    }
}

static void
free_one(uint64_t va, uint64_t *e, void *arg)
{
    (void)va;
    (void)arg;
    phys_free(pte_frame(*e));
    *e = 0;
}

void
vmspace_destroy(vmspace_t as)
{
    if (!as)
        return;
    vr_free(vmspace_ranges(as));
    user_walk(as, free_one, NULL);

    /* Free the per-process page tables, from 0 to take in the two that split the
     * kernel image as well as the user window's, then the directories themselves
     * and the top-level tables. The shared kernel 2 MiB mappings own no
     * per-process frames, and the heap window directory (pdpt[8]) is shared, so
     * it is not freed here. */
    uint64_t *pdpt = tbl(pte_frame(tbl(as)[0]));
    for (uint64_t base = 0; base < VM_USER_HI; base += 0x200000ULL) {
        uint64_t *pd = tbl(pte_frame(pdpt[(base >> 30) & 0x1FF]));
        uint64_t pdi = (base >> 21) & 0x1FF;
        if ((pd[pdi] & VM_P) && !(pd[pdi] & VM_PS))
            phys_free(pte_frame(pd[pdi]));
    }
    /* The physmap page tables splitting the kernel image -- the only
     * non-block entries in the physmap directories. High-RAM physmap
     * directories (pbase + 4 + g) are shared across all spaces. */
    uint64_t pbase = VM_PHYSMAP >> 30;
    for (int g = 0; g < 4; g++) {
        uint64_t *pp = tbl(pte_frame(pdpt[pbase + g]));
        for (int i = 0; i < 512; i++)
            if ((pp[i] & VM_P) && !(pp[i] & VM_PS))
                phys_free(pte_frame(pp[i]));
    }
    for (int g = 0; g < 4; g++) {
        phys_free(pte_frame(pdpt[g]));          /* pd_user[g]: [g GiB, g+1 GiB) */
        phys_free(pte_frame(pdpt[pbase + g]));  /* pd_phys[g]: physmap GPA g GiB */
    }
    phys_free(pte_frame(tbl(as)[0]));   /* pdpt */
    phys_free(as);                      /* pml4 */
}

struct clone_ctx {
    vmspace_t       dst;
    struct vranges *src_ranges;
    int             failed;
};

static void
clone_one(uint64_t va, uint64_t *e, void *arg)
{
    struct clone_ctx *c = arg;

    if (c->failed)
        return;
    uint64_t f = pte_frame(*e);
    uint64_t fl = *e & (0xFFFULL | VM_NX);
    if (c->src_ranges && vr_tag_at(c->src_ranges, va) == VR_SHARED) {
        if (phys_ref(f) != 0) {
            c->failed = 1;
            return;
        }
        if (map_flags(c->dst, va, f, fl) != 0) {
            phys_free(f);               /* drop the ref we just took */
            c->failed = 1;
        }
        return;
    }
    if (phys_ref(f) != 0) {
        c->failed = 1;
        return;
    }
    uint64_t ro = fl & ~VM_W;
    if (ro != fl) {
        *e = f | ro;
        __asm__ volatile ("invlpg (%0)" : : "r"(va) : "memory");
    }
    if (map_flags(c->dst, va, f, ro) != 0) {
        phys_free(f);                   /* drop the ref we just took */
        c->failed = 1;
    }
}

vmspace_t
vmspace_clone(vmspace_t src)
{
    struct clone_ctx c = { vmspace_new(), vmspace_ranges(src), 0 };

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
    /* Flush before unlocking: a sibling thread still holding a writable entry
     * could otherwise write the shared frame while another breaks COW on it. */
    x86_tlb_shootdown();
    if (t)
        vr_unlock(t);
    if (c.failed) {
        vmspace_destroy(c.dst);
        return 0;
    }
    return c.dst;
}

/* Free frames in the pool, and frames mapped in as's user window. */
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
