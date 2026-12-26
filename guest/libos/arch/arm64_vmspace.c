/* arm64_vmspace.c : per-process address spaces on AArch64. See arm64_vmspace.h.
 *
 * Mirrors the x86 backend: a free-list frame allocator, a per-process top-level
 * table that identity-maps the kernel and MMIO and keeps a private user window,
 * and a physmap so the kernel can reach any frame by physical address. The
 * differences are the ARMv8 translation-table format and that the first boot
 * turns the MMU on (the guest boots with it off).
 *
 * The translation granule is chosen at boot from what the CPU supports. Apple
 * Silicon only keeps the page-table walker coherent in 16 KiB units, so a 4 KiB
 * table (four to an Apple page) aliases its neighbours and the walker reads
 * stale descriptors; there the 16 KiB granule is used, which puts every table in
 * its own Apple page. A CPU that does not implement the (optional) 16 KiB
 * granule, such as a Cortex-A72, uses the 4 KiB granule instead, where the
 * walker is coherent at 4 KiB. Both use the same 36-bit VA and the same virtual
 * layout; only the table geometry differs:
 *
 *   16 KiB granule: 2-level walk from level 2. The root is the level-2 table,
 *       2048 entries of a 32 MiB block or a level-3 table; level-3 maps 16 KiB
 *       pages. The physmap is eight 32 MiB blocks in the root.
 *   4 KiB granule: 3-level walk from level 1. The root is the level-1 table,
 *       64 entries covering 1 GiB each; level-2 holds 2 MiB blocks or level-3
 *       tables; level-3 maps 4 KiB pages. The low 1 GiB (kernel, user window,
 *       device) hangs off L1[0]; the physmap is a single 1 GiB block at L1[1];
 *       the heap window hangs off L1[2].
 *
 * The frame allocator and every caller work in VM_PAGE (16 KiB) units regardless
 * of granule: on the 4 KiB granule a 16 KiB logical page is simply four adjacent
 * level-3 entries, so the Linux-compat page size stays 16 KiB on both. Only this
 * file knows the hardware page size.
 */
#include "arm64_vmspace.h"

#include "arch.h"
#include "mem.h"
#include "print.h"
#include "string.h"
#include "uaccess.h"

/* ARMv8 descriptor bits. The block/table/page encodings and attribute indices
 * are the same at every level and for both granules; only the output-address
 * field width differs (set at boot in g_addr). */
#define D_BLOCK      0x1ULL                 /* block (bits[1:0]=0b01) */
#define D_TABLE      0x3ULL                 /* table, or L3 page (bits[1:0]=0b11) */
#define D_AP_USER    (1ULL << 6)            /* AP[1]: EL0 RW (0 = EL1 only) */
#define D_AP_RO      (1ULL << 7)            /* AP[2]: read-only at EL0 and EL1 */
#define D_AF         (1ULL << 10)           /* access flag; 0 would fault */
#define D_NG         (1ULL << 11)           /* not-global: tagged by ASID */
#define D_PXN        (1ULL << 53)           /* privileged execute-never */
#define D_UXN        (1ULL << 54)           /* unprivileged execute-never */
#define D_SH_INNER   (3ULL << 8)            /* inner shareable */
#define D_ATTR_NORM  (0ULL << 2)            /* MAIR index 0: Normal WB */
#define D_ATTR_DEV   (1ULL << 2)            /* MAIR index 1: Device-nGnRE */
#define D_ATTR_NC    (2ULL << 2)            /* MAIR index 2: Normal non-cacheable */

#define BLOCK_NORMAL (D_BLOCK | D_AF | D_SH_INNER | D_ATTR_NORM | D_UXN)
#define BLOCK_DEVICE (D_BLOCK | D_AF | D_ATTR_DEV | D_PXN | D_UXN)
/* The physmap is mapped Normal non-cacheable: the kernel's physmap reads of a
 * page table then come from memory, coherent with what the hardware walker sees,
 * rather than from a stale cacheable line. */
#define BLOCK_PHYS   (D_BLOCK | D_AF | D_SH_INNER | D_ATTR_NC | D_PXN | D_UXN)
#define PAGE_NORMAL  (D_TABLE | D_AF | D_SH_INNER | D_ATTR_NORM | D_UXN)
/* A physmap page: the block's non-cacheable, never-executable attributes at
 * page granularity, so a split physmap block keeps the physmap's own
 * attributes rather than taking the identity map's cacheable ones. */
#define PAGE_PHYS    (D_TABLE | D_AF | D_SH_INNER | D_ATTR_NC | D_PXN | D_UXN)
/* A private user page, less what user_attr adds. Never executable at EL1 (PXN),
 * and not-global so it is tagged with
 * the owning address space's ASID and a stale entry from a previous space
 * cannot be used after a switch. The shared kernel identity, physmap and
 * heap-window pages stay EL1-only (no AP_USER, UXN) and global (no nG). */
#define PAGE_USER    (D_TABLE | D_AF | D_SH_INNER | D_ATTR_NORM | D_NG | D_PXN)

/* Descriptor bits for a kernel page (block or L3 entry) with a PROT_* set:
 * EL1 only, read-only unless writable, and never executable unless asked
 * (PXN). Text is therefore read-only and every data mapping -- heap, stacks,
 * physmap -- cannot be executed. */
static uint64_t
kern_attr(int prot, int block)
{
    uint64_t a = (block ? D_BLOCK : D_TABLE) | D_AF | D_SH_INNER | D_ATTR_NORM |
                 D_UXN;

    if (!(prot & PROT_WRITE))
        a |= D_AP_RO;
    if (!(prot & PROT_EXEC))
        a |= D_PXN;
    return a;
}

static uint64_t
kern_block_attr(int prot)
{
    return kern_attr(prot, 1);
}

static uint64_t
kern_page_attr(int prot)
{
    return kern_attr(prot, 0);
}

/* Descriptor bits for a physmap page with a PROT_* set: EL1 only, read-only
 * unless writable, and never executable at either EL. */
static uint64_t
phys_page_attr(int prot)
{
    uint64_t a = PAGE_PHYS;

    if (!(prot & PROT_WRITE))
        a |= D_AP_RO;
    return a;
}

/* MAIR: attr0 Normal write-back RW-allocate, attr1 Device-nGnRE, attr2 Normal
 * non-cacheable. Same for both granules. */
#define MAIR_VALUE   0x00000000000444FFULL

/* TCR, less the granule field: 36-bit VA (T0SZ=28), Non-cacheable Non-shareable
 * table walks (IRGN0 = ORGN0 = SH0 = 0), TTBR1 walks disabled (EPD1), 40-bit
 * intermediate PA. TG0 (bits[15:14]) is OR-ed in at boot: 0b10 for 16 KiB, 0b00
 * for 4 KiB. */
#define TCR_BASE     (28ULL | (1ULL << 23) | (2ULL << 32))

/* Largest table this build allocates statically (the 16 KiB granule's 2048
 * entries). The 4 KiB granule uses the first 512. */
#define TBL_MAX      2048

/* ---- translation geometry, chosen at boot ------------------------------- */
static uint64_t g_hwpage;       /* hardware page: 0x1000 (4K) or 0x4000 (16K) */
static unsigned g_pgshift;      /* log2 hardware page: 12 or 14 */
static unsigned g_l2shift;      /* 21 (4K, 2 MiB) or 25 (16K, 32 MiB) */
static unsigned g_l1shift;      /* 30 (4K, 1 GiB); unused on 16K */
static unsigned g_entries;      /* table entries: 512 (4K) or 2048 (16K) */
static uint64_t g_addr;         /* output-address field mask */
static uint64_t g_tcr;          /* TCR_EL1 value including TG0 */
static int      g_three;        /* 4K: a level-1 root above the level-2 (3 levels) */
static unsigned g_asid_bits;    /* ASID width the CPU implements: 8 or 16 */
static uint64_t g_asid_max;     /* 1 << g_asid_bits: ASIDs run 0..g_asid_max-1 */

