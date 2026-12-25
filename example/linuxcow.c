/* linuxcow.c : exercise copy-on-write fork isolation, mprotect on COW pages, and in-place upgrade. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

static void
die(const char *msg)
{
    perror(msg);
    exit(1);
}

int
main(void)
{
    long ps = sysconf(_SC_PAGESIZE);
    size_t npages = 32;
    size_t len = (size_t)ps * npages;

    unsigned char *buf = mmap(NULL, len, PROT_READ | PROT_WRITE,
                              MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (buf == MAP_FAILED)
        die("mmap");
    memset(buf, 0xaa, len);

    /* 1. Child writes COW pages; parent must still see 0xaa. */
    pid_t pid = fork();
    if (pid < 0)
        die("fork 1");
    if (pid == 0) {
        if (buf[0] != 0xaa || buf[10 * ps] != 0xaa)
            _exit(2);
        memset(buf, 0xbb, (size_t)ps);
        memset(buf + 10 * ps, 0xbb, (size_t)ps);
        if (buf[0] != 0xbb || buf[10 * ps] != 0xbb || buf[1 * ps] != 0xaa)
            _exit(3);
        _exit(0);
    }
    int st = 0;
    if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st) || WEXITSTATUS(st) != 0) {
        fprintf(stderr, "child 1 failed 0x%x\n", st);
        return 1;
    }
    if (buf[0] != 0xaa || buf[10 * ps] != 0xaa) {
        fprintf(stderr, "parent corrupted by child 1: %02x %02x\n",
                buf[0], buf[10 * ps]);
        return 1;
    }

    /* 2. Parent writes COW pages while child is alive; child must still see 0xaa. */
    int pfd[2];
    if (pipe(pfd) < 0)
        die("pipe");
    pid = fork();
    if (pid < 0)
        die("fork 2");
    if (pid == 0) {
        close(pfd[1]);
        char c;
        if (read(pfd[0], &c, 1) != 1)
            _exit(2);
        close(pfd[0]);
        if (buf[0] != 0xaa || buf[5 * ps] != 0xaa)
            _exit(3);
        _exit(0);
    }
    close(pfd[0]);
    memset(buf, 0xcc, (size_t)ps);
    memset(buf + 5 * ps, 0xcc, (size_t)ps);
    if (write(pfd[1], "!", 1) != 1)
        die("write pipe");
    close(pfd[1]);
    if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st) || WEXITSTATUS(st) != 0) {
        fprintf(stderr, "child 2 failed 0x%x\n", st);
        return 1;
    }

    /* 3. mprotect(PROT_READ|PROT_WRITE) on a COW page must not bypass COW. */
    if (pipe(pfd) < 0)
        die("pipe 2");
    pid = fork();
    if (pid < 0)
        die("fork 3");
    if (pid == 0) {
        close(pfd[1]);
        char c;
        if (read(pfd[0], &c, 1) != 1)
            _exit(2);
        close(pfd[0]);
        if (buf[0] != 0xcc)
            _exit(3);
        _exit(0);
    }
    close(pfd[0]);
    if (mprotect(buf, (size_t)ps, PROT_READ | PROT_WRITE) < 0)
        die("mprotect");
    buf[0] = 0xdd;
    if (write(pfd[1], "!", 1) != 1)
        die("write pipe 2");
    close(pfd[1]);
    if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st) || WEXITSTATUS(st) != 0) {
        fprintf(stderr, "child 3 failed 0x%x\n", st);
        return 1;
    }

    /* 4. After all children exit, parent upgrades remaining COW pages in-place. */
    memset(buf, 0xee, len);
    for (size_t i = 0; i < npages; i++) {
        if (buf[i * (size_t)ps] != 0xee) {
            fprintf(stderr, "in-place upgrade failed at page %zu\n", i);
            return 1;
        }
    }

    munmap(buf, len);
    printf("linuxcow: ok\n");
    return 0;
}
