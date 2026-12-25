/* p9smolvfs.c : a 9P backend backed by a smolvfs content-addressed bundle.
 *
 * A node's backend handle is "<hash>/<path>": the object's 64-hex hash, then its
 * path from the served root with every symlink already resolved. The hash alone
 * finds the object; the path is what a relative link or ".." resolves against,
 * which the hash cannot give since one tree may sit at several paths.
 * Directories are tree objects; files are blobs. The qid path is derived from
 * the hash, which is stable per content. File sizes are not stored in the tree,
 * so a file's length is obtained by opening its blob.
 *
 * Special files are blobs whose tree entry carries the type (see cas-tree.h). A
 * walk follows symlinks here, with the served root as "/", so the guest opens
 * through them at no extra cost; lwalk reports the link itself. */
#include "p9smolvfs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cas.h"
#include "cas-tree.h"
#include "cas-imageset.h"
#include "jotun_9p.h"

struct smolctx {
    struct cas      *store;
    struct cas_tree *ct;
    char            root[CAS_HASH_HEX + 1];
    char            config[CAS_HASH_HEX + 1]; /* run-config blob, or "" */
};

/* Fold the leading hex of a content hash into a 64-bit qid path. */
static uint64_t
qid_of(const char *hash)
{
    uint64_t v = 0;

    for (int i = 0; i < 16 && hash[i]; i++) {
        char c = hash[i];
        int d = 0;
        if (c >= '0' && c <= '9')
            d = c - '0';
        else if (c >= 'a' && c <= 'f')
            d = c - 'a' + 10;
        v = (v << 4) | (uint64_t)d;
    }
    return v;
}

static int
blob_len(struct smolctx *c, const char *hash, uint64_t *out)
{
    struct cas_file cf;

    if (cas_open(c->store, &cf, hash) != CAS_OK)
        return -1;
    *out = cf.len;
    cas_close(&cf);
    return 0;
}

/* A symlink target longer than this is refused, as on Linux. */
#define LINK_MAX_LEN 4096
#define LINK_MAX_DEPTH 40

/* A resolved place in the served tree. path has no leading slash, no "." or
 * "..", and no component that is a symlink; "" is the root. */
struct loc {
    char     hash[CAS_HASH_HEX + 1];
    int      mode;
    uint32_t uid;                   /* tree entry owner, as stored */
    uint32_t gid;
    char     path[P9_HANDLE_MAX - CAS_HASH_HEX - 1];
};

static int
is_type(int mode, int type)
{
    return (mode & CAS_TREE_S_IFMT) == type;
}

static void
loc_root(const struct smolctx *c, struct loc *l)
{
    memcpy(l->hash, c->root, sizeof l->hash);
    l->mode = CAS_TREE_S_IFDIR | 0555;
    l->uid = 0;
    l->gid = 0;
    l->path[0] = '\0';
}

/* Recover the location a directory node's handle describes. */
static int
loc_of(const struct p9_node *n, struct loc *l)
{
    if (strlen(n->handle) <= CAS_HASH_HEX || n->handle[CAS_HASH_HEX] != '/')
        return -1;
    memcpy(l->hash, n->handle, CAS_HASH_HEX);
    l->hash[CAS_HASH_HEX] = '\0';
    l->mode = n->is_dir ? CAS_TREE_S_IFDIR : CAS_TREE_S_IFREG;
    l->uid = n->uid;
    l->gid = n->gid;
    snprintf(l->path, sizeof l->path, "%s", n->handle + CAS_HASH_HEX + 1);
    return 0;
}

/* Step l to its child `name`, taking the entry as it is. */
static int
loc_child(struct smolctx *c, struct loc *l, const char *name)
{
    struct cas_tree_entry e;
    size_t pl = strlen(l->path);

    if (!is_type(l->mode, CAS_TREE_S_IFDIR)
        || cas_tree_lookup(c->ct, l->hash, name, &e) != CAS_OK)
        return -1;
    if (pl + 1 + strlen(name) >= sizeof l->path)
        return -1;
    snprintf(l->path + pl, sizeof l->path - pl, "%s%s", pl ? "/" : "", name);
    memcpy(l->hash, e.hash, sizeof l->hash);
    l->mode = e.mode;
    l->uid = (uint32_t)e.uid;
    l->gid = (uint32_t)e.gid;
    return 0;
}

/* Step l to its parent; the root is its own parent. A tree has no upward
 * pointer, so this walks down again from the root. */