#define L1I(va)   (((va) >> g_l1shift) & (g_entries - 1))
#define L2I(va)   (((va) >> g_l2shift) & (g_entries - 1))
#define L3I(va)   (((va) >> g_pgshift) & (g_entries - 1))
#define L2_BLK    (1ULL << g_l2shift)
#define FRAME_PTES (VM_PAGE / g_hwpage)     /* level-3 entries per 16 KiB frame */

/* Physical frame allocator: a free list threaded through the free frames. */
static uint64_t free_head;
static uint64_t nfree;                  /* frames on the free list */
static int      physmap_on;                 /* phys_to_virt uses the physmap once set */

/* Spinlocks for the frame/ASID allocator and page-fault path, padded onto
 * separate cache lines to avoid false sharing across vCPUs. */
static volatile int mm_lock __attribute__((aligned(256)));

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

/* The demand-grown kernel heap window. A run of level-3 tables (built once by
 * kheap_init) is shared by every address space. On the 4 KiB granule they hang
 * off one level-2 table (kheap_l2); on 16 KiB they sit directly in the root. */
#define KHEAP_WIN    0x18000000ULL          /* 384 MiB; the 9P cache may take 128 */
static uint64_t     kheap_l3[192];          /* enough L3 tables for 384 MiB at 4K */
static uint64_t     kheap_l2;               /* 4K: the L2 holding the L3 tables */
static int          kheap_nl3;
static uint64_t     kheap_top;
static volatile int kheap_lock;
static int          kheap_live;

#define KHEAP_CHUNK  0x200000ULL            /* map at least 2 MiB per growth */

static inline int
in_physmap(uint64_t p)
{
    return (p >= VM_USER_LO && p < VM_USER_HI) || p >= VM_HIGH_RAM_BASE;
}

void *
phys_to_virt(uint64_t p)
{
    /* A process map replaces the identity mapping of [VM_USER_LO, VM_USER_HI)
     * with its private pages, and high RAM has no identity mapping, so frames in
     * either are reached through the physmap. Everything else stays
     * identity-mapped in every map, so heap access does not depend on it. */
    if (physmap_on && in_physmap(p))
        return (void *)(uintptr_t)(VM_PHYSMAP + p);
    return (void *)(uintptr_t)p;
}

static uint64_t g_pool_lo, g_pool_hi;   /* low frame-allocator bounds */
static uint64_t g_high_lo, g_high_hi;   /* high RAM bounds [4 GiB, ...) */
static uint64_t g_high_next;            /* bump cursor for untouched high RAM */

void
phys_init(uint64_t lo, uint64_t hi)
{
    lo = (lo + VM_PAGE - 1) & ~(VM_PAGE - 1);
    hi &= ~(VM_PAGE - 1);
    g_pool_lo = lo;
    g_pool_hi = hi;
    g_high_lo = g_high_hi = g_high_next = 0;
    free_head = 0;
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
    /* The free list is a chain through the frames themselves, so a stray write to
     * a free frame (or a wrong free) can splice in an address outside the pool.
     * Handing that out would let a copy clobber whatever lives there (a kernel
     * stack in the heap band, say), so catch it here where the chain is still
     * intact rather than downstream. A healthy list never trips this. */
    int ok = ((f >= g_pool_lo && f < g_pool_hi) ||
              (f >= g_high_lo && f < g_high_hi)) && (f & (VM_PAGE - 1)) == 0;
    if (!ok) {
        mm_release(lk);
        con_puts("\n*** phys_alloc: out-of-pool frame ***\n  f=");
        con_puthex(f);
        con_puts(" next=");
        con_puthex(next);
        con_puts(" pool=[");
        con_puthex(g_pool_lo);
        con_putc(',');
        con_puthex(g_pool_hi);
        con_puts(")\nhalted\n");
        for (;;)
            __asm__ volatile ("wfi");
    }
    free_head = next;
    nfree--;
    mm_release(lk);
zero_frame:;
    uint8_t *zv = phys_to_virt(f);
    memset(zv, 0, VM_PAGE);
    /* The zero above is written through the non-cacheable physmap. The next
     * owner reads this frame through a cacheable user mapping, so a cacheable
     * line left over the physical frame would shadow the zeroed RAM and hand
     * the new owner a previous owner's data. The line survives process churn:
     * fork reads the parent's pages through their cacheable mapping, so copied
     * and reused frames carry cacheable lines that the non-cacheable zero
     * cannot override. Invalidate the frame by address so the cacheable read
     * misses to the zeroed RAM, and order the non-cacheable zero ahead of it.
     * The caches are physically tagged, so this reaches the lines whatever VA
     * loaded them. Invalidate, not clean-and-invalidate: a stale line must be
     * dropped, never written back over the zero. */
    if (physmap_on && in_physmap(f)) {
        __asm__ volatile ("dsb ish" ::: "memory");
        for (uint64_t off = 0; off < VM_PAGE; off += 64)
            __asm__ volatile ("dc ivac, %0" : : "r"(zv + off) : "memory");
        __asm__ volatile ("dsb ish" ::: "memory");
    }
    return f;
}

void
phys_free(uint64_t frame)
{
    if (frame == 0 || phys_unref(frame))
        return;
    uint8_t *v = phys_to_virt(frame);
    /* A frame returned here through the physmap may have been a process page: its
     * cacheable user mapping could have left dirty lines over it that the teardown
     * did not flush. The free-list link below is written through the non-cacheable
     * physmap straight to RAM, so a stale dirty line evicting afterwards would
     * clobber it and splice a live frame into the list. Clean and invalidate the
     * frame by address first (the caches are physically tagged, so this reaches
     * the lines whatever VA dirtied them), then write the link into clean RAM. */
    if (physmap_on && in_physmap(frame)) {
        for (uint64_t off = 0; off < VM_PAGE; off += 64)
            __asm__ volatile ("dc civac, %0" : : "r"(v + off) : "memory");
        __asm__ volatile ("dsb ish" ::: "memory");
    }
    unsigned long lk = mm_acquire();
    *(uint64_t *)v = free_head;
    free_head = frame;
    nfree++;
    mm_release(lk);
}

/* Map a table frame, or a vmspace handle, to its kernel pointer. g_addr masks off
 * both the low bits and the ASID a vmspace handle carries in bits[63:48], so this
 * accepts a bare frame or a vmspace_t alike. */
static uint64_t *
tbl(uint64_t frame)
{
    return (uint64_t *)phys_to_virt(frame & g_addr);
}

static uint64_t
pte_frame(uint64_t e)
{
    return e & g_addr;
}

/* The 16 KiB frame a level-3 entry belongs to (its output masked to the frame
 * unit). On the 4 KiB granule the first of a frame's four entries recovers the
 * frame; on 16 KiB the entry's output is already the frame. */
static uint64_t
pte_frame16(uint64_t e)
{
    return pte_frame(e) & ~(VM_PAGE - 1);
}

