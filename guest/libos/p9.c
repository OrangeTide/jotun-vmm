/* p9.c : the guest 9P2000.L client.
 *
 * Each operation builds a T-message in the shared channel's request buffer,
 * rings the doorbell (a synchronous MMIO exit the host services inline), and
 * parses the reply from the response buffer. One request is outstanding at a
 * time, so a fixed tag is fine.
 *
 * Concurrency: a channel lock (p9_lock) serializes whole transactions —
 * build, doorbell, and reply parse — because the channel buffers are shared.
 * Data operations (read/write/readdir) additionally drop the caller's giant lock
 * around the doorbell via hooks registered by the syscall layer, so another
 * vCPU's syscalls can progress while the host services the transfer. The
 * channel lock is released before the giant lock is retaken, so a waiter for
 * the channel lock that holds the giant lock cannot deadlock the holder;
 * metadata operations keep the giant lock throughout, which keeps multi-step
 * open/walk sequences atomic on the guest side. */
#include "p9.h"
#include "string.h"
#include "arch.h"
#include "mem.h"

#include <stddef.h>

static struct jotun_p9 *
chan(void)
{
    return (struct jotun_p9 *)(uintptr_t)JOTUN_P9_BASE;
}

static void
doorbell(void)
{
    *(volatile uint32_t *)(uintptr_t)JOTUN_P9_DOORBELL = 1;
}

/* Channel lock and the optional giant-lock hooks. */
static volatile int p9_lock;
static void (*giant_drop)(void);
static void (*giant_take)(void);

void
p9_set_giant_hooks(void (*drop)(void), void (*take)(void))
{
    giant_drop = drop;
    giant_take = take;
}

static void
p9_lock_acquire(void)
{
    while (__atomic_exchange_n(&p9_lock, 1, __ATOMIC_ACQUIRE))
        arch_cpu_relax();
}

static void
p9_lock_release(void)
{
    __atomic_store_n(&p9_lock, 0, __ATOMIC_RELEASE);
}

static int
txn(struct p9_out *o, struct p9_in *in, int drop_giant, int *dropped)
{
    struct jotun_p9 *c = chan();
    uint32_t sz = p9o_finish(o);

    *dropped = 0;
    if (!o->ok || sz == 0)
        return -1;
    c->req_len = sz;
    if (drop_giant && giant_drop) {
        giant_drop();
        *dropped = 1;
    }
    doorbell();

    p9i_init(in, c->rsp, c->rsp_len);
    (void)p9i_u32(in);              /* size */
    int type = p9i_u8(in);          /* type */
    (void)p9i_u16(in);              /* tag  */
    if (!in->ok)
        return -1;
    return type;
}

static void
txn_end(int dropped)
{
    p9_lock_release();
    if (dropped && giant_take)
        giant_take();
}

static void
begin(struct p9_out *o, uint8_t type)
{
    p9o_init(o, chan()->req, JOTUN_P9_MSIZE);
    p9o_hdr(o, type, 0);
}

/* The file cache. Only files whose mount is declared immutable out-of-band
 * (content-addressed bundles in jotun_bootinfo) enter it via
 * p9_fid_set_immutable(). Their qid.path is derived from a content hash, so an
 * entry can never go stale. Everything else, including a read-only host
 * directory, always goes to the server. */
#define PC_CHUNK    32768u              /* must fit one Rread */
#define PC_MAX      4096                /* chunks: 128 MiB at most */
#define PC_HASH     4096                /* buckets, a power of two */
#define PC_NFID     2048                /* covers the syscall layer's fid pool */

struct pc_ent {
    uint64_t path;
    uint64_t idx;                       /* chunk number within the file */
    uint8_t *data;
    uint32_t len;                       /* short of PC_CHUNK only at EOF */
    int16_t  next;                      /* hash chain, -1 ends it */
    uint8_t  live;                      /* on a hash chain */
    uint8_t  ref;                       /* used since the clock last passed */
};
static struct pc_ent pc_ents[PC_MAX];
static int16_t pc_head[PC_HASH];
static int pc_n;                        /* entries holding a buffer */
static int pc_hand;
static uint8_t pc_busy[PC_MAX];         /* being filled, giant lock dropped */