static int
loc_parent(struct smolctx *c, struct loc *l)
{
    char path[sizeof l->path];
    char *cut, *p = path;

    if (!is_type(l->mode, CAS_TREE_S_IFDIR))
        return -1;
    memcpy(path, l->path, sizeof path);
    cut = strrchr(path, '/');
    *(cut ? cut : path) = '\0';

    loc_root(c, l);
    while (*p) {
        char *slash = strchr(p, '/');
        if (slash)
            *slash = '\0';
        if (loc_child(c, l, p) != 0)
            return -1;
        if (!slash)
            break;
        p = slash + 1;
    }
    return 0;
}

/* Read a small blob (a link target or a device number) as a string. */
static int
blob_str(struct smolctx *c, const char *hash, char *out, size_t cap)
{
    struct cas_file cf;

    if (cas_open(c->store, &cf, hash) != CAS_OK)
        return -1;
    int ok = cf.len > 0 && cf.len < cap && !memchr(cf.data, '\0', cf.len);
    if (ok) {
        memcpy(out, cf.data, cf.len);
        out[cf.len] = '\0';
    }
    cas_close(&cf);
    return ok ? 0 : -1;
}

/* Resolve path from l, updating l. Symlinks resolve as in a chroot: an absolute
 * target restarts at the served root and ".." stops there, so nothing outside
 * the served tree is reachable. A link in the final position is followed only
 * when follow is set. Returns 0, or -1 if a component is missing, a link
 * dangles or loops, or a path is too long. */
static int
resolve(struct smolctx *c, struct loc *l, const char *path, int follow)
{
    char rest[2 * LINK_MAX_LEN];
    char target[LINK_MAX_LEN];
    int links = 0;

    if (strlen(path) >= sizeof rest)
        return -1;
    strcpy(rest, path);

    char *p = rest;
    for (;;) {
        while (*p == '/')
            p++;
        if (!*p)
            return 0;
        char *comp = p;
        while (*p && *p != '/')
            p++;
        if (*p)
            *p++ = '\0';
        while (*p == '/')
            p++;

        if (strcmp(comp, ".") == 0)
            continue;
        if (strcmp(comp, "..") == 0) {
            if (loc_parent(c, l) != 0)
                return -1;
            continue;
        }

        struct loc next = *l;
        if (loc_child(c, &next, comp) != 0)
            return -1;
        if (!is_type(next.mode, CAS_TREE_S_IFLNK) || (!*p && !follow)) {
            *l = next;
            continue;
        }

        /* A link: put its target in front of what remains, and carry on from
         * the directory holding it (or from the root). */
        if (++links > LINK_MAX_DEPTH
            || blob_str(c, next.hash, target, sizeof target) != 0)
            return -1;
        size_t tl = strlen(target), rl = strlen(p);
        if (tl + 1 + rl >= sizeof rest)
            return -1;
        memmove(rest + tl + 1, p, rl + 1);
        memcpy(rest, target, tl);
        rest[tl] = '/';
        p = rest;
        if (target[0] == '/')
            loc_root(c, l);
    }
}

/* Describe a tree entry: its special type, device number, and length. */
static void
entry_info(struct smolctx *c, int mode, const char *hash, uint32_t *ftype,
           uint32_t *rdev, uint64_t *length)
{
    char text[32];
    unsigned ma, mi;

    *ftype = 0;
    *rdev = 0;
    *length = 0;
    switch (mode & CAS_TREE_S_IFMT) {
    case CAS_TREE_S_IFDIR:
        return;
    case CAS_TREE_S_IFCHR:
    case CAS_TREE_S_IFBLK:
        if (blob_str(c, hash, text, sizeof text) == 0
            && sscanf(text, "%u:%u", &ma, &mi) == 2
            && ma <= P9_MAJOR_MAX && mi <= P9_MINOR_MAX)
            *rdev = P9_MKDEV(ma, mi);
        /* fall through */
    case CAS_TREE_S_IFIFO:
    case CAS_TREE_S_IFSOCK:
        *ftype = (uint32_t)(mode & CAS_TREE_S_IFMT);
        return;
    case CAS_TREE_S_IFLNK:
        *ftype = P9_FT_LNK;
        break;
    default:
        break;
    }
    blob_len(c, hash, length);
}

static void
fill_node(struct smolctx *c, struct p9_node *n, const char *name,
          const struct loc *l)
{
    memset(n, 0, sizeof *n);
    n->is_dir = is_type(l->mode, CAS_TREE_S_IFDIR);
    n->mode = (uint32_t)(l->mode & 07777);
    n->uid = l->uid;
    n->gid = l->gid;
    n->qid_path = qid_of(l->hash);
    snprintf(n->handle, sizeof n->handle, "%s/%s", l->hash, l->path);
    strncpy(n->name, name, sizeof n->name - 1);
    entry_info(c, l->mode, l->hash, &n->ftype, &n->rdev, &n->length);
}

