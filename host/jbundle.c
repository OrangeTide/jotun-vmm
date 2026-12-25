/* jbundle.c : build a jotun guest image in a smolvfs depot.
 *
 * Each --arch token=dir mirrors a staging directory into the CAS as that
 * architecture's root tree, preserving nested directories (so boot/kernel is
 * where the host lifts it). The per-arch root hashes are then written into an
 * imageset manifest object, whose hash is the image identity, and a ref is
 * committed to that object. Objects shared across arches (identical config or
 * whole subtrees) are stored once by content address.
 *
 * Symlinks, devices, fifos, and sockets are stored as themselves (cas-tree.h has
 * the encoding), never followed or opened. Creating a device node needs root, so
 * --node adds one to the image without it existing in the staging directory. */
#include <dirent.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#if defined(__linux__)
#include <sys/sysmacros.h>
#endif
#include <unistd.h>

#include "cas.h"
#include "cas-tree.h"
#include "cas-imageset.h"
#include "jotun_9p.h"

static const char *progname = "jbundle";

/* A special file requested with --node, placed in every arch's tree. */
#define MAXNODES 64
struct extra_node {
    char     path[1024];                /* no leading slash */
    int      mode;                      /* type and permission bits */
    unsigned major, minor;
    int      placed;                    /* its parent was found in this tree */
};
static struct extra_node nodes[MAXNODES];
static int nnodes;

/* Parse "<path>,<c|b|p|s>,<octal mode>[,<major>,<minor>]". */
static int
parse_node(const char *spec, struct extra_node *n)
{
    char type;
    unsigned perm;
    int used = 0;

    memset(n, 0, sizeof *n);
    while (*spec == '/')
        spec++;
    if (sscanf(spec, "%1023[^,],%c,%o%n", n->path, &type, &perm, &used) != 3
        || perm > 0777 || n->path[strlen(n->path) - 1] == '/')
        return -1;
    /* Each path component becomes a tree entry name, so none may exceed the
     * name limit. */
    for (const char *p = n->path, *end; *p; p = *end ? end + 1 : end) {
        end = strchr(p, '/');
        if (!end)
            end = p + strlen(p);
        if ((size_t)(end - p) > CAS_TREE_NAME_MAX)
            return -1;
    }
    spec += used;
    if (type == 'c' || type == 'b') {
        used = 0;
        if (sscanf(spec, ",%u,%u%n", &n->major, &n->minor, &used) != 2
            || spec[used] || n->major > P9_MAJOR_MAX || n->minor > P9_MINOR_MAX)
            return -1;
    } else if (*spec) {
        return -1;
    }
    n->mode = (int)perm | (type == 'c' ? CAS_TREE_S_IFCHR
                           : type == 'b' ? CAS_TREE_S_IFBLK
                           : type == 'p' ? CAS_TREE_S_IFIFO
                           : CAS_TREE_S_IFSOCK);
    return strchr("cbps", type) ? 0 : -1;
}

/* Store the blob for a device (its number), or a fifo or socket (empty). */
static int
put_node(struct cas *store, int mode, unsigned ma, unsigned mi, char *hash_out)
{
    char text[32] = "";
    int type = mode & CAS_TREE_S_IFMT;

    if (type == CAS_TREE_S_IFCHR || type == CAS_TREE_S_IFBLK) {
        if (ma > P9_MAJOR_MAX || mi > P9_MINOR_MAX)
            return CAS_ERR;
        snprintf(text, sizeof text, "%u:%u", ma, mi);
    }
    return cas_put_object(store, "blob", text, strlen(text), hash_out);
}

static unsigned char *
read_file(const char *path, size_t *out_len)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "%s: cannot open %s\n", progname, path);
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    rewind(f);
    if (n < 0) {
        fclose(f);
        return NULL;
    }
    unsigned char *buf = malloc((size_t)n ? (size_t)n : 1);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    if (n > 0 && fread(buf, 1, (size_t)n, f) != (size_t)n) {
        fprintf(stderr, "%s: short read on %s\n", progname, path);
        free(buf);
        fclose(f);
        return NULL;
    }
    fclose(f);
    *out_len = (size_t)n;
    return buf;
}

/* Mirror the directory at path into the CAS and write its tree hash into
 * hash_out. rel is its path within the image ("" for the root). Recurses into
 * subdirectories; stores each regular file as a blob and each special file in
 * its encoded form, then adds the --node entries that belong here.
 * Entry uid/gid/mtime are zeroed so the same inputs always hash the same way,
 * which keeps images reproducible and maximises dedup across builds. Returns 0,
 * or -1 on error. */