/* ASID allocator: a bitmap of the usable ASIDs (0 is the boot map, never handed
 * out). asid_init sizes it to the CPU's ASID width at boot: 256 bits on an 8-bit
 * part, 65536 (8 KiB) on a 16-bit part. A rotating cursor keeps allocation O(1)
 * in the common case rather than rescanning the whole bitmap on each fork or
 * execve; the bitmap stays the source of truth. */
static uint64_t *asid_used;     /* g_asid_max bits, kmalloc'd by asid_init */
static uint64_t  asid_words;    /* words in asid_used */
static uint64_t  asid_next = 1; /* next ASID to try (0 is reserved) */

static void
asid_init(void)
{
    asid_words = (g_asid_max + 63) / 64;
    asid_used = kmalloc(asid_words * sizeof *asid_used);
    if (!asid_used) {
        con_puts("asid: bitmap alloc failed\n");
        arch_halt();
    }
    memset(asid_used, 0, asid_words * sizeof *asid_used);
    asid_used[0] = 1;           /* ASID 0 is the kernel/boot map */
}

static uint64_t
asid_alloc(void)
{
    unsigned long lk = mm_acquire();
    /* One pass over the usable range from the cursor, so every ASID is tried
     * once before reporting exhaustion. */
    for (uint64_t n = 1; n < g_asid_max; n++) {
        uint64_t i = asid_next;
        if (++asid_next >= g_asid_max)
            asid_next = 1;      /* wrap past the reserved ASID 0 */
        if (!(asid_used[i >> 6] & (1ULL << (i & 63)))) {
            asid_used[i >> 6] |= (1ULL << (i & 63));
            mm_release(lk);
            return i;
        }
    }
    mm_release(lk);
    return 0;
}

static void
asid_free(uint64_t asid)
{
    if (asid == 0)
        return;
    __asm__ volatile ("dsb ish; tlbi aside1is, %0; dsb ish; isb"
                      : : "r"(asid << 48) : "memory");
    unsigned long lk = mm_acquire();
    asid_used[asid >> 6] &= ~(1ULL << (asid & 63));
    mm_release(lk);
}

/* Publish a translation-table write to the hardware table walker. */
static inline void
pte_sync(void *entry)
{
    __asm__ volatile ("dc civac, %0" : : "r"(entry) : "memory");
    __asm__ volatile ("dsb ish" ::: "memory");
}

/* Clean a whole freshly built table frame to the PoC (see pte_sync). */
static void
tbl_clean(uint64_t frame)
{
    uint8_t *p = (uint8_t *)phys_to_virt(frame & ~(VM_PAGE - 1));
    for (uint64_t off = 0; off < VM_PAGE; off += 64)
        __asm__ volatile ("dc civac, %0" : : "r"(p + off) : "memory");
    __asm__ volatile ("dsb ish");
}

/* ---- the user-window level-2 table -------------------------------------- */
/* The level-2 table covering va. On 16 KiB the root is a single level-2 table
 * spanning the whole window (64 GiB of VA), so va picks nothing. On 4 KiB each
 * level-1 entry is one 1 GiB level-2 table, and the 3.5 GiB user window spans
 * L1[0..3]; va selects which, allocated on demand (L1[0] and L1[3] are preset by
 * vmspace_new, L1[1] and L1[2] come in here). Returns NULL only on a create
 * failure. */
static uint64_t *
user_l2(vmspace_t as, uint64_t va, int create)
{
    uint64_t *r = tbl(as);
    if (!g_three)
        return r;                           /* the root is the level-2 table */
    uint64_t i = L1I(va);                    /* 0 or 1 across the user window */
    if (!(r[i] & 1)) {
        if (!create)
            return NULL;
        uint64_t l2 = phys_alloc();
        if (!l2)
            return NULL;
        r[i] = l2 | D_TABLE;
        pte_sync(&r[i]);
    }
    return tbl(pte_frame(r[i]));
}

/* Walk to the level-3 entry for a hardware-page-aligned user VA, allocating the
 * level-3 table if needed. */
static uint64_t *
walk_hw(vmspace_t as, uint64_t va, int create)
{
    uint64_t *l2 = user_l2(as, va, create);
    if (!l2)
        return NULL;
    uint64_t bi = L2I(va);
    uint64_t e = l2[bi];
    if (e && (e & 0x3) == D_BLOCK)
        return NULL;                        /* a block sits here (kernel/device) */
    if (!(e & 1)) {
        if (!create)
            return NULL;
        uint64_t l3 = phys_alloc();
        if (!l3)
            return NULL;
        l2[bi] = l3 | D_TABLE;
        pte_sync(&l2[bi]);
        e = l2[bi];
    }
    uint64_t *l3 = tbl(pte_frame(e));
    return &l3[L3I(va)];
}

/* Descriptor bits for a PROT_* set. PROT_NONE keeps the page, out of reach of
 * EL0 and so of the kernel's user copies. Write or execute implies read. */
static uint64_t
user_attr(int prot)
{
    uint64_t a = PAGE_USER;

    if (prot)
        a |= D_AP_USER;
    if (!(prot & PROT_WRITE) && prot)
        a |= D_AP_RO;
    if (!(prot & PROT_EXEC))
        a |= D_UXN;
    return a;
}

static int
map_attr(vmspace_t as, uint64_t vaddr, uint64_t frame, uint64_t attr)
{
    if (vaddr < VM_USER_LO || vaddr >= VM_USER_HI)
        return -1;
    /* A 16 KiB logical frame is one level-3 entry on the 16 KiB granule and four
     * adjacent entries on the 4 KiB granule. */
    for (unsigned k = 0; k < FRAME_PTES; k++) {
        uint64_t *e = walk_hw(as, vaddr + (uint64_t)k * g_hwpage, 1);
        if (!e)
            return -1;
        *e = ((frame + (uint64_t)k * g_hwpage) & g_addr) | attr;
        pte_sync(e);
    }
    return 0;
}

int
vmspace_map(vmspace_t as, uint64_t vaddr, uint64_t frame, int prot)
{
    return map_attr(as, vaddr, frame, user_attr(prot));
}

/* The last root entry covers addresses nothing uses. It holds the range table's
 * address, which is even and so reads as an invalid descriptor. */
struct vranges *
vmspace_ranges(vmspace_t as)
{
    return as ? (struct vranges *)(uintptr_t)tbl(as)[g_entries - 1] : NULL;
}

void
vmspace_set_ranges(vmspace_t as, struct vranges *t)
{
    tbl(as)[g_entries - 1] = (uint64_t)(uintptr_t)t;
    pte_sync(&tbl(as)[g_entries - 1]);
}

void
vmspace_protect(vmspace_t as, uint64_t lo, uint64_t hi, int prot)
{
    uint64_t attr = user_attr(prot);
    struct vranges *r = vmspace_ranges(as);

    for (uint64_t va = lo; va < hi; va += VM_PAGE) {
        uint64_t *e = walk_hw(as, va, 0);
        if (!e || !(*e & 1))
            continue;
        /* Newly executable: the frame may have held other code before. */
        if ((prot & PROT_EXEC) && (*e & D_UXN))
            arch_sync_icache((void *)(uintptr_t)va, VM_PAGE);
        uint64_t f = pte_frame16(*e);
        uint64_t a = attr;
        if ((prot & PROT_WRITE) && (!r || vr_tag_at(r, va) != VR_SHARED) &&
            phys_refcount(f) > 1)
            a |= D_AP_RO;
        map_attr(as, va, f, a);
    }
    __asm__ volatile ("dsb ishst; tlbi vmalle1is; dsb ish; isb");
}

