/* p9srv.c : the 9P2000.L protocol server.
 *
 * One request is handled at a time. The server decodes a T-message, consults
 * the backend, and encodes the R-message. Directory reads (Treaddir) serialize
 * the backend's listing into 9P2000.L dirent structures and serve byte ranges
 * of that. */
#include "p9srv.h"

#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "jotun_9p.h"

/* Standard Linux errno values for Rlerror. */
#define P9_ENOENT     2u
#define P9_EIO        5u
#define P9_EBADF      9u
#define P9_EACCES     13u
#define P9_EXDEV      18u
#define P9_ENOTDIR    20u
#define P9_EISDIR     21u
#define P9_EINVAL     22u
#define P9_ENFILE     23u
#define P9_EROFS      30u
#define P9_EOPNOTSUPP 95u

void
p9srv_init(struct p9srv *s, const struct p9_backend *be, void *ctx)
{
    memset(s, 0, sizeof(*s));
    s->be = be;
    s->ctx = ctx;
}

static int
find_fid(struct p9srv *s, uint32_t fid)
{
    for (int i = 0; i < P9_MAXFID; i++)
        if (s->fids[i].used && s->fids[i].fid == fid)
            return i;
    return -1;
}

/* Release a fid: close a held host descriptor and free the slot. */
static void
release_fid(struct p9srv *s, int fi)
{
    if (s->fids[fi].hostfd >= 0) {
        close(s->fids[fi].hostfd);
        s->fids[fi].hostfd = -1;
    }
    s->fids[fi].used = 0;
}

static int
alloc_fid(struct p9srv *s, uint32_t fid)
{
    int i = find_fid(s, fid);
    if (i >= 0)
        return i;
    for (i = 0; i < P9_MAXFID; i++) {
        if (!s->fids[i].used) {
            s->fids[i].used = 1;
            s->fids[i].open = 0;
            s->fids[i].hostfd = -1;
            s->fids[i].fid = fid;
            return i;
        }
    }
    return -1;
}

/* Open a host descriptor for a just-opened or just-created regular-file fid, if
 * the backend serves one. Held for the fid's lifetime; reads and writes then go
 * through it (so the file survives being unlinked while open). */
static void
hold_fid_fd(struct p9srv *s, int fi, int for_write)
{
    s->fids[fi].hostfd = -1;
    if (!s->fids[fi].node.is_dir && s->be->openh)
        s->fids[fi].hostfd = s->be->openh(s->ctx, &s->fids[fi].node, for_write);
}

static uint8_t
qid_type(int is_dir, uint32_t ftype)
{
    return is_dir ? P9_QTDIR : ftype == P9_FT_LNK ? P9_QTSYMLINK : P9_QTFILE;
}

static uint8_t
dirent_type(int is_dir, uint32_t ftype)
{
    if (is_dir)
        return P9_DT_DIR;
    switch (ftype) {
    case P9_FT_LNK:  return P9_DT_LNK;
    case P9_FT_CHR:  return P9_DT_CHR;
    case P9_FT_BLK:  return P9_DT_BLK;
    case P9_FT_FIFO: return P9_DT_FIFO;
    case P9_FT_SOCK: return P9_DT_SOCK;
    default:         return P9_DT_REG;
    }
}

static uint32_t
node_posix_mode(const struct p9_node *n)
{
    uint32_t ft = n->is_dir ? P9_FT_DIR : (n->ftype ? n->ftype : P9_FT_REG);
    return ft | (n->mode & 07777u);
}

static void
put_qid(struct p9_out *o, const struct p9_node *n)
{
    struct p9_qid q = {
        .type = qid_type(n->is_dir, n->ftype),
        .version = 0,
        .path = n->qid_path,
    };
    p9o_qid(o, &q);
}

/* Append one 9P2000.L dirent (qid[13] offset[8] type[1] name[s]) to the
 * server's growable directory buffer. offset is the byte offset of the NEXT
 * entry in dirbuf, so the client passes it directly to the next Treaddir. */
