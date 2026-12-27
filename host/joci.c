/* joci.c : import Docker and OCI images into a smolvfs depot as an imageset.
 *
 * "import" reads an OCI image layout directory. "pull" (below, later in this
 * file) fetches the same blobs from a registry into a cache directory laid
 * out like an OCI layout, then shares this code path. Layer bytes are checked
 * against their manifest digest and against the config's diff_id chain;
 * unpacked layers are merged in memory, so an archive path can never reach
 * the host filesystem.
 */

#define _POSIX_C_SOURCE 200809L
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <strings.h>
#include <termios.h>
#include <unistd.h>

#include <curl/curl.h>
#include <zstd.h>

#include "cas.h"
#include "cas-imageset.h"
#include "cas-tree.h"
#include "json.h"
#include "sha256.h"
#include "third_party/miniz.h"

static const char *progname = "joci";

#define JOCI_MAX_BLOB_JSON (4u << 20)     /* manifest, config, index cap */
#define JOCI_MAX_LAYERS 128
#define JOCI_MAX_PATHS 200000
#define JOCI_MAX_UNPACKED (8ull << 30)    /* per image, all arches */
#define JOCI_MAX_FILE (1ull << 30)        /* one unpacked file, held in RAM */
#define JOCI_MAX_PAX (16u << 20)
#define JOCI_IMPORTER "joci/1"

#if defined(__aarch64__) || defined(__arm64__)
#define HOST_ARCH_TOKEN "aarch64"
#elif defined(__x86_64__)
#define HOST_ARCH_TOKEN "x86_64"
#elif defined(__riscv)
#define HOST_ARCH_TOKEN "riscv64"
#else
#define HOST_ARCH_TOKEN "unknown"
#endif

static int die(const char *msg)
{
    fprintf(stderr, "%s: %s\n", progname, msg);
    return -1;
}

/****************************************************************
 * Small helpers
 ****************************************************************/

struct sbuf {
    char *buf;
    size_t len, cap;
};

static int
sb_grow(struct sbuf *sb, size_t need)
{
    if (sb->len + need + 1 <= sb->cap)
        return 0;
    size_t cap = sb->cap ? sb->cap : 64;
    while (cap < sb->len + need + 1)
        cap *= 2;
    char *buf = realloc(sb->buf, cap);
    if (!buf)
        return -1;
    sb->buf = buf;
    sb->cap = cap;
    return 0;
}

static int
sb_putn(struct sbuf *sb, const char *s, size_t n)
{
    if (sb_grow(sb, n) != 0)
        return -1;
    memcpy(sb->buf + sb->len, s, n);
    sb->len += n;
    sb->buf[sb->len] = '\0';
    return 0;
}

static int
sb_puts(struct sbuf *sb, const char *s)
{
    return sb_putn(sb, s, strlen(s));
}

/* Run-configuration escaping: backslash, newline and carriage return. */
static int
sb_put_escaped(struct sbuf *sb, const char *s)
{
    for (; *s; s++) {
        const char *rep = NULL;
        switch (*s) {
        case '\\': rep = "\\\\"; break;
        case '\n': rep = "\\n"; break;
        case '\r': rep = "\\r"; break;
        default: break;
        }
        if (rep) {
            if (sb_puts(sb, rep) != 0)
                return -1;
        } else if (sb_putn(sb, s, 1) != 0) {
            return -1;
        }
    }
    return 0;
}

static char *
xstrdup(const char *s)
{
    size_t n = strlen(s) + 1;
    char *p = malloc(n);
    if (p)
        memcpy(p, s, n);
    return p;
}

static char *
xstrndup(const char *s, size_t n)
{
    char *p = malloc(n + 1);
    if (!p)
        return NULL;
    memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

static int
hexval(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

/* Parse "sha256:<64 hex>" into lowercase hex. */
static int
parse_digest(const char *s, char out[CAS_HASH_HEX + 1])
{
    static const char hexd[] = "0123456789abcdef";

    if (!s || strncmp(s, "sha256:", 7) != 0)
        return -1;
    s += 7;
    if (strlen(s) != CAS_HASH_HEX)
        return -1;
    for (size_t i = 0; i < CAS_HASH_HEX; i++) {
        int v = hexval(s[i]);
        if (v < 0)
            return -1;
        out[i] = hexd[v];
    }
    out[CAS_HASH_HEX] = '\0';
    return 0;
}

/* Single-line imageset field text: no embedded newline can be represented. */
static void
sanitize_line(char *dst, size_t cap, const char *src)
{
    size_t n = 0;
    if (!src)
        src = "";
    while (src[n] && n + 1 < cap) {
        char c = src[n];
        dst[n] = (c == '\n' || c == '\r') ? '?' : c;
        n++;
    }
    dst[n] = '\0';
}

static unsigned char *
read_file_cap(const char *path, size_t max, size_t *out_len)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long n = ftell(f);
    if (n < 0 || (size_t)n > max) {
        fclose(f);
        return NULL;
    }
    rewind(f);
    unsigned char *buf = malloc((size_t)n + 1);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    if (n > 0 && fread(buf, 1, (size_t)n, f) != (size_t)n) {
        free(buf);
        fclose(f);
        return NULL;
    }
    fclose(f);
    buf[n] = '\0';
    *out_len = (size_t)n;
    return buf;
}

static const char *g_blobdir;   /* directory holding blobs/sha256/<hex> */

static int
blob_path(char *dst, size_t cap, const char *digest)
{
    int n = snprintf(dst, cap, "%s/blobs/sha256/%s", g_blobdir, digest);
    return (n < 0 || (size_t)n >= cap) ? -1 : 0;
}

/* Read and digest-verify a blob as a JSON document. */
static struct json *
load_blob_json(const char *digest, const char *what)
{
    char path[4096];
    char actual[65];
    size_t len = 0;
    unsigned char *data;
    struct json *j;

    if (blob_path(path, sizeof path, digest) != 0) {
        fprintf(stderr, "%s: blob path too long\n", progname);
        return NULL;
    }
    data = read_file_cap(path, JOCI_MAX_BLOB_JSON, &len);
    if (!data) {
        fprintf(stderr, "%s: cannot read %s blob %s\n", progname, what,
                digest);
        return NULL;
    }
    sha256_hex(data, len, actual);
    if (strcmp(actual, digest) != 0) {
        fprintf(stderr, "%s: %s blob %s does not match its digest\n",
                progname, what, digest);
        free(data);
        return NULL;
    }
    j = json_parse(data, len);
    free(data);
    if (!j)
        fprintf(stderr, "%s: %s blob %s is not valid JSON\n", progname,
                what, digest);
    return j;
}

/****************************************************************
 * Layer streams: plain tar or gzip, hashing both forms as they pass
 ****************************************************************/

static uint32_t crc_table[256];
static int crc_table_done;

static uint32_t
crc32_update(uint32_t crc, const unsigned char *p, size_t n)
{
    if (!crc_table_done) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++)
                c = (c & 1) ? 0xedb88320u ^ (c >> 1) : c >> 1;
            crc_table[i] = c;
        }
        crc_table_done = 1;
    }
    crc ^= 0xffffffffu;
    for (size_t i = 0; i < n; i++)
        crc = crc_table[(crc ^ p[i]) & 0xff] ^ (crc >> 8);
    return crc ^ 0xffffffffu;
}

enum stream_kind {
    STREAM_RAW,
    STREAM_GZIP,
    STREAM_ZSTD,
};

struct stream {
    FILE *f;
    enum stream_kind kind;
    struct sha256_ctx comp_sha, diff_sha;
    uint64_t comp_bytes, out_bytes;

    /* gzip state */
    tinfl_decompressor *dec;
    unsigned char inbuf[65536];
    size_t in_len, in_pos;
    int in_eof;
    unsigned char outbuf[65536];
    size_t out_len, out_pos;
    unsigned char dict[TINFL_LZ_DICT_SIZE];
    size_t dict_ofs;
    int gz_done, gz_err, trailer_checked;
    uint32_t crc;

    /* zstd state */
    ZSTD_DCtx *zdec;
    int z_done, z_err, z_in_frame, z_saw_frame;
};

static int
raw_fill(struct stream *st)
{
    size_t n;

    if (st->in_pos < st->in_len)
        return 1;
    if (st->in_eof)
        return 0;
    n = fread(st->inbuf, 1, sizeof st->inbuf, st->f);
    if (n == 0) {
        if (ferror(st->f))
            return -1;
        st->in_eof = 1;
        return 0;
    }
    sha256_update(&st->comp_sha, st->inbuf, n);
    st->comp_bytes += n;
    st->in_len = n;
    st->in_pos = 0;
    return 1;
}

static int
raw_getc(struct stream *st)
{
    int r = raw_fill(st);
    if (r <= 0)
        return -1;
    return st->inbuf[st->in_pos++];
}

static int
gz_parse_header(struct stream *st)
{
    int id1 = raw_getc(st), id2 = raw_getc(st), cm = raw_getc(st);
    int flg = raw_getc(st);

    if (id1 != 0x1f || id2 != 0x8b || cm != 8 || flg < 0 || (flg & 0xe0))
        return -1;
    for (int i = 0; i < 6; i++) /* MTIME(4), XFL, OS */
        if (raw_getc(st) < 0)
            return -1;
    if (flg & 0x04) {           /* FEXTRA */
        int lo = raw_getc(st), hi = raw_getc(st);
        if (lo < 0 || hi < 0)
            return -1;
        unsigned xlen = (unsigned)lo | ((unsigned)hi << 8);
        while (xlen-- > 0)
            if (raw_getc(st) < 0)
                return -1;
    }
    if ((flg & 0x08) || (flg & 0x10)) { /* FNAME, FCOMMENT */
        int c;
        do {
            c = raw_getc(st);
            if (c < 0)
                return -1;
        } while (c != 0);
    }
    if (flg & 0x02) {           /* FHCRC */
        if (raw_getc(st) < 0 || raw_getc(st) < 0)
            return -1;
    }
    tinfl_init(st->dec);
    return 0;
}

static int
stream_open(struct stream *st, FILE *f, enum stream_kind kind)
{
    memset(st, 0, sizeof *st);
    st->f = f;
    st->kind = kind;
    sha256_init(&st->comp_sha);
    sha256_init(&st->diff_sha);
    if (kind == STREAM_RAW)
        return 0;
    if (kind == STREAM_GZIP) {
        st->dec = tinfl_decompressor_alloc();
        if (!st->dec)
            return -1;
        if (gz_parse_header(st) != 0)
            return -1;
        return 0;
    }
    if (kind == STREAM_ZSTD) {
        st->zdec = ZSTD_createDCtx();
        if (!st->zdec)
            return -1;
        return 0;
    }
    return -1;
}

static void
stream_close(struct stream *st)
{
    if (st->dec)
        tinfl_decompressor_free(st->dec);
    st->dec = NULL;
    if (st->zdec)
        ZSTD_freeDCtx(st->zdec);
    st->zdec = NULL;
}

/* Fill the gzip output buffer. Returns 1 if data is available, 0 at the end
 * of the deflate stream, -1 on error. */
static int
gz_fill_out(struct stream *st)
{
    int guard = 0;

    if (st->out_pos < st->out_len)
        return 1;
    if (st->gz_done)
        return 0;
    if (st->gz_err)
        return -1;

    for (;;) {
        size_t avail_in, consumed, produced;
        tinfl_status status;
        int r;

        if (++guard > 100000) {
            st->gz_err = 1;
            return -1;
        }
        r = raw_fill(st);
        if (r < 0) {
            st->gz_err = 1;
            return -1;
        }
        if (r == 0 && st->in_pos >= st->in_len) {
            st->gz_err = 1;    /* EOF before the deflate stream ended */
            return -1;
        }
        avail_in = st->in_len - st->in_pos;
        consumed = avail_in;
        produced = TINFL_LZ_DICT_SIZE - st->dict_ofs;
        status = tinfl_decompress(st->dec, st->inbuf + st->in_pos,
                                  &consumed, st->dict,
                                  st->dict + st->dict_ofs, &produced,
                                  st->in_eof ? 0
                                             : TINFL_FLAG_HAS_MORE_INPUT);
        st->in_pos += consumed;
        if (produced > 0) {
            /* Copy out of the wrapping dictionary before the next call
             * overwrites it. */
            memcpy(st->outbuf, st->dict + st->dict_ofs, produced);
            sha256_update(&st->diff_sha, st->outbuf, produced);
            st->crc = crc32_update(st->crc, st->outbuf, produced);
            st->out_bytes += produced;
            st->out_len = produced;
            st->out_pos = 0;
            st->dict_ofs = (st->dict_ofs + produced) &
                           (TINFL_LZ_DICT_SIZE - 1);
        }
        if (status < 0) {
            st->gz_err = 1;
            return -1;
        }
        if (status == TINFL_STATUS_DONE) {
            st->gz_done = 1;
            return produced > 0 ? 1 : 0;
        }
        if (produced > 0)
            return 1;
        if (status == TINFL_STATUS_HAS_MORE_OUTPUT) {
            st->gz_err = 1;    /* cannot happen with a fresh empty buffer */
            return -1;
        }
        /* NEEDS_MORE_INPUT: loop to refill. */
    }
}

static int
gz_check_trailer(struct stream *st)
{
    uint32_t want_crc = 0, want_size;
    unsigned char tr[8];

    if (st->trailer_checked)
        return 0;
    st->trailer_checked = 1;
    for (int i = 0; i < 8; i++) {
        int c = raw_getc(st);
        if (c < 0)
            return -1;
        tr[i] = (unsigned char)c;
    }
    for (int i = 0; i < 4; i++) {
        want_crc |= (uint32_t)tr[i] << (8 * i);
        want_size = 0;
    }
    want_size = (uint32_t)tr[4] | ((uint32_t)tr[5] << 8) |
                ((uint32_t)tr[6] << 16) | ((uint32_t)tr[7] << 24);
    if (want_crc != st->crc)
        return -1;
    if (want_size != (uint32_t)(st->out_bytes & 0xffffffffu))
        return -1;
    if (raw_getc(st) >= 0)
        return -1;              /* trailing data after the one gzip member */
    return 0;
}

/* Fill the zstd output buffer. Returns 1 if data is available, 0 at EOF,
 * -1 on error. Concatenated zstd frames are accepted (as used by zstd:chunked
 * layers); an empty stream or EOF mid-frame is an error. */
