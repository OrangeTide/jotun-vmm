/* linuxmprotect.c : page protections are enforced, for the process and for the
 * kernel acting on its behalf.
 *
 * Each access runs in a child whose SIGSEGV handler reports si_code, so a wrong
 * kind of fault fails as well as a missing one. The same binary runs on Linux to
 * check the expectations. Exits 0 when every case matches. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif
#define RW (PROT_READ | PROT_WRITE)
#define RX (PROT_READ | PROT_EXEC)

enum { READ, WRITE, EXEC };
enum { OK = 0, MAPERR = 1, ACCERR = 2 };

static int fails, cases;
static size_t pg;

static void
check(const char *name, long got, long want)
{
    cases++;
    if (got == want)
        return;
    fails++;
    printf("FAIL %s: got %ld, want %ld\n", name, got, want);
}

static void
onsegv(int s, siginfo_t *si, void *u)
{
    (void)s;
    (void)u;
    _exit(si->si_code);
}

/* int f(void) { return 42; } */
#if defined(__aarch64__)
static const uint32_t code[] = { 0x52800540, 0xd65f03c0 };
#elif defined(__riscv)
/* addi a0, zero, 42 ; ret (jalr zero, 0(ra)) */
static const uint32_t code[] = { 0x02a00513, 0x00008067 };
#else
static const uint8_t code[] = { 0xb8, 42, 0, 0, 0, 0xc3 };
#endif

static int
call(void *p)
{
    return ((int (*)(void))p)();
}

static void
touch(void *p, int how)
{
    if (how == READ)
        (void)*(volatile char *)p;
    else if (how == WRITE)
        *(volatile char *)p = 1;
    else if (call(p) != 42)
        _exit(99);
}

/* The si_code of the fault an access raises in a child, or 0. */
static int
try(void *p, int how)
{
    int st = -1;
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        struct sigaction sa = { .sa_sigaction = onsegv, .sa_flags = SA_SIGINFO };
        sigaction(SIGSEGV, &sa, 0);
        touch(p, how);
        _exit(0);
    }
    waitpid(pid, &st, 0);
    return WIFEXITED(st) ? WEXITSTATUS(st) : -WTERMSIG(st);
}

static char *
map(size_t n, int prot)
{
    char *p = mmap(0, n, prot, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
        perror("mmap");
        exit(1);
    }
    return p;
}

static long
err(long r)
{
    return r == -1 ? errno : 0;
}

static void
put_code(char *p)
{
    memcpy(p, code, sizeof code);
    __builtin___clear_cache(p, p + sizeof code);
}

static const char rodata[64] = "constant";
static int data = 1;

static void
test_image(void)
{
    char stack[64];

    check("write text", try((void *)(uintptr_t)test_image, WRITE), ACCERR);
    check("write rodata", try((void *)(uintptr_t)rodata, WRITE), ACCERR);
    check("write data", try(&data, WRITE), OK);
    put_code(stack);
    check("exec stack", try(stack, EXEC), ACCERR);
    char *h = malloc(64);
    put_code(h);
    check("exec heap", try(h, EXEC), ACCERR);
    /* By hand, since musl's sbrk refuses to move the break. */
    uintptr_t old = (uintptr_t)syscall(SYS_brk, 0);
    char *b = (char *)((old + pg - 1) & ~(uintptr_t)(pg - 1));
    if ((uintptr_t)syscall(SYS_brk, b + pg) != (uintptr_t)b + pg) {
        check("move brk", 0, 1);
    } else {
        put_code(b);
        check("exec brk", try(b, EXEC), ACCERR);
        syscall(SYS_brk, old);
    }
    free(h);
}

