/* cas-imageset.c : parse and walk imageset manifest objects. */

#define _POSIX_C_SOURCE 200809L

#include "cas-imageset.h"

#include <stdlib.h>
#include <string.h>

struct span {
    const unsigned char *s;
    size_t n;
};

typedef int (*field_fn)(int version, struct span key, struct span value,
                        void *ctx);

static int
is_blank(unsigned char c)
{
    return c == ' ' || c == '\t' || c == '\r';
}

static int
span_eq(struct span a, const char *b)
{
    size_t n = strlen(b);
    return a.n == n && memcmp(a.s, b, n) == 0;
}

static int
copy_span(char *dst, size_t cap, struct span a, int truncate)
{
    if (cap == 0)
        return -1;
    if (a.n >= cap) {
        if (!truncate)
            return -1;
        a.n = cap - 1;
    }
    memcpy(dst, a.s, a.n);
    dst[a.n] = '\0';
    return 0;
}

/* Invoke fn for every field after the magic line. Lines beginning with a
 * blank are folded continuations of the previous field and are skipped, as
 * are blank lines; the fields this format reads never need the folded text. */
static int
scan_fields(const void *data, size_t len, field_fn fn, void *ctx,
            int *version_out)
{
    const unsigned char *p = data;
    size_t pos = 0;
    int version = 0;

    while (pos < len) {
        size_t start = pos;
        while (pos < len && p[pos] != '\n')
            pos++;
        size_t end = pos;
        if (pos < len)
            pos++;

        if (end > start && is_blank(p[start]) && p[start] != '\r')
            continue;

        while (start < end && is_blank(p[start]))
            start++;
        while (end > start && is_blank(p[end - 1]))
            end--;
        if (start == end)
            continue;

        size_t kend = start;
        while (kend < end && !is_blank(p[kend]))
            kend++;
        size_t vstart = kend;
        while (vstart < end && is_blank(p[vstart]))
            vstart++;

        struct span key = { p + start, kend - start };
        struct span val = { p + vstart, end - vstart };

        if (version == 0) {
            if (!span_eq(key, IMAGESET_MAGIC) || val.n != 1 ||
                (val.s[0] != '1' && val.s[0] != '2'))
                return -1;
            version = val.s[0] - '0';
            continue;
        }

        if (fn(version, key, val, ctx) != 0)
            return -1;
    }

    if (version == 0)
        return -1;
    if (version_out)
        *version_out = version;
    return 0;
}

/* Parse a variant or config value, "<variant> <hash>", with nothing after
 * the hash but blanks. */
static int
parse_ref(struct span val, char variant[64], char hash[IMAGESET_HASHLEN])
{
    const unsigned char *p = val.s;
    const unsigned char *end = val.s + val.n;

    while (p < end && is_blank(*p))
        p++;
    const unsigned char *vstart = p;
    while (p < end && !is_blank(*p))
        p++;
    size_t vlen = (size_t)(p - vstart);
    if (vlen == 0 || vlen >= 64)
        return -1;
    memcpy(variant, vstart, vlen);
    variant[vlen] = '\0';

    while (p < end && is_blank(*p))
        p++;
    const unsigned char *hstart = p;
    while (p < end && !is_blank(*p))
        p++;
    while (p < end && is_blank(*p))
        p++;
    if (p != end)
        return -1;

    struct span hspan = { hstart, (size_t)(p - hstart) };
    if (hspan.n != CAS_HASH_HEX ||
        copy_span(hash, IMAGESET_HASHLEN, hspan, 0) != 0)
        return -1;
    return cas_valid_hash(hash) ? 0 : -1;
}

/****************************************************************
 * Walker
 ****************************************************************/

struct refrow {
    enum cas_imageset_ref_kind kind;
    char variant[64];
    char hash[IMAGESET_HASHLEN];
};

struct walk_ctx {
    struct refrow *rows;
    size_t n, cap;
    int nvariant, nconfig;
    int oom;
};

static int
walk_field(int version, struct span key, struct span val, void *ctx)
{
    (void)version;
    struct walk_ctx *wc = ctx;
    enum cas_imageset_ref_kind kind;

    if (span_eq(key, "variant"))
        kind = CAS_IMAGESET_REF_VARIANT;
    else if (span_eq(key, "config"))
        kind = CAS_IMAGESET_REF_CONFIG;
    else
        return 0;

    /* Enforce the same per-kind ceiling the structured parser applies, so the
     * walker never accepts a manifest imageset_parse would reject: at most
     * IMAGESET_MAXVARIANT variant rows and IMAGESET_MAXVARIANT config rows.
     * The bound also keeps the O(n^2) duplicate check below from running away
     * on a huge manifest (H-064, H-065). */
    int *kcount = kind == CAS_IMAGESET_REF_VARIANT
        ? &wc->nvariant : &wc->nconfig;
    if (*kcount >= IMAGESET_MAXVARIANT)
        return -1;

    if (wc->n == wc->cap) {
        size_t cap = wc->cap ? wc->cap * 2 : 16;
        struct refrow *rows = realloc(wc->rows, cap * sizeof *rows);
        if (!rows) {
            wc->oom = 1;
            return -1;
        }
        wc->rows = rows;
        wc->cap = cap;
    }

    struct refrow *r = &wc->rows[wc->n];
    r->kind = kind;
    if (parse_ref(val, r->variant, r->hash) != 0)
        return -1;
    /* A variant token the structured parser could not store (its field is
     * IMAGESET_VARIANTLEN) is rejected here too (H-064). */
    if (strlen(r->variant) >= IMAGESET_VARIANTLEN)
        return -1;
    (*kcount)++;
    wc->n++;
    return 0;
}

