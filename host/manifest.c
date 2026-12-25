/* manifest.c : parse the per-guest manifest.
 *
 * One directive per line: "key value". Blank lines and lines beginning with
 * '#' are ignored. Keys include bundle, origin, key, ref, subtree, rootfs,
 * mount, net, name, label, console, cmdline, cwd, env, and init (whose value
 * is the whole argument vector). Unknown keys are ignored so the format can
 * grow. */
#include "manifest.h"
#ifdef JOTUN_USB
#include "usb.h"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
copy_field(char *dst, size_t cap, const char *src)
{
    size_t i = 0;
    for (; src[i] && i < cap - 1; i++)
        dst[i] = src[i];
    dst[i] = '\0';
}

/* Expand a leading "~" (followed by '/' or NUL) to $HOME, and $VAR / ${VAR}
 * references to host environment variables ($$ yields a literal '$'). Used for
 * host path fields so manifests need not hardcode usernames or home paths. */
static void
expand_field(char *dst, size_t cap, const char *src)
{
    size_t o = 0;
    const char *p = src;

    if (cap == 0)
        return;
    if (p[0] == '~' && (p[1] == '/' || p[1] == '\0')) {
        const char *home = getenv("HOME");
        if (home && home[0]) {
            for (size_t i = 0; home[i] && o < cap - 1; i++)
                dst[o++] = home[i];
            p++;
        }
    }
    while (*p && o < cap - 1) {
        if (*p == '$') {
            if (p[1] == '$') {
                dst[o++] = '$';
                p += 2;
                continue;
            }
            const char *ns = NULL, *ne = NULL;
            const char *after = NULL;
            if (p[1] == '{') {
                const char *close = strchr(p + 2, '}');
                if (close && close > p + 2) {
                    ns = p + 2;
                    ne = close;
                    after = close + 1;
                }
            } else if ((p[1] >= 'A' && p[1] <= 'Z') ||
                       (p[1] >= 'a' && p[1] <= 'z') || p[1] == '_') {
                ns = p + 1;
                ne = ns + 1;
                while ((*ne >= 'A' && *ne <= 'Z') ||
                       (*ne >= 'a' && *ne <= 'z') ||
                       (*ne >= '0' && *ne <= '9') || *ne == '_')
                    ne++;
                after = ne;
            }
            if (ns && ne > ns && (size_t)(ne - ns) < 128) {
                char name[128];
                memcpy(name, ns, (size_t)(ne - ns));
                name[ne - ns] = '\0';
                const char *val = getenv(name);
                if (val) {
                    for (size_t i = 0; val[i] && o < cap - 1; i++)
                        dst[o++] = val[i];
                }
                p = after;
                continue;
            }
        }
        dst[o++] = *p++;
    }
    dst[o] = '\0';
}

/* Whether s[0..n) is a valid environment variable name. */
static int
valid_env_name(const char *s, size_t n)
{
    if (n == 0)
        return 0;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        int alpha = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                    c == '_';
        int digit = c >= '0' && c <= '9';
        if (!alpha && !(digit && i > 0))
            return 0;
    }
    return 1;
}

/* Trim leading whitespace and a trailing newline in place. */
static char *
trim(char *s)
{
    while (*s == ' ' || *s == '\t')
        s++;
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r' ||
                     s[n - 1] == ' ' || s[n - 1] == '\t'))
        s[--n] = '\0';
    return s;
}

int
manifest_parse_size(const char *s, uint64_t *out)
{
    if (!s || !*s)
        return -1;
    char *end = NULL;
    unsigned long long v = strtoull(s, &end, 10);
    if (end == s || v == 0)
        return -1;
    uint64_t mult = 1;
    if (*end == '\0') {
        mult = 1;
    } else if (strcmp(end, "K") == 0 || strcmp(end, "k") == 0 ||
               strcmp(end, "KiB") == 0 || strcmp(end, "KB") == 0) {
        mult = 1024ULL;
    } else if (strcmp(end, "M") == 0 || strcmp(end, "m") == 0 ||
               strcmp(end, "MiB") == 0 || strcmp(end, "MB") == 0) {
        mult = 1024ULL * 1024ULL;
    } else if (strcmp(end, "G") == 0 || strcmp(end, "g") == 0 ||
               strcmp(end, "GiB") == 0 || strcmp(end, "GB") == 0) {
        mult = 1024ULL * 1024ULL * 1024ULL;
    } else {
        return -1;
    }
    if (v > UINT64_MAX / mult)
        return -1;
    *out = (uint64_t)v * mult;
    return 0;
}