static int
zstd_fill_out(struct stream *st)
{
    if (st->out_pos < st->out_len)
        return 1;
    if (st->z_done)
        return 0;
    if (st->z_err)
        return -1;

    for (;;) {
        int r = raw_fill(st);
        if (r < 0) {
            st->z_err = 1;
            return -1;
        }
        if (r == 0 && st->in_pos >= st->in_len) {
            if (st->z_in_frame || !st->z_saw_frame) {
                st->z_err = 1;
                return -1;
            }
            st->z_done = 1;
            return 0;
        }
        ZSTD_inBuffer in = { st->inbuf, st->in_len, st->in_pos };
        ZSTD_outBuffer out = { st->outbuf, sizeof st->outbuf, 0 };
        size_t ret = ZSTD_decompressStream(st->zdec, &out, &in);
        st->in_pos = in.pos;
        if (ZSTD_isError(ret)) {
            st->z_err = 1;
            return -1;
        }
        st->z_saw_frame = 1;
        st->z_in_frame = (ret != 0);
        if (out.pos > 0) {
            sha256_update(&st->diff_sha, st->outbuf, out.pos);
            st->out_bytes += out.pos;
            st->out_len = out.pos;
            st->out_pos = 0;
            return 1;
        }
    }
}

/* Returns bytes read (0 at EOF) or -1 on error. */
static long
stream_read_some(struct stream *st, unsigned char *buf, size_t cap)
{
    if (st->kind == STREAM_RAW) {
        size_t n = fread(buf, 1, cap, st->f);
        if (n > 0) {
            sha256_update(&st->comp_sha, buf, n);
            sha256_update(&st->diff_sha, buf, n);
            st->comp_bytes += n;
            st->out_bytes += n;
            return (long)n;
        }
        return ferror(st->f) ? -1 : 0;
    }

    if (st->out_pos >= st->out_len) {
        int r = (st->kind == STREAM_GZIP) ? gz_fill_out(st)
                                          : zstd_fill_out(st);
        if (r < 0)
            return -1;
        if (r == 0) {
            if (st->kind == STREAM_GZIP && gz_check_trailer(st) != 0)
                return -1;
            return 0;
        }
    }
    size_t avail = st->out_len - st->out_pos;
    if (avail > cap)
        avail = cap;
    memcpy(buf, st->outbuf + st->out_pos, avail);
    st->out_pos += avail;
    return (long)avail;
}

static int
stream_read_exact(struct stream *st, unsigned char *buf, size_t n)
{
    size_t got = 0;
    while (got < n) {
        long r = stream_read_some(st, buf + got, n - got);
        if (r <= 0)
            return -1;
        got += (size_t)r;
    }
    return 0;
}

/* Read up to n bytes; returns the count (short only at EOF) or -1. */
static long
stream_read_upto(struct stream *st, unsigned char *buf, size_t n)

{
    size_t got = 0;
    while (got < n) {
        long r = stream_read_some(st, buf + got, n - got);
        if (r < 0)
            return -1;
        if (r == 0)
            break;
        got += (size_t)r;
    }
    return (long)got;
}

static int
stream_skip(struct stream *st, uint64_t n)
{
    unsigned char buf[8192];
    while (n > 0) {
        size_t want = n > sizeof buf ? sizeof buf : (size_t)n;
        if (stream_read_exact(st, buf, want) != 0)
            return -1;
        n -= want;
    }
    return 0;
}

/* Drain to EOF, then report both digests. */
static int
stream_finish(struct stream *st, char comp_hex[65], char diff_hex[65])
{
    unsigned char buf[8192];
    unsigned char digest[32];
    static const char hexd[] = "0123456789abcdef";

    for (;;) {
        long r = stream_read_some(st, buf, sizeof buf);
        if (r < 0)
            return -1;
        if (r == 0)
            break;
    }
    sha256_final(&st->comp_sha, digest);
    for (int i = 0; i < 32; i++) {
        comp_hex[2 * i] = hexd[digest[i] >> 4];
        comp_hex[2 * i + 1] = hexd[digest[i] & 15];
    }
    comp_hex[64] = '\0';
    sha256_final(&st->diff_sha, digest);
    for (int i = 0; i < 32; i++) {
        diff_hex[2 * i] = hexd[digest[i] >> 4];
        diff_hex[2 * i + 1] = hexd[digest[i] & 15];
    }
    diff_hex[64] = '\0';
    return 0;
}

/****************************************************************
 * Tar reader
 ****************************************************************/

struct tarent {
    char *name;
    char *linkname;
    uint64_t size;
    unsigned mode, uid, gid, devmajor, devminor;
    int type;
    int xattrs;
};

struct tarreader {
    struct stream *s;
    struct node *root;
    char *pname, *plink;
    uint64_t psize;
    int have_psize, pxattrs, ended;
};

static void
tarent_clear(struct tarent *e)
{
    free(e->name);
    free(e->linkname);
    memset(e, 0, sizeof *e);
}

static int
parse_octal(const unsigned char *f, size_t len, uint64_t *out)
{
    size_t i = 0;
    uint64_t v = 0;
    int any = 0;

    if (len > 0 && (f[0] & 0x80)) {         /* base-256, GNU */
        for (i = 0; i < len; i++) {
            unsigned char c = f[i];
            if (i == 0)
                c &= 0x7f;
            if (v > (UINT64_MAX >> 8))
                return -1;
            v = (v << 8) | c;
        }
        *out = v;
        return 0;
    }
    while (i < len && (f[i] == ' ' || f[i] == '\0'))
        i++;
    for (; i < len; i++) {
        unsigned char c = f[i];
        if (c == '\0' || c == ' ')
            break;
        if (c < '0' || c > '7')
            return -1;
        if (v > (UINT64_MAX - 7) / 8)
            return -1;
        v = v * 8 + (uint64_t)(c - '0');
        any = 1;
    }
    (void)any;
    *out = v;
    return 0;
}

static char *
strndup_field(const unsigned char *f, size_t len)
{
    size_t n = 0;
    while (n < len && f[n] != '\0')
        n++;
    return xstrndup((const char *)f, n);
}

static int
tar_skip_data(struct tarreader *tr, uint64_t size)
{
    uint64_t pad = (512 - (size % 512)) % 512;
    if (stream_skip(tr->s, size) != 0)
        return -1;
    if (pad && stream_skip(tr->s, pad) != 0)
        return -1;
    return 0;
}

static unsigned char *
tar_read_data(struct tarreader *tr, uint64_t size, size_t max)
{
    unsigned char *buf;
    if (size > max)
        return NULL;
    buf = malloc((size_t)size + 1);
    if (!buf)
        return NULL;
    if (size > 0 && stream_read_exact(tr->s, buf, (size_t)size) != 0) {
        free(buf);
        return NULL;
    }
    buf[size] = '\0';
    uint64_t pad = (512 - (size % 512)) % 512;
    if (pad && stream_skip(tr->s, pad) != 0) {
        free(buf);
        return NULL;
    }
    return buf;
}

/* Parse pax records into the pending slot. */
static int
pax_apply(struct tarreader *tr, const unsigned char *data, size_t len,
          int global)
{
    size_t off = 0;

    while (off < len) {
        size_t sp = off, rlen = 0;
        int ndigits = 0;
        while (sp < len && data[sp] >= '0' && data[sp] <= '9') {
            rlen = rlen * 10 + (size_t)(data[sp] - '0');
            sp++;
            ndigits++;
            if (ndigits > 10)
                return -1;
        }
        if (ndigits == 0 || sp >= len || data[sp] != ' ' || rlen == 0 ||
            off + rlen > len)
            return -1;
        const unsigned char *rec = data + off + ndigits + 1;
        size_t reclen = rlen - (size_t)(ndigits + 1);
        if (reclen > 0 && rec[reclen - 1] == '\n')
            reclen--;
        const unsigned char *eq = memchr(rec, '=', reclen);
        if (!eq)
            return -1;
        size_t klen = (size_t)(eq - rec);
        const unsigned char *val = eq + 1;
        size_t vlen = reclen - klen - 1;

        if (memchr(val, '\0', vlen) != NULL)
            return -1;
        if (!global && klen == 4 && memcmp(rec, "path", 4) == 0) {
            free(tr->pname);
            tr->pname = xstrndup((const char *)val, vlen);
            if (!tr->pname)
                return -1;
        } else if (!global && klen == 8 && memcmp(rec, "linkpath", 8) == 0) {
            free(tr->plink);
            tr->plink = xstrndup((const char *)val, vlen);
            if (!tr->plink)
                return -1;
        } else if (!global && klen == 4 && memcmp(rec, "size", 4) == 0) {
            uint64_t v = 0;
            for (size_t i = 0; i < vlen; i++) {
                if (val[i] < '0' || val[i] > '9')
                    return -1;
                v = v * 10 + (uint64_t)(val[i] - '0');
            }
            tr->psize = v;
            tr->have_psize = 1;
        } else if (klen >= 13 && memcmp(rec, "SCHILY.xattr.", 13) == 0) {
            tr->pxattrs++;
        } else if (klen >= 10 && memcmp(rec, "GNU.sparse", 10) == 0) {
            return -1;
        }
        off += rlen;
    }
    return 0;
}

/* Returns 1 with *e filled, 0 at the end of the archive, -1 on error. */
static int
tar_next(struct tarreader *tr, struct tarent *e)
{
    unsigned char hdr[512];
    int zero_blocks = 0;

    memset(e, 0, sizeof *e);
    if (tr->ended)
        return 0;

    for (;;) {
        long n = stream_read_upto(tr->s, hdr, sizeof hdr);
        if (n < 0)
            return -1;
        if (n == 0) {           /* clean EOF at a header boundary */
            tr->ended = 1;
            return 0;
        }
        if (n != 512)
            return -1;

        int allzero = 1;
        for (int i = 0; i < 512; i++)
            if (hdr[i]) { allzero = 0; break; }
        if (allzero) {
            if (++zero_blocks >= 2) {
                tr->ended = 1;
                return 0;
            }
            continue;
        }
        zero_blocks = 0;

        /* Checksum. */
        uint64_t stored, sum = 0;
        if (parse_octal(hdr + 148, 8, &stored) != 0)
            return -1;
        for (int i = 0; i < 512; i++)
            sum += (i >= 148 && i < 156) ? ' ' : hdr[i];
        if (sum != stored)
            return -1;

        uint64_t size, mode, uid, gid, maj, min_;
        if (parse_octal(hdr + 100, 8, &mode) != 0 ||
            parse_octal(hdr + 108, 8, &uid) != 0 ||
            parse_octal(hdr + 116, 8, &gid) != 0 ||
            parse_octal(hdr + 124, 12, &size) != 0 ||
            parse_octal(hdr + 329, 8, &maj) != 0 ||
            parse_octal(hdr + 337, 8, &min_) != 0)
            return -1;

        int type = hdr[156];
        int is_ustar = memcmp(hdr + 257, "ustar", 5) == 0;
        char *name = strndup_field(hdr, 100);
        if (!name)
            return -1;
        if (is_ustar && hdr[345] != '\0') {
            char *prefix = strndup_field(hdr + 345, 155);
            if (!prefix) {
                free(name);
                return -1;
            }
            struct sbuf sb = { 0 };
            if (sb_puts(&sb, prefix) != 0 || sb_puts(&sb, "/") != 0 ||
                sb_puts(&sb, name) != 0) {
                free(prefix);
                free(name);
                free(sb.buf);
                return -1;
            }
            free(prefix);
            free(name);
            name = sb.buf;
        }
        char *linkname = strndup_field(hdr + 157, 100);
        if (!linkname) {
            free(name);
            return -1;
        }

        if (type == 'x' || type == 'g') {
            unsigned char *data =
                tar_read_data(tr, size, JOCI_MAX_PAX);
            int rc = data ? pax_apply(tr, data, (size_t)size,
                                      type == 'g')
                          : -1;
            free(data);
            free(name);
            free(linkname);
            if (rc != 0)
                return -1;
            if (type == 'g') {
                free(tr->pname); tr->pname = NULL;
                free(tr->plink); tr->plink = NULL;
                tr->have_psize = 0;
            }
            continue;
        }
        if (type == 'L' || type == 'K') {
            unsigned char *data = tar_read_data(tr, size, 1u << 20);
            if (!data) {
                free(name);
                free(linkname);
                return -1;
            }
            if (type == 'L') {
                free(tr->pname);
                tr->pname = (char *)data;
            } else {
                free(tr->plink);
                tr->plink = (char *)data;
            }
            free(name);
            free(linkname);
            continue;
        }

        e->name = tr->pname ? tr->pname : name;
        if (tr->pname)
            free(name);
        tr->pname = NULL;
        e->linkname = tr->plink ? tr->plink : linkname;
        if (tr->plink)
            free(linkname);
        tr->plink = NULL;
        e->size = tr->have_psize ? tr->psize : size;
        tr->have_psize = 0;
        e->mode = (unsigned)mode;
        e->uid = (unsigned)uid;
        e->gid = (unsigned)gid;
        e->devmajor = (unsigned)maj;
        e->devminor = (unsigned)min_;
        e->type = type;
        e->xattrs = tr->pxattrs;
        tr->pxattrs = 0;
        return 1;
    }
}

/****************************************************************
 * Flattened tree
 ****************************************************************/

struct node {
    char *name;
    unsigned mode;              /* type bits plus low permission bits */
    unsigned uid, gid;          /* owner ids from the tar entry */
    char hash[CAS_HASH_HEX + 1];
    long layer;
    struct node **children;
    size_t nch, cap;
};

struct stats {
    uint64_t entries, files, dirs, links, hardlinks, devices, fifos;
    uint64_t whiteouts, opaque, xattrs, suid_dropped, nonroot;
    uint64_t longpaths, unpacked, paths;
};

static struct cas *g_store;
static struct cas_tree *g_ct;
static struct stats g_stats;
static long g_layer;

static int
valid_utf8(const unsigned char *s, size_t n)
{
    size_t i = 0;
    while (i < n) {
        unsigned char c = s[i];
        uint32_t cp;
        size_t extra;
        if (c < 0x80) { i++; continue; }
        if ((c & 0xe0) == 0xc0) { cp = c & 0x1f; extra = 1; if (cp < 2) return 0; }
        else if ((c & 0xf0) == 0xe0) { cp = c & 0x0f; extra = 2; }
        else if ((c & 0xf8) == 0xf0) { cp = c & 0x07; extra = 3; }
        else return 0;
        if (i + extra >= n)
            return 0;
        for (size_t k = 1; k <= extra; k++) {
            unsigned char cc = s[i + k];
            if ((cc & 0xc0) != 0x80)
                return 0;
            cp = (cp << 6) | (cc & 0x3f);
        }
        if (extra == 2 && cp < 0x800)
            return 0;
        if (extra == 3 && cp < 0x10000)
            return 0;
        if (cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff))
            return 0;
        i += extra + 1;
    }
    return 1;
}

static unsigned
node_type(const struct node *n)
{
    return n->mode & CAS_TREE_S_IFMT;
}

static struct node *
node_new(const char *name, unsigned mode, long layer)
{
    struct node *n = calloc(1, sizeof *n);
    if (!n)
        return NULL;
    n->name = xstrdup(name);
    if (!n->name) {
        free(n);
        return NULL;
    }
    n->mode = mode;
    n->layer = layer;
    return n;
}

static void
free_subtree(struct node *n)
{
    if (!n)
        return;
    for (size_t i = 0; i < n->nch; i++)
        free_subtree(n->children[i]);
    free(n->children);
    free(n->name);
    free(n);
}

