/* linuxuptr.c : every syscall that takes a pointer, given a bad one.
 *
 * Each call must return EFAULT and leave the process and the kernel alive. The
 * addresses are ones the guest maps for itself (kernel image, heap, physmap) or
 * nothing maps, one that wraps past the top, and memory the process has unmapped
 * or protected. All are bad on Linux too, so the same binary checks the expectations there.
 *
 * Exits 0 when every case matches. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails, cases;

static void
expect(const char *name, uint64_t bad, long r, int err, int want)
{
    cases++;
    if (r == -1 && err == want)
        return;
    fails++;
    printf("FAIL %-22s bad=%#llx: returned %ld (%s), want %s\n", name,
           (unsigned long long)bad, r, r == -1 ? strerror(err) : "ok",
           strerror(want));
}

#define T(name, ...) do {                                       \
        errno = 0;                                              \
        long r_ = syscall(__VA_ARGS__);                         \
        expect(name, b, r_, errno, EFAULT);                     \
    } while (0)

static int file, dir, zero, proc, ram, pr[2], sk[2], ep;

/* Pointers the kernel writes through. */
static void
probe_out(uint64_t b)
{
    T("read file", SYS_read, file, b, 8);
    T("read /dev/zero", SYS_read, zero, b, 8);
    T("read proc", SYS_read, proc, b, 8);
    T("read ram", SYS_read, ram, b, 8);
    T("read pipe", SYS_read, pr[0], b, 8);
    T("pread", SYS_pread64, file, b, 8, 0);
    T("recvfrom", SYS_recvfrom, sk[1], b, 8, 0, 0, 0);
    T("getrandom", SYS_getrandom, b, 8, 0);
    T("fstat", SYS_fstat, file, b);
    T("newfstatat", SYS_newfstatat, AT_FDCWD, "/", b, 0);
    T("statx", SYS_statx, AT_FDCWD, "/", 0, 0xfff, b);
    T("getdents64", SYS_getdents64, dir, b, 512);
    T("pipe2", SYS_pipe2, b, 0);
    T("socketpair", SYS_socketpair, AF_UNIX, SOCK_STREAM, 0, b);
    T("readlinkat", SYS_readlinkat, AT_FDCWD, "/proc/self/exe", b, 64);
    T("getcwd", SYS_getcwd, b, 64);
    T("uname", SYS_uname, b);
    T("clock_gettime", SYS_clock_gettime, 0, b);
    T("clock_getres", SYS_clock_getres, 0, b);
    T("gettimeofday", SYS_gettimeofday, b, 0);
    T("rt_sigaction old", SYS_rt_sigaction, SIGUSR1, 0, b, 8);
    T("rt_sigprocmask old", SYS_rt_sigprocmask, 0, 0, b, 8);
    T("sigaltstack old", SYS_sigaltstack, 0, b);
    T("getitimer", SYS_getitimer, 0, b);
    T("sysinfo", SYS_sysinfo, b);
    T("prlimit old", SYS_prlimit64, 0, 7, 0, b);
    T("getaffinity", SYS_sched_getaffinity, 0, 128, b);
    T("getcpu", SYS_getcpu, b, 0, 0);
    T("epoll_pwait", SYS_epoll_pwait, ep, b, 4, 0, 0, 8);

    /* A child must be reaped even though its status cannot be stored. */
    pid_t p = fork();
    if (p == 0)
        _exit(3);
    T("wait4 status", SYS_wait4, p, b, 0, 0);
}

/* Pointers the kernel reads through. */
static void
probe_in(uint64_t b)
{
    struct iovec v = { (void *)b, 8 };
    char *okargv[] = { "x", 0 };

    T("write ram", SYS_write, ram, b, 8);
    T("write pipe", SYS_write, pr[1], b, 8);
    T("pwrite", SYS_pwrite64, ram, b, 8, 0);
    T("writev data", SYS_writev, pr[1], &v, 1);
    T("writev array", SYS_writev, pr[1], b, 1);
    T("sendto", SYS_sendto, sk[0], b, 8, 0, 0, 0);
    T("openat path", SYS_openat, AT_FDCWD, b, O_RDONLY);
    T("newfstatat path", SYS_newfstatat, AT_FDCWD, b, okargv, 0);
    T("readlinkat path", SYS_readlinkat, AT_FDCWD, b, okargv, 8);
    T("faccessat path", SYS_faccessat, AT_FDCWD, b, 0);
    T("mkdirat path", SYS_mkdirat, AT_FDCWD, b, 0700);
    T("unlinkat path", SYS_unlinkat, AT_FDCWD, b, 0);
    T("symlinkat target", SYS_symlinkat, b, AT_FDCWD, "/tmp/uptr.l");
    T("symlinkat path", SYS_symlinkat, "x", AT_FDCWD, b);
    T("fchmodat path", SYS_fchmodat, AT_FDCWD, b, 0600);
    T("chdir path", SYS_chdir, b);
    T("rt_sigaction new", SYS_rt_sigaction, SIGUSR1, b, 0, 8);
    T("rt_sigprocmask set", SYS_rt_sigprocmask, 0, b, 0, 8);
    T("sigaltstack new", SYS_sigaltstack, b, 0);
    T("setitimer new", SYS_setitimer, 0, b, 0);
    T("nanosleep", SYS_nanosleep, b, 0);
    T("epoll_ctl", SYS_epoll_ctl, ep, EPOLL_CTL_MOD, pr[0], b);
    T("ppoll fds", SYS_ppoll, b, 1, 0, 0, 8);
    T("pselect6 fds", SYS_pselect6, 1, b, 0, 0, 0, 0);
    T("futex wait", SYS_futex, b & ~3ull, 0, 0, 0, 0, 0);
    T("execve path", SYS_execve, b, okargv, 0);
    T("execve argv", SYS_execve, "/proc/self/exe", b, 0);
    T("execve envp", SYS_execve, "/proc/self/exe", okargv, b);
    char *badargv[] = { "x", (char *)b, 0 };
    T("execve argv[1]", SYS_execve, "/proc/self/exe", badargv, 0);
    struct sockaddr_un un = { AF_UNIX, "" };
    (void)un;
    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    T("bind", SYS_bind, s, b, 20);
    T("connect", SYS_connect, s, b, 20);
    close(s);
}

