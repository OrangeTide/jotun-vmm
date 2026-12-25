/* ns.c : namespace resolution over the single 9P2000.L tree.
 *
 * Each mount maps a mountpoint prefix to a source subpath of the server tree.
 * Resolving a path picks the longest matching mountpoint, replaces it with the
 * source subpath, and walks the result from the 9P root. Because standard
 * 9P2000.L Twalk does not follow symlinks, ns_walk resolves them client-side
 * with Treadlink (ns_lwalk leaves a final symlink unfollowed). */
#include "ns.h"

#include "p9.h"
#include "string.h"

#define NS_MAX       16
#define NS_NAMELEN   64
#define NS_PATHMAX   256
#define NS_LINK_MAX  40

struct ns_ent {
    char at[NS_NAMELEN];
    char src[NS_NAMELEN];
};

static struct ns_ent ents[NS_MAX];
static int nents;

void
ns_init(void)
{
    strlcpy(ents[0].at, "/", NS_NAMELEN);
    ents[0].src[0] = '\0';
    nents = 1;
}

int
ns_mount(const char *at, const char *src)
{
    if (nents >= NS_MAX)
        return -1;
    strlcpy(ents[nents].at, at, NS_NAMELEN);
    strlcpy(ents[nents].src, src, NS_NAMELEN);
    nents++;
    return 0;
}

int
ns_bind(const char *src, const char *at)
{
    return ns_mount(at, src);
}

/* Is at a path-boundary prefix of path? "/" matches everything. */
static int
is_prefix(const char *at, const char *path)
{
    int la = strlen(at);

    if (la == 1 && at[0] == '/')
        return 1;
    for (int i = 0; i < la; i++)
        if (at[i] != path[i])
            return 0;
    return path[la] == '\0' || path[la] == '/';
}

/* Rewrite path to its effective server path through the longest mount. */
static void
ns_resolve(const char *path, char *out, int cap)
{
    int best = -1, bestlen = -1;

    for (int i = 0; i < nents; i++) {
        if (is_prefix(ents[i].at, path)) {
            int l = strlen(ents[i].at);
            if (l > bestlen) {
                bestlen = l;
                best = i;
            }
        }
    }
    if (best < 0) {
        strlcpy(out, path, cap);
        return;
    }

    const char *rem;
    if (bestlen == 1 && ents[best].at[0] == '/')
        rem = (path[0] == '/') ? path + 1 : path;
    else {
        rem = path + bestlen;
        if (*rem == '/')
            rem++;
    }

    int n = 0;
    const char *src = ents[best].src;
    for (int i = 0; src[i] && n < cap - 1; i++)
        out[n++] = src[i];
    if (*rem) {
        if (n > 0 && out[n - 1] != '/' && n < cap - 1)
            out[n++] = '/';
        while (*rem && n < cap - 1)
            out[n++] = *rem++;
    }
    out[n] = '\0';
}

/* Normalize a path in place, collapsing ".", "..", and repeated slashes.
 * Output has no leading or trailing slash ("" is the root). */
static int
ns_norm(const char *in, char *out, int cap)
{
    const char *seg[64];
    int seglen[64];
    int nseg = 0;
    const char *p = in;

    while (*p) {
        while (*p == '/')
            p++;
        if (!*p)
            break;
        const char *s = p;
        while (*p && *p != '/')
            p++;
        int l = (int)(p - s);
        if (l == 1 && s[0] == '.')
            continue;
        if (l == 2 && s[0] == '.' && s[1] == '.') {
            if (nseg > 0)
                nseg--;
            continue;
        }
        if (nseg < 64) {
            seg[nseg] = s;
            seglen[nseg] = l;
            nseg++;
        }
    }

    int w = 0;
    for (int i = 0; i < nseg; i++) {
        if (i > 0) {
            if (w + 1 >= cap)
                return -1;
            out[w++] = '/';
        }
        if (w + seglen[i] >= cap)
            return -1;
        memcpy(out + w, seg[i], (size_t)seglen[i]);
        w += seglen[i];
    }
    out[w] = '\0';
    return 0;
}