static int
sv_root(void *vctx, struct p9_node *out)
{
    struct smolctx *c = vctx;
    struct loc l;

    loc_root(c, &l);
    fill_node(c, out, "/", &l);
    return 0;
}

static int
walk_common(struct smolctx *c, const struct p9_node *dir, const char *name,
            struct p9_node *out, int follow)
{
    struct loc l;

    /* One plain component: only a link target may contain "..". */
    if (!dir->is_dir || !name[0] || strchr(name, '/')
        || strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
        return -1;
    if (loc_of(dir, &l) != 0 || resolve(c, &l, name, follow) != 0)
        return -1;
    fill_node(c, out, name, &l);
    return 0;
}

static int
sv_walk(void *vctx, const struct p9_node *dir, const char *name,
        struct p9_node *out)
{
    return walk_common(vctx, dir, name, out, 1);
}

static int
sv_lwalk(void *vctx, const struct p9_node *dir, const char *name,
         struct p9_node *out)
{
    return walk_common(vctx, dir, name, out, 0);
}

static int
sv_list(void *vctx, const struct p9_node *dir, p9_emit_fn emit, void *ectx)
{
    struct smolctx *c = vctx;
    struct cas_tree_dir d;
    struct loc l;

    if (!dir->is_dir || loc_of(dir, &l) != 0)
        return -1;
    if (cas_tree_load(c->ct, l.hash, &d) != CAS_OK)
        return -1;

    for (int i = 0; i < d.count; i++) {
        struct cas_tree_entry *e = &d.entries[i];
        struct p9_dirent ent;

        memset(&ent, 0, sizeof ent);
        strncpy(ent.name, e->name, sizeof ent.name - 1);
        ent.is_dir = is_type(e->mode, CAS_TREE_S_IFDIR);
        ent.mode = (uint32_t)(e->mode & 07777);
        ent.qid_path = qid_of(e->hash);
        entry_info(c, e->mode, e->hash, &ent.ftype, &ent.rdev, &ent.length);
        if (emit(ectx, &ent) != 0)
            break;
    }
    cas_tree_dir_free(&d);
    return 0;
}

static long
sv_readf(void *vctx, const struct p9_node *file, uint64_t off, void *buf,
         uint32_t n)
{
    struct smolctx *c = vctx;
    struct cas_file cf;
    struct loc l;
    long r = 0;

    if (loc_of(file, &l) != 0 || cas_open(c->store, &cf, l.hash) != CAS_OK)
        return -1;
    if (off < cf.len) {
        uint64_t avail = cf.len - off;
        if (n > avail)
            n = (uint32_t)avail;
        memcpy(buf, cf.data + off, n);
        r = (long)n;
    }
    cas_close(&cf);
    return r;
}

static const struct p9_backend sv_backend = {
    .root = sv_root,
    .walk = sv_walk,
    .list = sv_list,
    .readf = sv_readf,
    .lwalk = sv_lwalk,
};

/* A ref is either a ref name (which its owner may advance) or a fixed 64-hex
 * root hash that pins an immutable snapshot. Pinning lets a guest sharing
 * another guest's depot serve a stable tree even as the owner commits new
 * roots. Return 1 if s is exactly a content-hash hex string. */
static int
is_root_hash(const char *s)
{
    size_t n = 0;
    for (; s[n]; n++) {
        char c = s[n];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')
              || (c >= 'A' && c <= 'F')))
            return 0;
    }
    return n == CAS_HASH_HEX;
}

/* If c->root names an imageset manifest object, replace it with the root tree for
 * `arch`. Leaves c->root untouched when it is an ordinary tree. Returns 0 on
 * success, -1 if the object is an imageset this host cannot use (bad format or no
 * row for arch). */
