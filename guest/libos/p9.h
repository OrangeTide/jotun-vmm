/* p9.h : the guest 9P2000.L client, over the shared 9P channel.
 *
 * One outstanding request at a time: each call builds a T-message, rings the
 * doorbell, and parses the reply. Fids are chosen by the caller. The root fid
 * is established by p9_mount. */
#ifndef LIBOS_P9_H
#define LIBOS_P9_H

#include <stdint.h>

#include "jotun_9p.h"

#define P9_ROOT_FID 0u

/* Decoded attributes from Tgetattr. */
struct p9_stat {
    struct p9_qid qid;
    uint32_t      mode;             /* permission bits (07777) */
    uint32_t      uid;              /* owner uid */
    uint32_t      gid;              /* owner gid */
    uint32_t      mtime;            /* modification time, Unix seconds (0 if none) */
    uint64_t      length;
    uint32_t      ftype;            /* P9_FT_* for a special file, else 0 */
    uint32_t      rdev;             /* device number, for a device */
};

/* One decoded directory entry from Treaddir. */
struct p9_dirent_l {
    struct p9_qid qid;
    uint64_t      offset;
    uint8_t       type;             /* P9_DT_* */
    char          name[256];
};

/* Negotiate 9P2000.L and attach the root fid (P9_ROOT_FID). Returns 0 or -1. */
int p9_mount(void);

/* Walk from fid along nwname path components into newfid. Returns the number
 * of components walked (equal to nwname on full success), or -1 on error. If
 * last_qid is non-NULL and nwqid > 0, it receives the last walked qid. */
int p9_walk_qid(uint32_t fid, uint32_t newfid, int nwname,
                const char *const *names, struct p9_qid *last_qid);
int p9_walk(uint32_t fid, uint32_t newfid, int nwname, const char *const *names);

/* Read a symlink fid's target (Treadlink). Returns byte count or -1. */
long p9_readlink(uint32_t fid, char *buf, uint32_t cap);

/* Open fid for reading (Tlopen P9_O_RDONLY). Returns 0 or -1. */
int p9_open(uint32_t fid);

/* Open fid with explicit 9P2000.L flags (P9_O_*). Returns 0 or -1. */
int p9_open_mode(uint32_t fid, uint32_t flags);

/* Mark an open fid as backed by an immutable bundle, enabling the guest-side
 * read cache for it (signaled out-of-band via bootinfo, not on the 9P wire). */
void p9_fid_set_immutable(uint32_t fid);

/* Create a regular file named `name` in the directory fid points at (Tlcreate);
 * fid then refers to the new file, open for writing. Returns 0 or -1. */
int p9_create(uint32_t fid, const char *name, uint32_t perm);

/* Create a directory named `name` in dfid (Tmkdir). dfid stays on the parent.
 * Returns 0 or -1. */
int p9_mkdir(uint32_t dfid, const char *name, uint32_t perm);

/* Read up to count bytes at offset into buf. Returns the byte count, or -1.
 * Files marked immutable via p9_fid_set_immutable are served from a cache. */
long p9_read(uint32_t fid, uint64_t offset, void *buf, uint32_t count);

/* Read directory entries at offset into buf (Treaddir). Returns byte count or -1. */
long p9_readdir(uint32_t fid, uint64_t offset, void *buf, uint32_t count);

/* Write up to count bytes at offset from buf. Returns the byte count the server
 * accepted (may be short), or -1. */
long p9_write(uint32_t fid, uint64_t offset, const void *buf, uint32_t count);

/* Remove the file fid names; the fid is clunked by the server regardless.
 * Returns 0 or -1. */
int p9_remove(uint32_t fid);
int p9_rename(uint32_t olddirfid, uint32_t newdirfid,
              const char *oldname, const char *newname);
int p9_truncate(uint32_t fid, uint64_t len);

/* Set the file's permission bits (Tsetattr). Returns 0 or -1. */
int p9_chmod(uint32_t fid, uint32_t mode);

/* Release a fid. Returns 0 or -1. */
int p9_clunk(uint32_t fid);

/* Register the syscall layer's giant-lock drop/take pair, used to release
 * the giant lock around data-transfer doorbells. May be NULL (no drop). */
void p9_set_giant_hooks(void (*drop)(void), void (*take)(void));

/* Get attributes of fid into out (Tgetattr). Returns 0 or -1. */
int p9_stat(uint32_t fid, struct p9_stat *out);

/* Decode one 9P2000.L dirent from a Treaddir buffer at *off, advancing *off.
 * Returns 1 if an entry was decoded, 0 at the end of the buffer. */
int p9_dirent_next(const uint8_t *buf, uint32_t len, uint32_t *off,
                   struct p9_dirent_l *out);

#endif /* LIBOS_P9_H */
