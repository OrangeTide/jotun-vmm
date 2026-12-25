/* linuxaffinity.c : sched_setaffinity(2), sched_getaffinity(2), getcpu(2).
 *
 * Pins to each CPU in turn and checks that the thread runs there, that children
 * inherit the mask, and that bad arguments fail. Works with any CPU count. */
#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <stdio.h>
#include <sys/syscall.h>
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
on_cpu(void)
{
    unsigned cpu = ~0u;
    return syscall(SYS_getcpu, &cpu, NULL, NULL) == 0 ? (int)cpu : -1;
}

int
main(void)
{
    unsigned long all = 0, got = 0, one;
    int st, ok = 1, stay = 1;

    setvbuf(stdout, NULL, _IONBF, 0);
    check(syscall(SYS_sched_getaffinity, 0, sizeof all, &all) == sizeof all &&
          (all & 1), "getaffinity returns one long");
    /* volatile keeps this in memory: on arm64 gcc otherwise holds it in d8, and
     * the libOS does not carry FP registers into a forked child. */
    volatile int ncpu = __builtin_popcountl(all);
    printf("cpus: %d\n", ncpu);

    for (int c = 0; c < ncpu; c++) {
        one = 1ul << c;
        ok &= syscall(SYS_sched_setaffinity, 0, sizeof one, &one) == 0 &&
              syscall(SYS_sched_getaffinity, 0, sizeof got, &got) > 0 &&
              got == one;
        for (int i = 0; i < 200; i++) {
            stay &= on_cpu() == c;
            sched_yield();
        }
    }
    check(ok, "the mask set is the mask read back");
    check(stay, "a pinned thread runs only on its cpu");

    pid_t pid = fork();
    if (pid == 0)
        _exit(syscall(SYS_sched_getaffinity, 0, sizeof got, &got) > 0 &&
              got == one && on_cpu() == ncpu - 1 ? 0 : 1);
    check(waitpid(pid, &st, 0) == pid && st == 0, "a child inherits the mask");

    one = 0;
    errno = 0;
    check(syscall(SYS_sched_setaffinity, 0, sizeof one, &one) == -1 &&
          errno == EINVAL, "an empty mask is EINVAL");
    one = 1ul << 60;
    errno = 0;
    check(syscall(SYS_sched_setaffinity, 0, sizeof one, &one) == -1 &&
          errno == EINVAL, "a mask of absent cpus is EINVAL");
    errno = 0;
    check(syscall(SYS_sched_setaffinity, 99999, sizeof all, &all) == -1 &&
          errno == ESRCH, "an unknown pid is ESRCH");
    errno = 0;
    check(syscall(SYS_sched_getaffinity, 0, 1, &got) == -1 && errno == EINVAL,
          "a short buffer is EINVAL");
    check(syscall(SYS_sched_setaffinity, 0, sizeof all, &all) == 0 &&
          syscall(SYS_sched_getaffinity, 0, sizeof got, &got) > 0 && got == all,
          "restore the full mask");

    printf("linuxaffinity: %s\n", fails ? "FAIL" : "ok");
    return fails != 0;
}
