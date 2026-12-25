/* vmrange.c : the per-address-space range table. See vmrange.h. */
#include "vmrange.h"

#include "arch.h"
#include "boot.h"
#include "mem.h"
#include "string.h"

#define VR_MAX  65530           /* as Linux's default vm.max_map_count */

void
vr_lock(struct vranges *t)
{
    while (__atomic_exchange_n(&t->lock, 1, __ATOMIC_ACQUIRE))
        while (__atomic_load_n(&t->lock, __ATOMIC_RELAXED))
            arch_cpu_relax();
}

void
vr_unlock(struct vranges *t)
{
    __atomic_store_n(&t->lock, 0, __ATOMIC_RELEASE);
}

static struct vranges *
vr_alloc(int cap)
{
    struct vranges *t = kmalloc(sizeof *t);
    if (!t)
        return NULL;
    memset(t, 0, sizeof *t);
    t->cap = cap;
    t->r = kmalloc((size_t)cap * sizeof *t->r);
    if (!t->r) {
        kfree(t);
        return NULL;
    }
    return t;
}

struct vranges *
vr_new(void)
{
    return vr_alloc(16);
}

struct vranges *
vr_clone(const struct vranges *src)
{
    struct vranges *t = vr_alloc(src->n + 8);
    if (!t)
        return NULL;
    memcpy(t->r, src->r, (size_t)src->n * sizeof *t->r);
    t->n = src->n;
    t->brk_base = src->brk_base;
    t->brk = src->brk;
    return t;
}

void
vr_free(struct vranges *t)
{
    if (!t)
        return;
    kfree(t->r);
    kfree(t);
}

/* Index of the first range ending above va; t->n if none does. */
static int
vr_index(const struct vranges *t, uint64_t va)
{
    int lo = 0, hi = t->n;

    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (t->r[mid].hi > va)
            hi = mid;
        else
            lo = mid + 1;
    }
    return lo;
}

int
vr_prot(const struct vranges *t, uint64_t va)
{
    int i = vr_index(t, va);
    return i < t->n && t->r[i].lo <= va ? (int)t->r[i].prot : -1;
}

int
vr_tag_at(const struct vranges *t, uint64_t va)
{
    int i = vr_index(t, va);
    return i < t->n && t->r[i].lo <= va ? (int)t->r[i].tag : -1;
}

/* Shared-frame reference counts: direct-indexed by frame number
 * (frame / VM_PAGE), allocated lazily on the first fork/MAP_SHARED so
 * unshared workloads pay zero memory and a single null-check in phys_free.
 * Stored value is (refs - 1): 0 means unshared (ref 1), k means k + 1 refs. */
#define PHYS_REF_MIN (1U << 20)         /* covers at least 4 GiB at 4 KiB pages */
static uint16_t *phys_refs;
static uint64_t  phys_ref_max;
static volatile int phys_refs_lock;

static void
pref_lock(void)
{
    while (__atomic_exchange_n(&phys_refs_lock, 1, __ATOMIC_ACQUIRE))
        while (__atomic_load_n(&phys_refs_lock, __ATOMIC_RELAXED))
            arch_cpu_relax();
}

static void
pref_unlock(void)
{
    __atomic_store_n(&phys_refs_lock, 0, __ATOMIC_RELEASE);
}

int
phys_ref(uint64_t frame)
{
    uint64_t idx = frame >> 12;
    pref_lock();
    if (!phys_refs) {
        uint64_t ram = boot_ram_size();
        uint64_t max_gpa = ram > 0xE0000000ULL
            ? 0x100000000ULL + (ram - 0xE0000000ULL)
            : 0x100000000ULL;
        uint64_t cap = max_gpa >> 12;
        if (cap < PHYS_REF_MIN)
            cap = PHYS_REF_MIN;
        uint16_t *t = kmalloc(cap * sizeof *t);
        if (!t) {
            pref_unlock();
            return -1;
        }
        memset(t, 0, cap * sizeof *t);
        phys_ref_max = cap;
        __atomic_store_n(&phys_refs, t, __ATOMIC_RELEASE);
    }
    if (idx >= phys_ref_max || phys_refs[idx] == 0xffff) {
        pref_unlock();
        return -1;
    }
    phys_refs[idx]++;
    pref_unlock();
    return 0;
}

int
phys_unref(uint64_t frame)
{
    uint16_t *t = __atomic_load_n(&phys_refs, __ATOMIC_ACQUIRE);
    if (!t)
        return 0;
    uint64_t idx = frame >> 12;
    if (idx >= phys_ref_max)
        return 0;
    pref_lock();
    if (t[idx] > 0) {
        t[idx]--;
        pref_unlock();
        return 1;                       /* still owned by another space */
    }
    pref_unlock();
    return 0;
}