int
vmspace_cow(vmspace_t as, uint64_t va, int prot)
{
    va &= ~(VM_PAGE - 1);
    uint64_t *e = walk_hw(as, va, 0);
    if (!e || !(*e & 1) || !(*e & D_AP_RO))
        return 0;
    uint64_t old = pte_frame16(*e);
    if (phys_refcount(old) <= 1) {
        map_attr(as, va, old, user_attr(prot));
        __asm__ volatile ("dsb ishst; tlbi vaae1is, %0; dsb ish; isb"
                          : : "r"(va >> 12) : "memory");
        return 1;
    }
    uint64_t nf = phys_alloc();
    if (!nf)
        return -1;
    uint8_t *dstp = phys_to_virt(nf);
    for (uint64_t off = 0; off < VM_PAGE; off += 64)
        __asm__ volatile ("dc ivac, %0" : : "r"(dstp + off) : "memory");
    __asm__ volatile ("dsb ish" ::: "memory");
    arch_user_copy_page(dstp, va, phys_to_virt(old));
    __asm__ volatile ("dsb ish" ::: "memory");
    if (prot & PROT_EXEC) {
        for (uint64_t off = 0; off < VM_PAGE; off += 64)
            __asm__ volatile ("ic ivau, %0" : : "r"(dstp + off) : "memory");
        __asm__ volatile ("dsb ish; isb" ::: "memory");
    }
    if (map_attr(as, va, nf, user_attr(prot)) != 0) {
        phys_free(nf);
        return -1;
    }
    __asm__ volatile ("dsb ishst; tlbi vaae1is, %0; dsb ish; isb"
                      : : "r"(va >> 12) : "memory");
    phys_free(old);                     /* drops our reference; the last one frees */
    return 1;
}

uint64_t
vmspace_lookup(vmspace_t as, uint64_t vaddr)
{
    if (vaddr < VM_USER_LO || vaddr >= VM_USER_HI)
        return 0;
    uint64_t *e = walk_hw(as, vaddr, 0);
    if (!e || !(*e & 1))
        return 0;
    return pte_frame16(*e);
}

int
vmspace_unmap(vmspace_t as, uint64_t vaddr)
{
    if (vaddr < VM_USER_LO || vaddr >= VM_USER_HI)
        return 0;
    uint64_t *first = walk_hw(as, vaddr, 0);
    if (!first || !(*first & 1))
        return 0;
    uint64_t victim = pte_frame16(*first);
    for (unsigned k = 0; k < FRAME_PTES; k++) {
        uint64_t *e = walk_hw(as, vaddr + (uint64_t)k * g_hwpage, 0);
        if (e) {
            *e = 0;
            pte_sync(e);
        }
    }
    if ((as & g_addr) == (cur_vmspace & g_addr))
        __asm__ volatile ("dsb ishst; tlbi vmalle1is; dsb ish; isb");
    phys_free(victim);
    return 1;
}

/* Privileged Access Never: with PSTATE.PAN set, an EL1 load or store to a page
 * EL0 can reach faults. The user copies use unprivileged accesses, which are
 * exempt. Spelled as opcodes so any assembler takes them. */
static int g_pan;
#define PAN_SET()   __asm__ volatile (".inst 0xd500419f" ::: "memory")
#define PAN_CLEAR() __asm__ volatile (".inst 0xd500409f" ::: "memory")

/* Turn the MMU on with as in TTBR0. The executing code is identity-mapped, so it
 * keeps running across the enable. */
static void
mmu_enable(vmspace_t as)
{
    uint64_t sctlr;
    __asm__ volatile ("msr mair_el1, %0" : : "r"(MAIR_VALUE));
    __asm__ volatile ("msr tcr_el1, %0"  : : "r"(g_tcr));
    __asm__ volatile ("msr ttbr0_el1, %0" : : "r"(as));
    __asm__ volatile ("dsb ish; isb");
    __asm__ volatile ("mrs %0, sctlr_el1" : "=r"(sctlr));
    /* M: enable the MMU. C and I: enable the data and instruction caches. The
     * caches are not optional on Apple Silicon: it only implements the exclusive
     * monitor behind the atomics for cacheable Normal memory, so with the data
     * cache off the first heap lock faults. RAM is mapped Normal write-back.
     * For EL0 processes: allow DC ZVA (DZE), CTR_EL0 (UCT) and cache
     * maintenance (UCI), and clear UMA so EL0 cannot mask interrupts. */
    sctlr &= ~(1ULL << 9);          /* UMA = 0 */
    sctlr |= (1ULL << 0) | (1ULL << 2) | (1ULL << 12) |
             (1ULL << 14) | (1ULL << 15) | (1ULL << 26);
    /* SPAN clear: every exception into EL1 sets PAN. Without FEAT_PAN the bit is
     * RES1. */
    uint64_t mmfr1;
    __asm__ volatile ("mrs %0, id_aa64mmfr1_el1" : "=r"(mmfr1));
    int pan = ((mmfr1 >> 20) & 0xf) != 0;
    sctlr = pan ? sctlr & ~(1ULL << 23) : sctlr | (1ULL << 23);
    __asm__ volatile ("msr sctlr_el1, %0; isb" : : "r"(sctlr));
    if (pan)
        PAN_SET();
    g_pan = pan;
    /* Allow EL0 reads of the virtual counter (CNTVCT_EL0 / CNTFRQ_EL0) only. */
    __asm__ volatile ("msr cntkctl_el1, %0; isb" : : "r"(1ULL << 1));
}

/* Fill a level-3 table's entries for [va_lo, va_hi) with identity Normal pages.
 * Used by the 16 KiB path to carve the kernel identity back into the two root
 * blocks that are otherwise handed to the user window. */
/* The linker's section bounds (Makefile --defsym): where .text starts and
 * ends, and where writable data begins. The page holding the first data byte
 * is data even if read-only bytes share it. */
extern char __ktext_start[], __ktext_end[], __kdata_start[];

static int
kernel_page_prot(uint64_t va)
{
    uint64_t m = g_hwpage - 1;
    uint64_t t0 = (uint64_t)(uintptr_t)__ktext_start & ~m;
    uint64_t t1 = ((uint64_t)(uintptr_t)__ktext_end + m) & ~m;
    uint64_t d0 = (uint64_t)(uintptr_t)__kdata_start & ~m;

    if (d0 < t1)
        t1 = d0;
    return va >= t0 && va < t1 ? PROT_READ | PROT_EXEC
                               : PROT_READ | PROT_WRITE;
}

static void
l3_identity(uint64_t l3, uint64_t va_lo, uint64_t va_hi, int prot)
{
    uint64_t *p = tbl(l3);
    for (uint64_t va = va_lo; va < va_hi; va += g_hwpage)
        p[L3I(va)] = (va & g_addr) | kern_page_attr(prot);
}

/* As l3_identity, but each page takes the protection its section dictates:
 * text and read-only data read-execute, everything else (the boot block,
 * headers, data, bss) read-write and non-executable. */
static void
l3_kernel_identity(uint64_t l3, uint64_t va_lo, uint64_t va_hi)
{
    uint64_t *p = tbl(l3);
    for (uint64_t va = va_lo; va < va_hi; va += g_hwpage)
        p[L3I(va)] = (va & g_addr) | kern_page_attr(kernel_page_prot(va));
}

/* A physmap level-3 table over [va_lo, va_hi) of physical addresses: each
 * page takes the protection its section dictates, less execute -- nothing
 * runs through the physmap -- so kernel text is read-only through the
 * physmap as at its identity address, and no alias of it is writable. */
