/* linuxfsops.c : rename, truncate, symlink, and statx on the writable overlay.
 *
 * Exercises file/directory rename (including subtree prefix rewrite and EXDEV
 * on a read-only source), truncate/ftruncate (shrink, zero-fill extend, and
 * error cases), symlink/readlink (absolute, relative, dangling, lstat vs stat),
 * and raw statx(2) (path, AT_SYMLINK_NOFOLLOW, AT_EMPTY_PATH). */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

static int fails;

static void
check(int ok, const char *what)
{
    printf("%s %s\n", ok ? "[ok]  " : "[FAIL]", what);
    if (!ok)
        fails++;
}

/* Kernel struct statx layout (independent of libc header version). */
struct raw_statx_ts {
    int64_t  tv_sec;
    uint32_t tv_nsec;
    int32_t  __reserved;
};

struct raw_statx {
    uint32_t stx_mask;
    uint32_t stx_blksize;
    uint64_t stx_attributes;
    uint32_t stx_nlink;
    uint32_t stx_uid;
    uint32_t stx_gid;
    uint16_t stx_mode;
    uint16_t __spare0;
    uint64_t stx_ino;
    uint64_t stx_size;
    uint64_t stx_blocks;
    uint64_t stx_attributes_mask;
    struct raw_statx_ts stx_atime;
    struct raw_statx_ts stx_btime;
    struct raw_statx_ts stx_ctime;
    struct raw_statx_ts stx_mtime;
    uint32_t stx_rdev_major, stx_rdev_minor;
    uint32_t stx_dev_major, stx_dev_minor;
    uint64_t stx_mnt_id;
    uint64_t __spare2[13];
};

#ifndef AT_EMPTY_PATH
#define AT_EMPTY_PATH 0x1000
#endif
#ifndef STATX_BASIC_STATS
#define STATX_BASIC_STATS 0x000007ffu
#endif

static int
write_file(const char *path, const char *data, size_t len)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        return -1;
    ssize_t w = write(fd, data, len);
    close(fd);
    return w == (ssize_t)len ? 0 : -1;
}

static ssize_t
read_file(const char *path, char *buf, size_t cap)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;
    ssize_t r = read(fd, buf, cap);
    close(fd);
    return r;
}