static int
import_dir(struct cas_tree *ct, struct cas *store, const char *path,
           const char *rel, char *hash_out)
{
    DIR *d = opendir(path);
    if (!d) {
        fprintf(stderr, "%s: cannot open directory %s\n", progname, path);
        return -1;
    }

    struct cas_tree_dir dir;
    cas_tree_dir_init(&dir);

    struct dirent *de;
    int rc = -1;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
            continue;

        char child[4096], crel[4096];
        if (snprintf(child, sizeof child, "%s/%s", path, de->d_name)
                >= (int)sizeof child
            || snprintf(crel, sizeof crel, "%s%s%s", rel, rel[0] ? "/" : "",
                        de->d_name) >= (int)sizeof crel) {
            fprintf(stderr, "%s: path too long under %s\n", progname, path);
            goto done;
        }

        struct stat st;
        if (lstat(child, &st) != 0) {
            fprintf(stderr, "%s: cannot stat %s\n", progname, child);
            goto done;
        }

        struct cas_tree_entry e;
        memset(&e, 0, sizeof e);
        snprintf(e.name, sizeof e.name, "%s", de->d_name);

        if (S_ISDIR(st.st_mode)) {
            if (import_dir(ct, store, child, crel, e.hash) != 0)
                goto done;
            e.mode = CAS_TREE_S_IFDIR | (st.st_mode & 0777);
        } else if (S_ISREG(st.st_mode)) {
            size_t len;
            unsigned char *data = read_file(child, &len);
            if (!data)
                goto done;
            int r = cas_put_object(store, "blob", data, len, e.hash);
            free(data);
            if (r != CAS_OK) {
                fprintf(stderr, "%s: cannot store %s: %s\n", progname, child,
                        cas_strerror(r));
                goto done;
            }
            e.mode = CAS_TREE_S_IFREG | (st.st_mode & 0777);
        } else if (S_ISLNK(st.st_mode)) {
            char target[4096];
            ssize_t tl = readlink(child, target, sizeof target);
            if (tl <= 0 || tl >= (ssize_t)sizeof target
                || cas_put_object(store, "blob", target, (size_t)tl, e.hash)
                       != CAS_OK) {
                fprintf(stderr, "%s: cannot store symlink %s\n", progname, child);
                goto done;
            }
            e.mode = CAS_TREE_S_IFLNK | 0777;   /* as Linux reports every link */
        } else {
            e.mode = (S_ISCHR(st.st_mode) ? CAS_TREE_S_IFCHR
                      : S_ISBLK(st.st_mode) ? CAS_TREE_S_IFBLK
                      : S_ISFIFO(st.st_mode) ? CAS_TREE_S_IFIFO
                      : CAS_TREE_S_IFSOCK) | (st.st_mode & 0777);
            if (put_node(store, e.mode, (unsigned)major(st.st_rdev),
                         (unsigned)minor(st.st_rdev), e.hash) != CAS_OK) {
                fprintf(stderr, "%s: cannot store special file %s\n", progname,
                        child);
                goto done;
            }
        }

        if (cas_tree_dir_add(&dir, &e) != CAS_OK) {
            fprintf(stderr, "%s: cannot add %s\n", progname, child);
            goto done;
        }
    }

    for (int i = 0; i < nnodes; i++) {
        struct extra_node *n = &nodes[i];
        const char *slash = strrchr(n->path, '/');
        size_t plen = slash ? (size_t)(slash - n->path) : 0;
        if (strlen(rel) != plen || strncmp(rel, n->path, plen) != 0)
            continue;

        struct cas_tree_entry e;
        const char *base = slash ? slash + 1 : n->path;
        memset(&e, 0, sizeof e);
        memcpy(e.name, base, strlen(base) + 1);     /* fits: checked in parse_node */
        e.mode = n->mode;
        for (int k = 0; k < dir.count; k++) {
            if (strcmp(dir.entries[k].name, e.name) == 0) {
                fprintf(stderr, "%s: --node %s already exists\n", progname,
                        n->path);
                goto done;
            }
        }
        if (put_node(store, n->mode, n->major, n->minor, e.hash) != CAS_OK
            || cas_tree_dir_add(&dir, &e) != CAS_OK) {
            fprintf(stderr, "%s: cannot add --node %s\n", progname, n->path);
            goto done;
        }
        n->placed = 1;
    }

    if (cas_tree_store(ct, &dir, hash_out) != CAS_OK) {
        fprintf(stderr, "%s: cannot store tree for %s\n", progname, path);
        goto done;
    }
    rc = 0;

done:
    cas_tree_dir_free(&dir);
    closedir(d);
    return rc;
}

static void
usage(void)
{
    fprintf(stderr,
            "usage: %s -d <depot> [--ref <name>] [--name <s>]\n"
            "         [--image-version <s>] [--upstream <s>] [--note <s>]\n"
            "         [--node <path>,<c|b|p|s>,<mode>[,<major>,<minor>]]...\n"
            "         --arch <token>=<dir> [--arch <token>=<dir>]...\n",
            progname);
}