static void
l3_phys_kernel(uint64_t l3, uint64_t va_lo, uint64_t va_hi)
{
    uint64_t *p = tbl(l3);
    for (uint64_t va = va_lo; va < va_hi; va += g_hwpage)
        p[L3I(va)] = (va & g_addr) |
                     phys_page_attr(kernel_page_prot(va) & ~PROT_EXEC);
}

/* 4 KiB path: the low-GiB level-2 table (L1[0], [0,1 GiB)) carries the kernel
 * image identity; the rest of [0,1 GiB) is user window, left invalid for demand
 * paging. */
static int
fill_low_l2(uint64_t l2)
{
    uint64_t *p = tbl(l2);

    /* Level-3 tables, one per 2 MiB block, so the kernel image's pages can be
     * split between text and data. The blocks below VM_USER_LO are two at
     * most (the window starts 4 MiB up). On failure none are left allocated. */
    for (uint64_t base = 0; base < VM_USER_LO; base += L2_BLK) {
        uint64_t l3 = phys_alloc();
        if (!l3) {
            while (base) {
                base -= L2_BLK;
                phys_free(pte_frame(p[L2I(base)]));
            }
            return -1;
        }
        p[L2I(base)] = l3 | D_TABLE;
        uint64_t *lp = tbl(l3);
        for (uint64_t va = base; va < base + L2_BLK; va += g_hwpage)
            lp[L3I(va)] = (va & g_addr) | kern_page_attr(kernel_page_prot(va));
        tbl_clean(l3);
    }
    return 0;
}

/* 4 KiB path: the top-GiB level-2 table (L1[3], [3 GiB,4 GiB)) carries the
 * kernel heap band and the vcpu stacks identity in [VM_KHEAP_LO, RAM top) and,
 * just above RAM, the unbacked device MMIO band as Device blocks. The rest of
 * the GiB below VM_USER_HI is user window, left invalid for demand paging. */
static void
fill_high_l2(uint64_t l2)
{
    uint64_t *p = tbl(l2);
    for (uint64_t va = VM_KHEAP_LO; va < VM_RAM_SIZE; va += L2_BLK)
        p[L2I(va)] = (va & g_addr) | kern_block_attr(PROT_READ | PROT_WRITE);  /* heap + stacks */
    for (uint64_t va = VM_DEV_LO; va < VM_DEV_HI; va += L2_BLK)
        p[L2I(va)] = (va & g_addr) | BLOCK_DEVICE;          /* device MMIO band */
}

vmspace_t
vmspace_new(void)
{
    uint64_t root = phys_alloc();
    if (!root)
        return 0;
    uint64_t *r = tbl(root);

    if (g_three) {
        /* 4 KiB granule: a level-1 root (1 GiB per entry). The 3.5 GiB user window
         * spans L1[0..3]. L1[0] (low level-2) carries the kernel image identity;
         * L1[1] and L1[2] are pure user, allocated on demand by user_l2; L1[3]
         * (top level-2) carries the user-window top plus the heap band, stacks and
         * device MMIO band identity. The physmap at 4 GiB is a level-2 table
         * (L1[4]) for GPA [0,1 GiB) -- split at the bottom so the kernel image
         * keeps its protections through the physmap -- two 1 GiB blocks
         * (L1[5..6], GPA [1,3 GiB)) and a level-2 table (L1[7]) for the partial
         * last GiB (GPA [3 GiB, RAM top)). L1[8] points at the shared heap
         * level-2 table. No L1 indices collide. */
        uint64_t l2lo = phys_alloc();
        uint64_t l2hi = phys_alloc();
        uint64_t pp3 = phys_alloc();
        uint64_t pp_lo = phys_alloc();      /* physmap L2 for GPA [0, 1 GiB) */
        uint64_t ph_lo[2];                  /* ..its kernel-image level-3 tables */
        for (int i = 0; i < 2; i++)
            ph_lo[i] = phys_alloc();
        if (!l2lo || !l2hi || !pp3 || !pp_lo || !ph_lo[0] || !ph_lo[1]) {
            phys_free(root); phys_free(l2lo); phys_free(l2hi); phys_free(pp3);
            phys_free(pp_lo); phys_free(ph_lo[0]); phys_free(ph_lo[1]);
            return 0;
        }
        if (fill_low_l2(l2lo) != 0) {
            phys_free(root); phys_free(l2lo); phys_free(l2hi); phys_free(pp3);
            phys_free(pp_lo); phys_free(ph_lo[0]); phys_free(ph_lo[1]);
            return 0;
        }
        fill_high_l2(l2hi);
        uint64_t *pp = tbl(pp3);                /* GPA [3 GiB, RAM top), 2 MiB blocks */
        for (uint64_t gpa = 0xC0000000ULL; gpa < VM_RAM_SIZE; gpa += L2_BLK)
            pp[L2I(gpa)] = (gpa & g_addr) | BLOCK_PHYS;
        /* The first physmap GiB's kernel-image blocks are level-3 tables, as
         * in the identity, so text is read-only through the physmap too; the
         * rest of the GiB stays 2 MiB physmap blocks. */
        uint64_t *plo = tbl(pp_lo);
        for (int b = 0; b < 2; b++) {
            uint64_t base = (uint64_t)b << 21;
            plo[L2I(base)] = ph_lo[b] | D_TABLE;
            l3_phys_kernel(ph_lo[b], base, base + L2_BLK);
        }
        for (uint64_t gpa = VM_USER_LO; gpa < 0x40000000ULL; gpa += L2_BLK)
            plo[L2I(gpa)] = (gpa & g_addr) | BLOCK_PHYS;
        r[0] = l2lo | D_TABLE;
        r[L1I(VM_USER_HI)] = l2hi | D_TABLE;                          /* L1[3] */
        r[L1I(VM_PHYSMAP)]     = pp_lo | D_TABLE;                     /* GPA [0,1 GiB) */
        r[L1I(VM_PHYSMAP) + 1] = (0x40000000ULL & g_addr) | BLOCK_PHYS; /* GPA [1,2 GiB) */
        r[L1I(VM_PHYSMAP) + 2] = (0x80000000ULL & g_addr) | BLOCK_PHYS; /* GPA [2,3 GiB) */
        r[L1I(VM_PHYSMAP) + 3] = pp3 | D_TABLE;                       /* GPA [3,RAM top) */
        for (uint64_t gpa = g_high_lo; gpa < g_high_hi; gpa += 0x40000000ULL)
            r[L1I(VM_PHYSMAP + gpa)] = (gpa & g_addr) | BLOCK_PHYS;
        if (kheap_l2)
            r[L1I(VM_KHEAP_VA)] = kheap_l2 | D_TABLE;
        tbl_clean(l2lo);
        tbl_clean(l2hi);
        tbl_clean(pp3);
        tbl_clean(pp_lo);
        tbl_clean(ph_lo[0]);
        tbl_clean(ph_lo[1]);
    } else {
        /* 16 KiB granule: the root is the level-2 table (64 GiB of VA). The two
         * blocks that straddle the user window (the first, holding the kernel
         * image, and the last, holding the heap band and stacks) become level-3
         * tables; the interior user blocks are demand-filled. The device band is
         * one 32 MiB block; the physmap is RAM/32 MiB blocks in the root,
         * except the first, a level-3 table splitting the kernel image's
         * pages as the identity does; the heap window is a run of shared
         * level-3 tables. */
        uint64_t l3_lo = phys_alloc();
        uint64_t l3_hi = phys_alloc();
        uint64_t l3_phys = phys_alloc();
        if (!l3_lo || !l3_hi || !l3_phys) {
            phys_free(root); phys_free(l3_lo); phys_free(l3_hi);
            phys_free(l3_phys);
            return 0;
        }
        l3_kernel_identity(l3_lo, 0, VM_USER_LO);
        l3_identity(l3_hi, VM_KHEAP_LO, VM_RAM_SIZE, PROT_READ | PROT_WRITE);
        l3_phys_kernel(l3_phys, 0, L2_BLK);
        r[L2I(VM_USER_LO)] = l3_lo | D_TABLE;
        r[L2I(VM_USER_HI - 1)] = l3_hi | D_TABLE;
        r[L2I(VM_DEV_LO)] = (VM_DEV_LO & g_addr) | BLOCK_DEVICE;
        r[L2I(VM_PHYSMAP)] = l3_phys | D_TABLE;
        for (uint64_t off = L2_BLK; off < VM_RAM_SIZE; off += L2_BLK)
            r[L2I(VM_PHYSMAP + off)] = (off & g_addr) | BLOCK_PHYS;
        for (uint64_t gpa = g_high_lo; gpa < g_high_hi; gpa += L2_BLK)
            r[L2I(VM_PHYSMAP + gpa)] = (gpa & g_addr) | BLOCK_PHYS;
        for (int k = 0; k < kheap_nl3; k++)
            r[L2I(VM_KHEAP_VA) + k] = kheap_l3[k] | D_TABLE;
        tbl_clean(l3_lo);
        tbl_clean(l3_hi);
        tbl_clean(l3_phys);
    }

    tbl_clean(root);
    /* Carry this space's ASID in the handle so every switch to it uses the same
     * ASID and its not-global user entries survive the scheduler's TTBR0 reloads;
     * tbl() masks the ASID off to recover the table address. */
    uint64_t asid = asid_alloc();
    if (asid == 0) {
        /* The ASID space is exhausted (more live address spaces than the usable
         * ASIDs: 255 on an 8-bit part, 65535 on a 16-bit one). Running with
         * ASID 0 would alias this space with the
         * kernel map and every other exhausted space in the TLB -- switches do
         * no flush and rely on the ASID alone -- and silently corrupt memory.
         * Fail cleanly instead; the caller turns this into ENOMEM. */
        vmspace_destroy(root);
        return 0;
    }
    return root | (asid << 48);
}