static int
resolve_image(struct smolctx *c, const char *arch)
{
    struct cas_file cf;
    char type[CAS_TYPE_MAX + 1] = "";

    if (cas_open_object(c->store, &cf, c->root, type, sizeof type) != CAS_OK)
        return 0;                       /* not readable as a typed object: treat as a tree */
    if (strcmp(type, CAS_IMAGESET_TYPE) != 0) {
        cas_close(&cf);
        return 0;                       /* an ordinary tree root */
    }

    struct imageset im;
    int ok = imageset_parse((const char *)cf.data, cf.len, &im) == 0;
    cas_close(&cf);
    if (!ok) {
        fprintf(stderr, "[9p] image manifest is malformed or unsupported\n");
        return -1;
    }

    const char *r = imageset_root_for(&im, arch ? arch : "");
    if (!r) {
        fprintf(stderr, "[9p] image has no variant for arch '%s'\n",
                arch ? arch : "");
        return -1;
    }
    strncpy(c->root, r, sizeof c->root - 1);
    c->root[sizeof c->root - 1] = '\0';
    const char *cfg = imageset_config_for(&im, arch ? arch : "");
    if (cfg) {
        strncpy(c->config, cfg, sizeof c->config - 1);
        c->config[sizeof c->config - 1] = '\0';
    }
    return 0;
}

const struct p9_backend *
p9smolvfs_open(const char *depot, const char *ref, const char *subtree,
               const char *arch, void **ctx_out)
{
    struct smolctx *c = calloc(1, sizeof *c);
    if (!c)
        return NULL;

    c->store = cas_new_ro(depot);       /* serving is read-only; shared lock */
    if (!c->store) {
        free(c);
        return NULL;
    }
    c->ct = cas_tree_new(c->store);
    if (!c->ct) {
        cas_free(c->store);
        free(c);
        return NULL;
    }
    if (ref && is_root_hash(ref)) {
        strncpy(c->root, ref, sizeof c->root - 1);          /* pinned snapshot */
        c->root[sizeof c->root - 1] = '\0';
    } else if (cas_tree_ref_read(c->ct, ref, c->root) != CAS_OK) {
        goto fail;
    }

    /* The resolved object is either a root tree (serve it) or an imageset manifest
     * that points at a root tree per arch (select this host's). */
    if (resolve_image(c, arch) != 0)
        goto fail;

    /* Confirm the root names a real tree. A ref name always resolves to a
     * committed tree, but a pinned or image-selected hash is caller-supplied,
     * so a mistyped one fails here rather than mounting an empty, broken root. */
    struct cas_tree_dir d;
    if (cas_tree_load(c->ct, c->root, &d) != CAS_OK)
        goto fail;
    cas_tree_dir_free(&d);

    /* Confine the served root to the manifest's subtree. */
    if (subtree) {
        struct loc l;
        loc_root(c, &l);
        if (resolve(c, &l, subtree, 1) != 0
            || !is_type(l.mode, CAS_TREE_S_IFDIR))
            goto fail;
        memcpy(c->root, l.hash, sizeof c->root);
    }

    *ctx_out = c;
    return &sv_backend;

fail:
    cas_tree_free(c->ct);
    cas_free(c->store);
    free(c);
    return NULL;
}

void
p9smolvfs_close(void *vctx)
{
    struct smolctx *c = vctx;
    if (!c)
        return;
    cas_tree_free(c->ct);
    cas_free(c->store);
    free(c);
}

int
p9smolvfs_readfile(void *vctx, const char *path, void **out, size_t *len)
{
    struct smolctx *c = vctx;
    struct loc l;
    struct cas_file cf;

    /* Follows links, so boot/kernel may name a versioned image. */
    loc_root(c, &l);
    if (resolve(c, &l, path, 1) != 0 || !is_type(l.mode, CAS_TREE_S_IFREG))
        return -1;
    if (cas_open(c->store, &cf, l.hash) != CAS_OK)
        return -1;
    void *b = malloc(cf.len ? cf.len : 1);
    if (!b) {
        cas_close(&cf);
        return -1;
    }
    memcpy(b, cf.data, cf.len);
    *out = b;
    *len = cf.len;
    cas_close(&cf);
    return 0;
}

int
p9smolvfs_has_runconf(void *vctx)
{
    struct smolctx *c = vctx;
    return c && c->config[0] != '\0';
}

int
p9smolvfs_runconf(void *vctx, char **out)
{
    struct smolctx *c = vctx;
    struct cas_file cf;
    char *b;

    if (!out)
        return -1;
    *out = NULL;
    if (!c || c->config[0] == '\0')
        return 0;
    if (cas_open(c->store, &cf, c->config) != CAS_OK)
        return -1;
    if (cf.len > (1u << 20)) {
        cas_close(&cf);
        return -1;
    }
    b = malloc(cf.len + 1);
    if (!b) {
        cas_close(&cf);
        return -1;
    }
    memcpy(b, cf.data, cf.len);
    b[cf.len] = '\0';
    cas_close(&cf);
    *out = b;
    return 0;
}