static int
ns_walk_common(const char *path, uint32_t fid, int follow)
{
    char work[NS_PATHMAX];
    char cur[NS_PATHMAX];
    char comps[P9_MAXWELEM][NS_NAMELEN];
    const char *names[P9_MAXWELEM];
    int links = 0;

    ns_resolve(path, cur, sizeof cur);
    if (ns_norm(cur, work, sizeof work) != 0)
        return -1;

restart:
    cur[0] = '\0';
    uint32_t base = P9_ROOT_FID;
    int any = 0;
    const char *p = work;

    for (;;) {
        int n = 0;
        const char *batch_start = p;
        while (*p && n < P9_MAXWELEM) {
            while (*p == '/')
                p++;
            if (!*p)
                break;
            int i = 0;
            while (*p && *p != '/') {
                if (i < NS_NAMELEN - 1)
                    comps[n][i++] = *p;
                p++;
            }
            comps[n][i] = '\0';
            names[n] = comps[n];
            n++;
        }
        if (n == 0)
            break;

        struct p9_qid q = { 0, 0, 0 };
        int got = p9_walk_qid(base, fid, n, names, &q);
        if (got <= 0) {
            if (any)
                p9_clunk(fid);
            return -1;
        }

        if (got < n) {
            /* Partial walk: if we stopped on a symlink, walk to it, readlink,
             * and splice its target in front of the remaining components. */
            if (q.type != P9_QTSYMLINK || ++links > NS_LINK_MAX) {
                if (any)
                    p9_clunk(fid);
                return -1;
            }
            if (p9_walk(base, fid, got, names) != got) {
                if (any)
                    p9_clunk(fid);
                return -1;
            }
            char target[NS_PATHMAX];
            char next[NS_PATHMAX];
            long tl = p9_readlink(fid, target, sizeof target);
            p9_clunk(fid);
            if (tl <= 0 || tl >= (long)sizeof target)
                return -1;

            /* Build: [prefix_before_link /] target / remaining_in_batch / *p */
            int w = 0;
            if (target[0] != '/') {
                /* Keep cur + names[0..got-2] as the parent directory. */
                int cl = strlen(cur);
                if (cl > 0) {
                    memcpy(next, cur, (size_t)cl);
                    w = cl;
                }
                for (int k = 0; k < got - 1; k++) {
                    int nl = strlen(names[k]);
                    if (w + 1 + nl >= (int)sizeof next)
                        return -1;
                    if (w > 0)
                        next[w++] = '/';
                    memcpy(next + w, names[k], (size_t)nl);
                    w += nl;
                }
                if (w > 0) {
                    if (w + 1 >= (int)sizeof next)
                        return -1;
                    next[w++] = '/';
                }
            }
            if (w + (int)tl >= (int)sizeof next)
                return -1;
            memcpy(next + w, target, (size_t)tl);
            w += (int)tl;
            for (int k = got; k < n; k++) {
                int nl = strlen(names[k]);
                if (w + 1 + nl >= (int)sizeof next)
                    return -1;
                next[w++] = '/';
                memcpy(next + w, names[k], (size_t)nl);
                w += nl;
            }
            if (*p) {
                int rl = strlen(p);
                if (w + 1 + rl >= (int)sizeof next)
                    return -1;
                if (*p != '/')
                    next[w++] = '/';
                memcpy(next + w, p, (size_t)rl);
                w += rl;
            }
            next[w] = '\0';
            if (ns_norm(next, work, sizeof work) != 0)
                return -1;
            goto restart;
        }

        /* Full batch walked (got == n). Check if the last component is a link
         * that needs following (always if more path remains, else if follow). */
        if (q.type == P9_QTSYMLINK && (*p != '\0' || follow)) {
            if (++links > NS_LINK_MAX) {
                p9_clunk(fid);
                return -1;
            }
            char target[NS_PATHMAX];
            char next[NS_PATHMAX];
            long tl = p9_readlink(fid, target, sizeof target);
            p9_clunk(fid);
            if (tl <= 0 || tl >= (long)sizeof target)
                return -1;

            int w = 0;
            if (target[0] != '/') {
                int cl = strlen(cur);
                if (cl > 0) {
                    memcpy(next, cur, (size_t)cl);
                    w = cl;
                }
                for (int k = 0; k < n - 1; k++) {
                    int nl = strlen(names[k]);
                    if (w + 1 + nl >= (int)sizeof next)
                        return -1;
                    if (w > 0)
                        next[w++] = '/';
                    memcpy(next + w, names[k], (size_t)nl);
                    w += nl;
                }
                if (w > 0) {
                    if (w + 1 >= (int)sizeof next)
                        return -1;
                    next[w++] = '/';
                }
            }
            if (w + (int)tl >= (int)sizeof next)
                return -1;
            memcpy(next + w, target, (size_t)tl);
            w += (int)tl;
            if (*p) {
                int rl = strlen(p);
                if (w + 1 + rl >= (int)sizeof next)
                    return -1;
                if (*p != '/')
                    next[w++] = '/';
                memcpy(next + w, p, (size_t)rl);
                w += rl;
            }
            next[w] = '\0';
            if (ns_norm(next, work, sizeof work) != 0)
                return -1;
            goto restart;
        }

        /* Advance cur by this batch. */
        int cl = strlen(cur);
        for (int k = 0; k < n; k++) {
            int nl = strlen(names[k]);
            if (cl + 1 + nl < (int)sizeof cur) {
                if (cl > 0)
                    cur[cl++] = '/';
                memcpy(cur + cl, names[k], (size_t)nl);
                cl += nl;
            }
        }
        cur[cl] = '\0';
        (void)batch_start;
        base = fid;
        any = 1;
    }

    if (!any)                                   /* empty path: clone the root */
        return p9_walk(P9_ROOT_FID, fid, 0, names) == 0 ? 0 : -1;
    return 0;
}

int
ns_walk(const char *path, uint32_t fid)
{
    return ns_walk_common(path, fid, 1);
}

int
ns_lwalk(const char *path, uint32_t fid)
{
    return ns_walk_common(path, fid, 0);
}