/* Boot-time translation tables, built like a process map but with no user
 * window, and no global mapping of the user-window VAs (a global boot entry
 * there would shadow a process's not-global user pages after the switch). The
 * tables live in the kernel image (identity-mapped by themselves), so no
 * allocator is needed. Sized for the larger (16 KiB) geometry. */
static uint64_t boot_root[TBL_MAX] __attribute__((aligned(0x4000)));
static uint64_t boot_ta[TBL_MAX]   __attribute__((aligned(0x4000)));
static uint64_t boot_tb[TBL_MAX]   __attribute__((aligned(0x4000)));
/* 4 KiB only: the partial last-GiB physmap level-2 table (GPA [3 GiB, RAM top)),
 * mirroring the per-process pp3 in vmspace_new. On the 16 KiB granule boot_tc
 * instead carries the first physmap block's level-3 table. */
static uint64_t boot_tc[TBL_MAX]   __attribute__((aligned(0x4000)));
static uint64_t boot_td[TBL_MAX]   __attribute__((aligned(0x4000)));
static uint64_t boot_te[TBL_MAX]   __attribute__((aligned(0x4000)));
/* 4 KiB only: the first physmap GiB's level-2 table (boot_tf) and its two
 * kernel-image level-3 tables, mirroring pp_lo/ph_lo in vmspace_new. */
static uint64_t boot_tf[TBL_MAX]   __attribute__((aligned(0x4000)));
static uint64_t boot_tg[TBL_MAX]   __attribute__((aligned(0x4000)));
static uint64_t boot_th[TBL_MAX]   __attribute__((aligned(0x4000)));

/* Detect the granule the CPU supports and set the geometry. 16 KiB is preferred
 * where available (Apple Silicon needs it for walker coherency); otherwise 4 KiB.
 * ID_AA64MMFR0_EL1.TGran16 (bits[23:20]) is 0 when 16 KiB is not implemented. */
static void
geom_detect(void)
{
    uint64_t mmfr0;
    __asm__ volatile ("mrs %0, id_aa64mmfr0_el1" : "=r"(mmfr0));
    unsigned tgran16 = (unsigned)((mmfr0 >> 20) & 0xf);

    /* ASID width: ID_AA64MMFR0_EL1.ASIDBits (bits[7:4]) is 0b0010 for 16-bit,
     * otherwise 8-bit. A 16-bit pool (65535 usable) leaves LINUX_NPROC range, so
     * asid_alloc never falls back to ASID 0 and the exhaustion aliasing cannot
     * arise; an 8-bit part (255 usable) keeps the exhaustion guard in
     * vmspace_new. */
    g_asid_bits = ((mmfr0 >> 4) & 0xf) == 2 ? 16 : 8;
    g_asid_max = 1ULL << g_asid_bits;

    if (tgran16 != 0) {
        g_hwpage = 0x4000; g_pgshift = 14; g_l2shift = 25;
        g_entries = 2048; g_addr = 0x0000FFFFFFFFC000ULL;
        g_tcr = TCR_BASE | (2ULL << 14);        /* TG0 = 0b10 */
        g_three = 0;
    } else {
        g_hwpage = 0x1000; g_pgshift = 12; g_l2shift = 21; g_l1shift = 30;
        g_entries = 512; g_addr = 0x0000FFFFFFFFF000ULL;
        g_tcr = TCR_BASE | (0ULL << 14);        /* TG0 = 0b00 */
        g_three = 1;
    }

    /* TCR_EL1.AS (bit 36): select the 16-bit ASID field [63:48] where the CPU
     * implements it. An 8-bit part leaves it clear and the ASID is [55:48]. The
     * handle build (asid << 48), g_addr, tbl() and the TLBI operands are already
     * width-agnostic, so only this bit and the allocator bound change. */
    if (g_asid_bits == 16)
        g_tcr |= (1ULL << 36);
}