static void
onsig(int s)
{
    (void)s;
}

/* Wait status of a child that runs fn(b). */
static int
in_child(void (*fn)(uint64_t), uint64_t b)
{
    int st = -1;
    pid_t p = fork();
    if (p == 0) {
        fn(b);
        _exit(0);
    }
    waitpid(p, &st, 0);
    return st;
}

static void
child_tidword(uint64_t b)
{
    syscall(SYS_set_tid_address, b);    /* cleared at exit, if it can be */
}

static void
child_sigstack(uint64_t b)
{
    stack_t ss = { .ss_sp = (void *)(b & ~15ull), .ss_size = 65536 };
    struct sigaction sa = { .sa_handler = onsig, .sa_flags = SA_ONSTACK };
    if (syscall(SYS_sigaltstack, &ss, 0) != 0)
        _exit(9);
    sigaction(SIGUSR1, &sa, 0);
    kill(getpid(), SIGUSR1);
}

static void
child_sigreturn(uint64_t b)
{
#if defined(__aarch64__)
    __asm__ volatile ("mov sp, %0; mov x8, #139; svc #0" : : "r"(b & ~15ull) : "x8");
#elif defined(__x86_64__)
    __asm__ volatile ("mov %0, %%rsp; mov $15, %%eax; syscall" : : "r"(b) : "rax");
#elif defined(__riscv)
    __asm__ volatile ("mv sp, %0; li a7, 139; ecall" : : "r"(b & ~15ull) : "a7");
#endif
}

static void
probe_children(uint64_t b)
{
    int st;

    cases += 3;
    if ((st = in_child(child_tidword, b)) != 0) {
        fails++;
        printf("FAIL exit tid word bad=%#llx: status %#x\n", (unsigned long long)b, st);
    }
    st = in_child(child_sigstack, b);
    if (!WIFSIGNALED(st) || WTERMSIG(st) != SIGSEGV) {
        fails++;
        printf("FAIL signal stack bad=%#llx: status %#x\n", (unsigned long long)b, st);
    }
    st = in_child(child_sigreturn, b);
    if (!WIFSIGNALED(st) || WTERMSIG(st) != SIGSEGV) {
        fails++;
        printf("FAIL sigreturn bad=%#llx: status %#x\n", (unsigned long long)b, st);
    }
}

int
main(void)
{
    static uint64_t bad[] = {
        0x1000,                         /* boot block / nothing */
        0x201000,                       /* guest kernel image */
        0x3ffff8,                       /* runs up to the user window */
        0xdf001000,                     /* guest kernel heap band */
        0xe0000000,                     /* guest device band */
        0x100201000,                    /* guest physmap, over the kernel */
        0x200000000,                    /* guest heap window */
        0xfffffffffffffff8ull,          /* wraps */
        0, 0,                           /* PROT_NONE, munmapped: set below */
    };
    enum { NBAD = sizeof bad / sizeof bad[0], SPAN = 256 * 1024 };

    setvbuf(stdout, 0, _IONBF, 0);
    char tmpl[] = "/tmp/uptrXXXXXX";
    ram = mkstemp(tmpl);
    unlink(tmpl);
    file = open("/proc/self/exe", O_RDONLY);
    dir = open("/", O_RDONLY | O_DIRECTORY);
    zero = open("/dev/zero", O_RDONLY);
    proc = open("/proc/self/stat", O_RDONLY);
    ep = epoll_create1(0);
    if (ram < 0 || file < 0 || dir < 0 || zero < 0 || proc < 0 || ep < 0 ||
        pipe(pr) || socketpair(AF_UNIX, SOCK_STREAM, 0, sk)) {
        perror("uptr: setup");
        return 1;
    }
    struct epoll_event ev = { EPOLLIN };
    epoll_ctl(ep, EPOLL_CTL_ADD, pr[0], &ev);

    /* Memory the process once had, and memory it can read but not write. */
    char *m = mmap(0, 3 * SPAN, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m == MAP_FAILED)
        return 1;
    memset(m, 1, 3 * SPAN);
    mprotect(m, SPAN, PROT_NONE);
    munmap(m + SPAN, SPAN);
    mprotect(m + 2 * SPAN, SPAN, PROT_READ);
    bad[NBAD - 2] = (uintptr_t)m;
    bad[NBAD - 1] = (uintptr_t)m + SPAN;
    uint64_t ro = (uintptr_t)m + 2 * SPAN;

    for (unsigned i = 0; i <= NBAD; i++) {
        if (write(pr[1], "abcdefgh", 8) != 8 || write(sk[0], "abcdefgh", 8) != 8 ||
            pwrite(ram, "abcdefgh", 8, 0) != 8 || lseek(ram, 0, SEEK_SET) != 0 ||
            lseek(dir, 0, SEEK_SET) != 0 || lseek(proc, 0, SEEK_SET) != 0) {
            perror("uptr: refill");
            return 1;
        }
        if (i == NBAD) {
            probe_out(ro);
            break;
        }
        probe_out(bad[i]);
        probe_in(bad[i]);
        probe_children(bad[i]);
    }
    printf("uptr: %d of %d cases ok\n", cases - fails, cases);
    return fails != 0;
}
