/* linuxflocktimer.c : exercise flock and timerfd_* (including poll). */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/timerfd.h>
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
    /* 1. flock: shared/exclusive and release on close */
    int fd1 = open("/tmp/locktest", O_CREAT | O_RDWR | O_TRUNC, 0644);
    int fd2 = open("/tmp/locktest", O_RDWR);
    check(fd1 >= 0 && fd2 >= 0, "open lockfile twice");
    check(flock(fd1, LOCK_EX | LOCK_NB) == 0, "fd1 LOCK_EX");
    check(flock(fd2, LOCK_EX | LOCK_NB) < 0 && errno == EWOULDBLOCK,
          "fd2 LOCK_EX|LOCK_NB conflicts");
    check(flock(fd2, LOCK_SH | LOCK_NB) < 0 && errno == EWOULDBLOCK,
          "fd2 LOCK_SH|LOCK_NB conflicts with EX");
    check(flock(fd1, LOCK_SH | LOCK_NB) == 0, "fd1 downgrades EX -> SH");
    check(flock(fd2, LOCK_SH | LOCK_NB) == 0, "fd2 LOCK_SH succeeds with SH");
    check(flock(fd1, LOCK_EX | LOCK_NB) < 0 && errno == EWOULDBLOCK,
          "fd1 upgrade blocked by fd2 SH");
    close(fd2);
    check(flock(fd1, LOCK_EX | LOCK_NB) == 0, "closing fd2 releases its SH lock");

    /* Contention across fork */
    pid_t pid = fork();
    if (pid == 0) {
        int cfd = open("/tmp/locktest", O_RDWR);
        int r = flock(cfd, LOCK_EX | LOCK_NB);
        int err = errno;
        close(cfd);
        _exit((r < 0 && err == EWOULDBLOCK) ? 0 : 1);
    }
    int st = 0;
    check(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0,
          "child sees parent's LOCK_EX");
    close(fd1);
    unlink("/tmp/locktest");

    /* 2. timerfd: one-shot + poll + gettime + nonblock */
    int tfd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
    check(tfd >= 0, "timerfd_create CLOCK_MONOTONIC");
    uint64_t exp = 0;
    check(read(tfd, &exp, sizeof exp) < 0 && errno == EAGAIN,
          "disarmed nonblock timerfd read -> EAGAIN");

    struct itimerspec its;
    memset(&its, 0, sizeof its);
    its.it_value.tv_nsec = 30 * 1000 * 1000;    /* 30 ms */
    check(timerfd_settime(tfd, 0, &its, NULL) == 0, "timerfd_settime 30ms");

    struct itimerspec cur;
    memset(&cur, 0, sizeof cur);
    check(timerfd_gettime(tfd, &cur) == 0 &&
          (cur.it_value.tv_sec > 0 || cur.it_value.tv_nsec > 0),
          "timerfd_gettime reports remaining time");

    struct pollfd pfd = { .fd = tfd, .events = POLLIN };
    int pr = poll(&pfd, 1, 1000);
    check(pr == 1 && (pfd.revents & POLLIN), "poll wakes on timerfd expiration");
    check(read(tfd, &exp, sizeof exp) == (ssize_t)sizeof exp && exp >= 1,
          "read returns expiration count >= 1");
    check(read(tfd, &exp, sizeof exp) < 0 && errno == EAGAIN,
          "one-shot timerfd disarmed after read");
    close(tfd);

    return fails ? 1 : 0;
}