void
arch_mmu_init(void)
{
    /* Every cpu runs this; they all write the same descriptors (a benign race)
     * and enable translation on themselves. The physmap is marked live from here
     * on, so the kernel reaches every frame through one virtual address from the
     * start, keeping the frame pool coherent. */
    geom_detect();

    if (g_three) {
        /* 4 KiB: L1 root. The boot map needs no user window (the kernel runs
         * identity until the first switch), only the kernel image, the heap band
         * and stacks near RAM top, the device band, and the physmap. boot_ta is the
         * low-GiB level-2 (kernel image, L1[0]); boot_tb the top-GiB level-2 (L1[3],
         * heap band + stacks + device band). The physmap is three 1 GiB L1 blocks
         * for the whole GiBs and boot_tc, a level-2 table, for the partial last;
         * the first GiB is boot_tf, a level-2 table split at the kernel image. */
        {
            uint64_t *lt[2] = { boot_td, boot_te };
            int bi = 0;
            for (uint64_t base = 0; base < VM_USER_LO; base += L2_BLK, bi++) {
                uint64_t *l3 = lt[bi];
                boot_ta[L2I(base)] = (uint64_t)(uintptr_t)l3 | D_TABLE;
                for (uint64_t va = base; va < base + L2_BLK; va += g_hwpage)
                    l3[L3I(va)] = (va & g_addr) | kern_page_attr(kernel_page_prot(va));
            }
        }
        for (uint64_t va = VM_KHEAP_LO; va < VM_RAM_SIZE; va += L2_BLK)
            boot_tb[L2I(va)] = (va & g_addr) | kern_block_attr(PROT_READ | PROT_WRITE);
        for (uint64_t va = VM_DEV_LO; va < VM_DEV_HI; va += L2_BLK)
            boot_tb[L2I(va)] = (va & g_addr) | BLOCK_DEVICE;
        for (uint64_t gpa = 0xC0000000ULL; gpa < VM_RAM_SIZE; gpa += L2_BLK)
            boot_tc[L2I(gpa)] = (gpa & g_addr) | BLOCK_PHYS;
        {
            uint64_t *lt[2] = { boot_tg, boot_th };
            int bi = 0;
            for (uint64_t base = 0; base < VM_USER_LO; base += L2_BLK, bi++) {
                uint64_t *l3 = lt[bi];
                boot_tf[L2I(base)] = (uint64_t)(uintptr_t)l3 | D_TABLE;
                for (uint64_t va = base; va < base + L2_BLK; va += g_hwpage)
                    l3[L3I(va)] = (va & g_addr) |
                        phys_page_attr(kernel_page_prot(va) & ~PROT_EXEC);
            }
        }
        for (uint64_t gpa = VM_USER_LO; gpa < 0x40000000ULL; gpa += L2_BLK)
            boot_tf[L2I(gpa)] = (gpa & g_addr) | BLOCK_PHYS;
        boot_root[0] = (uint64_t)(uintptr_t)boot_ta | D_TABLE;
        boot_root[L1I(VM_USER_HI)] = (uint64_t)(uintptr_t)boot_tb | D_TABLE;  /* L1[3] */
        boot_root[L1I(VM_PHYSMAP)]     = (uint64_t)(uintptr_t)boot_tf | D_TABLE;
        boot_root[L1I(VM_PHYSMAP) + 1] = (0x40000000ULL & g_addr) | BLOCK_PHYS;
        boot_root[L1I(VM_PHYSMAP) + 2] = (0x80000000ULL & g_addr) | BLOCK_PHYS;
        boot_root[L1I(VM_PHYSMAP) + 3] = (uint64_t)(uintptr_t)boot_tc | D_TABLE;
        for (uint64_t gpa = g_high_lo; gpa < g_high_hi; gpa += 0x40000000ULL)
            boot_root[L1I(VM_PHYSMAP + gpa)] = (gpa & g_addr) | BLOCK_PHYS;
    } else {
        /* 16 KiB: the root is the level-2 table; boot_ta/boot_tb are the two
         * straddle level-3 tables carrying only the kernel identity. The device
         * band is one 32 MiB block; the physmap is RAM/32 MiB blocks. */
        for (uint64_t va = 0; va < VM_USER_LO; va += g_hwpage)
            boot_ta[L3I(va)] = (va & g_addr) | kern_page_attr(kernel_page_prot(va));
        for (uint64_t va = VM_KHEAP_LO; va < VM_RAM_SIZE; va += g_hwpage)
            boot_tb[L3I(va)] = (va & g_addr) | kern_page_attr(PROT_READ | PROT_WRITE);
        boot_root[L2I(VM_USER_LO)] = (uint64_t)(uintptr_t)boot_ta | D_TABLE;
        boot_root[L2I(VM_USER_HI - 1)] = (uint64_t)(uintptr_t)boot_tb | D_TABLE;
        boot_root[L2I(VM_DEV_LO)] = (VM_DEV_LO & g_addr) | BLOCK_DEVICE;
        for (uint64_t va = 0; va < L2_BLK; va += g_hwpage)
            boot_tc[L3I(va)] = (va & g_addr) |
                phys_page_attr(kernel_page_prot(va) & ~PROT_EXEC);
        boot_root[L2I(VM_PHYSMAP)] = (uint64_t)(uintptr_t)boot_tc | D_TABLE;
        for (uint64_t off = L2_BLK; off < VM_RAM_SIZE; off += L2_BLK)
            boot_root[L2I(VM_PHYSMAP + off)] = (off & g_addr) | BLOCK_PHYS;
        for (uint64_t gpa = g_high_lo; gpa < g_high_hi; gpa += L2_BLK)
            boot_root[L2I(VM_PHYSMAP + gpa)] = (gpa & g_addr) | BLOCK_PHYS;
    }

    __asm__ volatile ("dsb ish");
    mmu_enable((vmspace_t)(uintptr_t)boot_root);
    physmap_on = 1;
}

void
vmspace_switch(vmspace_t as)
{
    /* The MMU is already on, so this just repoints TTBR0 at the process map. The
     * handle carries the space's stable ASID in bits[63:48], so no TLB flush is
     * needed: the not-global user entries are tagged by ASID. */
    __asm__ volatile ("msr ttbr0_el1, %0" : : "r"(as));
    __asm__ volatile ("isb");
    kheap_live = 1;
    cur_vmspace = as;
}

/* Map one zeroed pool frame at window VA va (page aligned, >= VM_KHEAP_VA) into
 * the shared heap-window level-3 tables. Returns 0, or -1 if the pool is empty or
 * the window is exhausted. The caller holds kheap_lock. */
static int
kheap_map_page(uint64_t va)
{
    uint64_t idx = (va - VM_KHEAP_VA) >> g_l2shift;
    if (idx >= (uint64_t)kheap_nl3)
        return -1;
    uint64_t *l3 = tbl(kheap_l3[idx]);
    uint64_t f = phys_alloc();
    if (!f)
        return -1;
    /* A 16 KiB frame is one or four level-3 entries. */
    for (unsigned k = 0; k < FRAME_PTES; k++) {
        uint64_t sva = va + (uint64_t)k * g_hwpage;
        l3[L3I(sva)] = ((f + (uint64_t)k * g_hwpage) & g_addr) | kern_page_attr(PROT_READ | PROT_WRITE);
        pte_sync(&l3[L3I(sva)]);
    }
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
        __asm__ volatile ("dsb ish; isb");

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
    /* Size and allocate the ASID bitmap first. geom_detect (in arch_mmu_init)
     * has set g_asid_max, and this runs once on cpu 0 before any process, while
     * the heap is the bootstrap band and bring-up is single-threaded, so the
     * kmalloc is safe and the bitmap is ready before the first vmspace_new. */
    asid_init();

    /* One level-3 table covers (g_entries << g_pgshift) of VA: 32 MiB at 16 KiB,
     * 2 MiB at 4 KiB. Allocate enough to span the window. On 4 KiB they hang off
     * one level-2 table installed in every process at L1[heap]. */
    uint64_t l3_span = (uint64_t)g_entries << g_pgshift;
    int want = (int)(KHEAP_WIN / l3_span);
    if (want > (int)(sizeof kheap_l3 / sizeof kheap_l3[0]))
        want = (int)(sizeof kheap_l3 / sizeof kheap_l3[0]);

    if (g_three) {
        kheap_l2 = phys_alloc();
        if (!kheap_l2)
            return;
    }
    uint64_t *l2p = g_three ? tbl(kheap_l2) : NULL;

    for (int k = 0; k < want; k++) {
        uint64_t l3 = phys_alloc();
        if (!l3)
            break;
        kheap_l3[k] = l3;
        if (g_three)
            l2p[k] = l3 | D_TABLE;          /* L2[k] -> the k-th L3 table */
        kheap_nl3++;
    }
    if (!kheap_nl3)
        return;
    if (g_three)
        tbl_clean(kheap_l2);
    kheap_top = VM_KHEAP_VA;
    mem_set_grower(kheap_grow);

    /* The window's tables are installed in every process by vmspace_new. The
     * guest boots with the MMU off, so the window comes alive at the first switch;
     * the grower stays idle until then. */
}