/* Per-fid qid.path (recorded by Tlopen) and cache-enabled flag. */
static struct { uint64_t path; uint8_t has_qid; uint8_t on; } pc_fid[PC_NFID];

static void
pc_forget(uint32_t fid)
{
    if (fid < PC_NFID) {
        pc_fid[fid].has_qid = 0;
        pc_fid[fid].on = 0;
    }
}

void
p9_fid_set_immutable(uint32_t fid)
{
    if (fid < PC_NFID && pc_fid[fid].has_qid)
        pc_fid[fid].on = 1;
}

static int16_t *
pc_bucket(uint64_t path, uint64_t idx)
{
    uint64_t h = (path ^ (idx * 0x9e3779b97f4a7c15ull)) * 0x9e3779b97f4a7c15ull;
    return &pc_head[h >> 52];           /* top 12 bits: PC_HASH buckets */
}

static struct pc_ent *
pc_find(uint64_t path, uint64_t idx)
{
    if (pc_n == 0)
        return NULL;
    for (int i = *pc_bucket(path, idx); i >= 0; i = pc_ents[i].next)
        if (pc_ents[i].path == path && pc_ents[i].idx == idx)
            return &pc_ents[i];
    return NULL;
}

static struct pc_ent *
pc_take(void)
{
    if (pc_n < PC_MAX) {
        uint8_t *d = kmalloc(PC_CHUNK);
        if (d) {
            if (pc_n == 0)
                for (int i = 0; i < PC_HASH; i++)
                    pc_head[i] = -1;
            pc_ents[pc_n].data = d;
            pc_busy[pc_n] = 1;
            return &pc_ents[pc_n++];
        }
    }
    for (int tries = 0; tries < 2 * pc_n; tries++) {
        int i = pc_hand;
        struct pc_ent *e = &pc_ents[i];
        pc_hand = (pc_hand + 1) % pc_n;
        if (pc_busy[i])
            continue;
        if (e->live && e->ref) {
            e->ref = 0;
            continue;
        }
        if (e->live) {
            int16_t *p = pc_bucket(e->path, e->idx);
            while (*p != i)
                p = &pc_ents[*p].next;
            *p = e->next;
            e->live = 0;
        }
        pc_busy[i] = 1;
        return e;
    }
    return NULL;
}

static void
pc_insert(struct pc_ent *e, uint64_t path, uint64_t idx, uint32_t len)
{
    int16_t *b = pc_bucket(path, idx);

    e->path = path;
    e->idx = idx;
    e->len = len;
    e->next = *b;
    e->live = 1;
    e->ref = 1;
    *b = (int16_t)(e - pc_ents);
}

int
p9_mount(void)
{
    struct p9_out o;
    struct p9_in in;
    int dropped;

    p9_lock_acquire();
    begin(&o, P9_TVERSION);
    p9o_u32(&o, JOTUN_P9_MSIZE);
    p9o_str(&o, "9P2000.L");
    int ok = txn(&o, &in, 0, &dropped) == P9_RVERSION;
    txn_end(dropped);
    if (!ok)
        return -1;

    p9_lock_acquire();
    begin(&o, P9_TATTACH);
    p9o_u32(&o, P9_ROOT_FID);
    p9o_u32(&o, P9_NOFID);          /* afid */
    p9o_str(&o, "jotun");           /* uname */
    p9o_str(&o, "");                /* aname */
    p9o_u32(&o, 0);                 /* n_uname */
    ok = txn(&o, &in, 0, &dropped) == P9_RATTACH;
    txn_end(dropped);
    return ok ? 0 : -1;
}

int
p9_walk_qid(uint32_t fid, uint32_t newfid, int nwname,
            const char *const *names, struct p9_qid *last_qid)
{
    struct p9_out o;
    struct p9_in in;
    int dropped;
    int rc = -1;

    if (nwname < 0 || nwname > P9_MAXWELEM)
        return -1;

    p9_lock_acquire();
    begin(&o, P9_TWALK);
    p9o_u32(&o, fid);
    p9o_u32(&o, newfid);
    p9o_u16(&o, (uint16_t)nwname);
    for (int i = 0; i < nwname; i++)
        p9o_str(&o, names[i]);
    if (txn(&o, &in, 0, &dropped) == P9_RWALK) {
        uint16_t nwqid = p9i_u16(&in);
        struct p9_qid q = { 0, 0, 0 };
        for (int i = 0; i < nwqid; i++)
            p9i_qid(&in, &q);
        if (in.ok) {
            if (last_qid && nwqid > 0)
                *last_qid = q;
            rc = (int)nwqid;
        }
    }
    txn_end(dropped);
    return rc;
}