static int
node_attach(struct node *parent, struct node *child)
{
    if (parent->nch == parent->cap) {
        size_t cap = parent->cap ? parent->cap * 2 : 8;
        struct node **ch = realloc(parent->children, cap * sizeof *ch);
        if (!ch)
            return -1;
        parent->children = ch;
        parent->cap = cap;
    }
    parent->children[parent->nch++] = child;
    return 0;
}

static struct node *
find_child(struct node *parent, const char *name)
{
    for (size_t i = 0; i < parent->nch; i++)
        if (strcmp(parent->children[i]->name, name) == 0)
            return parent->children[i];
    return NULL;
}

static int
remove_child(struct node *parent, const char *name)
{
    for (size_t i = 0; i < parent->nch; i++) {
        if (strcmp(parent->children[i]->name, name) == 0) {
            free_subtree(parent->children[i]);
            memmove(&parent->children[i], &parent->children[i + 1],
                    (parent->nch - i - 1) * sizeof *parent->children);
            parent->nch--;
            return 1;
        }
    }
    return 0;
}

/* Replace the named child with a fresh leaf or directory node. */
static struct node *
replace_child(struct node *parent, const char *name, unsigned mode)
{
    remove_child(parent, name);
    struct node *n = node_new(name, mode, g_layer);
    if (!n)
        return NULL;
    if (node_attach(parent, n) != 0) {
        free_subtree(n);
        return NULL;
    }
    return n;
}

/****************************************************************
 * Path handling
 ****************************************************************/

struct strlist {
    char **v;
    size_t n, cap;
};

static int
sl_push(struct strlist *sl, const char *s, size_t len)
{
    if (sl->n == sl->cap) {
        size_t cap = sl->cap ? sl->cap * 2 : 8;
        char **v = realloc(sl->v, cap * sizeof *v);
        if (!v)
            return -1;
        sl->v = v;
        sl->cap = cap;
    }
    sl->v[sl->n] = xstrndup(s, len);
    if (!sl->v[sl->n])
        return -1;
    sl->n++;
    return 0;
}

static void
sl_free(struct strlist *sl)
{
    for (size_t i = 0; i < sl->n; i++)
        free(sl->v[i]);
    free(sl->v);
    memset(sl, 0, sizeof *sl);
}

static void
sl_pop(struct strlist *sl)
{
    if (sl->n) {
        free(sl->v[--sl->n]);
    }
}

static int
sl_split(struct strlist *sl, const char *path)
{
    const char *p = path;
    while (*p) {
        while (*p == '/')
            p++;
        if (!*p)
            break;
        const char *start = p;
        while (*p && *p != '/')
            p++;
        if (sl_push(sl, start, (size_t)(p - start)) != 0)
            return -1;
    }
    return 0;
}

static char *
sl_join(const struct strlist *sl)
{
    struct sbuf sb = { 0 };
    for (size_t i = 0; i < sl->n; i++) {
        if (i && sb_puts(&sb, "/") != 0)
            goto fail;
        if (sb_puts(&sb, sl->v[i]) != 0)
            goto fail;
    }
    if (!sb.buf)
        return xstrdup("");
    return sb.buf;
fail:
    free(sb.buf);
    return NULL;
}

/* Normalize an archive-relative path. ".." is an error, as the design
 * requires: entries must stay inside the image. */
static char *
normalize_rel(const char *raw)
{
    struct strlist in = { 0 }, out = { 0 };
    char *r = NULL;

    if (sl_split(&in, raw) != 0)
        goto done;
    if (in.n > 1024)
        goto done;
    for (size_t i = 0; i < in.n; i++) {
        const char *c = in.v[i];
        if (strcmp(c, ".") == 0)
            continue;
        if (strcmp(c, "..") == 0)
            goto done;
        if (strlen(c) > CAS_TREE_NAME_MAX)
            goto done;
        if (sl_push(&out, c, strlen(c)) != 0)
            goto done;
    }
    r = sl_join(&out);
done:
    sl_free(&in);
    sl_free(&out);
    return r;
}

/* Normalize an absolute-under-root path the way symlink resolution does:
 * ".." pops, clamped at the root. */
static char *
normalize_abs(const char *raw)
{
    struct strlist in = { 0 }, out = { 0 };
    char *r = NULL;

    if (sl_split(&in, raw) != 0)
        goto done;
    for (size_t i = 0; i < in.n; i++) {
        const char *c = in.v[i];
        if (strcmp(c, ".") == 0)
            continue;
        if (strcmp(c, "..") == 0) {
            sl_pop(&out);
            continue;
        }
        if (sl_push(&out, c, strlen(c)) != 0)
            goto done;
    }
    r = sl_join(&out);
done:
    sl_free(&in);
    sl_free(&out);
    return r;
}

static char *
dirname_of(const char *path)
{
    const char *slash = strrchr(path, '/');
    if (!slash)
        return xstrdup("");
    return xstrndup(path, (size_t)(slash - path));
}