int
manifest_load(const char *path, struct manifest *m)
{
    FILE *f = fopen(path, "r");
    if (!f)
        return -1;

    memset(m, 0, sizeof *m);
    copy_field(m->ref, sizeof m->ref, "root");

    char line[1024];
    while (fgets(line, sizeof line, f)) {
        char *s = trim(line);
        if (*s == '\0' || *s == '#')
            continue;

        /* Split off the key. */
        char *key = s;
        char *val = s;
        while (*val && *val != ' ' && *val != '\t')
            val++;
        if (*val)
            *val++ = '\0';
        while (*val == ' ' || *val == '\t')
            val++;

        if (strcmp(key, "net") == 0) {
            /* "net allow <cidr> <ports> [proto]". Tokenize the value. */
            char *tok[4];
            int nt = 0;
            char *p = val;
            while (*p && nt < 4) {
                while (*p == ' ' || *p == '\t')
                    p++;
                if (!*p)
                    break;
                tok[nt++] = p;
                while (*p && *p != ' ' && *p != '\t')
                    p++;
                if (*p)
                    *p++ = '\0';
            }
            if (nt >= 3 && strcmp(tok[0], "allow") == 0
                && m->nnet < MANIFEST_MAXNET) {
                struct manifest_net *r = &m->net[m->nnet++];
                copy_field(r->cidr, sizeof r->cidr, tok[1]);
                copy_field(r->ports, sizeof r->ports, tok[2]);
                copy_field(r->proto, sizeof r->proto, nt >= 4 ? tok[3] : "");
            }
        } else if (strcmp(key, "mount") == 0) {
            /* "mount <name> <bundle> <ref> [subtree]": graft a shared tree at
             * the top-level name in the guest root. */
            char *tok[4];
            int nt = 0;
            char *p = val;
            while (*p && nt < 4) {
                while (*p == ' ' || *p == '\t')
                    p++;
                if (!*p)
                    break;
                tok[nt++] = p;
                while (*p && *p != ' ' && *p != '\t')
                    p++;
                if (*p)
                    *p++ = '\0';
            }
            if (nt >= 2 && m->nmount < MANIFEST_MAXMOUNT) {
                struct manifest_mount *mo = &m->mount[m->nmount++];
                copy_field(mo->name, sizeof mo->name, tok[0]);
                /* "host:<path>" serves a live host directory; otherwise the
                 * source is a bundle depot with a ref and optional subtree. */
                if (strncmp(tok[1], "host:", 5) == 0) {
                    mo->is_host = 1;
                    expand_field(mo->bundle, sizeof mo->bundle, tok[1] + 5);
                    /* A trailing "rw" token marks the host mount writable, so
                     * the guest's writes land on the host directory. Any other
                     * following token (or none) leaves it read-only. */
                    for (int t = 2; t < nt; t++)
                        if (strcmp(tok[t], "rw") == 0)
                            mo->writable = 1;
                } else {
                    mo->is_host = 0;
                    expand_field(mo->bundle, sizeof mo->bundle, tok[1]);
                    copy_field(mo->ref, sizeof mo->ref,
                               nt >= 3 ? tok[2] : "root");
                    copy_field(mo->subtree, sizeof mo->subtree,
                               nt >= 4 ? tok[3] : "");
                }
            }
        } else if (strcmp(key, "bundle") == 0) {
            expand_field(m->bundle, sizeof m->bundle, val);
        } else if (strcmp(key, "origin") == 0) {
            copy_field(m->origin, sizeof m->origin, val);
        } else if (strcmp(key, "key") == 0) {
            expand_field(m->key, sizeof m->key, val);
        } else if (strcmp(key, "label") == 0) {
            copy_field(m->label, sizeof m->label, val);
        } else if (strcmp(key, "name") == 0) {
            copy_field(m->name, sizeof m->name, val);
        } else if (strcmp(key, "ref") == 0) {
            copy_field(m->ref, sizeof m->ref, val);
        } else if (strcmp(key, "subtree") == 0) {
            copy_field(m->subtree, sizeof m->subtree, val);
        } else if (strcmp(key, "rootfs") == 0) {
            /* "rootfs host:<path>": serve the guest root from a live host
             * directory (read-only) instead of a bundle, so a distro rootfs
             * sits at "/" and its absolute symlinks resolve correctly. The
             * kernel then comes from the command-line image. */
            if (strncmp(val, "host:", 5) == 0)
                expand_field(m->rootfs, sizeof m->rootfs, val + 5);
        } else if (strcmp(key, "cmdline") == 0) {
            /* "cmdline <string>": the kernel command line the guest exposes as
             * /proc/cmdline. The whole value (which may contain spaces) is kept
             * verbatim. */
            copy_field(m->cmdline, sizeof m->cmdline, val);
        } else if (strcmp(key, "console") == 0) {
            /* "console interactive": wire the guest console to the host
             * terminal so the init program gets an interactive tty. */
            if (strcmp(val, "interactive") == 0)
                m->interactive = 1;
#ifdef JOTUN_USB
        } else if (strcmp(key, "usb") == 0) {
            /* "usb <vid>:<pid>" or "usb allow <vid>:<pid>". */
            char *p = val;
            if (strncmp(p, "allow", 5) == 0 && (p[5] == ' ' || p[5] == '\t')) {
                p += 5;
                while (*p == ' ' || *p == '\t')
                    p++;
            }
            uint16_t vid = 0, pid = 0;
            if (m->nusb < MANIFEST_MAXUSB && usb_parse_vidpid(p, &vid, &pid) == 0) {
                m->usb[m->nusb].vid = vid;
                m->usb[m->nusb].pid = pid;
                m->nusb++;
            }
#endif
        } else if (strcmp(key, "cwd") == 0) {
            /* "cwd <path>": the init program's working directory. The whole
             * trimmed value is the path. */
            copy_field(m->cwd, sizeof m->cwd, val);
        } else if (strcmp(key, "user") == 0) {
            /* "user <spec>": initial user ("uid[:gid]" or "user[:group]"). */
            copy_field(m->user, sizeof m->user, val);
        } else if (strcmp(key, "memory") == 0) {
            /* "memory <size>": guest RAM. An unreadable size is kept as an
             * impossible one, so the boot is refused rather than undersized. */
            if (manifest_parse_size(val, &m->memory_bytes) != 0)
                m->memory_bytes = UINT64_MAX;
        } else if (strcmp(key, "env") == 0) {
            /* "env NAME=value": one environment entry for the init program.
             * Invalid lines are ignored, matching the tolerant parser. */
            const char *eq = strchr(val, '=');
            if (eq && valid_env_name(val, (size_t)(eq - val)) &&
                m->nenv < MANIFEST_MAXENV) {
                copy_field(m->env[m->nenv], sizeof m->env[0], val);
                m->nenv++;
            }
        } else if (strcmp(key, "init") == 0) {
            /* Tokenize the rest into the argument vector. */
            char *p = val;
            while (*p && m->argc < MANIFEST_MAXARG) {
                while (*p == ' ' || *p == '\t')
                    p++;
                if (!*p)
                    break;
                char *tok = p;
                while (*p && *p != ' ' && *p != '\t')
                    p++;
                if (*p)
                    *p++ = '\0';
                copy_field(m->argv[m->argc], sizeof m->argv[0], tok);
                m->argc++;
            }
        }
    }

    fclose(f);
    return (m->bundle[0] || m->origin[0] || m->rootfs[0]) ? 0 : -1;
}