int
cas_imageset_walk(const void *data, size_t len, cas_imageset_ref_fn fn,
                  void *ctx)
{
    struct walk_ctx wc;
    int version = 0;
    int rc = CAS_ERR;

    if (!data || !fn)
        return CAS_ERR;
    memset(&wc, 0, sizeof wc);

    if (scan_fields(data, len, walk_field, &wc, &version) != 0) {
        rc = wc.oom ? CAS_ENOMEM : CAS_ERR;
        goto done;
    }

    for (size_t i = 0; i < wc.n; i++) {
        struct refrow *r = &wc.rows[i];
        for (size_t j = 0; j < i; j++) {
            if (wc.rows[j].kind == r->kind &&
                strcmp(wc.rows[j].variant, r->variant) == 0)
                goto done;
        }
        if (r->kind == CAS_IMAGESET_REF_CONFIG) {
            if (version < 2)
                goto done;
            size_t j = 0;
            for (; j < wc.n; j++)
                if (wc.rows[j].kind == CAS_IMAGESET_REF_VARIANT &&
                    strcmp(wc.rows[j].variant, r->variant) == 0)
                    break;
            if (j == wc.n)
                goto done;
        }
    }

    for (size_t i = 0; i < wc.n; i++) {
        if (fn(wc.rows[i].kind, wc.rows[i].variant, wc.rows[i].hash,
               ctx) != 0)
            goto done;
    }
    rc = CAS_OK;

done:
    free(wc.rows);
    return rc;
}

/****************************************************************
 * Structured parse
 ****************************************************************/

struct pending_config {
    char variant[64];
    char hash[IMAGESET_HASHLEN];
};

struct parse_ctx {
    struct imageset *im;
    struct pending_config configs[IMAGESET_MAXVARIANT];
    int nconfig;
};

static int
parse_field(int version, struct span key, struct span val, void *ctx)
{
    struct parse_ctx *pc = ctx;
    struct imageset *im = pc->im;
    char variant[64];
    char hash[IMAGESET_HASHLEN];

    if (span_eq(key, "variant")) {
        if (parse_ref(val, variant, hash) != 0)
            return -1;
        if (strlen(variant) >= IMAGESET_VARIANTLEN ||
            im->nvariant >= IMAGESET_MAXVARIANT)
            return -1;
        for (int i = 0; i < im->nvariant; i++)
            if (strcmp(im->variants[i].variant, variant) == 0)
                return -1;
        struct imageset_variant *v = &im->variants[im->nvariant++];
        memset(v, 0, sizeof *v);
        strcpy(v->variant, variant);
        strcpy(v->root, hash);
    } else if (span_eq(key, "config")) {
        if (version < 2 || parse_ref(val, variant, hash) != 0)
            return -1;
        if (pc->nconfig >= IMAGESET_MAXVARIANT)
            return -1;
        for (int i = 0; i < pc->nconfig; i++)
            if (strcmp(pc->configs[i].variant, variant) == 0)
                return -1;
        strcpy(pc->configs[pc->nconfig].variant, variant);
        strcpy(pc->configs[pc->nconfig].hash, hash);
        pc->nconfig++;
    } else if (span_eq(key, "name")) {
        copy_span(im->name, sizeof im->name, val, 1);
    } else if (span_eq(key, "version")) {
        copy_span(im->ver, sizeof im->ver, val, 1);
    } else if (span_eq(key, "upstream")) {
        copy_span(im->upstream, sizeof im->upstream, val, 1);
    } else if (span_eq(key, "importer")) {
        copy_span(im->importer, sizeof im->importer, val, 1);
    }
    /* Other keys are informational and ignored. */
    return 0;
}

int
imageset_parse(const char *text, size_t len, struct imageset *im)
{
    struct parse_ctx pc;
    int version = 0;

    if (!text || !im)
        return -1;
    memset(im, 0, sizeof *im);
    memset(&pc, 0, sizeof pc);
    pc.im = im;

    if (scan_fields(text, len, parse_field, &pc, &version) != 0)
        return -1;
    im->version = version;

    for (int i = 0; i < pc.nconfig; i++) {
        int j = 0;
        for (; j < im->nvariant; j++)
            if (strcmp(im->variants[j].variant, pc.configs[i].variant) == 0)
                break;
        if (j == im->nvariant)
            return -1;
        strcpy(im->variants[j].config, pc.configs[i].hash);
    }
    return 0;
}

const char *
imageset_root_for(const struct imageset *im, const char *variant)
{
    if (!im || !variant)
        return NULL;
    for (int i = 0; i < im->nvariant; i++)
        if (strcmp(im->variants[i].variant, variant) == 0)
            return im->variants[i].root;
    return NULL;
}

const char *
imageset_config_for(const struct imageset *im, const char *variant)
{
    if (!im || !variant)
        return NULL;
    for (int i = 0; i < im->nvariant; i++)
        if (strcmp(im->variants[i].variant, variant) == 0)
            return im->variants[i].config[0]
                ? im->variants[i].config : NULL;
    return NULL;
}