static const char *
basename_of(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

/* Read a symlink node's target from the CAS. */
static char *
blob_str(struct node *n)
{
    struct cas_file cf;
    char *s;

    if (cas_open(g_store, &cf, n->hash) != CAS_OK)
        return NULL;
    s = xstrndup((const char *)cf.data, cf.len);
    cas_close(&cf);
    return s;
}

/* Look up path under root, following symlinks in intermediate components
 * (and in the final component when follow_final). Missing parents are
 * created when create is set. Returns 0 found, 1 not found, -1 error. */
static int
lookup_path(struct node *root, const char *path, int follow_final,
            int create, struct node **out)
{
    char *cur = xstrdup(path ? path : "");
    int links = 0, result = 1;

    if (!cur)
        return -1;
    if (cur[0] == '\0') {
        *out = root;
        free(cur);
        return 0;
    }

    for (;;) {
        struct strlist comps = { 0 };
        struct node *node = root;
        int restart = 0;
        size_t i = 0;

        if (sl_split(&comps, cur) != 0) {
            sl_free(&comps);
            result = -1;
            break;
        }
        result = 1;
        if (comps.n == 0) {
            *out = root;
            sl_free(&comps);
            free(cur);
            return 0;
        }
        while (i < comps.n) {
            struct node *child = find_child(node, comps.v[i]);
            int last = (i + 1 == comps.n);

            if (!child) {
                if (!create)
                    break;
                child = node_new(comps.v[i],
                                 CAS_TREE_S_IFDIR | 0755, g_layer);
                if (!child || node_attach(node, child) != 0) {
                    free_subtree(child);
                    result = -1;
                    break;
                }
                node = child;
                if (last) {
                    *out = child;
                    result = 0;
                    break;
                }
                i++;
                continue;
            }
            if (node_type(child) == CAS_TREE_S_IFLNK &&
                (!last || follow_final)) {
                char *target = blob_str(child);
                struct sbuf sb = { 0 };
                int bad = 0;

                if (!target || ++links > 40)
                    bad = 1;
                for (size_t j = 0; !bad && j < i; j++)
                    bad = sb_puts(&sb, comps.v[j]) != 0 ||
                          sb_puts(&sb, "/") != 0;
                if (!bad && sb_puts(&sb, target) != 0)
                    bad = 1;
                for (size_t j = i + 1; !bad && j < comps.n; j++)
                    bad = sb_puts(&sb, "/") != 0 ||
                          sb_puts(&sb, comps.v[j]) != 0;
                free(target);
                char *norm = bad ? NULL : normalize_abs(sb.buf ? sb.buf : "");
                free(sb.buf);
                sl_free(&comps);
                if (!norm) {
                    result = -1;
                    break;
                }
                free(cur);
                cur = norm;
                restart = 1;
                break;
            }
            if (last) {
                *out = child;
                result = 0;
                break;
            }
            if (node_type(child) != CAS_TREE_S_IFDIR) {
                result = -1;
                break;
            }
            node = child;
            i++;
        }
        sl_free(&comps);
        if (!restart)
            break;
    }

    free(cur);
    return result;
}

static int
store_node(struct node *n, char hash_out[CAS_HASH_HEX + 1])
{
    if (node_type(n) != CAS_TREE_S_IFDIR) {
        strcpy(hash_out, n->hash);
        return 0;
    }

    struct cas_tree_dir dir;
    cas_tree_dir_init(&dir);
    int rc = -1;
    for (size_t i = 0; i < n->nch; i++) {
        struct node *child = n->children[i];
        struct cas_tree_entry e;
        memset(&e, 0, sizeof e);
        if (!valid_utf8((const unsigned char *)child->name,
                        strlen(child->name)) ||
            strchr(child->name, '\n') != NULL) {
            fprintf(stderr, "%s: %s: name is not storable in a tree\n",
                    progname, child->name);
            goto done;
        }
        snprintf(e.name, sizeof e.name, "%s", child->name);
        e.mode = (int)child->mode;
        e.uid = (int)child->uid;
        e.gid = (int)child->gid;
        if (node_type(child) == CAS_TREE_S_IFDIR) {
            if (store_node(child, e.hash) != 0)
                goto done;
        } else {
            strcpy(e.hash, child->hash);
        }
        if (cas_tree_dir_add(&dir, &e) != CAS_OK) {
            fprintf(stderr, "%s: cannot add %s to tree\n", progname,
                    child->name);
            goto done;
        }
    }
    if (cas_tree_store(g_ct, &dir, hash_out) != CAS_OK) {
        fprintf(stderr, "%s: cannot store tree\n", progname);
        goto done;
    }
    rc = 0;
done:
    cas_tree_dir_free(&dir);
    return rc;
}

/****************************************************************
 * Layer flattening
 ****************************************************************/

static int
put_blob(const void *data, size_t len, char hash_out[CAS_HASH_HEX + 1])
{
    return cas_put_object(g_store, "blob", data, len, hash_out) == CAS_OK
        ? 0 : -1;
}

static int
flatten_entry(struct tarreader *tr, struct tarent *e)
{
    char *path;
    const char *base;
    char *parent_path;
    struct node *parent = NULL;
    int rc = -1;

    g_stats.entries++;
    if (e->uid || e->gid)
        g_stats.nonroot++;
    g_stats.xattrs += (uint64_t)e->xattrs;
    if (e->mode & 07000)
        g_stats.suid_dropped++;

    path = normalize_rel(e->name);
    if (!path) {
        fprintf(stderr, "%s: unsafe or overlong path in layer: %s\n",
                progname, e->name);
        goto done;
    }
    if (strlen(path) > 191)
        g_stats.longpaths++;
    if (path[0] == '\0') {
        /* A "." entry naming the root itself; only meaningful as a dir. */
        if (e->type == '5')
            rc = tar_skip_data(tr, e->size);
        else
            fprintf(stderr, "%s: empty path in layer\n", progname);
        goto done;
    }

    base = basename_of(path);

    /* Whiteouts. */
    if (strncmp(base, ".wh.", 4) == 0) {
        if (strcmp(base, ".wh..wh..opq") == 0) {
            char *dirpath = dirname_of(path);
            struct node *dir = NULL;
            g_stats.opaque++;
            if (lookup_path(tr->root, dirpath, 1, 0, &dir) == 0 &&
                node_type(dir) == CAS_TREE_S_IFDIR) {
                size_t w = 0;
                for (size_t i = 0; i < dir->nch; i++) {
                    struct node *child = dir->children[i];
                    if (child->layer < g_layer) {
                        free_subtree(child);
                    } else {
                        dir->children[w++] = child;
                    }
                }
                dir->nch = w;
            }
            free(dirpath);
        } else {
            const char *victim = base + 4;
            char *dirpath = dirname_of(path);
            struct node *dir = NULL;
            g_stats.whiteouts++;
            if (victim[0] == '\0') {
                fprintf(stderr, "%s: bare whiteout name in layer\n",
                        progname);
                free(dirpath);
                goto done;
            }
            if (lookup_path(tr->root, dirpath, 1, 0, &dir) == 0 &&
                node_type(dir) == CAS_TREE_S_IFDIR)
                remove_child(dir, victim);
            free(dirpath);
        }
        rc = tar_skip_data(tr, e->size);
        goto done;
    }

    parent_path = dirname_of(path);
    int lr = lookup_path(tr->root, parent_path, 1, 1, &parent);
    free(parent_path);
    if (lr != 0 || !parent || node_type(parent) != CAS_TREE_S_IFDIR) {
        fprintf(stderr, "%s: cannot place %s in image\n", progname, path);
        goto done;
    }

    if (e->type == '5') {
        struct node *ex = find_child(parent, base);
        unsigned mode = CAS_TREE_S_IFDIR | (e->mode & 0777);
        if (ex && node_type(ex) == CAS_TREE_S_IFDIR) {
            ex->mode = mode;
            ex->uid = e->uid;
            ex->gid = e->gid;
            ex->layer = g_layer;
        } else {
            struct node *n = replace_child(parent, base, mode);
            if (!n)
                goto done;
            n->uid = e->uid;
            n->gid = e->gid;
        }
        g_stats.dirs++;
        rc = tar_skip_data(tr, e->size);
    } else if (e->type == '0' || e->type == 0) {
        unsigned char *data;
        struct node *n;
        if (e->size > JOCI_MAX_FILE) {
            fprintf(stderr, "%s: %s: file too large to import\n",
                    progname, path);
            goto done;
        }
        g_stats.unpacked += e->size;
        if (g_stats.unpacked > JOCI_MAX_UNPACKED) {
            fprintf(stderr, "%s: unpacked image exceeds the size limit\n",
                    progname);
            goto done;
        }
        data = tar_read_data(tr, e->size, JOCI_MAX_FILE);
        if (!data)
            goto done;
        n = replace_child(parent, base,
                          CAS_TREE_S_IFREG | (e->mode & 0777));
        if (!n || put_blob(data, (size_t)e->size, n->hash) != 0) {
            free(data);
            goto done;
        }
        n->uid = e->uid;
        n->gid = e->gid;
        free(data);
        g_stats.files++;
        rc = 0;
    } else if (e->type == '2') {
        struct node *n;
        if (!e->linkname || e->linkname[0] == '\0') {
            fprintf(stderr, "%s: %s: symlink without a target\n",
                    progname, path);
            goto done;
        }
        n = replace_child(parent, base, CAS_TREE_S_IFLNK | 0777);
        if (!n || put_blob(e->linkname, strlen(e->linkname), n->hash) != 0)
            goto done;
        n->uid = e->uid;
        n->gid = e->gid;
        g_stats.links++;
        rc = tar_skip_data(tr, e->size);
    } else if (e->type == '1') {
        char *target_path;
        struct node *target = NULL;
        struct node *n;
        if (!e->linkname) {
            fprintf(stderr, "%s: %s: hard link without a target\n",
                    progname, path);
            goto done;
        }
        target_path = normalize_rel(e->linkname);
        if (!target_path ||
            lookup_path(tr->root, target_path, 1, 0, &target) != 0 ||
            !target || node_type(target) == CAS_TREE_S_IFDIR ||
            target->hash[0] == '\0') {
            fprintf(stderr, "%s: %s: hard link target not in image: %s\n",
                    progname, path, e->linkname);
            free(target_path);
            goto done;
        }
        free(target_path);
        {
            /* Copy before replacing: the target may be the very node the
             * new entry replaces. */
            char thash[CAS_HASH_HEX + 1];
            unsigned tmode = target->mode, tuid = target->uid,
                     tgid = target->gid;
            strcpy(thash, target->hash);
            n = replace_child(parent, base, tmode);
            if (!n)
                goto done;
            strcpy(n->hash, thash);
            n->uid = tuid;
            n->gid = tgid;
        }
        g_stats.hardlinks++;
        rc = tar_skip_data(tr, e->size);
    } else if (e->type == '3' || e->type == '4' || e->type == '6' ||
               e->type == 's') {
        char text[40] = "";
        unsigned typebits = e->type == '3' ? CAS_TREE_S_IFCHR
                          : e->type == '4' ? CAS_TREE_S_IFBLK
                          : e->type == '6' ? CAS_TREE_S_IFIFO
                                           : CAS_TREE_S_IFSOCK;
        struct node *n;
        if (typebits == CAS_TREE_S_IFCHR || typebits == CAS_TREE_S_IFBLK)
            snprintf(text, sizeof text, "%u:%u", e->devmajor, e->devminor);
        n = replace_child(parent, base, typebits | (e->mode & 0777));
        if (!n || put_blob(text, strlen(text), n->hash) != 0)
            goto done;
        n->uid = e->uid;
        n->gid = e->gid;
        if (e->type == '6' || e->type == 's')
            g_stats.fifos++;
        else
            g_stats.devices++;
        rc = tar_skip_data(tr, e->size);
    } else {
        fprintf(stderr, "%s: %s: unsupported tar entry type %d\n",
                progname, path, e->type);
        goto done;
    }

    if (rc == 0 && g_stats.paths + 1 > JOCI_MAX_PATHS) {
        fprintf(stderr, "%s: image exceeds the path limit\n", progname);
        rc = -1;
    }
    if (rc == 0)
        g_stats.paths++;

done:
    free(path);
    return rc;
}

static int
flatten_stream(struct stream *st, struct node *root, long layer)
{
    struct tarreader tr;
    struct tarent e;
    int rc;

    g_layer = layer;
    memset(&tr, 0, sizeof tr);
    tr.s = st;
    tr.root = root;

    for (;;) {
        int r = tar_next(&tr, &e);
        if (r < 0) {
            fprintf(stderr, "%s: corrupt tar layer\n", progname);
            free(tr.pname);
            free(tr.plink);
            return -1;
        }
        if (r == 0)
            break;
        rc = flatten_entry(&tr, &e);
        tarent_clear(&e);
        if (rc != 0) {
            free(tr.pname);
            free(tr.plink);
            return -1;
        }
    }
    free(tr.pname);
    free(tr.plink);
    return 0;
}

/****************************************************************
 * Per-architecture jobs
 ****************************************************************/

struct layerinfo {
    char digest[CAS_HASH_HEX + 1];
    char *media_type;
    uint64_t size;
};

struct job {
    char token[IMAGESET_VARIANTLEN];
    char manifest_digest[CAS_HASH_HEX + 1];
    struct json *manifest;
    struct json *config;
    char config_digest[CAS_HASH_HEX + 1];
    struct layerinfo *layers;
    int nlayers;
    char (*diff_ids)[CAS_HASH_HEX + 1];
    int ndiff;
    char root_hash[CAS_HASH_HEX + 1];
    char config_hash[CAS_HASH_HEX + 1];
};

struct joblist {
    struct job *v;
    int n, cap;
};

static struct joblist g_jobs;
static char g_want[8][IMAGESET_VARIANTLEN];
static int g_nwant;
static int g_want_explicit;
static struct sbuf g_source;

static void
map_arch_token(const char *oci_arch, const char *fallback,
               char out[IMAGESET_VARIANTLEN])
{
    const char *a = oci_arch ? oci_arch : fallback;

    if (!a)
        a = "";
    if (strcmp(a, "amd64") == 0 || strcmp(a, "x86_64") == 0)
        a = "x86_64";
    else if (strcmp(a, "arm64") == 0 || strcmp(a, "arm64v8") == 0 ||
             strcmp(a, "aarch64") == 0)
        a = "aarch64";
    else if (strcmp(a, "riscv64") == 0)
        a = "riscv64";
    snprintf(out, IMAGESET_VARIANTLEN, "%s", a);
}

static int
wanted_token(const char *token)
{
    for (int i = 0; i < g_nwant; i++)
        if (strcmp(g_want[i], token) == 0)
            return 1;
    return 0;
}

static struct job *
job_for_token(const char *token)
{
    for (int i = 0; i < g_jobs.n; i++)
        if (strcmp(g_jobs.v[i].token, token) == 0)
            return &g_jobs.v[i];
    return NULL;
}

static int
resolve_index(struct json *idx, int depth)
{
    struct json *mans = json_get(idx, "manifests");
    int rc = -1;

    if (depth > 4 || !mans || mans->type != JSON_ARR)
        return die("index has no manifests array");
    rc = 0;
    for (size_t i = 0; i < mans->len; i++) {
        struct json *entry = mans->items[i];
        const char *mt = json_str(json_get(entry, "mediaType"));
        const char *digstr = json_str(json_get(entry, "digest"));
        struct json *platform = json_get(entry, "platform");
        const char *os = json_str(json_get(platform, "os"));
        const char *arch = json_str(json_get(platform, "architecture"));
        char dig[CAS_HASH_HEX + 1];
        char token[IMAGESET_VARIANTLEN];

        if (os && strcmp(os, "linux") != 0)
            continue;
        if (parse_digest(digstr, dig) != 0)
            return die("manifest entry without a sha256 digest");

        if (mt && (strstr(mt, "image.index") ||
                   strstr(mt, "manifest.list"))) {
            struct json *sub = load_blob_json(dig, "index");
            if (!sub)
                return -1;
            rc = resolve_index(sub, depth + 1);
            json_free(sub);
            if (rc != 0)
                return rc;
            continue;
        }

        map_arch_token(arch, g_nwant ? g_want[0] : HOST_ARCH_TOKEN, token);
        if (!wanted_token(token) || job_for_token(token))
            continue;
        if (g_jobs.n == g_jobs.cap) {
            int cap = g_jobs.cap ? g_jobs.cap * 2 : 4;
            struct job *v = realloc(g_jobs.v, (size_t)cap * sizeof *v);
            if (!v)
                return die("out of memory");
            g_jobs.v = v;
            g_jobs.cap = cap;
        }
        struct job *j = &g_jobs.v[g_jobs.n++];
        memset(j, 0, sizeof *j);
        strcpy(j->token, token);
        strcpy(j->manifest_digest, dig);
    }
    return rc;
}

static int
load_job(struct job *j)
{
    struct json *cfgobj, *layers, *rootfs, *diffs;
    const char *cfgarch;
    char tok[IMAGESET_VARIANTLEN];

    j->manifest = load_blob_json(j->manifest_digest, "manifest");
    if (!j->manifest)
        return -1;
    cfgobj = json_get(j->manifest, "config");
    if (parse_digest(json_str(json_get(cfgobj, "digest")),
                     j->config_digest) != 0)
        return die("manifest config without a sha256 digest");
    j->config = load_blob_json(j->config_digest, "config");
    if (!j->config)
        return -1;

    layers = json_get(j->manifest, "layers");
    if (!layers || layers->type != JSON_ARR || layers->len == 0 ||
        layers->len > JOCI_MAX_LAYERS)
        return die("manifest has no usable layers array");
    j->layers = calloc(layers->len, sizeof *j->layers);
    if (!j->layers)
        return die("out of memory");
    j->nlayers = (int)layers->len;
    for (size_t i = 0; i < layers->len; i++) {
        struct json *l = layers->items[i];
        struct json *num;
        if (parse_digest(json_str(json_get(l, "digest")),
                         j->layers[i].digest) != 0)
            return die("layer without a sha256 digest");
        const char *mt = json_str(json_get(l, "mediaType"));
        j->layers[i].media_type = xstrdup(mt ? mt : "");
        if (!j->layers[i].media_type)
            return die("out of memory");
        num = json_get(l, "size");
        if (num && num->type == JSON_NUM)
            j->layers[i].size = strtoull(num->str, NULL, 10);
    }

    rootfs = json_get(j->config, "rootfs");
    diffs = json_get(rootfs, "diff_ids");
    if (diffs && diffs->type == JSON_ARR) {
        if (diffs->len != layers->len)
            return die("config diff_id count does not match the layers");
        j->diff_ids = calloc(diffs->len, sizeof *j->diff_ids);
        if (!j->diff_ids)
            return die("out of memory");
        j->ndiff = (int)diffs->len;
        for (size_t i = 0; i < diffs->len; i++) {
            if (parse_digest(json_str(diffs->items[i]),
                             j->diff_ids[i]) != 0)
                return die("diff_id without a sha256 digest");
        }
    }

    cfgarch = json_str(json_get(j->config, "architecture"));
    if (cfgarch) {
        map_arch_token(cfgarch, NULL, tok);
        if (strcmp(tok, j->token) != 0) {
            fprintf(stderr, "%s: config architecture %s does not match "
                    "manifest platform %s\n", progname, cfgarch, j->token);
            return -1;
        }
    }
    return 0;
}

static int
flatten_job(struct job *j)
{
    struct node *root = node_new("", CAS_TREE_S_IFDIR | 0755, -1);
    int rc = -1;

    if (!root)
        return die("out of memory");
    fprintf(stderr, "%s: flattening %s (%d layer%s)\n", progname,
            j->token, j->nlayers, j->nlayers == 1 ? "" : "s");

    for (int i = 0; i < j->nlayers; i++) {
        struct layerinfo *l = &j->layers[i];
        const char *mt = l->media_type;
        char path[4096];
        char comp_hex[65], diff_hex[65];
        FILE *f;
        struct stream st;
        enum stream_kind kind;

        if (strstr(mt, "zstd") != NULL) {
            kind = STREAM_ZSTD;
        } else if (strstr(mt, "gzip") != NULL) {
            kind = STREAM_GZIP;
        } else if (strstr(mt, "tar") != NULL) {
            kind = STREAM_RAW;
        } else {
            fprintf(stderr, "%s: %s: unsupported layer media type %s\n",
                    progname, l->digest, mt);
            goto done;
        }
        if (blob_path(path, sizeof path, l->digest) != 0)
            goto done;
        f = fopen(path, "rb");
        if (!f) {
            fprintf(stderr, "%s: cannot open layer %s\n", progname, path);
            goto done;
        }
        if (stream_open(&st, f, kind) != 0) {
            fprintf(stderr, "%s: layer %s is not a valid %s stream\n",
                    progname, l->digest,
                    kind == STREAM_ZSTD ? "zstd" : "gzip");
            fclose(f);
            goto done;
        }
        rc = flatten_stream(&st, root, i);
        int frc = rc == 0 ? stream_finish(&st, comp_hex, diff_hex) : -1;
        stream_close(&st);
        fclose(f);
        if (rc != 0)
            goto done;
        if (frc != 0) {
            fprintf(stderr, "%s: layer %s failed its stream checks\n",
                    progname, l->digest);
            rc = -1;
            goto done;
        }
        if (strcmp(comp_hex, l->digest) != 0) {
            fprintf(stderr, "%s: layer %s digest mismatch\n", progname,
                    l->digest);
            rc = -1;
            goto done;
        }
        if (j->ndiff > 0 && strcmp(diff_hex, j->diff_ids[i]) != 0) {
            fprintf(stderr, "%s: layer %s does not match its diff_id\n",
                    progname, l->digest);
            rc = -1;
            goto done;
        }
    }

    rc = store_node(root, j->root_hash);
done:
    free_subtree(root);
    return rc;
}

/****************************************************************
 * Run configuration
 ****************************************************************/

static int
runconf_words(struct sbuf *sb, struct json *v, const char *prefix)
{
    if (!v || v->type == JSON_NULL)
        return 0;
    if (v->type == JSON_STR) {
        return sb_puts(sb, prefix) != 0 || sb_puts(sb, " ") != 0 ||
               sb_put_escaped(sb, v->str) != 0 || sb_puts(sb, "\n") != 0
            ? -1 : 0;
    }
    if (v->type != JSON_ARR)
        return -1;
    for (size_t i = 0; i < v->len; i++) {
        const char *s = json_str(v->items[i]);
        if (!s)
            return -1;
        if (sb_puts(sb, prefix) != 0 || sb_puts(sb, " ") != 0 ||
            sb_put_escaped(sb, s) != 0 || sb_puts(sb, "\n") != 0)
            return -1;
    }
    return 0;
}

static int
build_runconf(struct job *j)
{
    struct json *cfg = json_get(j->config, "config");
    const char *cwd = json_str(json_get(cfg, "WorkingDir"));
    const char *user = json_str(json_get(cfg, "User"));
    struct sbuf sb = { 0 };
    int rc = -1;

    if (sb_puts(&sb, "runconf 1\n") != 0)
        goto done;
    if (runconf_words(&sb, json_get(cfg, "Entrypoint"), "arg") != 0 ||
        runconf_words(&sb, json_get(cfg, "Cmd"), "arg") != 0 ||
        runconf_words(&sb, json_get(cfg, "Env"), "env") != 0)
        goto done;
    if (sb_puts(&sb, "cwd ") != 0 ||
        sb_put_escaped(&sb, cwd && cwd[0] ? cwd : "/") != 0 ||
        sb_puts(&sb, "\nuser ") != 0 ||
        sb_put_escaped(&sb, user && user[0] ? user : "root") != 0 ||
        sb_puts(&sb, "\n") != 0)
        goto done;

    rc = put_blob(sb.buf ? sb.buf : "", sb.len, j->config_hash);
done:
    free(sb.buf);
    return rc;
}

/****************************************************************
 * Commit
 ****************************************************************/

static void
build_source_id(void)
{
    if (g_source.buf)
        return;                     /* pull preset "<registry>/<repo>@sha256:<top>" */
    free(g_source.buf);
    memset(&g_source, 0, sizeof g_source);
    sb_puts(&g_source, "oci-layout@");
    for (int i = 0; i < g_jobs.n; i++) {
        if (i)
            sb_puts(&g_source, ",");
        sb_puts(&g_source, g_jobs.v[i].token);
        sb_puts(&g_source, "=sha256:");
        sb_puts(&g_source, g_jobs.v[i].manifest_digest);
    }
    if (!g_source.buf)
        sb_puts(&g_source, "?");
}

static int
already_current(const char *refname)
{
    char cur[CAS_HASH_HEX + 1];
    struct cas_file cf;
    char type[CAS_TYPE_MAX + 1];
    struct imageset im;
    int yes = 0;

    if (!g_source.buf ||
        cas_tree_ref_read(g_ct, refname, cur) != CAS_OK)
        return 0;
    if (cas_open_object(g_store, &cf, cur, type, sizeof type) != CAS_OK)
        return 0;
    if (strcmp(type, CAS_IMAGESET_TYPE) != 0 ||
        imageset_parse((const char *)cf.data, cf.len, &im) != 0) {
        cas_close(&cf);
        return 0;
    }
    cas_close(&cf);
    if (strcmp(im.upstream, g_source.buf) != 0 ||
        strcmp(im.importer, JOCI_IMPORTER) != 0 ||
        im.nvariant != g_jobs.n)
        return 0;
    yes = 1;
    for (int i = 0; i < g_jobs.n; i++) {
        if (!imageset_config_for(&im, g_jobs.v[i].token) ||
            !imageset_root_for(&im, g_jobs.v[i].token))
            yes = 0;
    }
    return yes;
}

static int
commit_jobs(const char *refname, const char *name)
{
    struct sbuf text = { 0 };
    char jhash[CAS_HASH_HEX + 1];
    char linebuf[1100];
    int rc = -1;

    if (sb_puts(&text, "imageset 2\n") != 0)
        goto done;
    if (name && name[0]) {
        sanitize_line(linebuf, sizeof linebuf, name);
        if (sb_puts(&text, "name ") != 0 || sb_puts(&text, linebuf) != 0 ||
            sb_puts(&text, "\n") != 0)
            goto done;
    }
    sanitize_line(linebuf, sizeof linebuf, g_source.buf);
    if (sb_puts(&text, "upstream ") != 0 ||
        sb_puts(&text, linebuf) != 0 ||
        sb_puts(&text, "\nimporter " JOCI_IMPORTER "\n") != 0)
        goto done;
    for (int i = 0; i < g_jobs.n; i++) {
        if (sb_puts(&text, "variant ") != 0 ||
            sb_puts(&text, g_jobs.v[i].token) != 0 ||
            sb_puts(&text, " ") != 0 ||
            sb_puts(&text, g_jobs.v[i].root_hash) != 0 ||
            sb_puts(&text, "\n") != 0)
            goto done;
    }
    for (int i = 0; i < g_jobs.n; i++) {
        if (g_jobs.v[i].config_hash[0] == '\0')
            continue;
        if (sb_puts(&text, "config ") != 0 ||
            sb_puts(&text, g_jobs.v[i].token) != 0 ||
            sb_puts(&text, " ") != 0 ||
            sb_puts(&text, g_jobs.v[i].config_hash) != 0 ||
            sb_puts(&text, "\n") != 0)
            goto done;
    }

    if (cas_put_object(g_store, CAS_IMAGESET_TYPE, text.buf, text.len,
                       jhash) != CAS_OK) {
        die("cannot store imageset object");
        goto done;
    }
    if (cas_tree_ref_commit(g_ct, refname, jhash, "joci") != CAS_OK) {
        fprintf(stderr, "%s: cannot commit ref %s\n", progname, refname);
        goto done;
    }
    printf("%s\n", jhash);
    for (int i = 0; i < g_jobs.n; i++)
        fprintf(stderr, "%s: arch %s root %s\n", progname,
                g_jobs.v[i].token, g_jobs.v[i].root_hash);
    rc = 0;
done:
    free(text.buf);
    return rc;
}

static void
print_stats(void)
{
    fprintf(stderr,
            "%s: %llu paths (%llu files, %llu dirs, %llu symlinks, "
            "%llu hard links, %llu devices, %llu fifos), "
            "%llu whiteouts, %llu opaque dirs\n",
            progname,
            (unsigned long long)g_stats.paths,
            (unsigned long long)g_stats.files,
            (unsigned long long)g_stats.dirs,
            (unsigned long long)g_stats.links,
            (unsigned long long)g_stats.hardlinks,
            (unsigned long long)g_stats.devices,
            (unsigned long long)g_stats.fifos,
            (unsigned long long)g_stats.whiteouts,
            (unsigned long long)g_stats.opaque);
    if (g_stats.xattrs)
        fprintf(stderr, "%s: dropped %llu extended attributes\n",
                progname, (unsigned long long)g_stats.xattrs);
    if (g_stats.suid_dropped)
        fprintf(stderr, "%s: dropped setuid/setgid/sticky bits on %llu "
                "entries\n", progname,
                (unsigned long long)g_stats.suid_dropped);
    if (g_stats.nonroot)
        fprintf(stderr, "%s: %llu entries had a non-root uid/gid, "
                "recorded in the tree\n", progname,
                (unsigned long long)g_stats.nonroot);
    if (g_stats.longpaths)
        fprintf(stderr, "%s: warning: %llu paths exceed 191 bytes and "
                "cannot be opened by the guest\n", progname,
                (unsigned long long)g_stats.longpaths);
}

/****************************************************************
 * Commands
 ****************************************************************/

static void
add_want(const char *arg)
{
    char tok[IMAGESET_VARIANTLEN];

    if (g_nwant >= 8)
        return;
    map_arch_token(arg, arg, tok);
    strcpy(g_want[g_nwant++], tok);
}

static int
run_jobs(const char *depot, const char *refname, const char *name)
{
    int rc = -1;

    g_store = cas_new(depot);
    if (!g_store) {
        fprintf(stderr, "%s: cannot open depot %s\n", progname, depot);
        return 1;
    }
    g_ct = cas_tree_new(g_store);
    if (!g_ct) {
        cas_free(g_store);
        return 1;
    }

    if (already_current(refname)) {
        fprintf(stderr, "%s: %s already holds this image\n", progname,
                refname);
        rc = 0;
        goto done;
    }

    for (int i = 0; i < g_jobs.n; i++) {
        if (flatten_job(&g_jobs.v[i]) != 0)
            goto done;
        if (build_runconf(&g_jobs.v[i]) != 0) {
            die("cannot build run configuration");
            goto done;
        }
    }

    rc = commit_jobs(refname, name) == 0 ? 0 : 1;
    if (rc == 0)
        print_stats();

done:
    cas_tree_free(g_ct);
    cas_free(g_store);
    g_ct = NULL;
    g_store = NULL;
    return rc;
}

static int
cmd_import(int argc, char **argv)
{
    const char *depot = NULL, *refname = "root", *name = NULL;
    const char *layout = NULL;
    struct json *index = NULL;
    size_t index_len = 0;
    unsigned char *index_data = NULL;
    char pathbuf[4096];

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-d") == 0 && i + 1 < argc)
            depot = argv[++i];
        else if (strcmp(argv[i], "--ref") == 0 && i + 1 < argc)
            refname = argv[++i];
        else if (strcmp(argv[i], "--name") == 0 && i + 1 < argc)
            name = argv[++i];
        else if (strcmp(argv[i], "--arch") == 0 && i + 1 < argc) {
            g_want_explicit = 1;
            add_want(argv[++i]);
        }
        else if (!layout)
            layout = argv[i];
        else {
            fprintf(stderr, "%s: unexpected argument %s\n", progname,
                    argv[i]);
            return 1;
        }
    }
    if (!depot || !layout) {
        fprintf(stderr,
                "usage: %s import -d <depot> [--ref <name>] [--name <s>] "
                "[--arch <token>]... <oci-layout>\n", progname);
        return 1;
    }
    if (g_nwant == 0) {
        if (strcmp(HOST_ARCH_TOKEN, "unknown") == 0) {
            die("cannot determine the host architecture; pass --arch");
            return 1;
        }
        add_want(HOST_ARCH_TOKEN);
    }

    g_blobdir = layout;

    /* Validate the layout marker when present. */
    snprintf(pathbuf, sizeof pathbuf, "%s/oci-layout", layout);
    size_t marker_len = 0;
    unsigned char *marker = read_file_cap(pathbuf, 65536, &marker_len);
    if (!marker) {
        fprintf(stderr, "%s: %s is not an OCI layout (no oci-layout file)\n",
                progname, layout);
        return 1;
    }
    struct json *mj = json_parse(marker, marker_len);
    free(marker);
    if (!mj) {
        die("oci-layout file is not valid JSON");
        return 1;
    }
    const char *ver = json_str(json_get(mj, "imageLayoutVersion"));
    if (ver && strncmp(ver, "1.", 2) != 0) {
        fprintf(stderr, "%s: unsupported imageLayoutVersion %s\n",
                progname, ver);
        json_free(mj);
        return 1;
    }
    json_free(mj);

    snprintf(pathbuf, sizeof pathbuf, "%s/index.json", layout);
    index_data = read_file_cap(pathbuf, JOCI_MAX_BLOB_JSON, &index_len);
    if (!index_data) {
        fprintf(stderr, "%s: cannot read %s/index.json\n", progname,
                layout);
        return 1;
    }
    index = json_parse(index_data, index_len);
    free(index_data);
    if (!index) {
        die("index.json is not valid JSON");
        return 1;
    }
    if (resolve_index(index, 0) != 0) {
        json_free(index);
        return 1;
    }
    json_free(index);
    if (g_jobs.n == 0) {
        die("no manifest for the requested architecture");
        return 1;
    }
    for (int i = 0; i < g_nwant; i++) {
        int found = 0;
        for (int k = 0; k < g_jobs.n; k++)
            if (strcmp(g_jobs.v[k].token, g_want[i]) == 0)
                found = 1;
        if (!found) {
            fprintf(stderr, "%s: no image for architecture %s\n",
                    progname, g_want[i]);
            return 1;
        }
    }
    for (int i = 0; i < g_jobs.n; i++) {
        if (load_job(&g_jobs.v[i]) != 0)
            return 1;
    }
    build_source_id();

    if (!name) {
        const char *slash = strrchr(layout, '/');
        const char *base = slash ? slash + 1 : layout;
        static char namebuf[256];
        size_t bl = strlen(base);
        while (bl > 1 && base[bl - 1] == '/')
            bl--;
        if (bl == 0 || (bl == 1 && base[0] == '/'))
            base = "oci-image", bl = strlen(base);
        if (bl >= sizeof namebuf)
            bl = sizeof namebuf - 1;
        memcpy(namebuf, base, bl);
        namebuf[bl] = '\0';
        sanitize_line(namebuf, sizeof namebuf, namebuf);
        name = namebuf;
    }

    return run_jobs(depot, refname, name);
}

