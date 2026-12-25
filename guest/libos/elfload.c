/* elfload.c : minimal ELF64 program loader, reading over 9P.
 *
 * Reads the header and program headers from the open fid, then copies each
 * PT_LOAD segment to its virtual address and zeroes the trailing bss. An
 * ET_EXEC loads at its fixed p_vaddr with no relocation. An ET_DYN (a PIE or a
 * dynamic linker) loads at a caller-chosen bias; the dynamic linker then does
 * the relocation in userspace. */
#include "elfload.h"

#include "arch.h"
#include "p9.h"
#include "mem.h"
#include "string.h"
#include "uaccess.h"
#include "vmspace.h"

/* Where the ELF bytes come from: an open 9P fid, or an in-memory image (a
 * program built in the writable overlay, which has no 9P fid). Exactly one of
 * the two is used, chosen by whether mem is set. */
struct elf_src {
    uint32_t             fid;   /* 9P fid, used when mem is NULL */
    const unsigned char *mem;   /* in-memory image, or NULL to read over 9P */
    uint64_t             len;   /* mem length in bytes */
};

typedef struct {
    uint8_t  e_ident[16];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint64_t e_entry;
    uint64_t e_phoff;
    uint64_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} Elf64_Ehdr;

typedef struct {
    uint32_t p_type;
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
} Elf64_Phdr;

#define PT_LOAD     1
#define PT_INTERP   3
#define PT_GNU_STACK 0x6474e551u
#define PF_X        1
#define PF_W        2
#define PF_R        4
#define PHDRS_MAX   65536u      /* as Linux */
#define ET_EXEC     2
#define ET_DYN      3
#define ELFCLASS64  2
#define ELFDATA2LSB 1

/* Read exactly len bytes at offset into dst, looping over short reads (9P) or
 * copying from the in-memory image. Returns the number of bytes read, which is
 * len on success; a short count means the source ended early. */
static uint64_t
read_full(const struct elf_src *src, uint64_t offset, void *dst, uint64_t len)
{
    if (src->mem) {
        if (offset >= src->len)
            return 0;
        uint64_t avail = src->len - offset;
        uint64_t n = len < avail ? len : avail;
        memcpy(dst, src->mem + offset, n);
        return n;
    }

    uint8_t *p = dst;
    uint64_t done = 0;
    while (done < len) {
        uint32_t want = (uint32_t)(len - done);
        long n = p9_read(src->fid, offset + done, p + done, want);
        if (n <= 0)
            break;
        done += (uint64_t)n;
    }
    return done;
}

/* Read len bytes at offset into user memory at va, through a kernel buffer.
 * Returns 0, or -1 if the source is short or the memory cannot be written. */
#define LOAD_CHUNK 65536u

static int
read_user(const struct elf_src *src, uint64_t offset, uint64_t va, uint64_t len)
{
    unsigned char *k = kmalloc(LOAD_CHUNK);
    int rc = k ? 0 : -1;

    for (uint64_t done = 0; rc == 0 && done < len; ) {
        uint64_t n = len - done < LOAD_CHUNK ? len - done : LOAD_CHUNK;
        if (read_full(src, offset + done, k, n) != n ||
            arch_user_write(va + done, k, n) != 0)
            rc = -1;
        done += n;
    }
    if (k)
        kfree(k);
    return rc;
}

/* The pages of a PT_LOAD segment, or 0 if it has none. */
static int
seg_pages(const Elf64_Phdr *ph, uint64_t bias, uint64_t *lo, uint64_t *hi)
{
    if (ph->p_type != PT_LOAD || ph->p_memsz == 0)
        return 0;
    *lo = (bias + ph->p_vaddr) & ~(VM_PAGE - 1);
    *hi = (bias + ph->p_vaddr + ph->p_memsz + VM_PAGE - 1) & ~(VM_PAGE - 1);
    return 1;
}

/* What the segments touching the page at va allow between them. */
static int
page_prot(const Elf64_Phdr *ph, int n, uint64_t bias, uint64_t va)
{
    uint64_t lo, hi;
    int prot = 0;

    for (int i = 0; i < n; i++)
        if (seg_pages(&ph[i], bias, &lo, &hi) && va >= lo && va < hi)
            prot |= (ph[i].p_flags & PF_R ? PROT_READ : 0) |
                    (ph[i].p_flags & PF_W ? PROT_WRITE : 0) |
                    (ph[i].p_flags & PF_X ? PROT_EXEC : 0);
    return prot;
}

/* Give each loaded segment its own protection. Segments may share the pages at
 * their ends (a 4 KiB-aligned binary on 16 KiB pages), so those get the union. */
static int
seg_protect(vmspace_t as, const Elf64_Phdr *ph, int n, uint64_t bias)
{
    uint64_t lo, hi;

    for (int i = 0; i < n; i++) {
        if (!seg_pages(&ph[i], bias, &lo, &hi))
            continue;
        uint64_t cut[4] = { lo, lo + VM_PAGE, hi - VM_PAGE, hi };
        for (int k = 0; k < 3; k++) {
            if (cut[k] >= cut[k + 1])
                continue;
            int prot = page_prot(ph, n, bias, cut[k]);
            if (vr_protect(vmspace_ranges(as), cut[k], cut[k + 1], prot) != 0)
                return -1;
            vmspace_protect(as, cut[k], cut[k + 1], prot);
        }
    }
    return 0;
}