int
phys_refcount(uint64_t frame)
{
    uint16_t *t = __atomic_load_n(&phys_refs, __ATOMIC_ACQUIRE);
    if (!t)
        return 1;
    uint64_t idx = frame >> 12;
    if (idx >= phys_ref_max)
        return 1;
    return (int)__atomic_load_n(&t[idx], __ATOMIC_RELAXED) + 1;
}

uint64_t
vr_span(const struct vranges *t, uint64_t va, uint64_t n, int prot)
{
    uint64_t at = va;

    for (int i = vr_index(t, va); i < t->n && at - va < n; i++) {
        if (t->r[i].lo > at || (t->r[i].prot & (uint32_t)prot) != (uint32_t)prot)
            break;
        at = t->r[i].hi;
    }
    return at - va < n ? at - va : n;
}

int
vr_empty(const struct vranges *t, uint64_t lo, uint64_t hi)
{
    int i = vr_index(t, lo);
    return i == t->n || t->r[i].lo >= hi;
}

uint64_t
vr_gap(const struct vranges *t, uint64_t floor, uint64_t top, uint64_t n)
{
    int i = vr_index(t, top - 1);       /* the first range not wholly below top */

    if (i < t->n && t->r[i].lo < top)
        top = t->r[i].lo;
    for (i--; ; i--) {
        uint64_t lo = i >= 0 && t->r[i].hi > floor ? t->r[i].hi : floor;
        if (top > lo && top - lo >= n)
            return top - n;
        if (lo == floor || i < 0)
            return 0;
        top = t->r[i].lo;
    }
}

/* Make sure k more entries fit, so the edits below cannot fail half way. */
static int
vr_room(struct vranges *t, int k)
{
    if (t->n + k <= t->cap)
        return 0;
    if (t->n + k > VR_MAX)
        return -1;
    int cap = t->cap * 2 < VR_MAX ? t->cap * 2 : VR_MAX;
    struct vrange *r = kmalloc((size_t)cap * sizeof *r);
    if (!r)
        return -1;
    struct vrange *old = t->r;
    vr_lock(t);
    memcpy(r, old, (size_t)t->n * sizeof *r);
    t->r = r;
    t->cap = cap;
    vr_unlock(t);
    kfree(old);
    return 0;
}

/* Cut the range containing at, if any, so that one starts there. */
static void
vr_split(struct vranges *t, uint64_t at)
{
    int i = vr_index(t, at);
    if (i == t->n || t->r[i].lo >= at)
        return;
    memmove(&t->r[i + 1], &t->r[i], (size_t)(t->n - i) * sizeof *t->r);
    t->n++;
    t->r[i].hi = at;
    t->r[i + 1].lo = at;
}

/* Join neighbours that touch and agree. */
static void
vr_join(struct vranges *t)
{
    int w = 0;

    for (int i = 1; i < t->n; i++) {
        struct vrange *a = &t->r[w], *b = &t->r[i];
        if (a->hi == b->lo && a->prot == b->prot && a->tag == b->tag)
            a->hi = b->hi;
        else
            t->r[++w] = *b;
    }
    if (t->n)
        t->n = w + 1;
}

/* Drop everything in [lo, hi). Returns the index where it was. */
static int
vr_cut(struct vranges *t, uint64_t lo, uint64_t hi)
{
    vr_split(t, lo);
    vr_split(t, hi);
    int i = vr_index(t, lo), j = i;
    while (j < t->n && t->r[j].lo < hi)
        j++;
    memmove(&t->r[i], &t->r[j], (size_t)(t->n - j) * sizeof *t->r);
    t->n -= j - i;
    return i;
}

int
vr_set(struct vranges *t, uint64_t lo, uint64_t hi, int prot, int tag)
{
    if (vr_room(t, 3) != 0)
        return -1;
    vr_lock(t);
    int i = vr_cut(t, lo, hi);
    memmove(&t->r[i + 1], &t->r[i], (size_t)(t->n - i) * sizeof *t->r);
    t->n++;
    t->r[i] = (struct vrange){ lo, hi, (uint32_t)prot, (uint32_t)tag };
    vr_join(t);
    vr_unlock(t);
    return 0;
}

int
vr_clear(struct vranges *t, uint64_t lo, uint64_t hi)
{
    if (vr_room(t, 2) != 0)
        return -1;
    vr_lock(t);
    vr_cut(t, lo, hi);
    vr_unlock(t);
    return 0;
}

int
vr_protect(struct vranges *t, uint64_t lo, uint64_t hi, int prot)
{
    if (vr_span(t, lo, hi - lo, PROT_NONE) != hi - lo || vr_room(t, 2) != 0)
        return -1;
    vr_lock(t);
    vr_split(t, lo);
    vr_split(t, hi);
    for (int i = vr_index(t, lo); i < t->n && t->r[i].lo < hi; i++)
        t->r[i].prot = (uint32_t)prot;
    vr_join(t);
    vr_unlock(t);
    return 0;
}