int
main(void)
{
    char buf[64];
    struct stat st;
    struct raw_statx sx;

    setvbuf(stdout, NULL, _IONBF, 0);

    /* ---- rename / renameat ---- */
    check(mkdir("/tmp/fsops", 0755) == 0, "mkdir /tmp/fsops");
    check(write_file("/tmp/fsops/a", "alpha", 5) == 0, "create file a");
    check(rename("/tmp/fsops/a", "/tmp/fsops/b") == 0, "rename a -> b");
    errno = 0;
    check(stat("/tmp/fsops/a", &st) == -1 && errno == ENOENT, "old name gone");
    check(read_file("/tmp/fsops/b", buf, sizeof buf) == 5 &&
          memcmp(buf, "alpha", 5) == 0, "new name has data");

    /* Overwrite an existing destination. */
    check(write_file("/tmp/fsops/c", "gamma", 5) == 0, "create file c");
    check(rename("/tmp/fsops/b", "/tmp/fsops/c") == 0, "rename overwrites dest");
    check(read_file("/tmp/fsops/c", buf, sizeof buf) == 5 &&
          memcmp(buf, "alpha", 5) == 0, "overwritten dest has source data");

    /* Directory rename carries its descendants. */
    check(mkdir("/tmp/fsops/d1", 0755) == 0 &&
          write_file("/tmp/fsops/d1/leaf", "nested", 6) == 0,
          "create dir with child");
    check(rename("/tmp/fsops/d1", "/tmp/fsops/d2") == 0, "rename directory");
    check(read_file("/tmp/fsops/d2/leaf", buf, sizeof buf) == 6 &&
          memcmp(buf, "nested", 6) == 0, "child moved with directory");

    /* renameat with dirfd. */
    int dfd = open("/tmp/fsops", O_RDONLY | O_DIRECTORY);
    check(dfd >= 0 && renameat(dfd, "c", dfd, "c2") == 0 &&
          stat("/tmp/fsops/c2", &st) == 0, "renameat with dirfd");
    close(dfd);

    errno = 0;
    check(rename("/tmp/fsops/missing", "/tmp/fsops/x") == -1 && errno == ENOENT,
          "rename missing is ENOENT");

    /* Renaming off a read-only mount (here: this test binary itself, wherever
     * the harness put it) into the overlay is EXDEV, so callers fall back to
     * copy-and-delete. */
    {
        const char *self = (const char *)getauxval(AT_EXECFN);
        int ok = 0;
        if (self) {
            errno = 0;
            ok = rename(self, "/tmp/fsops/selfx") == -1 &&
                 errno == (geteuid() ? EACCES : EXDEV);
        }
        check(ok, "rename off read-only source is EXDEV");
    }

    /* ---- truncate / ftruncate ---- */
    check(write_file("/tmp/fsops/tr", "0123456789", 10) == 0, "create tr");
    check(truncate("/tmp/fsops/tr", 4) == 0 &&
          stat("/tmp/fsops/tr", &st) == 0 && st.st_size == 4,
          "truncate shrinks file");
    check(read_file("/tmp/fsops/tr", buf, sizeof buf) == 4 &&
          memcmp(buf, "0123", 4) == 0, "shrunk contents intact");

    /* Extend zero-fills. */
    check(truncate("/tmp/fsops/tr", 8) == 0, "truncate extends file");
    memset(buf, 0xaa, sizeof buf);
    check(read_file("/tmp/fsops/tr", buf, sizeof buf) == 8 &&
          memcmp(buf, "0123\0\0\0\0", 8) == 0, "extended region is zeroed");

    int fd = open("/tmp/fsops/tr", O_RDWR);
    check(fd >= 0 && ftruncate(fd, 2) == 0 &&
          fstat(fd, &st) == 0 && st.st_size == 2, "ftruncate updates open fd");
    close(fd);

    errno = 0;
    check(truncate("/tmp/fsops/d2", 0) == -1 && errno == EISDIR,
          "truncate directory is EISDIR");

    /* ---- symlink / readlink ---- */
    check(symlink("/tmp/fsops/c2", "/tmp/fsops/lnk_abs") == 0,
          "absolute symlink");
    ssize_t rl = readlink("/tmp/fsops/lnk_abs", buf, sizeof buf - 1);
    check(rl == 13 && memcmp(buf, "/tmp/fsops/c2", 13) == 0,
          "readlink returns target");
    check(lstat("/tmp/fsops/lnk_abs", &st) == 0 && S_ISLNK(st.st_mode),
          "lstat sees S_IFLNK");
    check(stat("/tmp/fsops/lnk_abs", &st) == 0 && S_ISREG(st.st_mode) &&
          st.st_size == 5, "stat follows symlink");
    check(read_file("/tmp/fsops/lnk_abs", buf, sizeof buf) == 5 &&
          memcmp(buf, "alpha", 5) == 0, "open/read follows symlink");

    /* Relative symlink. */
    check(symlink("c2", "/tmp/fsops/lnk_rel") == 0, "relative symlink");
    check(read_file("/tmp/fsops/lnk_rel", buf, sizeof buf) == 5 &&
          memcmp(buf, "alpha", 5) == 0, "relative symlink resolves");

    /* Dangling symlink: lstat succeeds, stat is ENOENT. */
    check(symlink("no_such_target", "/tmp/fsops/lnk_dang") == 0,
          "dangling symlink");
    check(lstat("/tmp/fsops/lnk_dang", &st) == 0 && S_ISLNK(st.st_mode),
          "lstat dangling succeeds");
    errno = 0;
    check(stat("/tmp/fsops/lnk_dang", &st) == -1 && errno == ENOENT,
          "stat dangling is ENOENT");

    /* Unlinking a symlink leaves its target intact. */
    check(unlink("/tmp/fsops/lnk_abs") == 0 &&
          stat("/tmp/fsops/c2", &st) == 0, "unlink symlink keeps target");

    /* ---- statx ---- */
    memset(&sx, 0, sizeof sx);
    check(syscall(SYS_statx, AT_FDCWD, "/tmp/fsops/c2", 0,
                  STATX_BASIC_STATS, &sx) == 0 &&
          S_ISREG(sx.stx_mode) && sx.stx_size == 5 && sx.stx_ino != 0,
          "statx regular file");

    memset(&sx, 0, sizeof sx);
    check(syscall(SYS_statx, AT_FDCWD, "/tmp/fsops/lnk_rel",
                  AT_SYMLINK_NOFOLLOW, STATX_BASIC_STATS, &sx) == 0 &&
          S_ISLNK(sx.stx_mode), "statx AT_SYMLINK_NOFOLLOW");

    fd = open("/tmp/fsops/c2", O_RDONLY);
    memset(&sx, 0, sizeof sx);
    check(fd >= 0 && syscall(SYS_statx, fd, "", AT_EMPTY_PATH,
                             STATX_BASIC_STATS, &sx) == 0 &&
          S_ISREG(sx.stx_mode) && sx.stx_size == 5,
          "statx AT_EMPTY_PATH on fd");
    close(fd);

    int dfd2 = open("/tmp/fsops/d2", O_RDONLY | O_DIRECTORY);
    memset(&sx, 0, sizeof sx);
    check(dfd2 >= 0 && syscall(SYS_statx, dfd2, "", AT_EMPTY_PATH,
                               STATX_BASIC_STATS, &sx) == 0 &&
          S_ISDIR(sx.stx_mode), "statx AT_EMPTY_PATH on dirfd");
    close(dfd2);

    printf("linuxfsops: %s\n", fails ? "FAIL" : "ok");
    return fails != 0;
}