void
vmspace_fault_tlb(uint64_t va)
{
    (void)va;
    __asm__ volatile ("dsb ishst; isb");
}

/* Copy usrc (the parent's cacheable user page) into the kernel page kdst. The
 * one place the kernel opens user memory outside the copy routines, so it is
 * bracketed by PAN like a user access. */
void
arch_user_copy_page(void *kdst, uint64_t usrc, const void *ksrc)
{
    const void *srcp = usrc ? (const void *)(uintptr_t)usrc : ksrc;

    if (g_pan)
        PAN_CLEAR();
    memcpy(kdst, srcp, VM_PAGE);
    if (g_pan)
        PAN_SET();
}

/* Decode an abort into the shared fault policy (vm_fault.c). */
int
pf_handle(uint64_t far, uint64_t esr, uint64_t elr, uint64_t spsr)
{
    uint32_t dfsc = (uint32_t)(esr & 0x3f);
    int absent = dfsc >= 0x04 && dfsc <= 0x07;    /* translation fault */
    int present = dfsc >= 0x0c && dfsc <= 0x0f;   /* permission fault */
    if (!absent && !present)
        return 0;

    /* What the access needs: EC 0x20 is an EL0 instruction fetch; WnR (bit 6)
     * is a write, except on cache maintenance (CM, bit 8), which only reads. */
    int cache = (esr & (1ULL << 8)) != 0;
    int access = (esr >> 26) == 0x20 ? PROT_EXEC
               : (esr & (1ULL << 6)) && !cache ? PROT_WRITE : 0;
    struct vmfault f = { far, elr, access, (spsr & 0xf) == 0, present, cache,
                         VMF_FATAL };
    return vm_fault(&f);
}

/* Visit every present user-window 16 KiB page, calling fn(vaddr, first-L3-entry,
 * arg). Steps the level-3 table by a frame (one or four entries) and skips VAs
 * outside the user window (kernel identity that shares a straddle block on 16K). */
static void
user_walk(vmspace_t as, void (*fn)(uint64_t, uint64_t *, void *), void *arg)
{
    /* Step by level-2 block over the whole window, picking the level-2 table per
     * block (one on 16 KiB, two across L1[0]/L1[1] on 4 KiB). */
    for (uint64_t base = VM_USER_LO & ~(L2_BLK - 1); base < VM_USER_HI;
         base += L2_BLK) {
        uint64_t *l2 = user_l2(as, base, 0);
        if (!l2)
            continue;
        uint64_t e = l2[L2I(base)];
        if (!(e & 1) || (e & 0x3) == D_BLOCK)
            continue;
        uint64_t *l3 = tbl(pte_frame(e));
        for (uint64_t i = 0; i < g_entries; i += FRAME_PTES) {
            if (!(l3[i] & 1))
                continue;
            uint64_t va = base | (i << g_pgshift);
            if (va < VM_USER_LO || va >= VM_USER_HI)
                continue;
            fn(va, &l3[i], arg);
        }
    }
}

static void
free_one(uint64_t va, uint64_t *e, void *arg)
{
    (void)va;
    (void)arg;
    phys_free(pte_frame16(*e));
    *e = 0;
}

void
vmspace_destroy(vmspace_t as)
{
    if (!as)
        return;
    vr_free(vmspace_ranges(as));
    user_walk(as, free_one, NULL);

    /* Free the level-3 tables, from 0 to take in those that split the kernel
     * image as well as the user window's, then the per-process level-2 tables
     * (4 KiB) or nothing extra (16 KiB, where the root is the level-2), then the
     * root. The physmap's blocks, the device blocks and the heap-window tables
     * own no per-process frames or are shared; its split kernel-image tables
     * are freed with the rest below. */
    for (uint64_t base = 0; base < VM_USER_HI; base += L2_BLK) {
        uint64_t *l2 = user_l2(as, base, 0);
        if (!l2)
            continue;
        uint64_t bi = L2I(base);
        if ((l2[bi] & 1) && (l2[bi] & 0x3) == D_TABLE)
            phys_free(pte_frame(l2[bi]));
    }
    if (g_three) {
        uint64_t *r = tbl(as);
        for (int i = 0; i <= 3; i++)         /* the user-window level-2 tables */
            if ((r[i] & 1) && (r[i] & 0x3) == D_TABLE)
                phys_free(pte_frame(r[i]));
        if ((r[L1I(VM_PHYSMAP) + 3] & 1) &&
            (r[L1I(VM_PHYSMAP) + 3] & 0x3) == D_TABLE)
            phys_free(pte_frame(r[L1I(VM_PHYSMAP) + 3]));   /* partial physmap L2 */
        if ((r[L1I(VM_PHYSMAP)] & 1) &&
            (r[L1I(VM_PHYSMAP)] & 0x3) == D_TABLE) {
            uint64_t *plo = tbl(pte_frame(r[L1I(VM_PHYSMAP)]));
            for (unsigned i = 0; i < g_entries; i++)
                if ((plo[i] & 1) && (plo[i] & 0x3) == D_TABLE)
                    phys_free(pte_frame(plo[i]));   /* kernel-image physmap L3s */
            phys_free(pte_frame(r[L1I(VM_PHYSMAP)]));       /* first-GiB physmap L2 */
        }
    } else {
        uint64_t *r = tbl(as);
        uint64_t e = r[L2I(VM_PHYSMAP)];
        if ((e & 1) && (e & 0x3) == D_TABLE)
            phys_free(pte_frame(e));        /* kernel-image physmap L3 */
    }
    asid_free((as >> 48) & 0xFFFF);
    phys_free(as & g_addr);                  /* the root table */
}

struct clone_ctx {
    vmspace_t       src;
    vmspace_t       dst;
    struct vranges *src_ranges;
    int             src_active; /* the source space is the running one (fork) */
    int             failed;
};

static void
clone_one(uint64_t va, uint64_t *e, void *arg)
{
    struct clone_ctx *c = arg;

    if (c->failed)
        return;
    uint64_t f = pte_frame16(*e);
    uint64_t attr = *e & ~g_addr;
    if (c->src_ranges && vr_tag_at(c->src_ranges, va) == VR_SHARED) {
        if (phys_ref(f) != 0) {
            c->failed = 1;
            return;
        }
        if (map_attr(c->dst, va, f, attr) != 0) {
            phys_free(f);               /* drop the ref we just took */
            c->failed = 1;
        }
        return;
    }
    /* Copy-on-write: share the physical frame read-only in both parent and
     * child. The first write by either side traps into vmspace_cow. */
    if (phys_ref(f) != 0) {
        c->failed = 1;
        return;
    }
    uint64_t ro = attr | D_AP_RO;
    if (ro != attr)
        map_attr(c->src, va, f, ro);
    if (map_attr(c->dst, va, f, ro) != 0) {
        phys_free(f);                   /* drop the ref we just took */
        c->failed = 1;
    }
}

vmspace_t
vmspace_clone(vmspace_t src)
{
    struct clone_ctx c = { src, vmspace_new(), vmspace_ranges(src), 0, 0 };

    if (!c.dst)
        return 0;
    c.src_active = ((src & g_addr) == (cur_vmspace & g_addr));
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
    __asm__ volatile ("dsb ishst; tlbi vmalle1is; dsb ish; isb" ::: "memory");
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
