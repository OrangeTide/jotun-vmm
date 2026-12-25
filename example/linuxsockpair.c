/* linuxsockpair.c : socketpair(2), and sockets shared with a child.
 *
 * Checks flags and errors, both directions, half-close, EOF, and that a child
 * made by fork or by CLONE_VM|CLONE_VFORK (posix_spawn) holds its own reference:
 * its exit must not close the parent's sockets. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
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

/* Send a byte each way. */
static int
both_ways(int a, int b)
{
    char c = 0;
    return write(a, "x", 1) == 1 && read(b, &c, 1) == 1 && c == 'x' &&
           write(b, "y", 1) == 1 && read(a, &c, 1) == 1 && c == 'y';
}

static int
child_exit(void *arg)
{
    (void)arg;
    _exit(0);
}

int
main(void)
{
    int sv[2], other[2], st;
    char buf[8];
    static char stack[65536] __attribute__((aligned(16)));

    setvbuf(stdout, NULL, _IONBF, 0);
    signal(SIGPIPE, SIG_IGN);

    errno = 0;
    check(socketpair(AF_INET, SOCK_STREAM, 0, sv) == -1 &&
          errno == EAFNOSUPPORT, "AF_INET is EAFNOSUPPORT");
    check(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0,
                     sv) == 0, "socketpair with flags");
    check((fcntl(sv[0], F_GETFL) & O_NONBLOCK) &&
          (fcntl(sv[1], F_GETFL) & O_NONBLOCK), "SOCK_NONBLOCK on both ends");
    check((fcntl(sv[0], F_GETFD) & FD_CLOEXEC) &&
          (fcntl(sv[1], F_GETFD) & FD_CLOEXEC), "SOCK_CLOEXEC on both ends");
    errno = 0;
    check(read(sv[0], buf, 1) == -1 && errno == EAGAIN, "empty read is EAGAIN");
    close(sv[0]);
    close(sv[1]);

    check(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "socketpair");
    check(both_ways(sv[0], sv[1]), "data passes both ways");

    pid_t pid = fork();
    if (pid == 0)
        _exit(both_ways(sv[0], sv[1]) ? 0 : 1);
    check(waitpid(pid, &st, 0) == pid && st == 0, "fork child uses the pair");
    check(both_ways(sv[0], sv[1]), "pair survives a fork child's exit");

    int ok = 1;
    for (int i = 0; i < 3; i++) {
        pid = clone(child_exit, stack + sizeof stack,
                    CLONE_VM | CLONE_VFORK | SIGCHLD, NULL);
        ok &= pid > 0 && waitpid(pid, &st, 0) == pid && st == 0;
    }
    check(ok, "vfork children exit");
    check(both_ways(sv[0], sv[1]), "pair survives vfork children's exit");
    check(socketpair(AF_UNIX, SOCK_STREAM, 0, other) == 0, "second pair");
    ok = write(other[0], "other", 5) == 5;
    struct pollfd p = { sv[1], POLLIN, 0 };
    check(ok && poll(&p, 1, 0) == 0, "second pair does not share the first's slots");
    close(other[0]);
    close(other[1]);

    /* Half-close: the peer reads EOF but can still write back. */
    check(write(sv[0], "last", 4) == 4 && shutdown(sv[0], SHUT_WR) == 0,
          "shutdown(SHUT_WR)");
    check(read(sv[1], buf, sizeof buf) == 4, "data sent before it arrives");
    check(read(sv[1], buf, sizeof buf) == 0, "then EOF");
    check(write(sv[1], "back", 4) == 4 && read(sv[0], buf, sizeof buf) == 4,
          "the peer can still write back");
    errno = 0;
    check(write(sv[0], "x", 1) == -1 && errno == EPIPE,
          "write after SHUT_WR is EPIPE");
    close(sv[1]);
    check(read(sv[0], buf, 1) == 0, "EOF when the peer closes");
    close(sv[0]);

    printf("linuxsockpair: %s\n", fails ? "FAIL" : "ok");
    return fails != 0;
}