static void
test_mmap(void)
{
    char *p = map(pg, PROT_READ);
    check("read R", try(p, READ), OK);
    check("write R", try(p, WRITE), ACCERR);
    char *n = map(pg, PROT_NONE);
    check("read NONE", try(n, READ), ACCERR);
    check("write NONE", try(n, WRITE), ACCERR);
    char *w = map(pg, RW);
    put_code(w);
    check("exec RW", try(w, EXEC), ACCERR);
    char *x = map(pg, RW | PROT_EXEC);
    put_code(x);
    check("exec RWX", try(x, EXEC), OK);

    munmap(p, pg);
    check("read unmapped", try(p, READ), MAPERR);
    check("munmap twice", err(munmap(p, pg)), 0);
    check("munmap unaligned", err(munmap(n + 1, pg)), EINVAL);
    check("munmap empty", err(munmap(n, 0)), EINVAL);
    check("mmap empty", err((long)mmap(0, 0, RW, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0)), EINVAL);
    check("mmap no type", err((long)mmap(0, pg, RW, MAP_ANONYMOUS, -1, 0)), EINVAL);
    check("mmap bad fd", err((long)mmap(0, pg, RW, MAP_PRIVATE, -1, 0)), EBADF);

    /* MAP_FIXED replaces contents and protection; NOREPLACE refuses to. */
    int fx = MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED;
    w[9] = 7;
    check("noreplace", err((long)mmap(w, pg, RW, (fx & ~MAP_FIXED) | MAP_FIXED_NOREPLACE,
                                      -1, 0)), EEXIST);
    check("kept", w[9], 7);
    check("fixed", mmap(w, pg, PROT_READ, fx, -1, 0) == w, 1);
    check("fixed zeroed", w[9], 0);
    check("fixed R", try(w, WRITE), ACCERR);

    /* A read-only file mapping holds the file and still refuses writes. */
    int fd = open("/proc/self/exe", O_RDONLY);
    char *f = mmap(0, pg, PROT_READ, MAP_PRIVATE, fd, 0);
    check("file bytes", f != MAP_FAILED && !memcmp(f, "\177ELF", 4), 1);
    check("file write", try(f, WRITE), ACCERR);
    close(fd);
}

static void
test_mprotect(void)
{
    char *p = map(3 * pg, RW);
    memset(p, 5, 3 * pg);
    char *mid = p + pg;

    check("to R", err(mprotect(mid, pg, PROT_READ)), 0);
    check("write mid", try(mid, WRITE), ACCERR);
    check("write before", try(mid - 1, WRITE), OK);
    check("write after", try(mid + pg, WRITE), OK);
    check("to NONE", err(mprotect(mid, pg, PROT_NONE)), 0);
    check("read mid", try(mid, READ), ACCERR);
    check("back to RW", err(mprotect(mid, pg, RW)), 0);
    check("data kept", mid[0] + mid[pg - 1], 10);
    mid[0] = 6;
    check("writable again", mid[0], 6);

    /* Pages never touched take the new protection too. */
    char *q = map(2 * pg, PROT_NONE);
    check("untouched to RW", err(mprotect(q, pg, RW)), 0);
    check("write untouched", try(q, WRITE), OK);
    check("rest stays NONE", try(q + pg, READ), ACCERR);

    /* Generate code, then make it executable. */
    put_code(p);
    check("RW to RX", err(mprotect(p, pg, RX)), 0);
    check("run", call(p), 42);
    check("write code", try(p, WRITE), ACCERR);

    /* The raw call: musl rounds the address before making it. */
    check("unaligned", err(syscall(SYS_mprotect, p + 1, pg, RW)), EINVAL);
    check("bad prot", err(mprotect(p, pg, 0x40)), EINVAL);
    check("empty", err(mprotect(p, 0, RW)), 0);
    munmap(mid, pg);
    check("over a gap", err(mprotect(p, 3 * pg, RW)), ENOMEM);
    check("gap", try(mid, READ), MAPERR);
    check("past gap", try(mid + pg, READ), OK);
}