int
p9_walk(uint32_t fid, uint32_t newfid, int nwname, const char *const *names)
{
    return p9_walk_qid(fid, newfid, nwname, names, NULL);
}

long
p9_readlink(uint32_t fid, char *buf, uint32_t cap)
{
    struct p9_out o;
    struct p9_in in;
    int dropped;
    long rc = -1;

    p9_lock_acquire();
    begin(&o, P9_TREADLINK);
    p9o_u32(&o, fid);
    if (txn(&o, &in, 0, &dropped) == P9_RREADLINK) {
        uint16_t len = p9i_str(&in, buf, cap);
        if (in.ok)
            rc = (long)len;
    }
    txn_end(dropped);
    return rc;
}

int
p9_open_mode(uint32_t fid, uint32_t flags)
{
    struct p9_out o;
    struct p9_in in;
    struct p9_qid q;
    int dropped;
    int rc = -1;

    pc_forget(fid);
    p9_lock_acquire();
    begin(&o, P9_TLOPEN);
    p9o_u32(&o, fid);
    p9o_u32(&o, flags);
    if (txn(&o, &in, 0, &dropped) == P9_RLOPEN) {
        p9i_qid(&in, &q);
        (void)p9i_u32(&in);         /* iounit */
        if (in.ok) {
            rc = 0;
            if (fid < PC_NFID) {
                pc_fid[fid].path = q.path;
                pc_fid[fid].has_qid = 1;
            }
        }
    }
    txn_end(dropped);
    return rc;
}

int
p9_open(uint32_t fid)
{
    return p9_open_mode(fid, P9_O_RDONLY);
}

int
p9_create(uint32_t fid, const char *name, uint32_t perm)
{
    struct p9_out o;
    struct p9_in in;
    int dropped;
    int rc = -1;

    pc_forget(fid);
    p9_lock_acquire();
    begin(&o, P9_TLCREATE);
    p9o_u32(&o, fid);
    p9o_str(&o, name);
    p9o_u32(&o, P9_O_RDWR);
    p9o_u32(&o, perm & 0777u);
    p9o_u32(&o, 0);                 /* gid */
    if (txn(&o, &in, 0, &dropped) == P9_RLCREATE)
        rc = 0;
    txn_end(dropped);
    return rc;
}

int
p9_mkdir(uint32_t dfid, const char *name, uint32_t perm)
{
    struct p9_out o;
    struct p9_in in;
    int dropped;
    int rc = -1;

    p9_lock_acquire();
    begin(&o, P9_TMKDIR);
    p9o_u32(&o, dfid);
    p9o_str(&o, name);
    p9o_u32(&o, perm & 0777u);
    p9o_u32(&o, 0);                 /* gid */
    if (txn(&o, &in, 0, &dropped) == P9_RMKDIR)
        rc = 0;
    txn_end(dropped);
    return rc;
}

static long
read_server(uint32_t fid, uint64_t offset, void *buf, uint32_t count)
{
    struct p9_out o;
    struct p9_in in;
    int dropped;
    long rc = -1;
    uint8_t *out = buf;

    uint32_t room = JOTUN_P9_MSIZE - 32;
    if (count > room)
        count = room;

    p9_lock_acquire();
    begin(&o, P9_TREAD);
    p9o_u32(&o, fid);
    p9o_u64(&o, offset);
    p9o_u32(&o, count);
    if (txn(&o, &in, 1, &dropped) == P9_RREAD) {
        uint32_t n = p9i_u32(&in);
        if (in.ok) {
            if (n > count)
                n = count;
            if (n <= in.len - in.p) {
                if (out)
                    memcpy(out, in.b + in.p, n);
                rc = (long)n;
            }
        }
    }
    txn_end(dropped);
    return rc;
}