static int
dir_ser_emit(void *vctx, const struct p9_dirent *de)
{
    struct p9srv *s = vctx;
    uint8_t tmp[320];                   /* 13 + 8 + 1 + 2 + name(<=255) */
    struct p9_out o;
    struct p9_qid q = {
        .type = qid_type(de->is_dir, de->ftype),
        .version = 0,
        .path = de->qid_path,
    };
    uint32_t namelen = (uint32_t)strlen(de->name);
    uint64_t next_off = (uint64_t)s->dirbuf_len + 13 + 8 + 1 + 2 + namelen;

    p9o_init(&o, tmp, sizeof tmp);
    p9o_qid(&o, &q);
    p9o_u64(&o, next_off);
    p9o_u8(&o, dirent_type(de->is_dir, de->ftype));
    p9o_str(&o, de->name);
    if (!o.ok)
        return 0;                       /* skip an entry that will not fit */

    if (s->dirbuf_len + o.n > s->dirbuf_cap) {
        uint32_t ncap = s->dirbuf_cap ? s->dirbuf_cap : 65536;
        while (ncap < s->dirbuf_len + o.n)
            ncap *= 2;
        uint8_t *nb = realloc(s->dirbuf, ncap);
        if (!nb)
            return -1;
        s->dirbuf = nb;
        s->dirbuf_cap = ncap;
    }
    memcpy(s->dirbuf + s->dirbuf_len, tmp, o.n);
    s->dirbuf_len += o.n;
    return 0;
}

/* Build an R-message header into o. */
static void
reply_hdr(struct p9_out *o, uint8_t *rsp, uint32_t rspcap, uint8_t type,
          uint16_t tag)
{
    p9o_init(o, rsp, rspcap);
    p9o_hdr(o, type, tag);
}

static uint32_t
reply_error(uint8_t *rsp, uint32_t rspcap, uint16_t tag, uint32_t ecode)
{
    struct p9_out o;

    reply_hdr(&o, rsp, rspcap, P9_RLERROR, tag);
    p9o_u32(&o, ecode);
    return p9o_finish(&o);
}