/* The kernel honours the same protections on the caller's behalf. */
static void
test_kernel(void)
{
    char *r = map(pg, PROT_READ), *n = map(pg, PROT_NONE), *w = map(2 * pg, RW);
    char buf[16];
    int fd = open("/dev/zero", O_RDONLY), pp[2];

    if (pipe(pp) != 0)
        exit(1);
    check("read() into R", err(read(fd, r, 8)), EFAULT);
    check("read() into NONE", err(read(fd, n, 8)), EFAULT);
    check("write() from R", write(pp[1], r, 8), 8);
    check("write() from NONE", err(write(pp[1], n, 8)), EFAULT);
    check("pipe into R", err(read(pp[0], r, 8)), EFAULT);
    check("pipe data kept", read(pp[0], buf, sizeof buf), 8);

    /* A buffer that runs into a read-only page takes what fits. */
    mprotect(w + pg, pg, PROT_READ);
    check("read() part", read(fd, w + pg - 8, 16), 8);
    close(fd);
}

static void
test_fork(void)
{
    char *r = map(pg, RW), *x = map(pg, RW);
    int st;

    r[0] = 3;
    mprotect(r, pg, PROT_READ);
    put_code(x);
    mprotect(x, pg, RX);
    pid_t p = fork();
    if (p == 0) {
        int bad = try(r, WRITE) != ACCERR || r[0] != 3 || call(x) != 42;
        mprotect(r, pg, RW);
        r[0] = 4;                       /* the child's copy only */
        _exit(bad);
    }
    waitpid(p, &st, 0);
    check("fork keeps protections", st, 0);
    check("parent stays R", try(r, WRITE), ACCERR);
    check("parent data", r[0], 3);
}

static volatile int got;

static void
onusr(int s)
{
    got = s;
}

static void
test_signal(void)
{
    signal(SIGUSR1, onusr);
    raise(SIGUSR1);                     /* returns through a non-stack page */
    check("handler on NX stack", got, SIGUSR1);
}

/* Another thread uses a page while its protection changes under it. */
static char *shared;
static volatile int stop;

static void *
reader(void *arg)
{
    long n = 0;
    (void)arg;
    while (!stop)
        n += *(volatile char *)shared;
    return (void *)n;
}

static void
test_threads(void)
{
    pthread_t t[3];

    shared = map(pg, RW);
    for (int i = 0; i < 3; i++)
        if (pthread_create(&t[i], 0, reader, 0))
            exit(1);
    int bad = 0;
    for (int i = 0; i < 2000; i++) {
        bad |= mprotect(shared, pg, PROT_READ);
        bad |= mprotect(shared, pg, RW);
        shared[1] = (char)i;
        bad |= shared[1] != (char)i;
    }
    stop = 1;
    for (int i = 0; i < 3; i++)
        pthread_join(t[i], 0);
    check("mprotect under readers", bad, 0);
}

/* Many small mappings with alternating protections stay distinct. */
static void
test_many(void)
{
    enum { N = 600 };
    char *p = map(N * pg, RW);
    int bad = 0;

    for (int i = 0; i < N; i += 2)
        bad |= mprotect(p + (size_t)i * pg, pg, PROT_READ);
    bad |= try(p + 300 * pg, WRITE) != ACCERR || try(p + 301 * pg, WRITE) != OK;
    for (int i = 1; i < N; i += 2)
        bad |= munmap(p + (size_t)i * pg, pg);
    bad |= try(p + 300 * pg, READ) != OK || try(p + 301 * pg, READ) != MAPERR;
    bad |= munmap(p, N * pg);
    check("600 pieces", bad, 0);
}

int
main(void)
{
    pg = (size_t)sysconf(_SC_PAGESIZE);
    test_image();
    test_mmap();
    test_mprotect();
    test_kernel();
    test_fork();
    test_signal();
    test_threads();
    test_many();
    printf("mprotect: %d of %d cases ok\n", cases - fails, cases);
    return fails != 0;
}
