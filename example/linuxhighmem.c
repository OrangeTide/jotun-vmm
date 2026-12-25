/* linuxhighmem.c : processes that together use more RAM than fits below 4 GiB.
 *
 * Three children each fill 1.5 GiB and hold it until all are resident, then check
 * their contents, so frames above 4 GiB are allocated, mapped and kept distinct.
 * A second round reuses the freed frames, which must read as zero. Needs a guest
 * with at least 6 GiB ("memory 8G"), so it has its own target, linux-highmem. */
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/sysinfo.h>
#include <sys/wait.h>
#include <unistd.h>

#define NCHILD 3
#define SPAN   ((size_t)1536 << 20)
#define STRIDE 4096

static int
child(int id, int ready, int go)
{
    char b = 1;
    uint64_t *m = mmap(NULL, SPAN, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m == MAP_FAILED)
        return 10;
    size_t step = STRIDE / sizeof *m, n = SPAN / sizeof *m;
    for (size_t i = 0; i < n; i += step) {
        if (m[i] != 0)
            return 11;
        m[i] = ((uint64_t)(id + 1) << 56) | i;
    }
    if (write(ready, &b, 1) != 1 || read(go, &b, 1) != 1)
        return 12;
    for (size_t i = 0; i < n; i += step)
        if (m[i] != (((uint64_t)(id + 1) << 56) | i))
            return 13;
    return 0;
}

int
main(void)
{
    struct sysinfo si;

    if (sysinfo(&si) != 0 || (uint64_t)si.totalram * si.mem_unit < 6ULL << 30) {
        printf("FAIL highmem: needs a guest with 6 GiB\n");
        return 1;
    }
    for (int round = 0; round < 2; round++) {
        int ready[2], go[2], bad = 0;
        char b[NCHILD] = {0};
        if (pipe(ready) != 0 || pipe(go) != 0)
            return 1;
        for (int c = 0; c < NCHILD; c++) {
            pid_t p = fork();
            if (p < 0)
                return 1;
            if (p == 0) {
                close(ready[0]);
                close(go[1]);
                _exit(child(c, ready[1], go[0]));
            }
        }
        close(ready[1]);
        close(go[0]);
        for (int c = 0; c < NCHILD; c++)
            if (read(ready[0], b, 1) != 1)
                bad = 1;
        if (!bad && write(go[1], b, NCHILD) != NCHILD)
            bad = 1;
        close(go[1]);
        close(ready[0]);
        for (int c = 0; c < NCHILD; c++) {
            int st = 0;
            if (wait(&st) < 0 || !WIFEXITED(st) || WEXITSTATUS(st) != 0) {
                printf("FAIL highmem: round %d child status 0x%x\n", round, st);
                bad = 1;
            }
        }
        if (bad)
            return 1;
    }
    printf("highmem ok\n");
    return 0;
}
