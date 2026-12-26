/* linuxdev.c : a static Linux test for the guest's synthetic /dev.
 *
 * Exercises the character devices the libOS emulates in-guest (no host round
 * trip): null, zero, full, random, urandom, tty/console. Also checks that the
 * /dev/stdin, /dev/stdout, /dev/stderr aliases are symlinks into
 * /proc/self/fd, so opening one reopens the process's real fd 0/1/2 rather than
 * a dead synthetic node, that stat reports a character device with the real
 * major/minor device numbers, and that /dev lists its nodes. Run with
 * `make linux-example EXAMPLE_PROG=linuxdev`. An ordinary Linux binary. */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

static void
puts2(const char *s)
{
    write(1, s, strlen(s));
}

static int fails;

static void
check(int ok, const char *what)
{
    puts2(ok ? "[ok]   " : "[FAIL] ");
    puts2(what);
    puts2("\n");
    if (!ok)
        fails++;
}

int
main(void)
{
    char buf[64];

    /* /dev/null: write is swallowed, read is immediate EOF. */
    int fd = open("/dev/null", O_RDWR);
    check(fd >= 0, "open /dev/null");
    check(write(fd, "discard me", 10) == 10, "write /dev/null returns count");
    check(read(fd, buf, sizeof buf) == 0, "read /dev/null is EOF");
    close(fd);

    /* /dev/zero: an endless run of zero bytes. */
    fd = open("/dev/zero", O_RDONLY);
    check(fd >= 0, "open /dev/zero");
    memset(buf, 0xff, sizeof buf);
    long n = read(fd, buf, sizeof buf);
    int allzero = (n == (long)sizeof buf);
    for (long i = 0; i < n; i++)
        if (buf[i] != 0)
            allzero = 0;
    check(allzero, "read /dev/zero gives zeros");
    close(fd);

    /* /dev/full: reads zeros, but a write fails with ENOSPC. */
    fd = open("/dev/full", O_RDWR);
    check(fd >= 0, "open /dev/full");
    check(read(fd, buf, 8) == 8, "read /dev/full gives data");
    errno = 0;
    check(write(fd, "x", 1) < 0 && errno == ENOSPC, "write /dev/full is ENOSPC");
    close(fd);

    /* /dev/urandom: fills the buffer; not all bytes should be equal. */
    fd = open("/dev/urandom", O_RDONLY);
    check(fd >= 0, "open /dev/urandom");
    memset(buf, 0, sizeof buf);
    n = read(fd, buf, 32);
    int varied = (n == 32);
    int differ = 0;
    for (int i = 1; i < 32; i++)
        if (buf[i] != buf[0])
            differ = 1;
    check(varied && differ, "read /dev/urandom varies");
    close(fd);

    /* A shell redirect `>/dev/null` opens with O_CREAT|O_TRUNC. It must still
     * reach the device, not fall through and create an overlay regular file. */
    fd = open("/dev/null", O_WRONLY | O_CREAT | O_TRUNC, 0666);
    check(fd >= 0 && write(fd, "redir", 5) == 5, "redirect >/dev/null swallows");
    if (fd >= 0)
        close(fd);

    /* stat reports a character device, not a regular file. */
    struct stat st;
    check(stat("/dev/null", &st) == 0 && S_ISCHR(st.st_mode), "stat /dev/null is CHR");
    check(stat("/dev", &st) == 0 && S_ISDIR(st.st_mode), "stat /dev is a directory");

    /* stat reports the real device numbers, not 0:0. */
    check(stat("/dev/null", &st) == 0 && major(st.st_rdev) == 1 && minor(st.st_rdev) == 3,
          "stat /dev/null rdev is 1:3");
    check(stat("/dev/zero", &st) == 0 && major(st.st_rdev) == 1 && minor(st.st_rdev) == 5,
          "stat /dev/zero rdev is 1:5");
    check(stat("/dev/tty", &st) == 0 && major(st.st_rdev) == 5 && minor(st.st_rdev) == 0,
          "stat /dev/tty rdev is 5:0");
    /* fstat on an open device fd reports the same rdev. */
    fd = open("/dev/zero", O_RDONLY);
    check(fd >= 0 && fstat(fd, &st) == 0 && major(st.st_rdev) == 1 &&
          minor(st.st_rdev) == 5, "fstat /dev/zero rdev is 1:5");
    if (fd >= 0)
        close(fd);

    /* /dev/stdin reopens the process's real fd 0: redirect fd 0 at a file,
     * then read it back through /dev/stdin. */
    {
        int tf = open("/tmp/devin.txt", O_RDWR | O_CREAT | O_TRUNC, 0644);
        check(tf >= 0 && write(tf, "STDIN-DATA", 10) == 10, "seed /tmp/devin.txt");
        int old0 = dup(0);
        dup2(tf, 0);
        close(tf);
        int sfd = open("/dev/stdin", O_RDONLY);
        memset(buf, 0, sizeof buf);
        long rn = sfd >= 0 ? read(sfd, buf, sizeof buf) : -1;
        if (sfd >= 0)
            close(sfd);
        dup2(old0, 0);
        close(old0);
        check(rn == 10 && memcmp(buf, "STDIN-DATA", 10) == 0,
              "/dev/stdin reopens the real fd 0");
    }

    /* /dev/stdout reaches the process's real fd 1: redirect fd 1 at a file,
     * write through /dev/stdout, then read the file back. The checks run after
     * fd 1 is restored so the result lines still reach the console. */
    {
        int tf = open("/tmp/devout.txt", O_RDWR | O_CREAT | O_TRUNC, 0644);
        int ok_open = tf >= 0;
        int old1 = dup(1);
        dup2(tf, 1);
        int sfd = open("/dev/stdout", O_WRONLY);
        int ok_write = sfd >= 0 && write(sfd, "OUT", 3) == 3;
        if (sfd >= 0)
            close(sfd);
        dup2(old1, 1);
        close(old1);
        lseek(tf, 0, SEEK_SET);
        memset(buf, 0, sizeof buf);
        long rn = tf >= 0 ? read(tf, buf, sizeof buf) : -1;
        if (tf >= 0)
            close(tf);
        check(ok_open, "seed /tmp/devout.txt");
        check(ok_write && rn == 3 && memcmp(buf, "OUT", 3) == 0,
              "/dev/stdout reaches the real fd 1");
    }

    /* The fd aliases report as symlinks, not character devices. */
    check(lstat("/dev/stdin", &st) == 0 && S_ISLNK(st.st_mode),
          "lstat /dev/stdin is a symlink");

    /* /dev lists its nodes. */
    DIR *d = opendir("/dev");
    check(d != NULL, "opendir /dev");
    int saw_null = 0, saw_zero = 0, saw_random = 0;
    int saw_stdin = 0, saw_stdout = 0, saw_stderr = 0, saw_fd = 0;
    if (d) {
        struct dirent *de;
        while ((de = readdir(d))) {
            if (strcmp(de->d_name, "null") == 0)
                saw_null = 1;
            else if (strcmp(de->d_name, "zero") == 0)
                saw_zero = 1;
            else if (strcmp(de->d_name, "random") == 0)
                saw_random = 1;
            else if (strcmp(de->d_name, "stdin") == 0)
                saw_stdin = 1;
            else if (strcmp(de->d_name, "stdout") == 0)
                saw_stdout = 1;
            else if (strcmp(de->d_name, "stderr") == 0)
                saw_stderr = 1;
            else if (strcmp(de->d_name, "fd") == 0)
                saw_fd = 1;
        }
        closedir(d);
    }
    check(saw_null && saw_zero && saw_random, "readdir /dev sees the nodes");
    check(saw_fd && saw_stdin && saw_stdout && saw_stderr,
          "readdir /dev sees the fd aliases");

    /* /dev/stdout reaches the console. */
    fd = open("/dev/stdout", O_WRONLY);
    check(fd >= 0, "open /dev/stdout");
    if (fd >= 0) {
        write(fd, "dev: hello via /dev/stdout\n", 27);
        close(fd);
    }

    puts2(fails ? "linuxdev: FAILED\n" : "linuxdev: all ok\n");
    return fails ? 1 : 0;
}