/****************************************************************
 * Registry pull
 *
 * A deliberately small OCI distribution client over libcurl: anonymous
 * first, one bearer-token round trip on a 401 challenge, redirects followed
 * manually so the token never crosses to another host, and every byte
 * digest-checked against the manifest chain before it is trusted. Blobs
 * land in a cache directory shaped like an OCI layout
 * (<cache>/blobs/sha256/<hex>), which is then flattened through exactly the
 * import code path above. HTTPS is required except for loopback registries
 * with --plain-http.
 ****************************************************************/

static char g_reg_host[512];        /* host[:port] to talk to */
static char g_reg_display[512];     /* normalized registry for upstream ids */
static char g_repo[512];            /* repository path */
static char g_scheme[8];            /* "https" or "http" */
static int g_plain_http;
static char g_token[8192];
static char g_cred_user[256];
static char g_cred_pass[512];
static int g_have_creds;
static int g_use_basic;
static int g_prompted;
static int g_no_prompt;

static void
scrub_buf(void *p, size_t n)
{
    volatile unsigned char *v = p;
    while (n--)
        *v++ = 0;
}

static int g_tty_fd = -1;
static struct termios g_tty_saved;
static int g_tty_echo_off;

static void
tty_restore(void)
{
    if (g_tty_echo_off && g_tty_fd >= 0) {
        tcsetattr(g_tty_fd, TCSANOW, &g_tty_saved);
        g_tty_echo_off = 0;
    }
}

static void
tty_sigint(int sig)
{
    (void)sig;
    tty_restore();
    if (g_tty_fd >= 0)
        (void)write(g_tty_fd, "\n", 1);
    _exit(130);
}

static int
tty_readline(int fd, char *dst, size_t cap)
{
    size_t n = 0;
    char c;

    for (;;) {
        ssize_t r = read(fd, &c, 1);
        if (r <= 0)
            return n > 0 ? 0 : -1;
        if (c == '\n')
            break;
        if (c == '\r')
            continue;
        if (n + 1 < cap)
            dst[n++] = c;
    }
    dst[n] = '\0';
    return 0;
}

static int
prompt_creds(void)
{
    struct sigaction sa, old_int, old_term;
    char msg[640];
    int fd, rc = -1;

    if (g_prompted || g_no_prompt)
        return -1;
    g_prompted = 1;

    fd = open("/dev/tty", O_RDWR);
    if (fd < 0) {
        fprintf(stderr, "%s: authentication required for %s; no tty "
                "available (use --creds-file or --password-stdin)\n",
                progname, g_reg_display);
        return -1;
    }
    g_tty_fd = fd;

    if (!g_cred_user[0]) {
        int m = snprintf(msg, sizeof msg, "Username (%s): ", g_reg_display);
        if (m > 0)
            (void)write(fd, msg, (size_t)m);
        if (tty_readline(fd, g_cred_user, sizeof g_cred_user) != 0 ||
            !g_cred_user[0])
            goto done;
    }

    if (tcgetattr(fd, &g_tty_saved) == 0) {
        struct termios noecho = g_tty_saved;
        noecho.c_lflag &= ~(tcflag_t)ECHO;
        if (tcsetattr(fd, TCSANOW, &noecho) == 0)
            g_tty_echo_off = 1;
    }

    memset(&sa, 0, sizeof sa);
    sa.sa_handler = tty_sigint;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, &old_int);
    sigaction(SIGTERM, &sa, &old_term);

    {
        int m = snprintf(msg, sizeof msg, "Password (%s): ", g_reg_display);
        if (m > 0)
            (void)write(fd, msg, (size_t)m);
    }

    rc = tty_readline(fd, g_cred_pass, sizeof g_cred_pass);

    tty_restore();
    sigaction(SIGINT, &old_int, NULL);
    sigaction(SIGTERM, &old_term, NULL);
    (void)write(fd, "\n", 1);

    if (rc == 0)
        g_have_creds = 1;
done:
    close(fd);
    g_tty_fd = -1;
    return rc;
}

static int
read_password_stdin(void)
{
    if (!fgets(g_cred_pass, sizeof g_cred_pass, stdin))
        return -1;
    size_t n = strlen(g_cred_pass);
    while (n > 0 && (g_cred_pass[n - 1] == '\n' || g_cred_pass[n - 1] == '\r'))
        g_cred_pass[--n] = '\0';
    g_have_creds = 1;
    return 0;
}

static const char g_accept_hdr[] =
    "Accept: application/vnd.oci.image.index.v1+json, "
    "application/vnd.docker.distribution.manifest.list.v2+json, "
    "application/vnd.oci.image.manifest.v1+json, "
    "application/vnd.docker.distribution.manifest.v2+json";

static void
strlower(char *s)
{
    for (; *s; s++)
        if (*s >= 'A' && *s <= 'Z')
            *s += 32;
}

