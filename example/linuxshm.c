/* linuxshm.c : exercise MAP_SHARED | MAP_ANONYMOUS across fork and
 * madvise(MADV_DONTNEED) on private mappings. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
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
    long pg = sysconf(_SC_PAGESIZE);

    /* 1. MAP_SHARED anonymous: untouched before fork, written by child */
    volatile int *sh = mmap(NULL, (size_t)pg * 2, PROT_READ | PROT_WRITE,
                            MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    check(sh != MAP_FAILED, "mmap MAP_SHARED anonymous");

    pid_t p1 = fork();
    if (p1 == 0) {
        sh[0] = 0x12345678;
        sh[pg / sizeof(int)] = 0x9abcdef0;
        _exit(0);
    }
    int st = 0;
    check(waitpid(p1, &st, 0) == p1 && WIFEXITED(st) && WEXITSTATUS(st) == 0,
          "child 1 exited 0");
    check(sh[0] == 0x12345678 && sh[pg / sizeof(int)] == (int)0x9abcdef0,
          "parent sees child writes in MAP_SHARED");

    /* 2. Multiple forks sharing the same frames (refcount > 2) */
    pid_t p2 = fork();
    if (p2 == 0) {
        sh[1] = 111;
        _exit(0);
    }
    pid_t p3 = fork();
    if (p3 == 0) {
        sh[2] = 222;
        _exit(0);
    }
    waitpid(p2, &st, 0);
    waitpid(p3, &st, 0);
    check(sh[0] == 0x12345678 && sh[1] == 111 && sh[2] == 222,
          "parent sees both children's writes");
    check(munmap((void *)sh, (size_t)pg * 2) == 0, "munmap MAP_SHARED");

    /* 3. madvise(MADV_DONTNEED) zeroes private anonymous pages */
    unsigned char *pr = mmap(NULL, (size_t)pg, PROT_READ | PROT_WRITE,
                             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(pr != MAP_FAILED, "mmap MAP_PRIVATE anonymous");
    memset(pr, 0x5a, (size_t)pg);
    check(pr[0] == 0x5a && pr[pg - 1] == 0x5a, "private page dirtied");
    check(madvise(pr, (size_t)pg, MADV_DONTNEED) == 0,
          "madvise MADV_DONTNEED");
    check(pr[0] == 0 && pr[pg - 1] == 0,
          "MADV_DONTNEED discards and re-zeroes private page");
    check(munmap(pr, (size_t)pg) == 0, "munmap MAP_PRIVATE");

    return fails ? 1 : 0;
}
