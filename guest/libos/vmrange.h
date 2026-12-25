/* vmrange.h : what each part of a process's address space may be used for.
 *
 * One sorted, non-overlapping table per address space. It is the authority: the
 * page tables hold only pages already touched, and pf_handle fills or refuses the
 * rest from here. An address in no range is unmapped. The table hangs off the
 * vmspace, so a posix_spawn child that borrows its parent's space shares it.
 *
 * Changes come from syscalls, under the giant lock. The table's own lock covers
 * page faults, which do not take the giant lock. */
#ifndef LIBOS_VMRANGE_H
#define LIBOS_VMRANGE_H

#include <stdint.h>

#define PROT_NONE   0
#define PROT_READ   1
#define PROT_WRITE  2
#define PROT_EXEC   4

enum vr_tag { VR_MMAP, VR_IMAGE, VR_HEAP, VR_STACK, VR_SIGPAGE, VR_SHARED };

struct vrange {
    uint64_t lo, hi;            /* page aligned, [lo, hi) */
    uint32_t prot;
    uint32_t tag;               /* enum vr_tag, for /proc/<pid>/maps */
};

struct vranges {
    volatile int lock;
    int      n, cap;
    struct vrange *r;
    uint64_t brk_base, brk;     /* the brk heap; brk need not be page aligned */
};

struct vranges *vr_new(void);
struct vranges *vr_clone(const struct vranges *src);
void vr_free(struct vranges *t);

void vr_lock(struct vranges *t);
void vr_unlock(struct vranges *t);

/* Protection at va, or -1 if unmapped. No lock taken: the caller holds the
 * table's lock or the giant lock. */
int vr_prot(const struct vranges *t, uint64_t va);
int vr_tag_at(const struct vranges *t, uint64_t va);

/* Reference counting for physical frames shared across address spaces
 * (MAP_SHARED and COW fork). Unshared frames are not in the table (implicit ref 1). */
int phys_ref(uint64_t frame);
int phys_unref(uint64_t frame);
int phys_refcount(uint64_t frame);

/* Bytes from va on, up to n, that all allow prot. */
uint64_t vr_span(const struct vranges *t, uint64_t va, uint64_t n, int prot);

/* Whether nothing in [lo, hi) is mapped. */
int vr_empty(const struct vranges *t, uint64_t lo, uint64_t hi);

/* The highest free n-byte span inside [floor, top), or 0. */
uint64_t vr_gap(const struct vranges *t, uint64_t floor, uint64_t top, uint64_t n);

/* Map, unmap, or change [lo, hi). Return 0, or -1 if out of memory; vr_protect
 * also returns -1 if any of the span is unmapped, and then changes nothing.
 * They do not touch the page tables. */
int vr_set(struct vranges *t, uint64_t lo, uint64_t hi, int prot, int tag);
int vr_clear(struct vranges *t, uint64_t lo, uint64_t hi);
int vr_protect(struct vranges *t, uint64_t lo, uint64_t hi, int prot);

#endif /* LIBOS_VMRANGE_H */