static int
mkdir_p(const char *path)
{
    char tmp[4096];
    size_t n = strlen(path);

    if (n == 0 || n >= sizeof tmp)
        return -1;
    memcpy(tmp, path, n + 1);
    for (size_t i = 1; i < n; i++) {
        if (tmp[i] == '/') {
            tmp[i] = '\0';
            mkdir(tmp, 0755);
            tmp[i] = '/';
        }
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST)
        return -1;
    return 0;
}

/* Trimmed value of a response header (into dst), or -1. Case-insensitive. */
static int
hdr_value(const char *hdrs, const char *name, char *dst, size_t cap)
{
    size_t nl = strlen(name);
    const char *p = hdrs;

    if (!hdrs)
        return -1;
    while (*p) {
        const char *e = strchr(p, '\n');
        size_t linelen = e ? (size_t)(e - p) : strlen(p);

        if (linelen > nl && strncasecmp(p, name, nl) == 0 && p[nl] == ':') {
            const char *v = p + nl + 1;
            size_t vl = linelen - (nl + 1);

            while (vl && (*v == ' ' || *v == '\t')) {
                v++;
                vl--;
            }
            while (vl && (v[vl - 1] == ' ' || v[vl - 1] == '\t' ||
                          v[vl - 1] == '\r'))
                vl--;
            if (vl >= cap)
                vl = cap - 1;
            memcpy(dst, v, vl);
            dst[vl] = '\0';
            return 0;
        }
        if (!e)
            break;
        p = e + 1;
    }
    return -1;
}

static size_t
hdr_cb(void *ptr, size_t size, size_t nmemb, void *ud)
{
    struct sbuf *h = ud;
    size_t n = size * nmemb;

    if (h->len + n > (128u << 10))
        return n;                   /* stop recording, keep the transfer */
    if (sb_putn(h, ptr, n) != 0)
        return 0;
    return n;
}

/* Read one key=value from a Bearer challenge (quoted or bare value). */
static int
chal_param(const char *ch, const char *key, char *dst, size_t cap)
{
    size_t kl = strlen(key);

    for (const char *p = ch; *p; p++) {
        if ((p == ch || p[-1] == ' ' || p[-1] == ',') &&
            strncmp(p, key, kl) == 0 && p[kl] == '=') {
            const char *v = p + kl + 1;
            size_t vl;

            if (*v == '"') {
                v++;
                vl = 0;
                while (v[vl] && v[vl] != '"' && vl + 1 < cap)
                    vl++;
            } else {
                vl = 0;
                while (v[vl] && v[vl] != ',' && v[vl] != ' ' &&
                       vl + 1 < cap)
                    vl++;
            }
            memcpy(dst, v, vl);
            dst[vl] = '\0';
            return 0;
        }
    }
    return -1;
}

static int
sb_put_url_escaped(struct sbuf *sb, const char *s)
{
    static const char hexd[] = "0123456789ABCDEF";

    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_' ||
            c == '~') {
            if (sb_putn(sb, s, 1) != 0)
                return -1;
        } else {
            char esc[3] = { '%', hexd[c >> 4], hexd[c & 15] };
            if (sb_putn(sb, esc, 3) != 0)
                return -1;
        }
    }
    return 0;
}

/* One HTTP round trip with no redirect following. Returns 0 when curl
 * completed the transfer (whatever the status); *code_out says which. */
static int
http_once(const char *url, int bearer, int basic, int send_accept,
          size_t (*cb)(void *, size_t, size_t, void *), void *ud,
          struct sbuf *hdrs, long *code_out)
{
    CURL *c = curl_easy_init();
    struct curl_slist *hl = NULL;
    char *authbuf = NULL;
    CURLcode rc;
    long code = 0;

    if (!c)
        return -1;
    hdrs->len = 0;
    if (hdrs->buf)
        hdrs->buf[0] = '\0';
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, cb);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, ud);
    curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, hdr_cb);
    curl_easy_setopt(c, CURLOPT_HEADERDATA, hdrs);
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 30L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 900L);
    curl_easy_setopt(c, CURLOPT_USERAGENT, "joci/1");
    if (send_accept)
        hl = curl_slist_append(hl, g_accept_hdr);
    if (bearer && g_token[0]) {
        size_t need = strlen(g_token) + 32;
        authbuf = malloc(need);
        if (authbuf) {
            snprintf(authbuf, need, "Authorization: Bearer %s", g_token);
            hl = curl_slist_append(hl, authbuf);
        }
    }
    if (hl)
        curl_easy_setopt(c, CURLOPT_HTTPHEADER, hl);
    if (basic && g_have_creds) {
        curl_easy_setopt(c, CURLOPT_USERNAME, g_cred_user);
        curl_easy_setopt(c, CURLOPT_PASSWORD, g_cred_pass);
    }
    rc = curl_easy_perform(c);
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
    curl_slist_free_all(hl);
    free(authbuf);
    curl_easy_cleanup(c);
    *code_out = code;
    return rc == CURLE_OK ? 0 : -1;
}

/* The host[:port] span of a URL, for same-host redirect checks. */
static const char *
url_host_span(const char *url, size_t *len)
{
    const char *p = strstr(url, "://");

    p = p ? p + 3 : url;
    *len = strcspn(p, "/");
    return p;
}

static int
resolve_redirect(const char *cur, const char *loc, char *out, size_t cap,
                 int *cross_host)
{
    size_t chlen, nlen;
    const char *chost = url_host_span(cur, &chlen);
    int n;

    *cross_host = 0;
    if (strncmp(loc, "http://", 7) == 0 || strncmp(loc, "https://", 8) == 0) {
        const char *nhost = url_host_span(loc, &nlen);
        *cross_host = !(nlen == chlen &&
                        strncasecmp(chost, nhost, chlen) == 0);
        n = snprintf(out, cap, "%s", loc);
    } else if (loc[0] == '/' && loc[1] == '/') {
        const char *scolon = strchr(cur, ':');
        size_t slen = scolon ? (size_t)(scolon - cur) : 0;
        n = snprintf(out, cap, "%.*s:%s", (int)slen, cur, loc);
        *cross_host = 1;
    } else if (loc[0] == '/') {
        n = snprintf(out, cap, "%.*s://%.*s%s", (int)(chost - cur - 3), cur,
                     (int)chlen, chost, loc);
    } else {
        const char *path = chost + chlen;
        const char *last = strrchr(path, '/');
        if (last)
            n = snprintf(out, cap, "%.*s%s", (int)(last - cur + 1), cur, loc);
        else
            n = snprintf(out, cap, "%.*s/%s", (int)(chost - cur + chlen),
                         cur, loc);
    }
    return (n < 0 || (size_t)n >= cap) ? -1 : 0;
}

struct memwr {
    struct sbuf sb;
    size_t cap;
};

static size_t
mem_cb(void *ptr, size_t size, size_t nmemb, void *ud)
{
    struct memwr *m = ud;
    size_t n = size * nmemb;

    if (m->sb.len + n > m->cap)
        return 0;                   /* abort: document too large */
    if (sb_putn(&m->sb, ptr, n) != 0)
        return 0;
    return n;
}

static void
mem_reset(void *ud)
{
    struct memwr *m = ud;

    m->sb.len = 0;
    if (m->sb.buf)
        m->sb.buf[0] = '\0';
}

struct filewr {
    FILE *f;
    struct sha256_ctx sha;
    uint64_t total;
};

static size_t
file_cb(void *ptr, size_t size, size_t nmemb, void *ud)
{
    struct filewr *w = ud;
    size_t n = size * nmemb;

    if (n && fwrite(ptr, 1, n, w->f) != n)
        return 0;
    sha256_update(&w->sha, ptr, n);
    w->total += n;
    return n;
}

static void
file_reset(void *ud)
{
    struct filewr *w = ud;

    sha256_init(&w->sha);
    w->total = 0;
    fflush(w->f);
    if (fseek(w->f, 0, SEEK_SET) == 0)
        (void)ftruncate(fileno(w->f), 0);
}

/* GET with bearer-token acquisition on a 401 and manual redirect following
 * (the Authorization header is dropped when a redirect crosses hosts). The
 * sink is reset before each attempt. Returns 0 on HTTP 200. */
static int
fetch_token(const char *hdrs);

static int
http_get(const char *url0, int send_accept,
         size_t (*cb)(void *, size_t, size_t, void *), void *ud,
         void (*reset)(void *), long *code_out, struct sbuf *hdrs)
{
    char url[4096];
    int drop_auth = 0;

    if (strlen(url0) >= sizeof url)
        return -1;
    strcpy(url, url0);
    for (int redir = 0;;) {
        long code = 0;
        int rc;

        reset(ud);
        rc = http_once(url, !drop_auth, (!drop_auth && g_use_basic),
                       send_accept, cb, ud, hdrs, &code);
        if (rc != 0) {
            *code_out = code;
            return -1;
        }
        if ((code == 301 || code == 302 || code == 303 || code == 307 ||
             code == 308) &&
            redir < 5) {
            char loc[4096], next[4096];
            int cross = 0;

            if (hdr_value(hdrs->buf, "Location", loc, sizeof loc) != 0)
                break;
            if (resolve_redirect(url, loc, next, sizeof next, &cross) != 0)
                break;
            strcpy(url, next);
            if (cross)
                drop_auth = 1;
            redir++;
            continue;
        }
        if (code == 401 && !drop_auth) {
            char chal[256];
            if (hdr_value(hdrs->buf, "WWW-Authenticate", chal,
                          sizeof chal) == 0) {
                if (strncasecmp(chal, "Bearer", 6) == 0) {
                    if (!g_token[0]) {
                        if (fetch_token(hdrs->buf) == 0)
                            continue;
                        if (!g_have_creds && prompt_creds() == 0 &&
                            fetch_token(hdrs->buf) == 0)
                            continue;
                    } else if (!g_have_creds && prompt_creds() == 0) {
                        /* Anonymous token lacked scope; re-exchange with creds. */
                        scrub_buf(g_token, sizeof g_token);
                        if (fetch_token(hdrs->buf) == 0)
                            continue;
                    }
                } else if (strncasecmp(chal, "Basic", 5) == 0 && !g_use_basic) {
                    if (g_have_creds || prompt_creds() == 0) {
                        g_use_basic = 1;
                        continue;
                    }
                }
            }
        }
        *code_out = code;
        return code == 200 ? 0 : -1;
    }
    *code_out = 0;
    return -1;
}

/* Exchange a Bearer challenge for a token. Basic credentials from the
 * docker config (when present) authenticate the token request itself. */
static int
fetch_token(const char *hdrs)
{
    char chal[4096], realm[1024], service[512], scope[512];
    struct sbuf url = { 0 }, thdrs = { 0 };
    struct memwr mw = { { 0 }, 1u << 20 };
    struct json *j;
    const char *tok;
    long code = 0;
    int rc = -1;

    realm[0] = service[0] = scope[0] = '\0';
    if (hdr_value(hdrs, "WWW-Authenticate", chal, sizeof chal) != 0 ||
        strncasecmp(chal, "Bearer", 6) != 0 ||
        chal_param(chal, "realm", realm, sizeof realm) != 0 || !realm[0])
        return -1;
    (void)chal_param(chal, "service", service, sizeof service);
    (void)chal_param(chal, "scope", scope, sizeof scope);
    if (sb_puts(&url, realm) != 0 || sb_puts(&url, "?") != 0)
        goto done;
    if (service[0]) {
        if (sb_puts(&url, "service=") != 0 ||
            sb_put_url_escaped(&url, service) != 0)
            goto done;
    }
    if (scope[0]) {
        if (sb_puts(&url, service[0] ? "&scope=" : "scope=") != 0 ||
            sb_put_url_escaped(&url, scope) != 0)
            goto done;
    }
    if (http_once(url.buf, 0, 1, 0, mem_cb, &mw, &thdrs, &code) != 0 ||
        code != 200 || !mw.sb.buf)
        goto done;
    j = json_parse(mw.sb.buf, mw.sb.len);
    if (!j)
        goto done;
    tok = json_str(json_get(j, "token"));
    if (!tok)
        tok = json_str(json_get(j, "access_token"));
    if (tok && strlen(tok) < sizeof g_token)
        strcpy(g_token, tok);
    if (g_token[0])
        rc = 0;
    json_free(j);
done:
    free(thdrs.buf);
    free(mw.sb.buf);
    free(url.buf);
    return rc;
}

/* Fetch a URL into memory (capped). The caller frees *out. */
static unsigned char *
fetch_mem_url(const char *url, int send_accept, size_t cap, size_t *len_out,
              long *code_out)
{
    struct memwr mw = { { 0 }, cap };
    struct sbuf hdrs = { 0 };
    unsigned char *data = NULL;

    *len_out = 0;
    *code_out = 0;
    if (http_get(url, send_accept, mem_cb, &mw, mem_reset, code_out,
                 &hdrs) == 0) {
        if (!mw.sb.buf && sb_putn(&mw.sb, "", 0) != 0)
            goto done;
        data = (unsigned char *)mw.sb.buf;
        mw.sb.buf = NULL;
        *len_out = mw.sb.len;
    }
done:
    free(mw.sb.buf);
    free(hdrs.buf);
    return data;
}

static int
manifest_url(char *dst, size_t cap, const char *ref)
{
    int n = snprintf(dst, cap, "%s://%s/v2/%s/manifests/%s", g_scheme,
                     g_reg_host, g_repo, ref);
    return (n < 0 || (size_t)n >= cap) ? -1 : 0;
}

static int
blob_url(char *dst, size_t cap, const char *digest)
{
    int n = snprintf(dst, cap, "%s://%s/v2/%s/blobs/sha256:%s", g_scheme,
                     g_reg_host, g_repo, digest);
    return (n < 0 || (size_t)n >= cap) ? -1 : 0;
}

/* Fetch a small blob by digest, verify it, and return its bytes. */
static unsigned char *
fetch_digest_mem(const char *digest, int is_manifest, size_t cap,
                 size_t *len_out)
{
    char url[4096], actual[65];
    unsigned char *data;
    long code = 0;

    if (is_manifest) {
        char digref[80];
        snprintf(digref, sizeof digref, "sha256:%s", digest);
        if (manifest_url(url, sizeof url, digref) != 0)
            return NULL;
    } else {
        if (blob_url(url, sizeof url, digest) != 0)
            return NULL;
    }
    data = fetch_mem_url(url, is_manifest, cap, len_out, &code);
    if (!data) {
        fprintf(stderr, "%s: cannot fetch sha256:%s (HTTP %ld)\n", progname,
                digest, code);
        return NULL;
    }
    sha256_hex(data, *len_out, actual);
    if (strcmp(actual, digest) != 0) {
        fprintf(stderr, "%s: fetched blob sha256:%s does not match its "
                "digest\n", progname, digest);
        free(data);
        return NULL;
    }
    return data;
}

