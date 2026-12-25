/* linuxchmod.c : file modes. chmod, fchmod, fchmodat, umask, and the mode that
 * open, mkdir, bind, stat, fstat, and lstat agree on. Works in argv[1], or /tmp;
 * point it at a writable host mount to test modes over 9P. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;

static void
check(int ok, const char *what)
{
    printf("%s %s\n", ok ? "[ok]  " : "[FAIL]", what);
    if (!ok)
        fails++;
}

static int
mode_of(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 ? (int)(st.st_mode & 07777) : -1;
}

static int
fmode_of(int fd)
{
    struct stat st;
    return fstat(fd, &st) == 0 ? (int)(st.st_mode & 07777) : -1;
}

int
main(int argc, char **argv)
{
    const char *dir = argc > 1 ? argv[1] : "/tmp";
    char f[128], g[128], d[128], buf[8];
    struct stat st;
    int fd, status;

    setvbuf(stdout, NULL, _IONBF, 0);
    snprintf(f, sizeof f, "%s/cm.file", dir);
    snprintf(g, sizeof g, "%s/cm.moved", dir);
    snprintf(d, sizeof d, "%s/cm.dir", dir);
    unlink(f);
    unlink(g);
    rmdir(d);

    check(umask(027) == 022, "the default umask is 022");
    fd = open(f, O_RDWR | O_CREAT | O_EXCL, 0666);
    check(fd >= 0 && mode_of(f) == 0640, "open applies the umask");
    check(fmode_of(fd) == 0640, "fstat agrees");
    check(mkdir(d, 0777) == 0 && mode_of(d) == 0750, "mkdir applies the umask");
    pid_t pid = fork();
    if (pid == 0)
        _exit(umask(0) == 027 ? 0 : 1);
    check(waitpid(pid, &status, 0) == pid && status == 0,
          "a child inherits the umask");
    check(umask(022) == 027, "and cannot change its parent's");

    check(chmod(f, 0755) == 0 && mode_of(f) == 0755, "chmod");
    check(fmode_of(fd) == 0755, "an open descriptor sees it");
    check(fchmod(fd, 0600) == 0 && mode_of(f) == 0600, "fchmod");
    check(rename(f, g) == 0 && fchmod(fd, 0640) == 0 && mode_of(g) == 0640,
          "fchmod after a rename");
    close(fd);
    check(chmod(d, 0700) == 0 && mode_of(d) == 0700 && stat(d, &st) == 0 &&
          S_ISDIR(st.st_mode), "chmod a directory");
    int dfd = open(dir, O_RDONLY | O_DIRECTORY);
    check(dfd >= 0 && fchmodat(dfd, "cm.moved", 0604, 0) == 0 &&
          mode_of(g) == 0604, "fchmodat with a directory descriptor");
    close(dfd);
    unlink(g);

    /* A file created read-only is still writable by its creator. */
    fd = open(f, O_RDWR | O_CREAT | O_EXCL, 0444);
    check(fd >= 0 && write(fd, "data", 4) == 4 && fmode_of(fd) == 0444,
          "write to a file created 0444");
    close(fd);
    fd = open(f, O_RDONLY);
    check(fd >= 0 && read(fd, buf, sizeof buf) == 4 && !memcmp(buf, "data", 4) &&
          mode_of(f) == 0444, "and read it back");
    close(fd);
    unlink(f);
    rmdir(d);

    errno = 0;
    check(chmod(f, 0600) == -1 && errno == ENOENT, "a missing file is ENOENT");
    errno = 0;
    check(fchmod(99, 0600) == -1 && errno == EBADF, "a bad descriptor is EBADF");
    check((chmod("/dev/null", 0666) == 0) == (geteuid() == 0),
          "chmod that changes nothing succeeds, for root");

    struct sockaddr_un a = { .sun_family = AF_UNIX };
    strcpy(a.sun_path, "/tmp/cm.sock");
    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    check(bind(s, (struct sockaddr *)&a, sizeof a) == 0 &&
          chmod(a.sun_path, 0770) == 0 && stat(a.sun_path, &st) == 0 &&
          st.st_mode == (S_IFSOCK | 0770), "chmod a bound socket");
    close(s);

    /* stat follows a descriptor link; lstat does not. */
    int p[2];
    check(pipe(p) == 0, "pipe");
    snprintf(f, sizeof f, "/dev/fd/%d", p[0]);
    check(stat(f, &st) == 0 && S_ISFIFO(st.st_mode), "stat /dev/fd/N is the pipe");
    check(lstat(f, &st) == 0 && S_ISLNK(st.st_mode), "lstat /dev/fd/N is a link");
    errno = 0;
    check(open(f, O_RDWR) == -1 && errno == EACCES,
          "a pipe's read end does not open read-write");

    printf("linuxchmod: %s\n", fails ? "FAIL" : "ok");
    return fails != 0;
}