int
main(int argc, char **argv)
{
    const char *depot = NULL;
    const char *refname = "root";
    const char *name = NULL;
    const char *imgver = NULL;
    const char *upstream = NULL;
    const char *note = NULL;
    char tokens[IMAGESET_MAXVARIANT][IMAGESET_VARIANTLEN];
    const char *dirs[IMAGESET_MAXVARIANT];
    int narch = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-d") == 0 && i + 1 < argc) {
            depot = argv[++i];
        } else if (strcmp(argv[i], "--ref") == 0 && i + 1 < argc) {
            refname = argv[++i];
        } else if (strcmp(argv[i], "--name") == 0 && i + 1 < argc) {
            name = argv[++i];
        } else if (strcmp(argv[i], "--image-version") == 0 && i + 1 < argc) {
            imgver = argv[++i];
        } else if (strcmp(argv[i], "--upstream") == 0 && i + 1 < argc) {
            upstream = argv[++i];
        } else if (strcmp(argv[i], "--note") == 0 && i + 1 < argc) {
            note = argv[++i];
        } else if (strcmp(argv[i], "--node") == 0 && i + 1 < argc) {
            i++;
            if (nnodes >= MAXNODES || parse_node(argv[i], &nodes[nnodes]) != 0) {
                fprintf(stderr, "%s: bad --node '%s'\n", progname, argv[i]);
                return 1;
            }
            nnodes++;
        } else if (strcmp(argv[i], "--arch") == 0 && i + 1 < argc) {
            char *spec = argv[++i];
            char *eq = strchr(spec, '=');
            if (!eq || narch >= IMAGESET_MAXVARIANT) {
                fprintf(stderr, "%s: bad --arch '%s'\n", progname, spec);
                return 1;
            }
            *eq = '\0';
            snprintf(tokens[narch], IMAGESET_VARIANTLEN, "%s", spec);
            dirs[narch] = eq + 1;
            narch++;
        } else {
            usage();
            return 1;
        }
    }

    if (!depot || narch == 0) {
        usage();
        return 1;
    }

    struct cas *store = cas_new(depot);
    if (!store) {
        fprintf(stderr, "%s: cannot open depot %s\n", progname, depot);
        return 1;
    }
    struct cas_tree *ct = cas_tree_new(store);
    if (!ct) {
        cas_free(store);
        return 1;
    }

    /* Build the manifest text as each arch root is imported. */
    char text[4096];
    int n = snprintf(text, sizeof text, "%s %d\n", IMAGESET_MAGIC,
                     IMAGESET_VERSION);
    if (name)
        n += snprintf(text + n, sizeof text - n, "name %s\n", name);
    if (imgver)
        n += snprintf(text + n, sizeof text - n, "version %s\n", imgver);
    if (upstream)
        n += snprintf(text + n, sizeof text - n, "upstream %s\n", upstream);
    if (note)
        n += snprintf(text + n, sizeof text - n, "note %s\n", note);

    for (int i = 0; i < narch; i++) {
        char root[CAS_HASH_HEX + 1];
        int bad = 0;
        for (int k = 0; k < nnodes; k++)
            nodes[k].placed = 0;
        if (import_dir(ct, store, dirs[i], "", root) != 0)
            bad = 1;
        for (int k = 0; !bad && k < nnodes; k++) {
            if (!nodes[k].placed) {
                fprintf(stderr, "%s: --node %s: no such directory in %s\n",
                        progname, nodes[k].path, dirs[i]);
                bad = 1;
            }
        }
        if (bad) {
            cas_tree_free(ct);
            cas_free(store);
            return 1;
        }
        fprintf(stderr, "%s: arch %s root %s\n", progname, tokens[i], root);
        n += snprintf(text + n, sizeof text - n, "variant %s %s\n", tokens[i],
                      root);
        if (n >= (int)sizeof text) {
            fprintf(stderr, "%s: manifest too large\n", progname);
            cas_tree_free(ct);
            cas_free(store);
            return 1;
        }
    }

    char jhash[CAS_HASH_HEX + 1];
    if (cas_put_object(store, CAS_IMAGESET_TYPE, text, (size_t)n, jhash)
            != CAS_OK) {
        fprintf(stderr, "%s: cannot store image manifest\n", progname);
        cas_tree_free(ct);
        cas_free(store);
        return 1;
    }
    if (cas_tree_ref_commit(ct, refname, jhash, "jbundle") != CAS_OK) {
        fprintf(stderr, "%s: cannot commit ref %s\n", progname, refname);
        cas_tree_free(ct);
        cas_free(store);
        return 1;
    }

    printf("%s\n", jhash);
    cas_tree_free(ct);
    cas_free(store);
    return 0;
}