/* Store verified bytes in the cache (no-op when already present). */
static int
save_blob(const char *digest, const unsigned char *data, size_t len)
{
    char path[4096], tmp[4096];
    FILE *f;

    if (blob_path(path, sizeof path, digest) != 0)
        return -1;
    if (access(path, F_OK) == 0)
        return 0;
    if (snprintf(tmp, sizeof tmp, "%s.tmp%ld", path, (long)getpid()) >=
            (int)sizeof tmp ||
        (f = fopen(tmp, "wb")) == NULL)
        return -1;
    if (len && fwrite(data, 1, len, f) != len) {
        fclose(f);
        unlink(tmp);
        return -1;
    }
    if (fclose(f) != 0 || rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

static int
file_sha256(const char *path, char out[65])
{
    unsigned char buf[65536];
    struct sha256_ctx sha;
    unsigned char dig[32];
    static const char hexd[] = "0123456789abcdef";
    FILE *f = fopen(path, "rb");
    size_t n;

    if (!f)
        return -1;
    sha256_init(&sha);
    while ((n = fread(buf, 1, sizeof buf, f)) > 0)
        sha256_update(&sha, buf, n);
    if (ferror(f)) {
        fclose(f);
        return -1;
    }
    fclose(f);
    sha256_final(&sha, dig);
    for (int i = 0; i < 32; i++) {
        out[i * 2] = hexd[dig[i] >> 4];
        out[i * 2 + 1] = hexd[dig[i] & 15];
    }
    out[64] = '\0';
    return 0;
}

/* Download one layer blob into the cache, reusing a digest-verified file. */
static int
fetch_layer_blob(const char *digest, uint64_t size)
{
    char path[4096], tmp[4096], url[4096], hex[65];
    struct filewr fw;
    struct sbuf hdrs = { 0 };
    unsigned char dig[32];
    long code = 0;
    FILE *f;
    int rc = -1;

    if (blob_path(path, sizeof path, digest) != 0)
        return -1;
    if (access(path, F_OK) == 0) {
        if (file_sha256(path, hex) == 0 && strcmp(hex, digest) == 0) {
            fprintf(stderr, "%s: layer sha256:%s already cached\n",
                    progname, digest);
            return 0;
        }
        fprintf(stderr, "%s: cached layer sha256:%s fails verification; "
                "downloading again\n", progname, digest);
        unlink(path);
    }
    if (snprintf(tmp, sizeof tmp, "%s.tmp%ld", path, (long)getpid()) >=
            (int)sizeof tmp ||
        blob_url(url, sizeof url, digest) != 0)
        return -1;
    f = fopen(tmp, "wb");
    if (!f)
        return -1;
    memset(&fw, 0, sizeof fw);
    fw.f = f;
    sha256_init(&fw.sha);
    fprintf(stderr, "%s: fetching layer sha256:%s\n", progname, digest);
    if (http_get(url, 0, file_cb, &fw, file_reset, &code, &hdrs) != 0) {
        fprintf(stderr, "%s: download of layer sha256:%s failed (HTTP %ld)\n",
                progname, digest, code);
        goto done;
    }
    sha256_final(&fw.sha, dig);
    {
        static const char hexd[] = "0123456789abcdef";
        for (int i = 0; i < 32; i++) {
            hex[i * 2] = hexd[dig[i] >> 4];
            hex[i * 2 + 1] = hexd[dig[i] & 15];
        }
        hex[64] = '\0';
    }
    if (strcmp(hex, digest) != 0) {
        fprintf(stderr, "%s: downloaded layer does not match digest "
                "sha256:%s\n", progname, digest);
        goto done;
    }
    if (size && fw.total != size) {
        fprintf(stderr, "%s: downloaded layer sha256:%s is %llu bytes, "
                "manifest said %llu\n", progname, digest,
                (unsigned long long)fw.total, (unsigned long long)size);
        goto done;
    }
    fclose(f);
    f = NULL;
    if (rename(tmp, path) != 0)
        goto done;
    rc = 0;
done:
    if (f)
        fclose(f);
    if (rc != 0)
        unlink(tmp);
    free(hdrs.buf);
    return rc;
}

/****************************************************************
 * Reference parsing and docker-config credentials
 ****************************************************************/

static int
is_loopback_host(const char *host)
{
    char h[512];
    size_t n = strlen(host);

    if (host[0] == '[') {           /* [::1]:5000 */
        const char *e = strchr(host, ']');
        if (!e)
            return 0;
        n = (size_t)(e - host - 1);
        if (n >= sizeof h)
            return 0;
        memcpy(h, host + 1, n);
        h[n] = '\0';
    } else {
        const char *c = strchr(host, ':');
        if (c)
            n = (size_t)(c - host);
        if (n >= sizeof h)
            return 0;
        memcpy(h, host, n);
        h[n] = '\0';
    }
    return strcmp(h, "localhost") == 0 || strcmp(h, "127.0.0.1") == 0 ||
           strcmp(h, "::1") == 0;
}

/*
 * Parse [registry[:port]/]repository[:tag][@sha256:digest] with Docker's
 * defaulting rules into g_reg_host / g_reg_display / g_repo, plus the tag
 * (default "latest") and pinned digest when present.
 */
static int
parse_ref(const char *in, char *tag, size_t tagcap, char *digest,
          int *has_digest)
{
    char buf[1024], first[512];
    char *at, *name, *slash, *colon, *rest;
    size_t fl;

    *has_digest = 0;
    digest[0] = '\0';
    tag[0] = '\0';
    if (strlen(in) >= sizeof buf)
        return -1;
    strcpy(buf, in);
    at = strchr(buf, '@');
    if (at) {
        if (parse_digest(at + 1, digest) != 0)
            return -1;
        *has_digest = 1;
        *at = '\0';
    }
    name = buf;
    slash = strrchr(name, '/');
    colon = slash ? strrchr(slash, ':') : strrchr(name, ':');
    if (colon) {
        size_t tl = strlen(colon + 1);
        if (tl == 0 || tl >= tagcap)
            return -1;
        strcpy(tag, colon + 1);
        *colon = '\0';
    }
    if (!tag[0] && !*has_digest)
        strcpy(tag, "latest");
    for (const char *p = tag; *p; p++) {
        char c = *p;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-'))
            return -1;
    }

    slash = strchr(name, '/');
    rest = NULL;
    if (slash) {
        fl = (size_t)(slash - name);
        if (fl == 0 || fl >= sizeof first)
            return -1;
        memcpy(first, name, fl);
        first[fl] = '\0';
        rest = slash + 1;
    } else {
        first[0] = '\0';
    }
    if (slash && (strchr(first, '.') != NULL || strchr(first, ':') != NULL ||
                  strcmp(first, "localhost") == 0)) {
        if (strlen(first) >= sizeof g_reg_host ||
            strlen(rest) >= sizeof g_repo)
            return -1;
        strcpy(g_reg_display, first);
        if (strcmp(first, "docker.io") == 0)
            strcpy(g_reg_host, "registry-1.docker.io");
        else
            strcpy(g_reg_host, first);
        strcpy(g_repo, rest);
    } else {
        strcpy(g_reg_display, "docker.io");
        strcpy(g_reg_host, "registry-1.docker.io");
        if (slash) {
            if (strlen(name) >= sizeof g_repo)
                return -1;
            strcpy(g_repo, name);
        } else {
            if (snprintf(g_repo, sizeof g_repo, "library/%s", name) >=
                (int)sizeof g_repo)
                return -1;
        }
    }
    strlower(g_reg_host);
    strlower(g_reg_display);
    if (!g_repo[0] || g_repo[0] == '/' ||
        g_repo[strlen(g_repo) - 1] == '/' || strstr(g_repo, "//"))
        return -1;
    for (const char *p = g_repo; *p; p++) {
        char c = *p;
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' ||
              c == '_' || c == '-' || c == '/'))
            return -1;              /* uppercase included: Docker is lowercase */
    }
    return 0;
}

static int
b64_val(char c)
{
    if (c >= 'A' && c <= 'Z')
        return c - 'A';
    if (c >= 'a' && c <= 'z')
        return c - 'a' + 26;
    if (c >= '0' && c <= '9')
        return c - '0' + 52;
    if (c == '+')
        return 62;
    if (c == '/')
        return 63;
    return -1;
}

static int
b64_decode(const char *in, char *out, size_t cap)
{
    size_t o = 0;
    int acc = 0, nbits = 0;

    for (; *in; in++) {
        int v = b64_val(*in);
        if (v < 0) {
            if (*in == '=')
                break;
            continue;               /* whitespace */
        }
        acc = (acc << 6) | v;
        nbits += 6;
        if (nbits >= 8) {
            nbits -= 8;
            if (o + 1 >= cap)
                return -1;
            out[o++] = (char)((acc >> nbits) & 0xff);
        }
    }
    out[o] = '\0';
    return 0;
}

/* Docker config registry keys vary ("docker.io", "https://index.docker.io/v1/");
 * reduce one to its host for comparison. */
static void
config_host_key(const char *key, char *dst, size_t cap)
{
    const char *p = strstr(key, "://");
    size_t n;

    p = p ? p + 3 : key;
    n = strcspn(p, "/");
    if (n >= cap)
        n = cap - 1;
    memcpy(dst, p, n);
    dst[n] = '\0';
    strlower(dst);
}

static int
creds_match(const char *key)
{
    char norm[512];

    config_host_key(key, norm, sizeof norm);
    if (strcmp(norm, g_reg_host) == 0 ||
        strcmp(norm, g_reg_display) == 0)
        return 1;
    if (strcmp(g_reg_display, "docker.io") == 0 &&
        strcmp(norm, "index.docker.io") == 0)
        return 1;
    return 0;
}

/* Run `docker-credential-<helper> get` with server_url on stdin, parsing
 * `{"Username":"...","Secret":"..."}` from stdout. Returns 0 on success. */
static int
run_cred_helper(const char *helper, const char *server_url)
{
    char bin[256];
    int in_p[2], out_p[2];
    pid_t pid;
    struct sbuf out = { 0 };
    struct json *j = NULL;
    int status = 0, rc = -1;

    if (!helper || !helper[0])
        return -1;
    for (const char *p = helper; *p; p++) {
        char c = *p;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.'))
            return -1;
    }
    if (snprintf(bin, sizeof bin, "docker-credential-%s", helper) >=
        (int)sizeof bin)
        return -1;
    if (pipe(in_p) != 0)
        return -1;
    if (pipe(out_p) != 0) {
        close(in_p[0]);
        close(in_p[1]);
        return -1;
    }

    pid = fork();
    if (pid < 0) {
        close(in_p[0]); close(in_p[1]);
        close(out_p[0]); close(out_p[1]);
        return -1;
    }
    if (pid == 0) {
        int devnull = open("/dev/null", O_WRONLY);
        dup2(in_p[0], STDIN_FILENO);
        dup2(out_p[1], STDOUT_FILENO);
        if (devnull >= 0) {
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        close(in_p[0]); close(in_p[1]);
        close(out_p[0]); close(out_p[1]);
        char *argv[] = { bin, "get", NULL };
        execvp(bin, argv);
        _exit(127);
    }

    close(in_p[0]);
    close(out_p[1]);
    {
        size_t sl = strlen(server_url);
        ssize_t w = write(in_p[1], server_url, sl);
        (void)w;
        w = write(in_p[1], "\n", 1);
        (void)w;
    }
    close(in_p[1]);

    for (;;) {
        char buf[4096];
        ssize_t r = read(out_p[0], buf, sizeof buf);
        if (r <= 0)
            break;
        if (out.len + (size_t)r > 65536)
            break;
        if (sb_putn(&out, buf, (size_t)r) != 0)
            break;
    }
    close(out_p[0]);
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
        ;
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0 || !out.buf)
        goto done;

    j = json_parse(out.buf, out.len);
    if (!j)
        goto done;
    {
        const char *user = json_str(json_get(j, "Username"));
        const char *pass = json_str(json_get(j, "Secret"));
        if (user && pass && user[0] &&
            strlen(user) < sizeof g_cred_user &&
            strlen(pass) < sizeof g_cred_pass) {
            strcpy(g_cred_user, user);
            strcpy(g_cred_pass, pass);
            g_have_creds = 1;
            rc = 0;
        }
    }
done:
    if (out.buf)
        scrub_buf(out.buf, out.len);
    free(out.buf);
    json_free(j);
    return rc;
}

static void
try_cred_helper(const char *helper)
{
    if (strcmp(g_reg_display, "docker.io") == 0) {
        if (run_cred_helper(helper, "https://index.docker.io/v1/") == 0)
            return;
    }
    (void)run_cred_helper(helper, g_reg_display);
}

/* Load registry credentials for this pull's host from a docker config file,
 * checking credHelpers, inline auths, and credsStore in Docker's precedence
 * order. A missing file is fine unless the user named one explicitly. */
static int
load_creds(const char *path, int explicit_path)
{
    char defpath[4096];
    size_t len = 0;
    unsigned char *data;
    struct json *root, *auths, *helpers;

    if (!path) {
        const char *home = getenv("HOME");
        if (!home || !home[0] ||
            snprintf(defpath, sizeof defpath, "%s/.docker/config.json",
                     home) >= (int)sizeof defpath)
            return 0;
        path = defpath;
    }
    data = read_file_cap(path, 4u << 20, &len);
    if (!data) {
        if (explicit_path)
            fprintf(stderr, "%s: cannot read credentials file %s\n",
                    progname, path);
        return explicit_path ? -1 : 0;
    }
    root = json_parse(data, len);
    free(data);
    if (!root)
        return explicit_path ? -1 : 0;

    helpers = json_get(root, "credHelpers");
    if (helpers && helpers->type == JSON_OBJ) {
        for (size_t i = 0; i < helpers->len && !g_have_creds; i++) {
            if (!creds_match(helpers->keys[i]))
                continue;
            const char *h = json_str(helpers->items[i]);
            if (h && h[0])
                try_cred_helper(h);
        }
    }

    auths = json_get(root, "auths");
    if (!g_have_creds && auths && auths->type == JSON_OBJ) {
        for (size_t i = 0; i < auths->len && !g_have_creds; i++) {
            struct json *e, *a;
            const char *user, *pass;

            if (!creds_match(auths->keys[i]))
                continue;
            e = auths->items[i];
            a = json_get(e, "auth");
            if (a && a->type == JSON_STR) {
                char dec[1024], *colon;
                if (b64_decode(a->str, dec, sizeof dec) != 0)
                    continue;
                colon = strchr(dec, ':');
                if (!colon)
                    continue;
                *colon = '\0';
                if (strlen(dec) >= sizeof g_cred_user ||
                    strlen(colon + 1) >= sizeof g_cred_pass)
                    continue;
                strcpy(g_cred_user, dec);
                strcpy(g_cred_pass, colon + 1);
                g_have_creds = 1;
                break;
            }
            user = json_str(json_get(e, "username"));
            pass = json_str(json_get(e, "password"));
            if (user && pass && strlen(user) < sizeof g_cred_user &&
                strlen(pass) < sizeof g_cred_pass) {
                strcpy(g_cred_user, user);
                strcpy(g_cred_pass, pass);
                g_have_creds = 1;
            }
        }
    }
    if (!g_have_creds) {
        const char *store = json_str(json_get(root, "credsStore"));
        if (store && store[0])
            try_cred_helper(store);
    }
    json_free(root);
    return 0;
}

