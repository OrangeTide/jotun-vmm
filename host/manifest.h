/* manifest.h : the per-guest manifest the host reads at launch.
 *
 * The manifest is the sandbox's control surface. It names the bundle and the
 * ref to serve, the subtree within it the guest may see, and the init program
 * and arguments. Network and display rights join it in later milestones. */
#ifndef MANIFEST_H
#define MANIFEST_H

#include <limits.h>
#include <stdint.h>

#define MANIFEST_MAXARG 16
#define MANIFEST_MAXENV 32
#define MANIFEST_MAXNET 16
#define MANIFEST_MAXMOUNT 8
#define MANIFEST_MAXUSB 8

struct manifest_usb {
    uint16_t vid;
    uint16_t pid;
};

/* One "net allow <cidr> <ports> [proto]" rule, kept as unparsed strings; the
 * host turns these into the numeric net policy. */
struct manifest_net {
    char cidr[64];                      /* "a.b.c.d" or "a.b.c.d/prefix" */
    char ports[32];                     /* "p", "lo-hi", or "*" */
    char proto[8];                      /* "tcp", "udp", or "" for any */
};

/* One "mount <name> <source> <ref> [subtree]" graft: a shared read-only tree
 * that appears as the top-level directory `name` in the guest root. Several may
 * be declared; the host chains them, so each adds one top-level name. The
 * source is a bundle depot, or a live host directory when written "host:<path>"
 * (then is_host is 1, bundle holds the path, and ref and subtree are unused). */
struct manifest_mount {
    char name[64];                      /* top-level name in the guest root */
    char bundle[PATH_MAX];              /* depot path, or host dir when is_host */
    char ref[64];                       /* ref name, default "root" */
    char subtree[PATH_MAX];             /* subtree within that bundle, or "" */
    int  is_host;                       /* source is a live host directory */
    int  writable;                      /* host mount serves writes (rw) */
};

struct manifest {
    char bundle[PATH_MAX];              /* depot path */
    char origin[256];                   /* http origin to pull from, or "" */
    char key[128];                      /* trusted publisher key (hex), or "" */
    char label[64];                     /* topic label, or "" for the bare topic */
    char ref[64];                       /* ref name, default "root" */
    char subtree[PATH_MAX];             /* guest root within the bundle */
    char rootfs[PATH_MAX];              /* host dir to serve as the guest root
                                         * (read-only), or "" to use the bundle */
    char name[64];                      /* this guest's network name, or "" */
    char cmdline[512];                  /* kernel command line, exposed to the
                                         * guest as /proc/cmdline, or "" */
    int  interactive;                   /* wire the console to the host terminal */
    char cwd[PATH_MAX];                 /* initial working directory, or "" */
    char user[128];                     /* initial user ("uid[:gid]" or "name[:group]"), or "" */
    int  argc;
    char argv[MANIFEST_MAXARG][PATH_MAX];   /* init program and arguments */
    int  nenv;
    char env[MANIFEST_MAXENV][256];     /* "NAME=value" overrides/additions */
    int  nnet;
    struct manifest_net net[MANIFEST_MAXNET];   /* network-allow rules */

    /* Read-only graft mounts: shared trees that appear as top-level directories
     * in the guest root, chained so each adds one name. nmount is 0 when none
     * are declared. */
    int  nmount;
    struct manifest_mount mount[MANIFEST_MAXMOUNT];

    /* Authorized USB devices to take over for this guest ("usb <vid>:<pid>" or
     * "usb allow <vid>:<pid>"). */
    int  nusb;
    struct manifest_usb usb[MANIFEST_MAXUSB];

    /* Guest RAM size in bytes ("memory <size>", e.g. 8G, 16384M). 0 = default. */
    uint64_t memory_bytes;
};

/* Parse a memory size string ("8G", "16384M", "8GiB", or plain bytes).
 * Returns 0 on success, -1 on invalid input. */
int manifest_parse_size(const char *s, uint64_t *out);

/* Parse the manifest file at path. Returns 0 on success, -1 on error. */
int manifest_load(const char *path, struct manifest *m);

#endif /* MANIFEST_H */