uint32_t
p9srv_handle(struct p9srv *s, const uint8_t *req, uint32_t reqlen,
             uint8_t *rsp, uint32_t rspcap)
{
    struct p9_in in;
    struct p9_out o;

    p9i_init(&in, req, reqlen);
    (void)p9i_u32(&in);             /* size */
    uint8_t type = p9i_u8(&in);
    uint16_t tag = p9i_u16(&in);
    if (!in.ok)
        return reply_error(rsp, rspcap, P9_NOTAG, P9_EINVAL);

    switch (type) {
    case P9_TVERSION: {
        uint32_t msize = p9i_u32(&in);
        char ver[32];
        p9i_str(&in, ver, sizeof ver);
        if (msize > JOTUN_P9_MSIZE)
            msize = JOTUN_P9_MSIZE;
        /* A new session: drop any existing fids, closing held descriptors. */
        for (int i = 0; i < P9_MAXFID; i++)
            if (s->fids[i].used)
                release_fid(s, i);
        reply_hdr(&o, rsp, rspcap, P9_RVERSION, tag);
        p9o_u32(&o, msize);
        p9o_str(&o, "9P2000.L");
        return p9o_finish(&o);
    }
    case P9_TATTACH: {
        uint32_t fid = p9i_u32(&in);
        (void)p9i_u32(&in);         /* afid */
        char uname[64], aname[64];
        p9i_str(&in, uname, sizeof uname);
        p9i_str(&in, aname, sizeof aname);
        (void)p9i_u32(&in);         /* n_uname */
        if (!in.ok)
            return reply_error(rsp, rspcap, tag, P9_EINVAL);
        int i = alloc_fid(s, fid);
        if (i < 0)
            return reply_error(rsp, rspcap, tag, P9_ENFILE);
        if (s->be->root(s->ctx, &s->fids[i].node) != 0) {
            s->fids[i].used = 0;
            return reply_error(rsp, rspcap, tag, P9_EIO);
        }
        reply_hdr(&o, rsp, rspcap, P9_RATTACH, tag);
        put_qid(&o, &s->fids[i].node);
        return p9o_finish(&o);
    }
    case P9_TWALK: {
        uint32_t fid = p9i_u32(&in);
        uint32_t newfid = p9i_u32(&in);
        uint16_t nwname = p9i_u16(&in);
        if (nwname > P9_MAXWELEM)
            return reply_error(rsp, rspcap, tag, P9_EINVAL);
        int fi = find_fid(s, fid);
        if (fi < 0)
            return reply_error(rsp, rspcap, tag, P9_EBADF);

        /* Standard 9P2000.L Twalk does not follow symlinks; the client resolves
         * them with Treadlink when needed. */
        int (*step)(void *, const struct p9_node *, const char *,
                    struct p9_node *) = s->be->lwalk ? s->be->lwalk : s->be->walk;

        struct p9_node cur = s->fids[fi].node;
        struct p9_qid qids[P9_MAXWELEM];
        int nq = 0;
        for (int k = 0; k < nwname; k++) {
            char name[256];
            p9i_str(&in, name, sizeof name);
            if (!in.ok)
                return reply_error(rsp, rspcap, tag, P9_EINVAL);
            struct p9_node next;
            if (!cur.is_dir || step(s->ctx, &cur, name, &next) != 0)
                break;
            cur = next;
            qids[nq].type = qid_type(cur.is_dir, cur.ftype);
            qids[nq].version = 0;
            qids[nq].path = cur.qid_path;
            nq++;
        }
        /* A walk that matched no leading component at all is an error; a
         * partial walk returns the qids it managed and sets no new fid. */
        if (nwname > 0 && nq == 0)
            return reply_error(rsp, rspcap, tag, P9_ENOENT);
        if (nq == nwname) {
            int ni = alloc_fid(s, newfid);
            if (ni < 0)
                return reply_error(rsp, rspcap, tag, P9_ENFILE);
            s->fids[ni].node = cur;
            s->fids[ni].open = 0;
        }
        reply_hdr(&o, rsp, rspcap, P9_RWALK, tag);
        p9o_u16(&o, (uint16_t)nq);
        for (int k = 0; k < nq; k++)
            p9o_qid(&o, &qids[k]);
        return p9o_finish(&o);
    }
    case P9_TLOPEN: {
        uint32_t fid = p9i_u32(&in);
        uint32_t flags = p9i_u32(&in);
        if (!in.ok)
            return reply_error(rsp, rspcap, tag, P9_EINVAL);
        int fi = find_fid(s, fid);
        if (fi < 0)
            return reply_error(rsp, rspcap, tag, P9_EBADF);
        /* A special file has no contents here: the client implements devices
         * itself, and nothing of the host's is reachable through one. */
        if (s->fids[fi].node.ftype)
            return reply_error(rsp, rspcap, tag, P9_EACCES);
        int acc = (int)(flags & P9_O_ACCMODE);
        int wants_write = acc == P9_O_WRONLY || acc == P9_O_RDWR
                          || (flags & P9_O_TRUNC);
        if (wants_write && !s->be->writef)
            return reply_error(rsp, rspcap, tag, P9_EROFS);
        if ((flags & P9_O_TRUNC) && !s->fids[fi].node.is_dir) {
            if (!s->be->truncate ||
                s->be->truncate(s->ctx, &s->fids[fi].node, 0) != 0)
                return reply_error(rsp, rspcap, tag, P9_EIO);
            s->fids[fi].node.length = 0;
        }
        s->fids[fi].open = 1;
        hold_fid_fd(s, fi, wants_write);
        reply_hdr(&o, rsp, rspcap, P9_RLOPEN, tag);
        put_qid(&o, &s->fids[fi].node);
        p9o_u32(&o, 0);             /* iounit */
        return p9o_finish(&o);
    }
    case P9_TLCREATE: {
        uint32_t fid = p9i_u32(&in);
        char name[256];
        p9i_str(&in, name, sizeof name);
        (void)p9i_u32(&in);         /* flags */
        uint32_t mode = p9i_u32(&in);
        (void)p9i_u32(&in);         /* gid */
        if (!in.ok)
            return reply_error(rsp, rspcap, tag, P9_EINVAL);
        int fi = find_fid(s, fid);
        if (fi < 0)
            return reply_error(rsp, rspcap, tag, P9_EBADF);
        if (!s->be->create)
            return reply_error(rsp, rspcap, tag, P9_EROFS);
        struct p9_node nn;
        /* The creator may write the file whatever its mode (git and install
         * make 0444 files this way), so hold it open owner-writable, then set
         * the exact mode, which the host's umask may also have narrowed. */
        mode &= 0777u;
        if (s->be->create(s->ctx, &s->fids[fi].node, name,
                          s->be->chmodf ? mode | 0600u : mode, &nn) != 0)
            return reply_error(rsp, rspcap, tag, P9_EACCES);
        s->fids[fi].node = nn;
        s->fids[fi].open = 1;
        hold_fid_fd(s, fi, 1);
        if (nn.mode != mode && s->be->chmodf &&
            s->be->chmodf(s->ctx, &nn, s->fids[fi].hostfd, mode) == 0)
            s->fids[fi].node.mode = mode;
        reply_hdr(&o, rsp, rspcap, P9_RLCREATE, tag);
        put_qid(&o, &s->fids[fi].node);
        p9o_u32(&o, 0);             /* iounit */
        return p9o_finish(&o);
    }
    case P9_TMKDIR: {
        uint32_t dfid = p9i_u32(&in);
        char name[256];
        p9i_str(&in, name, sizeof name);
        uint32_t mode = p9i_u32(&in);
        (void)p9i_u32(&in);         /* gid */
        if (!in.ok)
            return reply_error(rsp, rspcap, tag, P9_EINVAL);
        int fi = find_fid(s, dfid);
        if (fi < 0)
            return reply_error(rsp, rspcap, tag, P9_EBADF);
        if (!s->be->create)
            return reply_error(rsp, rspcap, tag, P9_EROFS);
        struct p9_node nn;
        if (s->be->create(s->ctx, &s->fids[fi].node, name,
                          P9_DMDIR | (mode & 0777u), &nn) != 0)
            return reply_error(rsp, rspcap, tag, P9_EACCES);
        reply_hdr(&o, rsp, rspcap, P9_RMKDIR, tag);
        put_qid(&o, &nn);
        return p9o_finish(&o);
    }
    case P9_TREADLINK: {
        uint32_t fid = p9i_u32(&in);
        if (!in.ok)
            return reply_error(rsp, rspcap, tag, P9_EINVAL);
        int fi = find_fid(s, fid);
        if (fi < 0)
            return reply_error(rsp, rspcap, tag, P9_EBADF);
        struct p9_node *n = &s->fids[fi].node;
        if (n->ftype != P9_FT_LNK)
            return reply_error(rsp, rspcap, tag, P9_EINVAL);
        char target[4096];
        long got = s->be->readf(s->ctx, n, 0, target, sizeof target - 1);
        if (got < 0)
            return reply_error(rsp, rspcap, tag, P9_EIO);
        target[got] = '\0';
        reply_hdr(&o, rsp, rspcap, P9_RREADLINK, tag);
        p9o_str(&o, target);
        return p9o_finish(&o);
    }
    case P9_TGETATTR: {
        uint32_t fid = p9i_u32(&in);
        uint64_t mask = p9i_u64(&in);
        if (!in.ok)
            return reply_error(rsp, rspcap, tag, P9_EINVAL);
        int fi = find_fid(s, fid);
        if (fi < 0)
            return reply_error(rsp, rspcap, tag, P9_EBADF);
        struct p9_node *n = &s->fids[fi].node;
        uint64_t valid = mask & P9_GETATTR_BASIC;
        struct stat hst;            /* the mode may have changed by another fid */
        if (s->fids[fi].open && s->fids[fi].hostfd >= 0 &&
            fstat(s->fids[fi].hostfd, &hst) == 0)
            n->mode = hst.st_mode & 07777u;
        reply_hdr(&o, rsp, rspcap, P9_RGETATTR, tag);
        p9o_u64(&o, valid);
        put_qid(&o, n);
        p9o_u32(&o, node_posix_mode(n));
        p9o_u32(&o, n->uid);                /* uid */
        p9o_u32(&o, n->gid);                /* gid */
        p9o_u64(&o, 1);                     /* nlink */
        p9o_u64(&o, n->rdev);               /* rdev */
        p9o_u64(&o, n->length);             /* size */
        p9o_u64(&o, 4096);                  /* blksize */
        p9o_u64(&o, (n->length + 511) / 512); /* blocks */
        p9o_u64(&o, n->mtime);              /* atime_sec */
        p9o_u64(&o, 0);                     /* atime_nsec */
        p9o_u64(&o, n->mtime);              /* mtime_sec */
        p9o_u64(&o, 0);                     /* mtime_nsec */
        p9o_u64(&o, n->mtime);              /* ctime_sec */
        p9o_u64(&o, 0);                     /* ctime_nsec */
        p9o_u64(&o, 0);                     /* btime_sec */
        p9o_u64(&o, 0);                     /* btime_nsec */
        p9o_u64(&o, 0);                     /* gen */
        p9o_u64(&o, 0);                     /* data_version */
        return p9o_finish(&o);
    }
    case P9_TSETATTR: {
        uint32_t fid = p9i_u32(&in);
        uint32_t valid = p9i_u32(&in);
        uint32_t mode = p9i_u32(&in);
        (void)p9i_u32(&in);         /* uid */
        (void)p9i_u32(&in);         /* gid */
        uint64_t size = p9i_u64(&in);
        (void)p9i_u64(&in);         /* atime_sec */
        (void)p9i_u64(&in);         /* atime_nsec */
        (void)p9i_u64(&in);         /* mtime_sec */
        (void)p9i_u64(&in);         /* mtime_nsec */
        if (!in.ok)
            return reply_error(rsp, rspcap, tag, P9_EINVAL);
        int fi = find_fid(s, fid);
        if (fi < 0)
            return reply_error(rsp, rspcap, tag, P9_EBADF);
        if (valid & P9_SETATTR_MODE) {
            struct p9_node *n = &s->fids[fi].node;
            int hfd = s->fids[fi].open ? s->fids[fi].hostfd : -1;
            if (!s->be->chmodf)
                return reply_error(rsp, rspcap, tag, P9_EROFS);
            if (s->be->chmodf(s->ctx, n, hfd, mode & 0777u) != 0)
                return reply_error(rsp, rspcap, tag, P9_EACCES);
            n->mode = mode & 0777u;
        }
        if (valid & P9_SETATTR_SIZE) {
            if (!s->be->truncate)
                return reply_error(rsp, rspcap, tag, P9_EROFS);
            if (s->be->truncate(s->ctx, &s->fids[fi].node, size) != 0)
                return reply_error(rsp, rspcap, tag, P9_EIO);
            s->fids[fi].node.length = size;
        }
        reply_hdr(&o, rsp, rspcap, P9_RSETATTR, tag);
        return p9o_finish(&o);
    }
    case P9_TREADDIR: {
        uint32_t fid = p9i_u32(&in);
        uint64_t offset = p9i_u64(&in);
        uint32_t count = p9i_u32(&in);
        if (!in.ok)
            return reply_error(rsp, rspcap, tag, P9_EINVAL);
        int fi = find_fid(s, fid);
        if (fi < 0)
            return reply_error(rsp, rspcap, tag, P9_EBADF);
        struct p9_node *n = &s->fids[fi].node;
        if (!n->is_dir)
            return reply_error(rsp, rspcap, tag, P9_ENOTDIR);

        uint32_t room = (rspcap > 11) ? rspcap - 11 : 0;
        if (count > room)
            count = room;

        if (offset == 0 || !s->dir_valid || s->dir_fid != fid) {
            s->dirbuf_len = 0;
            if (s->be->list(s->ctx, n, dir_ser_emit, s) != 0)
                return reply_error(rsp, rspcap, tag, P9_EIO);
            s->dir_fid = fid;
            s->dir_valid = 1;
        }
        uint32_t total = s->dirbuf_len;
        uint32_t start = (offset < total) ? (uint32_t)offset : total;
        /* Emit only whole entries that fit in count bytes. */
        uint32_t end = start;
        while (end + 24 <= total) {
            uint16_t nlen = (uint16_t)(s->dirbuf[end + 22]
                                       | ((uint16_t)s->dirbuf[end + 23] << 8));
            uint32_t esz = 24u + nlen;
            if (end - start + esz > count)
                break;
            end += esz;
        }
        uint32_t send = end - start;
        reply_hdr(&o, rsp, rspcap, P9_RREADDIR, tag);
        p9o_u32(&o, send);
        p9o_bytes(&o, s->dirbuf + start, send);
        return p9o_finish(&o);
    }
    case P9_TREAD: {
        uint32_t fid = p9i_u32(&in);
        uint64_t offset = p9i_u64(&in);
        uint32_t count = p9i_u32(&in);
        int fi = find_fid(s, fid);
        if (fi < 0)
            return reply_error(rsp, rspcap, tag, P9_EBADF);
        struct p9_node *n = &s->fids[fi].node;
        if (n->is_dir)
            return reply_error(rsp, rspcap, tag, P9_EISDIR);
        if (n->ftype)
            return reply_error(rsp, rspcap, tag, P9_EACCES);

        /* Bound the reply to the buffer: header(7) + count[4] = 11 bytes. */
        uint32_t room = (rspcap > 11) ? rspcap - 11 : 0;
        if (count > room)
            count = room;

        reply_hdr(&o, rsp, rspcap, P9_RREAD, tag);
        p9o_u32(&o, 0);
        long got;
        if (s->fids[fi].hostfd >= 0) {
            ssize_t r = pread(s->fids[fi].hostfd, o.b + o.n, count,
                              (off_t)offset);
            got = r < 0 ? -1 : r;
        } else {
            got = s->be->readf(s->ctx, n, offset, o.b + o.n, count);
        }
        if (got < 0)
            return reply_error(rsp, rspcap, tag, P9_EIO);
        o.b[7] = (uint8_t)got;
        o.b[8] = (uint8_t)(got >> 8);
        o.b[9] = (uint8_t)(got >> 16);
        o.b[10] = (uint8_t)(got >> 24);
        o.n += (uint32_t)got;
        return p9o_finish(&o);
    }
    case P9_TCLUNK: {
        uint32_t fid = p9i_u32(&in);
        int fi = find_fid(s, fid);
        if (fi >= 0)
            release_fid(s, fi);
        if (s->dir_valid && s->dir_fid == fid)
            s->dir_valid = 0;           /* its cached listing is now stale */
        reply_hdr(&o, rsp, rspcap, P9_RCLUNK, tag);
        return p9o_finish(&o);
    }
    case P9_TWRITE: {
        uint32_t fid = p9i_u32(&in);
        uint64_t offset = p9i_u64(&in);
        uint32_t count = p9i_u32(&in);
        if (!in.ok || in.p + count > in.len)
            return reply_error(rsp, rspcap, tag, P9_EINVAL);
        const uint8_t *data = in.b + in.p;      /* the payload follows count */
        int fi = find_fid(s, fid);
        if (fi < 0)
            return reply_error(rsp, rspcap, tag, P9_EBADF);
        if (!s->be->writef)
            return reply_error(rsp, rspcap, tag, P9_EROFS);
        long wrote;
        if (s->fids[fi].hostfd >= 0) {
            ssize_t w = pwrite(s->fids[fi].hostfd, data, count, (off_t)offset);
            wrote = w < 0 ? -1 : w;
        } else {
            wrote = s->be->writef(s->ctx, &s->fids[fi].node, offset, data, count);
        }
        if (wrote < 0)
            return reply_error(rsp, rspcap, tag, P9_EIO);
        if (offset + (uint64_t)wrote > s->fids[fi].node.length)
            s->fids[fi].node.length = offset + (uint64_t)wrote;
        reply_hdr(&o, rsp, rspcap, P9_RWRITE, tag);
        p9o_u32(&o, (uint32_t)wrote);
        return p9o_finish(&o);
    }
    case P9_TREMOVE: {
        uint32_t fid = p9i_u32(&in);
        int fi = find_fid(s, fid);
        if (fi < 0)
            return reply_error(rsp, rspcap, tag, P9_EBADF);
        int rc = s->be->removef ? s->be->removef(s->ctx, &s->fids[fi].node) : -1;
        release_fid(s, fi);
        if (s->dir_valid && s->dir_fid == fid)
            s->dir_valid = 0;
        if (rc != 0)
            return reply_error(rsp, rspcap, tag, P9_EACCES);
        reply_hdr(&o, rsp, rspcap, P9_RREMOVE, tag);
        return p9o_finish(&o);
    }
    case P9_TRENAMEAT: {
        uint32_t olddirfid = p9i_u32(&in);
        char oldname[256], newname[256];
        p9i_str(&in, oldname, sizeof oldname);
        uint32_t newdirfid = p9i_u32(&in);
        p9i_str(&in, newname, sizeof newname);
        if (!in.ok)
            return reply_error(rsp, rspcap, tag, P9_EINVAL);
        int oi = find_fid(s, olddirfid);
        int ni = find_fid(s, newdirfid);
        if (oi < 0 || ni < 0)
            return reply_error(rsp, rspcap, tag, P9_EBADF);
        if (!s->be->renamef)
            return reply_error(rsp, rspcap, tag, P9_EROFS);
        if (s->be->renamef(s->ctx, &s->fids[oi].node, oldname,
                           &s->fids[ni].node, newname) != 0)
            return reply_error(rsp, rspcap, tag, P9_EXDEV);
        s->dir_valid = 0;           /* a listing may have changed */
        reply_hdr(&o, rsp, rspcap, P9_RRENAMEAT, tag);
        return p9o_finish(&o);
    }
    default:
        return reply_error(rsp, rspcap, tag, P9_EOPNOTSUPP);
    }
}