/* Collect jobs from a fetched index, recursing into nested indexes. */
static int
pull_resolve_index(struct json *idx, int depth)
{
    struct json *mans = json_get(idx, "manifests");
    int rc = -1;

    if (depth > 4 || !mans || mans->type != JSON_ARR)
        return die("index has no manifests array");
    rc = 0;
    for (size_t i = 0; i < mans->len; i++) {
        struct json *entry = mans->items[i];
        const char *mt = json_str(json_get(entry, "mediaType"));
        const char *digstr = json_str(json_get(entry, "digest"));
        struct json *platform = json_get(entry, "platform");
        const char *os = json_str(json_get(platform, "os"));
        const char *arch = json_str(json_get(platform, "architecture"));
        char dig[CAS_HASH_HEX + 1], token[IMAGESET_VARIANTLEN];

        if (os && strcmp(os, "linux") != 0)
            continue;
        if (parse_digest(digstr, dig) != 0)
            return die("manifest entry without a sha256 digest");
        if (mt && (strstr(mt, "image.index") ||
                   strstr(mt, "manifest.list"))) {
            size_t blen = 0;
            unsigned char *data =
                fetch_digest_mem(dig, 1, JOCI_MAX_BLOB_JSON, &blen);
            struct json *sub;
            if (!data)
                return -1;
            if (save_blob(dig, data, blen) != 0) {
                free(data);
                return die("cannot write index blob to the cache");
            }
            sub = json_parse(data, blen);
            free(data);
            if (!sub)
                return die("nested index is not valid JSON");
            rc = pull_resolve_index(sub, depth + 1);
            json_free(sub);
            if (rc != 0)
                return rc;
            continue;
        }
        map_arch_token(arch, g_nwant ? g_want[0] : HOST_ARCH_TOKEN, token);
        if (!wanted_token(token) || job_for_token(token))
            continue;
        if (g_jobs.n == g_jobs.cap) {
            int cap = g_jobs.cap ? g_jobs.cap * 2 : 4;
            struct job *v = realloc(g_jobs.v, (size_t)cap * sizeof *v);
            if (!v)
                return die("out of memory");
            g_jobs.v = v;
            g_jobs.cap = cap;
        }
        struct job *j = &g_jobs.v[g_jobs.n++];
        memset(j, 0, sizeof *j);
        strcpy(j->token, token);
        strcpy(j->manifest_digest, dig);
    }
    return rc;
}

static struct job *
add_job(const char *token, const char *manifest_digest)
{
    if (g_jobs.n == g_jobs.cap) {
        int cap = g_jobs.cap ? g_jobs.cap * 2 : 4;
        struct job *v = realloc(g_jobs.v, (size_t)cap * sizeof *v);
        if (!v)
            return NULL;
        g_jobs.v = v;
        g_jobs.cap = cap;
    }
    struct job *j = &g_jobs.v[g_jobs.n++];
    memset(j, 0, sizeof *j);
    snprintf(j->token, sizeof j->token, "%s", token);
    strcpy(j->manifest_digest, manifest_digest);
    return j;
}

/* Fetch a manifest and its config into the cache so load_job can read them
 * through the shared blob path. */
static int
fetch_job_blobs(struct job *j)
{
    size_t mlen = 0, clen = 0;
    unsigned char *mdata, *cdata;
    struct json *man;
    char cfgdig[CAS_HASH_HEX + 1];

    mdata = fetch_digest_mem(j->manifest_digest, 1, JOCI_MAX_BLOB_JSON, &mlen);
    if (!mdata)
        return -1;
    if (save_blob(j->manifest_digest, mdata, mlen) != 0) {
        free(mdata);
        return die("cannot write manifest blob to the cache");
    }
    man = json_parse(mdata, mlen);
    free(mdata);
    if (!man)
        return die("manifest is not valid JSON");
    if (parse_digest(json_str(json_get(json_get(man, "config"), "digest")),
                     cfgdig) != 0) {
        json_free(man);
        return die("manifest config without a sha256 digest");
    }
    json_free(man);
    cdata = fetch_digest_mem(cfgdig, 0, JOCI_MAX_BLOB_JSON, &clen);
    if (!cdata)
        return -1;
    if (save_blob(cfgdig, cdata, clen) != 0) {
        free(cdata);
        return die("cannot write config blob to the cache");
    }
    free(cdata);
    return 0;
}

static int
cmd_pull(int argc, char **argv)
{
    const char *depot = NULL, *refname = "root", *name = NULL;
    const char *image = NULL, *creds_file = NULL, *cli_user = NULL;
    char cachebuf[4096] = "", tag[256], digest[CAS_HASH_HEX + 1], tophex[65];
    unsigned char *top = NULL;
    size_t top_len = 0;
    struct json *topjson = NULL;
    int has_digest = 0, password_stdin = 0, rc = 1;
    long code = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-d") == 0 && i + 1 < argc)
            depot = argv[++i];
        else if (strcmp(argv[i], "--ref") == 0 && i + 1 < argc)
            refname = argv[++i];
        else if (strcmp(argv[i], "--name") == 0 && i + 1 < argc)
            name = argv[++i];
        else if (strcmp(argv[i], "--arch") == 0 && i + 1 < argc) {
            g_want_explicit = 1;
            add_want(argv[++i]);
        } else if (strcmp(argv[i], "--cache") == 0 && i + 1 < argc) {
            if (snprintf(cachebuf, sizeof cachebuf, "%s", argv[++i]) >=
                (int)sizeof cachebuf)
                return die("cache path too long");
        } else if (strcmp(argv[i], "--creds-file") == 0 && i + 1 < argc)
            creds_file = argv[++i];
        else if ((strcmp(argv[i], "--user") == 0 ||
                  strcmp(argv[i], "-u") == 0) && i + 1 < argc)
            cli_user = argv[++i];
        else if (strcmp(argv[i], "--password-stdin") == 0)
            password_stdin = 1;
        else if (strcmp(argv[i], "--no-prompt") == 0)
            g_no_prompt = 1;
        else if (strcmp(argv[i], "--plain-http") == 0)
            g_plain_http = 1;
        else if (!image)
            image = argv[i];
        else {
            fprintf(stderr, "%s: unexpected argument %s\n", progname,
                    argv[i]);
            return 1;
        }
    }
    if (!depot || !image) {
        fprintf(stderr,
                "usage: %s pull -d <depot> [--ref <name>] [--name <s>] "
                "[--arch <token>]... [--cache <dir>] [--creds-file <file>] "
                "[--user <name>] [--password-stdin] [--no-prompt] "
                "[--plain-http] <image>[:<tag>|@<digest>]\n", progname);
        return 1;
    }
    if (g_nwant == 0) {
        if (strcmp(HOST_ARCH_TOKEN, "unknown") == 0) {
            die("cannot determine the host architecture; pass --arch");
            return 1;
        }
        add_want(HOST_ARCH_TOKEN);
    }
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != 0)
        return die("cannot initialize libcurl");
    if (parse_ref(image, tag, sizeof tag, digest, &has_digest) != 0) {
        fprintf(stderr, "%s: %s is not a valid image reference\n", progname,
                image);
        return 1;
    }
    strcpy(g_scheme,
           (g_plain_http && is_loopback_host(g_reg_host)) ? "http" : "https");
    if (load_creds(creds_file, creds_file != NULL) != 0)
        return 1;
    if (cli_user) {
        if (strlen(cli_user) >= sizeof g_cred_user)
            return die("username too long");
        strcpy(g_cred_user, cli_user);
        g_have_creds = 0;           /* explicit --user overrides config creds */
    }
    if (password_stdin) {
        if (!g_cred_user[0]) {
            die("--password-stdin requires --user");
            return 1;
        }
        if (read_password_stdin() != 0) {
            die("failed to read password from stdin");
            return 1;
        }
    }

    /* The blob cache, shaped like an OCI layout. */
    if (!cachebuf[0]) {
        const char *env = getenv("JOCI_CACHE");
        const char *home = getenv("HOME");
        const char *base = env && env[0] ? env : NULL;
        if (base) {
            if (snprintf(cachebuf, sizeof cachebuf, "%s", base) >=
                (int)sizeof cachebuf)
                return die("cache path too long");
        } else if (home && home[0]) {
            if (snprintf(cachebuf, sizeof cachebuf, "%s/.cache/jotun/joci",
                         home) >= (int)sizeof cachebuf)
                return die("cache path too long");
        } else {
            die("no cache directory: pass --cache or set JOCI_CACHE or HOME");
            return 1;
        }
    }
    {
        char sub[4096];
        if (mkdir_p(cachebuf) != 0 ||
            snprintf(sub, sizeof sub, "%s/blobs/sha256", cachebuf) >=
                (int)sizeof sub ||
            mkdir_p(sub) != 0) {
            fprintf(stderr, "%s: cannot create cache directory %s\n",
                    progname, cachebuf);
            return 1;
        }
    }
    g_blobdir = cachebuf;

    /* Fetch the top document (index or single manifest). */
    {
        char url[4096], ref[288];
        if (has_digest)
            snprintf(ref, sizeof ref, "sha256:%s", digest);
        else
            snprintf(ref, sizeof ref, "%s", tag);
        if (manifest_url(url, sizeof url, ref) != 0)
            return die("image URL too long");
        top = fetch_mem_url(url, 1, JOCI_MAX_BLOB_JSON, &top_len, &code);
        if (!top) {
            fprintf(stderr, "%s: cannot fetch %s (HTTP %ld)\n", progname,
                    image, code);
            return 1;
        }
    }
    sha256_hex(top, top_len, tophex);
    if (has_digest && strcmp(tophex, digest) != 0) {
        fprintf(stderr, "%s: fetched document does not match pinned digest "
                "sha256:%s\n", progname, digest);
        goto done;
    }
    topjson = json_parse(top, top_len);
    if (!topjson) {
        die("registry returned a document that is not valid JSON");
        goto done;
    }

    /* Upstream identity: normalized <registry>/<repo>@sha256:<top>. */
    free(g_source.buf);
    memset(&g_source, 0, sizeof g_source);
    if (sb_puts(&g_source, g_reg_display) != 0 ||
        sb_puts(&g_source, "/") != 0 || sb_puts(&g_source, g_repo) != 0 ||
        sb_puts(&g_source, "@sha256:") != 0 || sb_puts(&g_source, tophex) != 0)
        goto done;

    if (json_get(topjson, "manifests")) {
        if (save_blob(tophex, top, top_len) != 0 ||
            pull_resolve_index(topjson, 0) != 0)
            goto done;
        if (g_jobs.n == 0) {
            die("no manifest for the requested architecture");
            goto done;
        }
        for (int i = 0; i < g_nwant; i++) {
            int found = 0;
            for (int k = 0; k < g_jobs.n; k++)
                if (strcmp(g_jobs.v[k].token, g_want[i]) == 0)
                    found = 1;
            if (!found) {
                fprintf(stderr, "%s: no image for architecture %s\n",
                        progname, g_want[i]);
                goto done;
            }
        }
        for (int i = 0; i < g_jobs.n; i++) {
            if (fetch_job_blobs(&g_jobs.v[i]) != 0)
                goto done;
        }
    } else {
        /* A single-arch manifest: its config names the architecture. */
        char cfgdig[CAS_HASH_HEX + 1], token[IMAGESET_VARIANTLEN];
        size_t clen = 0;
        unsigned char *cdata;
        struct json *cfg;
        const char *carch;

        if (parse_digest(json_str(json_get(json_get(topjson, "config"),
                                           "digest")),
                         cfgdig) != 0) {
            die("manifest config without a sha256 digest");
            goto done;
        }
        cdata = fetch_digest_mem(cfgdig, 0, JOCI_MAX_BLOB_JSON, &clen);
        if (!cdata)
            goto done;
        cfg = json_parse(cdata, clen);
        if (!cfg) {
            free(cdata);
            die("config is not valid JSON");
            goto done;
        }
        carch = json_str(json_get(cfg, "architecture"));
        map_arch_token(carch, g_want[0], token);
        json_free(cfg);
        if (g_want_explicit && !wanted_token(token)) {
            fprintf(stderr, "%s: image is for architecture %s, not one of "
                    "the requested architectures\n", progname, token);
            free(cdata);
            goto done;
        }
        if (!wanted_token(token))
            strcpy(g_want[0], token);
        if (!add_job(token, tophex)) {
            free(cdata);
            die("out of memory");
            goto done;
        }
        if (save_blob(tophex, top, top_len) != 0 ||
            save_blob(cfgdig, cdata, clen) != 0) {
            free(cdata);
            die("cannot write blob to the cache");
            goto done;
        }
        free(cdata);
    }
    for (int i = 0; i < g_jobs.n; i++) {
        if (load_job(&g_jobs.v[i]) != 0)
            goto done;
    }

    /* Already-current pre-check before the (potentially large) layer
     * downloads, opening the depot only momentarily. */
    g_store = cas_new(depot);
    if (!g_store) {
        fprintf(stderr, "%s: cannot open depot %s\n", progname, depot);
        goto done;
    }
    g_ct = cas_tree_new(g_store);
    {
        int cur = g_ct && already_current(refname);
        cas_tree_free(g_ct);
        cas_free(g_store);
        g_ct = NULL;
        g_store = NULL;
        if (cur) {
            fprintf(stderr, "%s: %s already holds this image\n", progname,
                    refname);
            rc = 0;
            goto done;
        }
    }

    for (int i = 0; i < g_jobs.n; i++) {
        for (int k = 0; k < g_jobs.v[i].nlayers; k++) {
            if (fetch_layer_blob(g_jobs.v[i].layers[k].digest,
                                 g_jobs.v[i].layers[k].size) != 0)
                goto done;
        }
    }

    if (!name) {
        const char *slash = strrchr(g_repo, '/');
        name = slash ? slash + 1 : g_repo;
    }
    rc = run_jobs(depot, refname, name) == 0 ? 0 : 1;

done:
    scrub_buf(g_cred_pass, sizeof g_cred_pass);
    scrub_buf(g_token, sizeof g_token);
    if (topjson)
        json_free(topjson);
    free(top);
    return rc;
}

static void
usage(void)
{
    fprintf(stderr,
            "usage: %s import -d <depot> [--ref <name>] [--name <s>] "
            "[--arch <token>]... <oci-layout>\n"
            "       %s pull -d <depot> [--ref <name>] [--name <s>] "
            "[--arch <token>]... [--cache <dir>] [--creds-file <file>] "
            "[--plain-http] <image>[:<tag>|@<digest>]\n",
            progname, progname);
}

int
main(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[1], "import") == 0)
        return cmd_import(argc - 1, argv + 1);
    if (argc >= 2 && strcmp(argv[1], "pull") == 0)
        return cmd_pull(argc - 1, argv + 1);
    usage();
    return 1;
}

