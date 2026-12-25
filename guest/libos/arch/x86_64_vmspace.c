/* x86_64_vmspace.c : per-process address spaces. See x86_64_vmspace.h. */
#include "x86_64_vmspace.h"

#include "arch.h"
#include "mem.h"
#include "string.h"

/* Physical frame allocator: a free list whose link lives in each free frame,
 * reached through phys_to_virt. */
static uint64_t free_head;              /* 0 means empty */
static uint64_t nfree;                  /* frames on the free list */
static int      physmap_on;             /* phys_to_virt uses the physmap once set */

/* The address space the page-fault handler maps into (the running process). */
vmspace_t cur_vmspace;

/* The stack guard band pf_handle refuses to back; see vmspace.h. Disabled until
 * the Linux-compat loader sets it. */
uint64_t pf_guard_lo, pf_guard_hi;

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

void
phys_init(uint64_t lo, uint64_t hi)
{
    lo = (lo + VM_PAGE - 1) & ~(VM_PAGE - 1);
    hi &= ~(VM_PAGE - 1);
    free_head = 0;
    /* Thread high-to-low so low frames are handed out first (tidier dumps). */
    for (uint64_t f = hi; f >= lo + VM_PAGE; ) {
        f -= VM_PAGE;
        *(uint64_t *)phys_to_virt(f) = free_head;
        free_head = f;
        nfree++;
    }
}

uint64_t
phys_alloc(void)
{
    uint64_t f = free_head;
    if (f == 0)
        return 0;
    free_head = *(uint64_t *)phys_to_virt(f);
    nfree--;
    memset(phys_to_virt(f), 0, VM_PAGE);
    return f;
}