long
p9_read(uint32_t fid, uint64_t offset, void *buf, uint32_t count)
{
    if (!giant_drop || !buf || fid >= PC_NFID || !pc_fid[fid].on)
        return read_server(fid, offset, buf, count);

    uint64_t path = pc_fid[fid].path;
    uint8_t *out = buf;
    uint32_t done = 0;

    if (count > 0x40000000u)
        count = 0x40000000u;
    while (done < count) {
        uint64_t idx = (offset + done) / PC_CHUNK;
        uint32_t skip = (uint32_t)((offset + done) % PC_CHUNK);
        struct pc_ent *e = pc_find(path, idx);

        if (!e) {
            struct pc_ent *n = pc_take();
            if (!n) {
                long r = read_server(fid, offset + done, out + done,
                                     count - done);
                return r < 0 ? (done ? (long)done : r) : (long)done + r;
            }
            long r = read_server(fid, idx * PC_CHUNK, n->data, PC_CHUNK);
            pc_busy[n - pc_ents] = 0;
            if (r < 0)
                return done ? (long)done : r;
            e = pc_find(path, idx);
            if (!e) {
                pc_insert(n, path, idx, (uint32_t)r);
                e = n;
            }
        }
        e->ref = 1;
        if (skip >= e->len)
            break;
        uint32_t m = e->len - skip;
        if (m > count - done)
            m = count - done;
        memcpy(out + done, e->data + skip, m);
        done += m;
        if (e->len < PC_CHUNK)
            break;
    }
    return (long)done;
}

long
p9_readdir(uint32_t fid, uint64_t offset, void *buf, uint32_t count)
{
    struct p9_out o;
    struct p9_in in;
    int dropped;
    long rc = -1;
    uint8_t *out = buf;

    uint32_t room = JOTUN_P9_MSIZE - 32;
    if (count > room)
        count = room;

    p9_lock_acquire();
    begin(&o, P9_TREADDIR);
    p9o_u32(&o, fid);
    p9o_u64(&o, offset);
    p9o_u32(&o, count);
    if (txn(&o, &in, 1, &dropped) == P9_RREADDIR) {
        uint32_t n = p9i_u32(&in);
        if (in.ok) {
            if (n > count)
                n = count;
            if (n <= in.len - in.p) {
                if (out)
                    memcpy(out, in.b + in.p, n);
                rc = (long)n;
            }
        }
    }
    txn_end(dropped);
    return rc;
}

long
p9_write(uint32_t fid, uint64_t offset, const void *buf, uint32_t count)
{
    struct p9_out o;
    struct p9_in in;
    int dropped;
    long rc = -1;
    const uint8_t *src = buf;

    uint32_t room = JOTUN_P9_MSIZE - 32;
    if (count > room)
        count = room;

    p9_lock_acquire();
    begin(&o, P9_TWRITE);
    p9o_u32(&o, fid);
    p9o_u64(&o, offset);
    p9o_u32(&o, count);
    p9o_bytes(&o, src, count);
    if (txn(&o, &in, 1, &dropped) == P9_RWRITE) {
        uint32_t n = p9i_u32(&in);
        if (in.ok) {
            if (n > count)
                n = count;
            rc = (long)n;
        }
    }
    txn_end(dropped);
    return rc;
}

int
p9_clunk(uint32_t fid)
{
    struct p9_out o;
    struct p9_in in;
    int dropped;
    int rc = -1;

    pc_forget(fid);
    p9_lock_acquire();
    begin(&o, P9_TCLUNK);
    p9o_u32(&o, fid);
    if (txn(&o, &in, 0, &dropped) == P9_RCLUNK)
        rc = 0;
    txn_end(dropped);
    return rc;
}

int
p9_remove(uint32_t fid)
{
    struct p9_out o;
    struct p9_in in;
    int dropped;
    int rc = -1;

    pc_forget(fid);
    p9_lock_acquire();
    begin(&o, P9_TREMOVE);
    p9o_u32(&o, fid);
    if (txn(&o, &in, 0, &dropped) == P9_RREMOVE)
        rc = 0;
    txn_end(dropped);
    return rc;
}