/* Load the segments described by phs, filling in the rest of out. */
static int
load_segments(const struct elf_src *src, const Elf64_Ehdr *eh,
              const Elf64_Phdr *phs, uint64_t lo, uint64_t hi,
              struct elf_info *out)
{
    vmspace_t as = cur_vmspace;         /* 0 on the native path: no protection */
    struct vranges *t = as ? vmspace_ranges(as) : NULL;
    uint64_t bias = out->bias;

    for (uint16_t i = 0; i < eh->e_phnum; i++) {
        const Elf64_Phdr ph = phs[i];

        if (ph.p_type == PT_GNU_STACK)
            out->exec_stack = (ph.p_flags & PF_X) != 0;
        if (ph.p_type == PT_INTERP) {
            uint64_t n = ph.p_filesz;
            if (n == 0 || n > sizeof out->interp)
                return -1;
            if (read_full(src, ph.p_offset, out->interp, n) != n)
                return -1;
            out->interp[n - 1] = 0;         /* the stored path is NUL-terminated */
            out->has_interp = 1;
            continue;
        }
        if (ph.p_type != PT_LOAD)
            continue;
        if (ph.p_filesz > ph.p_memsz)
            return -1;

        uint64_t va = bias + ph.p_vaddr;
        /* The whole segment, including bss, must fit the allowed window. */
        if (va < lo || ph.p_memsz > hi - va)
            return -1;

        uint64_t plo, phi;
        if (t && seg_pages(&ph, bias, &plo, &phi) &&
            vr_set(t, plo, phi, PROT_READ | PROT_WRITE, VR_IMAGE) != 0)
            return -1;                  /* writable until it is loaded */
        if (read_user(src, ph.p_offset, va, ph.p_filesz) != 0 ||
            arch_user_zero(va + ph.p_filesz, ph.p_memsz - ph.p_filesz) != 0)
            return -1;
        /* Make the just-written bytes executable where the caches are not
         * coherent (arm64): the frames backing this segment may have held code in
         * an earlier life, so stale instruction-cache lines must be dropped. A
         * no-op on x86. */
        arch_sync_icache((void *)(uintptr_t)va, ph.p_memsz);

        if (va + ph.p_memsz > out->load_end)
            out->load_end = va + ph.p_memsz;
        /* The program headers live in the LOAD segment that spans e_phoff. */
        if (ph.p_offset <= eh->e_phoff &&
            eh->e_phoff < ph.p_offset + ph.p_filesz)
            out->phdr = va + (eh->e_phoff - ph.p_offset);
    }
    return t ? seg_protect(as, phs, eh->e_phnum, bias) : 0;
}

static int
elf_load_src(const struct elf_src *src, uint64_t lo, uint64_t hi,
             uint64_t bias_hint, struct elf_info *out)
{
    Elf64_Ehdr eh;

    if (read_full(src, 0, &eh, sizeof eh) != sizeof eh)
        return -1;
    if (eh.e_ident[0] != 0x7f || eh.e_ident[1] != 'E' ||
        eh.e_ident[2] != 'L' || eh.e_ident[3] != 'F')
        return -1;
    if (eh.e_ident[4] != ELFCLASS64 || eh.e_ident[5] != ELFDATA2LSB)
        return -1;
    if (eh.e_phentsize != sizeof(Elf64_Phdr) || eh.e_phnum == 0 ||
        eh.e_phnum * sizeof(Elf64_Phdr) > PHDRS_MAX)
        return -1;
    if (eh.e_type != ET_EXEC && eh.e_type != ET_DYN)
        return -1;

    /* ET_EXEC carries absolute vaddrs; ET_DYN is relocatable, so apply a bias. */
    uint64_t bias = (eh.e_type == ET_EXEC) ? 0 : bias_hint;

    out->bias = bias;
    out->entry = bias + eh.e_entry;
    out->phentsize = eh.e_phentsize;
    out->phnum = eh.e_phnum;
    out->phdr = 0;
    out->load_end = 0;
    out->has_interp = 0;
    out->exec_stack = 0;
    out->interp[0] = 0;

    size_t phlen = eh.e_phnum * sizeof(Elf64_Phdr);
    Elf64_Phdr *phs = kmalloc(phlen);
    if (!phs)
        return -1;
    int rc = read_full(src, eh.e_phoff, phs, phlen) == phlen
                 ? load_segments(src, &eh, phs, lo, hi, out) : -1;
    kfree(phs);
    if (rc != 0 || out->entry < lo || out->entry >= hi)
        return -1;
    return 0;
}

int
elf_load_ex(uint32_t fid, uint64_t lo, uint64_t hi, uint64_t bias_hint,
            struct elf_info *out)
{
    struct elf_src src = { .fid = fid, .mem = 0, .len = 0 };
    return elf_load_src(&src, lo, hi, bias_hint, out);
}

int
elf_load_mem(const void *data, uint64_t len, uint64_t lo, uint64_t hi,
             uint64_t bias_hint, struct elf_info *out)
{
    struct elf_src src = { .fid = 0, .mem = (const unsigned char *)data,
                           .len = len };
    return elf_load_src(&src, lo, hi, bias_hint, out);
}

uint64_t
elf_load_fid(uint32_t fid, uint64_t lo, uint64_t hi)
{
    struct elf_info info;

    if (elf_load_ex(fid, lo, hi, 0, &info) != 0)
        return 0;
    return info.entry;
}