void
phys_free(uint64_t frame)
{
    if (frame == 0)
        return;
    *(uint64_t *)phys_to_virt(frame) = free_head;
    free_head = frame;
    nfree++;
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
    uint64_t pd_user[4], pd_phys[4];
    int ok = pml4 && pdpt;

    for (int i = 0; i < 4; i++) {
        pd_user[i] = phys_alloc();
        pd_phys[i] = phys_alloc();
        ok = ok && pd_user[i] && pd_phys[i];
    }
    if (!ok) {
        phys_free(pml4); phys_free(pdpt);
        for (int i = 0; i < 4; i++) { phys_free(pd_user[i]); phys_free(pd_phys[i]); }
        return 0;
    }

    tbl(pml4)[0] = pdpt | VM_P | VM_W | VM_U;
    for (int g = 0; g < 4; g++) {
        tbl(pdpt)[g]     = pd_user[g] | VM_P | VM_W | VM_U;  /* [g GiB, g+1 GiB) */
        tbl(pdpt)[4 + g] = pd_phys[g] | VM_P | VM_W;         /* physmap GPA g GiB */
    }
    if (kheap_pd)
        tbl(pdpt)[VM_KHEAP_VA >> 30] = kheap_pd | VM_P | VM_W;   /* [8 GiB, ...) */

    /* Identity-map every 2 MiB block of [0, 4 GiB) that is outside the user
     * window but backing something the kernel reaches under any CR3: the kernel
     * image and page tables below VM_USER_LO, and above the window the kernel
     * heap band, the vcpu stacks, and the unbacked device MMIO band (present but
     * faulting out as an MMIO exit on access). [VM_USER_LO, VM_USER_HI) is left
     * unmapped for per-process demand paging. The device band carries no user
     * bit, so user code cannot reach it even though its PDPT slot allows user. */
    for (int g = 0; g < 4; g++) {
        uint64_t *pd = tbl(pd_user[g]);
        for (uint64_t i = 0; i < 512; i++) {
            uint64_t base = ((uint64_t)g << 30) + (i << 21);
            if (base < VM_USER_LO || (base >= VM_USER_HI && base < VM_DEV_HI))
                pd[i] = base | VM_P | VM_W | VM_PS;
        }
    }

    /* physmap: all of backed RAM as 2 MiB pages at VM_PHYSMAP, so the kernel
     * reaches any frame by physical address regardless of the active CR3. 3.5 GiB
     * fills pd_phys[0..2] whole and the first 256 entries of pd_phys[3]. */
    for (int g = 0; g < 4; g++) {
        uint64_t *pp = tbl(pd_phys[g]);
        for (uint64_t i = 0; i < 512; i++) {
            uint64_t gpa = ((uint64_t)g << 30) + (i << 21);
            if (gpa < VM_RAM_SIZE)
                pp[i] = gpa | VM_P | VM_W | VM_PS;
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

int
vmspace_map(vmspace_t as, uint64_t vaddr, uint64_t frame, uint64_t flags)
{
    if (vaddr < VM_USER_LO || vaddr >= VM_USER_HI)
        return -1;
    uint64_t *e = walk_user(as, vaddr, 1);
    if (!e)
        return -1;
    *e = (frame & ~0xFFFULL) | (flags & 0xFFFULL) | VM_P;
    return 0;
}

uint64_t
vmspace_lookup(vmspace_t as, uint64_t vaddr)
{
    if (vaddr < VM_USER_LO || vaddr >= VM_USER_HI)
        return 0;
    uint64_t *e = walk_user(as, vaddr, 0);
    if (!e || !(*e & VM_P))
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
    pt[(va >> 12) & 0x1FF] = f | VM_P | VM_W;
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
int
pf_handle(uint64_t cr2, uint64_t err)
{
    if (!cur_vmspace || (err & VM_P))           /* protection fault: not ours */
        return 0;
    if (cr2 < VM_USER_LO || cr2 >= VM_USER_HI)
        return 0;
    if (cr2 >= pf_guard_lo && cr2 < pf_guard_hi) /* stack guard: a fault here is overflow */
        return 0;

    uint64_t f = phys_alloc();
    if (!f)
        return 0;
    if (vmspace_map(cur_vmspace, cr2 & ~0xFFFULL, f, VM_W | VM_U) != 0) {
        phys_free(f);
        return 0;
    }
    __asm__ volatile ("invlpg (%0)" : : "r"(cr2) : "memory");
    return 1;
}

int
vmspace_unmap(vmspace_t as, uint64_t vaddr)
{
    if (vaddr < VM_USER_LO || vaddr >= VM_USER_HI)
        return 0;
    uint64_t *e = walk_user(as, vaddr, 0);
    if (!e || !(*e & VM_P))
        return 0;
    phys_free(pte_frame(*e));
    *e = 0;
    if (as == cur_vmspace)
        __asm__ volatile ("invlpg (%0)" : : "r"(vaddr) : "memory");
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
            if (pt[pti] & VM_P) {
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
    user_walk(as, free_one, NULL);

    /* Free the per-process user-window page tables across both directories, then
     * the directories themselves and the top-level tables. The shared kernel
     * 2 MiB mappings own no per-process frames, and the heap window directory
     * (pdpt[8]) is shared, so it is not freed here. */
    uint64_t *pdpt = tbl(pte_frame(tbl(as)[0]));
    for (uint64_t base = VM_USER_LO; base < VM_USER_HI; base += 0x200000ULL) {
        uint64_t *pd = tbl(pte_frame(pdpt[(base >> 30) & 0x1FF]));
        uint64_t pdi = (base >> 21) & 0x1FF;
        if ((pd[pdi] & VM_P) && !(pd[pdi] & VM_PS))
            phys_free(pte_frame(pd[pdi]));
    }
    for (int g = 0; g < 4; g++) {
        phys_free(pte_frame(pdpt[g]));      /* pd_user[g]: [g GiB, g+1 GiB) */
        phys_free(pte_frame(pdpt[4 + g]));  /* pd_phys[g]: physmap GPA g GiB */
    }
    phys_free(pte_frame(tbl(as)[0]));   /* pdpt */
    phys_free(as);                      /* pml4 */
}

struct clone_ctx {
    vmspace_t dst;
    int       failed;
};

static void
clone_one(uint64_t va, uint64_t *e, void *arg)
{
    struct clone_ctx *c = arg;

    if (c->failed)
        return;
    uint64_t nf = phys_alloc();
    if (!nf) {
        c->failed = 1;
        return;
    }
    memcpy(phys_to_virt(nf), phys_to_virt(pte_frame(*e)), VM_PAGE);
    if (vmspace_map(c->dst, va, nf, *e & 0xFFFULL) != 0)
        c->failed = 1;
}

vmspace_t
vmspace_clone(vmspace_t src)
{
    struct clone_ctx c = { vmspace_new(), 0 };

    if (!c.dst)
        return 0;
    user_walk(src, clone_one, &c);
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
