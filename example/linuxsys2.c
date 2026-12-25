/* linuxsys2.c : exercise readv, fsync/fdatasync, times, rlimits, statfs/fstatfs,
 * and waitid. Runs as a static Linux binary in the bin guest. */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/statfs.h>
#include <sys/times.h>
#include <sys/uio.h>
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

int
main(void)
{
    /* 1. readv */
    int fd = open("/tmp/sys2.txt", O_CREAT | O_RDWR | O_TRUNC, 0644);
    check(fd >= 0, "open /tmp/sys2.txt");
    const char *msg = "hello world!";
    check(write(fd, msg, 12) == 12, "write 12 bytes");
    check(lseek(fd, 0, SEEK_SET) == 0, "lseek 0");
    char b1[6] = {0}, b2[8] = {0};
    struct iovec iov[2] = { { b1, 5 }, { b2, 7 } };
    check(readv(fd, iov, 2) == 12 &&
          strcmp(b1, "hello") == 0 && strcmp(b2, " world!") == 0,
          "readv scatters across 2 iovecs");

    /* 2. fsync / fdatasync */
    check(fsync(fd) == 0, "fsync regular file");
    check(fdatasync(fd) == 0, "fdatasync regular file");
    check(fsync(999) < 0 && errno == EBADF, "fsync bad fd -> EBADF");
    int pfd[2];
    check(pipe(pfd) == 0, "pipe");
    check(fsync(pfd[0]) < 0 && errno == EINVAL, "fsync pipe -> EINVAL");
    close(pfd[0]);
    close(pfd[1]);

    /* 3. statfs / fstatfs */
    struct statfs sf;
    memset(&sf, 0, sizeof sf);
    check(statfs("/proc", &sf) == 0 && sf.f_type == 0x9fa0 && sf.f_bsize > 0,
          "statfs /proc -> PROC_SUPER_MAGIC");
    memset(&sf, 0, sizeof sf);
    check(fstatfs(fd, &sf) == 0 && sf.f_blocks > 0 && sf.f_namelen == 255,
          "fstatfs regular file");
    close(fd);
    unlink("/tmp/sys2.txt");

    /* 4. times */
    struct tms tm;
    clock_t t = times(&tm);
    check(t != (clock_t)-1, "times succeeds");

    /* 5. getrlimit / setrlimit */
    struct rlimit rl;
    check(getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur > 0,
          "getrlimit RLIMIT_NOFILE");
    check(setrlimit(RLIMIT_NOFILE, &rl) == 0, "setrlimit RLIMIT_NOFILE");

    /* 6. waitid (WNOWAIT then reap, plus WNOHANG) */
    pid_t pid = fork();
    if (pid == 0)
        _exit(42);
    siginfo_t si;
    memset(&si, 0, sizeof si);
    check(waitid(P_PID, (id_t)pid, &si, WEXITED | WNOWAIT) == 0 &&
          si.si_signo == SIGCHLD && si.si_code == CLD_EXITED &&
          si.si_pid == pid && si.si_status == 42,
          "waitid WNOWAIT peeks child status 42");
    memset(&si, 0, sizeof si);
    check(waitid(P_PID, (id_t)pid, &si, WEXITED) == 0 &&
          si.si_pid == pid && si.si_status == 42,
          "waitid reaps child status 42");
    check(waitid(P_PID, (id_t)pid, &si, WEXITED) < 0 && errno == ECHILD,
          "waitid after reap -> ECHILD");

    return fails ? 1 : 0;
}
