/* linuxsysvshm.c : System V shared memory. Every expectation here also holds on
 * Linux, where this program can be run unchanged. */
#include <errno.h>
#include <grp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/shm.h>
#include <sys/wait.h>
#include <unistd.h>

#define BAD ((void *)-1)

static int fails;

static void
check(int ok, const char *what)
{
    printf("%s %s\n", ok ? "[ok]  " : "[FAIL]", what);
    if (!ok)
        fails++;
}

static int
nattch(int id)
{
    struct shmid_ds ds;
    return shmctl(id, IPC_STAT, &ds) == 0 ? (int)ds.shm_nattch : -1;
}

static int
reap(pid_t p)
{
    int st = -1;
    return waitpid(p, &st, 0) == p ? st : -1;
}

/* Whether some line of a /proc file contains s. */
static int
file_has(const char *path, const char *s)
{
    char line[512];
    int hit = 0;
    FILE *f = fopen(path, "r");
    while (f && fgets(line, sizeof line, f))
        hit |= strstr(line, s) != NULL;
    if (f)
        fclose(f);
    return hit;
}

int
main(int argc, char **argv)
{
    size_t pg = (size_t)sysconf(_SC_PAGESIZE);
    key_t key = 0x4a000000 | (getpid() & 0xffff);
    struct shmid_ds ds;
    char buf[64];

    if (argc == 3 && strcmp(argv[1], "nattch") == 0)    /* after exec, below */
        return nattch(atoi(argv[2])) == 1 ? 0 : 1;

    /* shmget */
    check(shmget(key, pg, 0600) == -1 && errno == ENOENT, "no such key: ENOENT");
    check(shmget(IPC_PRIVATE, 0, 0600) == -1 && errno == EINVAL,
          "size 0: EINVAL");
    int id = shmget(key, 3 * pg + 100, IPC_CREAT | IPC_EXCL | 0600);
    check(id >= 0, "create");
    if (id < 0)
        return 1;
    check(shmget(key, pg, IPC_CREAT | IPC_EXCL | 0600) == -1 && errno == EEXIST,
          "IPC_EXCL: EEXIST");
    check(shmget(key, 0, 0) == id, "find by key");
    check(shmget(key, 5 * pg, 0600) == -1 && errno == EINVAL,
          "larger than the segment: EINVAL");

    /* attach, stat */
    unsigned char *a = shmat(id, NULL, 0);
    check(a != BAD, "shmat");
    if (a == BAD)
        return 1;
    int zero = 1;
    for (size_t i = 0; i < 4 * pg; i++)
        zero &= a[i] == 0;
    check(zero, "new segment is zeroed, to the end of its last page");
    unsigned char *b = shmat(id, NULL, 0);
    a[pg] = 7;
    check(b != BAD && b != a && b[pg] == 7, "two attachments alias");
    check(shmctl(id, IPC_STAT, &ds) == 0 && ds.shm_segsz == 3 * pg + 100 &&
          ds.shm_nattch == 2 && ds.shm_cpid == getpid() &&
          ds.shm_lpid == getpid() && (ds.shm_perm.mode & 0777) == 0600 &&
          ds.shm_perm.__key == key && ds.shm_perm.uid == geteuid() &&
          ds.shm_atime != 0 && ds.shm_ctime != 0, "IPC_STAT");
    snprintf(buf, sizeof buf, "/SYSV%08x", (unsigned)key);
    check(file_has("/proc/self/maps", buf), "named in /proc/self/maps");
    snprintf(buf, sizeof buf, " %d ", id);
    check(file_has("/proc/sysvipc/shm", buf), "listed in /proc/sysvipc/shm");
    check(shmdt(b) == 0 && nattch(id) == 1, "shmdt");
    check(shmdt(b) == -1 && errno == EINVAL, "shmdt again: EINVAL");

    /* fork, exit, exec */
    int pfd[2], qfd[2];
    char c;
    if (pipe(pfd) || pipe(qfd))
        return 1;
    pid_t p = fork();
    if (p == 0) {
        a[0] = 42;
        (void)!write(pfd[1], "x", 1);
        (void)!read(qfd[0], &c, 1);
        _exit(a[1] == 43 ? 0 : 1);
    }
    (void)!read(pfd[0], &c, 1);
    check(a[0] == 42, "child's write is visible");
    check(nattch(id) == 2, "fork attaches the child");
    a[1] = 43;
    (void)!write(qfd[1], "x", 1);
    check(reap(p) == 0, "parent's write is visible");
    check(nattch(id) == 1, "exit detaches");
    p = fork();
    if (p == 0) {
        snprintf(buf, sizeof buf, "%d", id);
        execl(argv[0], argv[0], "nattch", buf, (char *)NULL);
        _exit(9);
    }
    check(reap(p) == 0, "exec detaches");

    /* an unrelated attach in the child, by key */
    p = fork();
    if (p == 0) {
        shmdt(a);
        unsigned char *q = shmat(shmget(key, 0, 0), NULL, 0);
        if (q == BAD || q[0] != 42)
            _exit(1);
        q[2] = 44;
        _exit(0);
    }
    check(reap(p) == 0 && a[2] == 44, "attach by key in another process");

    /* read-only */
    unsigned char *ro = shmat(id, NULL, SHM_RDONLY);
    check(ro != BAD && ro[0] == 42, "SHM_RDONLY reads");
    check(mprotect(ro, pg, PROT_READ | PROT_WRITE) == -1 && errno == EACCES,
          "mprotect cannot add write: EACCES");
    p = fork();
    if (p == 0) {
        signal(SIGSEGV, SIG_DFL);
        *(volatile unsigned char *)ro = 1;
        _exit(0);
    }
    int st = reap(p);
    check(WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV, "write to it: SIGSEGV");
    check(shmdt(ro) == 0, "detach it");

    /* fixed addresses, partial unmapping */
    unsigned char *at = mmap(NULL, 8 * pg, PROT_NONE,
                             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(shmat(id, at, 0) == BAD && errno == EINVAL, "occupied: EINVAL");
    check(shmat(id, at + 1, SHM_REMAP) == BAD && errno == EINVAL,
          "unaligned: EINVAL");
    check(shmat(id, at, SHM_REMAP) == at && at[0] == 42, "SHM_REMAP");
    check(nattch(id) == 2, "counted once");
    check(munmap(at + pg, pg) == 0 && nattch(id) == 3, "a hole splits it");
    check(at[0] == 42 && at[2 * pg] == a[2 * pg], "both sides still work");
    check(mmap(at, pg, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0)
              == at && at[0] == 0 && nattch(id) == 2, "MAP_FIXED replaces a piece");
    check(munmap(at, 8 * pg) == 0 && nattch(id) == 1, "munmap detaches the rest");
    check(a[0] == 42, "the segment is intact");
    check(madvise(a, pg, MADV_DONTNEED) == 0 && a[0] == 42,
          "MADV_DONTNEED keeps the contents");

    /* permissions */
    if (geteuid() == 0) {
        p = fork();
        if (p == 0) {
            if (setgroups(0, NULL) || setgid(4242) || setuid(4242))
                _exit(9);
            int ok = shmat(id, NULL, 0) == BAD && errno == EACCES;
            ok &= shmget(key, 0, 0400) == -1 && errno == EACCES;
            ok &= shmctl(id, IPC_STAT, &ds) == -1 && errno == EACCES;
            ok &= shmctl(id, IPC_RMID, NULL) == -1 && errno == EPERM;
            _exit(ok ? 0 : 1);
        }
        check(reap(p) == 0, "another user is refused");
        shmctl(id, IPC_STAT, &ds);
        ds.shm_perm.mode = 0604;
        check(shmctl(id, IPC_SET, &ds) == 0, "IPC_SET");
        p = fork();
        if (p == 0) {
            if (setgroups(0, NULL) || setgid(4242) || setuid(4242))
                _exit(9);
            int ok = shmat(id, NULL, 0) == BAD && errno == EACCES;
            unsigned char *q = shmat(id, NULL, SHM_RDONLY);
            _exit(ok && q != BAD && q[0] == 42 ? 0 : 1);
        }
        check(reap(p) == 0, "mode 0604 lets it read only");
    }

    /* removal */
    check(shmctl(id, IPC_RMID, NULL) == 0, "IPC_RMID while attached");
    check(a[0] == 42, "still mapped");
    check(shmget(key, 0, 0) == -1 && errno == ENOENT, "its key is gone");
    check(shmctl(id, IPC_STAT, &ds) == 0 && (ds.shm_perm.mode & SHM_DEST),
          "SHM_DEST is set");
    check(shmdt(a) == 0, "last detach");
    check(shmctl(id, IPC_STAT, &ds) == -1, "the segment is gone");
    check(shmat(id, NULL, 0) == BAD, "and cannot be attached");

    /* memory comes back: 240 x 16 MiB is more than the default RAM */
    int round = 0;
    for (; round < 240; round++) {
        int t = shmget(IPC_PRIVATE, 16 << 20, IPC_CREAT | 0600);
        unsigned char *q = t < 0 ? BAD : shmat(t, NULL, 0);
        if (q == BAD || q[(16 << 20) - 1] != 0)
            break;
        memset(q, 0xff, 16 << 20);
        shmctl(t, IPC_RMID, NULL);
        p = fork();
        if (p == 0)
            _exit(0);
        if (reap(p) != 0 || shmdt(q) != 0)
            break;
    }
    check(round == 240, "segments are freed");

    printf(fails ? "sysvshm: %d FAILED\n" : "sysvshm: all ok\n", fails);
    return fails != 0;
}