int
p9_rename(uint32_t olddirfid, uint32_t newdirfid,
          const char *oldname, const char *newname)
{
    struct p9_out o;
    struct p9_in in;
    int dropped;
    int rc = -1;

    p9_lock_acquire();
    begin(&o, P9_TRENAMEAT);
    p9o_u32(&o, olddirfid);
    p9o_str(&o, oldname);
    p9o_u32(&o, newdirfid);
    p9o_str(&o, newname);
    if (txn(&o, &in, 0, &dropped) == P9_RRENAMEAT)
        rc = 0;
    txn_end(dropped);
    return rc;
}

/* Tsetattr for the attributes in valid (P9_SETATTR_*). */
static int
setattr(uint32_t fid, uint32_t valid, uint32_t mode, uint64_t size)
{
    struct p9_out o;
    struct p9_in in;
    int dropped;
    int rc = -1;

    p9_lock_acquire();
    begin(&o, P9_TSETATTR);
    p9o_u32(&o, fid);
    p9o_u32(&o, valid);
    p9o_u32(&o, mode);
    p9o_u32(&o, 0);                 /* uid */
    p9o_u32(&o, 0);                 /* gid */
    p9o_u64(&o, size);
    p9o_u64(&o, 0);                 /* atime_sec */
    p9o_u64(&o, 0);                 /* atime_nsec */
    p9o_u64(&o, 0);                 /* mtime_sec */
    p9o_u64(&o, 0);                 /* mtime_nsec */
    if (txn(&o, &in, 0, &dropped) == P9_RSETATTR)
        rc = 0;
    txn_end(dropped);
    return rc;
}

int
p9_truncate(uint32_t fid, uint64_t len)
{
    return setattr(fid, P9_SETATTR_SIZE, 0, len);
}

int
p9_chmod(uint32_t fid, uint32_t mode)
{
    return setattr(fid, P9_SETATTR_MODE, mode, 0);
}

int
p9_stat(uint32_t fid, struct p9_stat *out)
{
    struct p9_out o;
    struct p9_in in;
    int dropped;
    int rc = -1;

    p9_lock_acquire();
    begin(&o, P9_TGETATTR);
    p9o_u32(&o, fid);
    p9o_u64(&o, P9_GETATTR_BASIC);
    if (txn(&o, &in, 0, &dropped) == P9_RGETATTR) {
        (void)p9i_u64(&in);         /* valid */
        p9i_qid(&in, &out->qid);
        uint32_t mode = p9i_u32(&in);
        uint32_t uid = p9i_u32(&in);
        uint32_t gid = p9i_u32(&in);
        (void)p9i_u64(&in);         /* nlink */
        uint64_t rdev = p9i_u64(&in);
        uint64_t size = p9i_u64(&in);
        (void)p9i_u64(&in);         /* blksize */
        (void)p9i_u64(&in);         /* blocks */
        (void)p9i_u64(&in);         /* atime_sec */
        (void)p9i_u64(&in);         /* atime_nsec */
        uint64_t mtime = p9i_u64(&in);
        (void)p9i_u64(&in);         /* mtime_nsec */
        (void)p9i_u64(&in);         /* ctime_sec */
        (void)p9i_u64(&in);         /* ctime_nsec */
        (void)p9i_u64(&in);         /* btime_sec */
        (void)p9i_u64(&in);         /* btime_nsec */
        (void)p9i_u64(&in);         /* gen */
        (void)p9i_u64(&in);         /* data_version */
        if (in.ok) {
            uint32_t ft = mode & P9_FT_MASK;
            out->mode = mode & 07777u;
            out->uid = uid;
            out->gid = gid;
            out->ftype = (ft == P9_FT_REG || ft == P9_FT_DIR) ? 0 : ft;
            out->rdev = (uint32_t)rdev;
            out->length = size;
            out->mtime = (uint32_t)mtime;
            rc = 0;
        }
    }
    txn_end(dropped);
    return rc;
}

int
p9_dirent_next(const uint8_t *buf, uint32_t len, uint32_t *off,
               struct p9_dirent_l *out)
{
    struct p9_in in;

    if (*off >= len)
        return 0;
    p9i_init(&in, buf, len);
    in.p = *off;
    p9i_qid(&in, &out->qid);
    out->offset = p9i_u64(&in);
    out->type = p9i_u8(&in);
    p9i_str(&in, out->name, sizeof out->name);
    if (!in.ok)
        return 0;
    *off = in.p;
    return 1;
}
