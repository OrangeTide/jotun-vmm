/* linuxelf.c : run unmodified static Linux binaries under a syscall trap (M16).
 *
 * This is the arch-neutral core. It loads a static, non-PIE ELF (ET_EXEC linked
 * at 0x400000, the window the native programs use), builds a System V initial
 * stack (argc/argv/envp/auxv), gives each process a private address space, and
 * services the syscalls real musl and glibc programs issue: a file table over
 * the 9P bundle and a writable ramfs, a heap arena, fork/clone/wait4, pipes,
 * threads, and a futex. The machine-specific parts (the syscall numbers, the
 * user trapframe, entering user code, the thread pointer, arming the trap) come
 * from the per-arch backend selected by linux_arch.h; the page tables come from
 * vmspace.h. On an unsupported arch linux_elf_run is a stub. */
#include "linuxelf.h"

#include "print.h"

#if defined(__x86_64__) || defined(__aarch64__) || defined(__riscv)

#include "arch.h"
#include "boot.h"
#include "elfload.h"
#include "fmt.h"
#include "mem.h"
#include "net.h"
#include "ns.h"
#include "p9.h"
#include "random.h"
#include "string.h"
#include "task.h"
#include "uaccess.h"
#include "jotun_boot.h"      /* JOTUN_BOOT_RWMOUNT_MAX */
#include "jotun_svc.h"       /* JOTUN_PROG_BASE */
#include "vmspace.h"
#include "linux_arch.h"

#include <stdint.h>

/* The uname machine string, the name Linux reports for this architecture. */
#if defined(__aarch64__)
#define UNAME_MACHINE "aarch64"
#elif defined(__riscv)
#define UNAME_MACHINE "riscv64"
#else
#define UNAME_MACHINE "x86_64"
#endif

/* The 9P fid used to load the program ELF, distinct from the native loader's
 * (prog.c uses 10), and the pool of fids backing open file descriptors. */
#define LINUX_FID      12u          /* boot-time loader only (pre-dispatch) */
#define LINUX_FID_BASE 32u          /* 9P-backed opens use fids 32..32+GFID_MAX */

/* The Linux program's address space, independent of the native program window.
 * A static non-PIE binary is linked at 0x400000; the load window runs to 8 MiB,
 * which holds a 2 MiB-ish glibc image. Above that is the heap: brk grows up from
 * LINUX_HEAP_BASE and anonymous mmap grows down from the top of RAM, less the
 * stack reservation. They meet in the middle and fail there. The stack is the
 * top LINUX_USTACK_SIZE of the window. It is sized to match a Linux main-thread
 * stack (8 MiB): the optimizer recurses deeply on a large translation unit, and
 * a smaller stack silently grew down into the mmap arena and corrupted it.
 *
 * Below the stack reservation sits a LINUX_STACK_GUARD guard band: mmap never
 * allocates into it, and it is in no range, so pf_handle refuses it (see
 * vmspace.h). A stack frame that overflows past the reservation faults there,
 * which is a clean fatal fault, instead of silently writing into the mmap arena
 * below. The 1 MiB width matches the Linux stack guard gap default; a frame that
 * steps more than that past the reservation in one go could still skip it. */
#define LINUX_PROG_BASE    0x400000ULL
#define LINUX_PROG_LIMIT   0x800000ULL
#define LINUX_HEAP_BASE    0x800000ULL
#define LINUX_USTACK_SIZE  (8u * 1024 * 1024)
#define LINUX_USTACK_TOP   VM_USER_HI       /* top of the user window */
#define LINUX_STACK_GUARD  (1u * 1024 * 1024)   /* unmapped gap below the stack */
#define LINUX_STACK_BOTTOM (LINUX_USTACK_TOP - LINUX_USTACK_SIZE)
#define PAGE_SIZE          VM_PAGE      /* the arch translation granule (vmspace.h) */
#ifdef ARCH_SIGTRAMP
/* One read-execute page under the guard band holds the code a signal handler
 * returns through (Linux keeps it in the vDSO). */
#define LINUX_SIGPAGE      (LINUX_STACK_BOTTOM - LINUX_STACK_GUARD - PAGE_SIZE)
#define LINUX_MMAP_TOP     LINUX_SIGPAGE
#else
#define LINUX_MMAP_TOP     (LINUX_STACK_BOTTOM - LINUX_STACK_GUARD)
#endif

/* mmap flags and failure value. */
#define MAP_SHARED    0x01
#define MAP_PRIVATE   0x02
#define MAP_FIXED     0x10
#define MAP_TYPE      0x0f              /* shared or private; one is required */
#define MAP_FIXED_NOREPLACE 0x100000
#define PROT_SEM      0x8               /* accepted, no effect */
#define PROT_GROWSDOWN 0x01000000       /* mprotect: from the start of the mapping */
#define MAP_ANONYMOUS 0x20
#define MADV_DONTNEED 4
#define MMAP_FAILED   (-LERR_NOMEM)

/* The most argv (or envp) entries delivered to a Linux program. A compiler
 * driver builds long linker command lines: gcc's collect2 invocation of ld
 * passes the crt objects, every -L path, the input objects, the -l libraries,
 * and the end crt objects, which runs well past a few dozen arguments. Too low
 * a cap silently drops the trailing arguments (the end crt objects, or the
 * input object itself), which a linker then reports as undefined symbols. A
 * kernel build goes much further: a directory's built-in.a recipe runs one
 * `ar` with every member object as a separate argument, and a large driver
 * (nouveau) has over 700. The cap sits well above that so the archive is built
 * whole. build_stack_vec no longer sizes any stack array on this value (its
 * argv/envp scratch is passed in), so raising it costs only the per-execve
 * snapshot heap buffer, not kernel stack. */
#define LINUX_MAX_ARGS 2048

#define AT_FDCWD (-100)

/* open() flags we care about. The 9P bundle is read-only; writable files live
 * in the in-memory ramfs, reached by a write intent or O_CREAT. */
#define O_RDONLY    0x0000
#define O_WRONLY    0x0001
#define O_RDWR      0x0002
#define O_ACCMODE   0x0003
#define O_CREAT     0x0040
#define O_EXCL      0x0080
#define O_TRUNC     0x0200
#define O_APPEND    0x0400
#define O_NONBLOCK  0x0800      /* non-blocking: reads/writes return EAGAIN not block */
/* O_DIRECTORY, O_NOFOLLOW and O_LARGEFILE take arch-specific values. aarch64
 * keeps the legacy ARM layout (O_DIRECTORY 0x4000, O_NOFOLLOW 0x8000), where
 * musl's O_LARGEFILE is 0x20000. x86-64 and riscv64 use the asm-generic layout
 * (O_DIRECTORY 0x10000, O_NOFOLLOW 0x20000), where musl's O_LARGEFILE is 0x8000.
 * musl sets O_LARGEFILE on every open, so the guest must not read that bit as
 * O_NOFOLLOW: on aarch64 its 0x20000 is O_LARGEFILE, not O_NOFOLLOW. */
#if defined(__aarch64__)
#define O_DIRECTORY 0x4000
#define O_NOFOLLOW  0x8000      /* do not follow a symlink at the final component */
#define O_LARGEFILE 0x20000     /* musl sets this on every aarch64 open */
#else
#define O_DIRECTORY 0x10000
#define O_NOFOLLOW  0x20000     /* do not follow a symlink at the final component */
#define O_LARGEFILE 0x8000      /* musl sets this on every x86-64/riscv64 open */
#endif
#define O_CLOEXEC   0x80000     /* close this fd on execve */
#define FD_CLOEXEC  1           /* the fcntl F_GETFD/F_SETFD close-on-exec bit */

/* lseek whence. */
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2

/* Linux st_mode type bits and dirent types. */
#define S_IFDIR  0040000
#define S_IFREG  0100000
#define S_IFLNK  0120000
#define S_IFIFO  0010000
#define S_IFCHR  0020000
#define S_IFSOCK 0140000
#define DT_DIR  4
#define DT_REG  8
#define DT_LNK  10
#define DT_CHR  2

/* Signals. The guest tracks dispositions, masks, and pending sets, acts on the
 * default-terminate action (so a process is killable, and a fatal signal sets
 * WIFSIGNALED), and delivers a caught signal to its handler: at the syscall
 * return boundary it builds a handler frame on the user stack and returns into
 * the handler, which resumes the interrupted code through rt_sigreturn. The
 * handler modes are supported: SA_SIGINFO, SA_ONSTACK (the alternate stack),
 * SA_RESTART (restart an interrupted syscall instead of EINTR), SA_NODEFER, and
 * SA_RESETHAND. Synchronous fault signals (SIGSEGV and the like) still terminate
 * rather than invoking a handler. */
#define NSIG         64         /* signals 1..64 (32 standard, the rest realtime) */
#define SIG_DFL      0          /* default action */
#define SIG_IGN      1          /* ignore */
#define SIGKILL      9          /* cannot be caught, blocked, or ignored */
#define SIGSTOP      19         /* likewise; we have no stop state, so a no-op */
#define SIGPIPE      13
#define SIGALRM      14
#define SIGCHLD      17
#define SIGCONT      18
#define SIGURG       23
#define SIGWINCH     28

/* Bit for signal s (1-based) in a 64-bit signal set. */
#define SIGBIT(s)    (1ULL << ((s) - 1))

/* sigaction flags that affect delivery. */
#define SA_SIGINFO   0x00000004u    /* 3-argument handler (sig, info, ucontext) */
#define SA_RESTORER  0x04000000u    /* sa_restorer holds the return trampoline */
#define SA_ONSTACK   0x08000000u    /* run the handler on the alternate stack */
#define SA_RESTART   0x10000000u    /* restart an interrupted syscall, not EINTR */
#define SA_NODEFER   0x40000000u    /* do not mask the signal inside its handler */
#define SA_RESETHAND 0x80000000u    /* reset to SIG_DFL after one delivery */
#define SS_DISABLE   2              /* sigaltstack is not installed */

/* A few errnos, returned as negatives in rax the way the kernel does. */
#define LERR_2BIG   7           /* E2BIG: argv or envp too large */
#define LERR_BADF   9
#define LERR_NOMEM  12
#define LERR_ACCES  13
#define LERR_NOTDIR 20
#define LERR_INVAL  22
#define LERR_NOTTY  25
#define LERR_NOSYS  38
#define LERR_NOENT  2
#define LERR_IO     5           /* EIO */
#define LERR_NXIO   6           /* ENXIO: no driver behind a device or socket node */
#define LERR_ROFS   30
#define LERR_PIPE   32          /* EPIPE: write to a pipe with no readers */
#define LERR_CHILD  10          /* ECHILD: wait with no children */
#define LERR_AGAIN  11          /* EAGAIN */
#define LERR_EXIST  17          /* EEXIST */
#define LERR_BUSY   16          /* EBUSY */
#define LERR_XDEV   18          /* EXDEV: cross-device link/rename */
#define LERR_ISDIR  21          /* EISDIR */
#define LERR_NOTEMPTY 39        /* ENOTEMPTY */
#define LERR_RANGE  34          /* ERANGE: getcwd buffer too small */
#define LERR_PERM   1           /* EPERM: an operation the overlay forbids */
#define LERR_SPIPE  29          /* ESPIPE: seek on a pipe or other non-seekable fd */
#define LERR_NOTSUP 95          /* EOPNOTSUPP: the filesystem lacks this feature */
#define LERR_FAULT  14          /* EFAULT: a user pointer fell outside the user window */
#define LERR_NAMETOOLONG 36     /* ENAMETOOLONG: a user path did not fit the bounce buffer */
#define LERR_NOSPC  28          /* ENOSPC: a write to /dev/full */
#define LERR_SRCH   3           /* ESRCH: kill of a pid that does not exist */
#define LERR_INTR   4           /* EINTR: a blocking call interrupted by a signal */
#define LERR_NOEXEC 8           /* ENOEXEC: not an executable (bad "#!" line) */
#define LERR_LOOP   40          /* ELOOP: too many nested "#!" interpreters */
#define LERR_NOTSOCK   88       /* ENOTSOCK: a socket op on a non-socket fd */
#define LERR_ADDRINUSE 98       /* EADDRINUSE: bind to a name already in use */
#define LERR_SOCKTNOSUPPORT 94  /* ESOCKTNOSUPPORT: socket type not offered */
#define LERR_AFNOSUPPORT 97     /* EAFNOSUPPORT: address family not offered */
#define LERR_ISCONN    106      /* EISCONN: connect on a connected socket */
#define LERR_NOTCONN   107      /* ENOTCONN: op needs a connected socket */
#define LERR_CONNREFUSED 111    /* ECONNREFUSED: no listener at the address */

/* An internal marker (never returned to user): a blocking syscall was cut short
 * by a deliverable caught signal. The signal-delivery boundary turns it into a
 * handler invocation, then either restarts the syscall (SA_RESTART) or reports
 * EINTR. Matches the kernel's internal ERESTARTSYS value. */
#define LERR_RESTARTSYS 512

/* ELF auxv entry tags. */
#define AT_NULL    0
#define AT_PHDR    3
#define AT_PHENT   4
#define AT_PHNUM   5
#define AT_PAGESZ  6
#define AT_BASE    7
#define AT_ENTRY   9
#define AT_UID    11
#define AT_EUID   12
#define AT_GID    13
#define AT_EGID   14
#define AT_HWCAP  16
#define AT_SECURE 23
#define AT_RANDOM 25
#define AT_EXECFN 31

/* How many auxv entries build_stack_vec writes, AT_NULL included. */
#define LINUX_NAUXV 15

/* The program stack lives at the top of the per-process user window, its pages
 * pre-mapped so growth never faults (which would fault on the stack itself). */

/* Print a signed decimal, since con_printf's specifier set is not relied on. */
static void
put_dec(long v)
{
    char b[24];
    int n = 0;
    unsigned long u;

    if (v < 0) {
        con_putc('-');
        u = (unsigned long)(-v);
    } else {
        u = (unsigned long)v;
    }
    do {
        b[n++] = (char)('0' + (int)(u % 10));
        u /= 10;
    } while (u);
    while (n)
        con_putc(b[--n]);
}

/* Print an unsigned value in hex with a 0x prefix, for fault diagnostics. */
static void
put_hex(uint64_t u)
{
    char b[16];
    int n = 0;

    con_putc('0');
    con_putc('x');
    do {
        int d = (int)(u & 0xf);
        b[n++] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
        u >>= 4;
    } while (u);
    while (n)
        con_putc(b[--n]);
}

/****************************************************************
 * File descriptors over the read-only 9P bundle.
 ****************************************************************/

struct iovec {
    const void *base;
    unsigned long len;
};

/* The Linux struct stat the stat/fstat/newfstatat syscalls fill. Its layout is
 * architecture-specific: x86-64 orders st_nlink before st_mode, while the
 * generic layout AArch64 and RISC-V use puts a 32-bit st_mode first, so the
 * field offsets up to st_size differ. The field names match across both, so
 * fill_stat and the stat handlers are written once against them. */
#if defined(__aarch64__) || defined(__riscv)
struct linux_stat {
    uint64_t st_dev;
    uint64_t st_ino;
    uint32_t st_mode;
    uint32_t st_nlink;
    uint32_t st_uid;
    uint32_t st_gid;
    uint64_t st_rdev;
    uint64_t __pad1;
    int64_t  st_size;
    int32_t  st_blksize;
    int32_t  __pad2;
    int64_t  st_blocks;
    uint64_t st_atime;  uint64_t st_atime_nsec;
    uint64_t st_mtime;  uint64_t st_mtime_nsec;
    uint64_t st_ctime;  uint64_t st_ctime_nsec;
    uint32_t __unused4; uint32_t __unused5;
};
#else
struct linux_stat {
    uint64_t st_dev;
    uint64_t st_ino;
    uint64_t st_nlink;
    uint32_t st_mode;
    uint32_t st_uid;
    uint32_t st_gid;
    uint32_t __pad0;
    uint64_t st_rdev;
    int64_t  st_size;
    int64_t  st_blksize;
    int64_t  st_blocks;
    uint64_t st_atime;  uint64_t st_atime_nsec;
    uint64_t st_mtime;  uint64_t st_mtime_nsec;
    uint64_t st_ctime;  uint64_t st_ctime_nsec;
    int64_t  __unused[3];
};
#endif

/* The getdents64 record. d_name is NUL-terminated and the record is padded so
 * d_reclen is 8-aligned. */
struct linux_dirent64 {
    uint64_t d_ino;
    int64_t  d_off;
    uint16_t d_reclen;
    uint8_t  d_type;
    char     d_name[];
};

#define LINUX_NFD   128                 /* per-process descriptors (0..NFD-1) */
/* Pipes are a global pool shared across processes (a pipe inherited across fork
 * is the same buffer in parent and child). A parallel build (`make -j`) holds
 * many live at once: every $(shell) and command substitution a recursive make
 * or a config script runs is a pipe, nested pipelines use several, and the -j
 * jobserver holds one more. Four was enough for a serial run but a parallel one
 * exhausts it (the shell reports "Pipe call failed" when pipe() returns
 * -ENOMEM). The pool holds only metadata (a slot is a few dozen bytes), so 256
 * slots are cheap; each live pipe's PIPE_CAP ring is kmalloc'd on creation and
 * freed on last close, so ring memory tracks the pipes actually open, not the
 * pool size. */
#define LINUX_NPIPE 256
#define PIPE_CAP    4096

/* The writable in-memory overlay: files and directories created or written by
 * the guest, keyed by normalized bundle-relative path ("" is the root). A
 * compiler toolchain and a configure run create many files across a few
 * directories, so the table is generous and names hold a nested path. The
 * overlay is the fallback for anything not under a writable host mount; a real
 * build directs its large outputs (object files, archives, the linked binary)
 * to such a mount, so the overlay holds scratch and generated sources. Both
 * caps are sized for that: the per-file cap clears a medium generated file
 * (ICU's data is ~30 MiB), and the table holds a configure/compile run's files.
 * The buffers are kmalloc'd on demand from the growable kernel heap, so the
 * real ceiling is guest RAM, not these numbers. RAMFS_MAX must stay below
 * 0x10000: an overlay inode is 0x10000+index and the pipe inode range starts
 * at 0x20000 (see the inode comments below), so the two must not overlap. */
#define RAMFS_MAX     8192
#define RAMFS_NAME    192
#define RAMFS_FILE_MAX (128u * 1024u * 1024u)   /* per-file cap */

struct ofile;                   /* shared open-file description, defined below */
struct lfd;

/* Every descriptor has a kind that names its backend. The kind selects an ops
 * table (read/write/poll/ref/close), so the generic syscall paths dispatch
 * through the backend instead of testing a pile of per-type booleans, and a new
 * backend is added by giving it a kind and an ops entry. Fields below the kind
 * are backend-private (a pipe's direction, a device number, a pool index). */
enum fd_kind {
    FD_NONE = 0,                /* an unused slot */
    FD_CON,                     /* the console (stdin/out/err) */
    FD_PIPE,                    /* a pipe end (wr picks the direction) */
    FD_RAM,                     /* a writable-overlay file */
    FD_9P,                      /* a 9P-backed file (bundle ro, or host mount) */
    FD_DIR,                     /* a directory (9P-backed or overlay-only) */
    FD_DEV,                     /* a synthetic /dev character device */
    FD_EPOLL,                   /* an epoll instance */
    FD_EVENTFD,                 /* an eventfd counter */
    FD_SOCK,                    /* an AF_UNIX socket endpoint */
    FD_INET,                    /* an AF_INET TCP/UDP socket endpoint */
    FD_PROC,                    /* a synthetic /proc file snapshot */
    FD_TIMERFD,                 /* a timerfd expiration counter */
};

/* Refcounted snapshot buffer for an open /proc file, generated at open() time
 * so read/pread/lseek/dup/fork all see a consistent view. */
struct proc_buf {
    int      nref;
    uint32_t len;
    uint8_t  data[];
};

struct fd_ops {
    const char *name;
    long  (*read)(struct lfd *f, void *buf, unsigned long n);
    long  (*write)(struct lfd *f, const void *buf, unsigned long n);
    short (*poll)(struct lfd *f, short events);
    void  (*ref)(struct lfd *f);        /* dup/fork: take one backend reference */
    void  (*close)(struct lfd *f);      /* drop one; free the backing when last */
};

struct lfd {
    int      used;
    enum fd_kind kind;          /* the backend this descriptor speaks to */
    const struct fd_ops *ops;   /* kind's ops table (set with the kind) */
    int      is9w;              /* FD_9P opened writable (a host rw mount) */
    union {                     /* the pool index, by kind */
        int  devno;             /* which device (a DEV_* kind) when FD_DEV */
        int  epidx;             /* epoll pool index when FD_EPOLL */
        int  efdidx;            /* eventfd pool index when FD_EVENTFD */
        int  tfdidx;            /* timerfd pool index when FD_TIMERFD */
        int  sidx;              /* usock pool index when FD_SOCK */
        int  pidx;              /* pipe pool index when FD_PIPE */
        int  ridx;              /* ramfs index when FD_RAM */
    };
    int      wr;                /* pipe write end when set, else read end */
    int      cloexec;           /* close this fd on execve (O_CLOEXEC/FD_CLOEXEC);
                                 * subprocess marks its exec-error pipe this way
                                 * and waits for it to close as the exec signal */
    int      oflags;            /* open access mode (O_RDONLY/WRONLY/RDWR) plus
                                 * O_APPEND, reported by fcntl(F_GETFL): glibc
                                 * fdopen checks it to accept the stream mode */
    uint32_t p9fid;             /* backing 9P fid, 0 for the console fds */
    uint32_t mode;              /* permission bits at open, when FD_9P */
    uint32_t uid, gid;          /* owner at open, when FD_9P */
    /* The seekable position lives in a shared open-file description, so a dup'd
     * or forked fd advances the same offset, as Unix requires: writes by any
     * sharer move the one cursor, which is what lets a shell point several
     * commands at one redirected file. NULL for a console or pipe fd, which
     * have no position. */
    struct ofile *of;
    struct proc_buf *pbuf;      /* snapshot buffer when FD_PROC */
    uint64_t size;
    uint64_t ino;               /* stable identity (9P qid path): a fresh fd for
                                 * the same file reports the same inode, which
                                 * the dynamic linker relies on to dedup a
                                 * library it has already mapped */
};

/* Bind a descriptor to a kind and its ops table (defined with the backends). */
static void fd_set_kind(struct lfd *f, enum fd_kind k);

/* A writable overlay entry: a file (buffer grows on write, persists across
 * close for the run) or a directory. The read-only 9P bundle and host mounts
 * cannot hold new files, so anything created or written goes here, shadowing a
 * bundle path of the same name. See the RAMFS_* sizes above. */
struct ramfile {
    int      used;
    int      is_dir;
    int      is_link;           /* symlink: data holds the target path string */
    int      unlinked;          /* name removed; slot held until the last fd closes */
    int      nref;              /* open fds referencing this entry */
    uint32_t mode;              /* permission bits (07777) */
    uint32_t uid;               /* owner uid */
    uint32_t gid;               /* owner gid */
    char     name[RAMFS_NAME];
    uint8_t *data;
    uint32_t len;
    uint32_t cap;
    uint64_t mtime;             /* seconds; stamped on create and write */
};

/* The guest has no battery clock. The host passes its real wall-clock time at
 * boot (boot_unix_time); the realtime clock is that plus the elapsed monotonic
 * time. A file written during a run is then stamped near real time, so it beats
 * both the read-only bundle files (reported at the epoch) and host-mounted
 * sources that carry their real host mtimes: autotools' sanity check rejects a
 * build tree whose freshly created file is older than its sources. A host that
 * supplies no time (0) falls back to the fixed date below. */
#define GUEST_EPOCH 1735689600ULL       /* 2025-01-01 UTC: fallback only */

static uint64_t
guest_epoch(void)
{
    uint64_t t = boot_unix_time();
    return t ? t : GUEST_EPOCH;
}

/* Nanoseconds since boot, monotonic. With the host preemption timer running,
 * this comes from the tick counter the host advances in wall time. Without a
 * timer, it converts the arch counter using arch_cycles_hz() (cntfrq_el0 on
 * arm64, 1 GHz approximation on x86-64). */
static uint64_t
guest_mono_ns(void)
{
    uint32_t hz = boot_timer_hz();
    if (hz == 0) {
        static uint64_t base;
        static uint64_t freq;
        uint64_t c = arch_cycles();
        if (!freq) {
            base = c;
            freq = arch_cycles_hz();
            if (!freq)
                freq = 1000000000ULL;
        }
        uint64_t dc = c - base;
        return (dc / freq) * 1000000000ULL + ((dc % freq) * 1000000000ULL) / freq;
    }
    uint64_t per_tick_ns = 1000000000ULL / hz;
    return boot_timer_ticks() * per_tick_ns;
}

static uint64_t
guest_now_sec(void)
{
    return guest_epoch() + guest_mono_ns() / 1000000000ULL;
}

/* Overlay files are timestamped from the same wall clock the time syscalls
 * report (GUEST_EPOCH + elapsed), so a freshly built file is never in the
 * future relative to the clock make reads, which otherwise warns of clock skew.
 * The stamp is held strictly above the epoch, so a generated file still beats
 * the read-only bundle files (reported at the epoch) and passes autotools'
 * "not older than the sources" sanity check, and never steps backwards, so a
 * later write is never older than an earlier one. Within one clock second
 * several files share a stamp, as on a real second-granularity filesystem. */
static uint64_t fs_last_stamp;

static uint64_t
fs_stamp(void)
{
    uint64_t t = guest_now_sec();
    uint64_t ep = guest_epoch();
    if (t <= ep)
        t = ep + 1;
    if (t < fs_last_stamp)
        t = fs_last_stamp;
    fs_last_stamp = t;
    return t;
}

/* The big per-run tables (the overlay, the open-file descriptions, and the
 * per-process state and thread records) are allocated once from the kernel heap
 * at init, not kept in .bss, so their element counts are not bounded by the
 * kernel image's room below the user window. See linux_tables_init. */
static struct ramfile *ramfs;           /* [RAMFS_MAX] */

/* A unidirectional in-memory pipe: a byte ring with a reader and writer end
 * count. Single-threaded and non-blocking, which is enough for a program that
 * writes then reads; a read on an empty pipe returns 0 (end of data). */
struct lpipe {
    int      used;
    int      readers;
    int      writers;
    uint32_t head;              /* next byte to read */
    uint32_t count;             /* bytes buffered */
    uint8_t  *buf;              /* PIPE_CAP ring, kmalloc'd while the pipe lives */
};

/* The pipe pool is shared across processes: a pipe inherited across fork is the
 * same buffer in parent and child. File tables and heaps are per process. */
/* Enough live threads (processes and their threads, plus zombies awaiting reap)
 * for a real parallel build: configure nests subshells and pipelines, gcc fans
 * out to cc1/as/ld, and a `make -j` holds many such pipelines live at once. The
 * procs and shareds tables are kmalloc'd from the growable kernel heap at init
 * (see linux_tables_init), so a slot costs one struct lshared (its fd table
 * dominates) off the heap, not the sub-VM_USER_LO
 * kernel image. TASK_MAX must stay above this (every thread runs on a libOS
 * task); see task.h. */
#define LINUX_NPROC  256
/* Per-process syscall/fault handler stack (SP_EL1 on arm64). It must hold the
 * deepest kernel chain a syscall can reach. The execve path is the worst case:
 * do_execve builds the new image and user stack with multi-kilobyte local
 * buffers (argv/envp arrays, a path buffer), elf_load writes the segments, and
 * each write demand-faults through abort_entry (a 256-byte register frame) into
 * pf_handle. At 16 KiB that chain overflowed and silently corrupted the adjacent
 * process's kstack in the kheap, surfacing as a wild kernel branch during a
 * build. 64 KiB gives ample headroom; the cost is trivial since only a handful
 * of processes are live at once. */
#define LINUX_KSTACK (64u * 1024)
#define CLONE_VM     0x00000100u        /* clone shares the address space (thread) */
static struct lpipe *pipes;             /* [LINUX_NPIPE], heap, see linux_tables_init */

/* The epoll pool. An epoll fd owns an interest list of (fd, events, data)
 * entries that epoll_wait scans for readiness the same way poll does. The pool
 * is global and refcounted so dup and fork can share one instance, freed when
 * the last fd across all processes closes. Level-triggered: a watched fd is
 * reported every time it is ready, which matches poll's model; EPOLLET is
 * accepted but treated as level-triggered. */
#define EPOLL_MAX   16              /* concurrent epoll instances, all processes */
#define EPOLL_NINT  256             /* interest-list entries per epoll */
struct epitem {
    int      used;
    int      fd;                    /* the watched descriptor */
    int      armed;                 /* 0 after a ONESHOT report, until re-MOD'd */
    uint32_t events;                /* requested EPOLL* mask */
    uint64_t data;                  /* opaque epoll_data the caller gets back */
};
struct epoll {
    int      used;
    int      nref;                  /* open fds referencing this instance */
    struct epitem items[EPOLL_NINT];
};
static struct epoll epolls[EPOLL_MAX];

/* The eventfd pool. An eventfd is a 64-bit counter behind a descriptor: a write
 * adds to it, a read returns it (and clears it, or in semaphore mode returns 1
 * and decrements), and it polls readable while non-zero. libuv builds its async
 * wakeup handle on one (EFD_NONBLOCK|EFD_CLOEXEC), and uv_loop_init fails without
 * it, so node's snapshot builder could not start. The pool is global and
 * refcounted so dup and fork share one counter, as they must: one thread writes
 * to wake the loop that another reads. */
#define EVENTFD_MAX  16
#define EFD_SEMAPHORE 1
#define EFD_CLOEXEC   0x80000
#define EFD_NONBLOCK  0x800
#define EVENTFD_MAXVAL 0xfffffffffffffffeULL    /* ULLONG_MAX - 1, the Linux cap */
struct leventfd {
    int      used;
    int      nref;                  /* open fds referencing this counter */
    int      semaphore;             /* EFD_SEMAPHORE: read returns 1 and decrements */
    uint64_t count;
};
static struct leventfd eventfds[EVENTFD_MAX];

/* AF_UNIX stream sockets, entirely in-guest. A socket endpoint is one of three
 * shapes: fresh (just socket()), a passive listener (bind + listen), or a
 * connected stream with a peer endpoint. A connection is a pair of stream
 * endpoints, each holding the receive ring the other writes into, so a write on
 * one appends to the peer's buf and a read drains this endpoint's own buf. The
 * pool is global and refcounted like pipes so an endpoint inherited across fork
 * or dup is the same object. connect() finds a listener by its bound path (a
 * plain in-guest name, no filesystem node), makes the server-side endpoint, and
 * queues it for accept(). Readiness feeds poll/epoll through poll_ready, so the
 * sockets work under an event loop. */
#define AF_UNIX         1
#define SOCK_STREAM     1
#define SOCK_TYPE_MASK  0x0f            /* type is the low bits; flags are high */
#define SOCK_NONBLOCK   0x800           /* == O_NONBLOCK */
#define SOCK_CLOEXEC    0x80000         /* == O_CLOEXEC */
#define USOCK_MAX       64              /* concurrent endpoints, all processes */
#define USOCK_BUF       16384           /* per-direction stream buffer */
#define USOCK_BACKLOG   64              /* pending connections a listener holds */
#define USOCK_PATHMAX   108             /* sun_path */
#define USOCK_MAXFDS    16              /* max in-flight SCM_RIGHTS fds */
#define SHUT_RD         0
#define SHUT_WR         1
#define SHUT_RDWR       2
#define SOL_SOCKET      1
#define SCM_RIGHTS      1
#define MSG_CTRUNC      0x8
#define MSG_DONTWAIT    0x40
#define MSG_CMSG_CLOEXEC 0x40000000
struct usock {
    int      used;
    int      nref;                  /* open fds referencing this endpoint */
    int      listening;             /* a passive (listen) socket */
    int      bound;                 /* bind() gave it a path */
    char     path[USOCK_PATHMAX];   /* the bound/listen address */
    int      backlog;
    int      acceptq[USOCK_BACKLOG];/* server endpoint indices awaiting accept */
    int      acceptq_n;
    int      acceptq_head;
    int      peer;                  /* connected: peer endpoint index, else -1 */
    int      peer_closed;           /* the peer endpoint has gone away (read EOF) */
    uint32_t mode;                  /* permission bits of the bound name */
    uint32_t uid;                   /* owner uid */
    uint32_t gid;                   /* owner gid */
    int      shut_rd, shut_wr;      /* shutdown() halves */
    uint32_t head, count;           /* receive ring: bytes the peer wrote to us */
    uint8_t  buf[USOCK_BUF];
    struct lfd rights[USOCK_MAXFDS];/* in-flight SCM_RIGHTS fds */
    int      rights_n;
};
static struct usock *usocks;            /* [USOCK_MAX], kmalloc'd at init */

#define AF_INET         2
#define SOCK_DGRAM      2
#define ISOCK_MAX       64
#define ISOCK_BACKLOG   32
#define ISOCK_BUF       16384
#define ISOCK_UDPMQ     16              /* queued loopback UDP datagrams */

struct udp_pkt {
    uint32_t saddr;                     /* host byte order */
    uint16_t sport;                     /* host byte order */
    uint32_t len;
    uint8_t *data;                      /* kmalloc'd payload */
};

struct isock {
    int      used;
    int      nref;
    int      type;                      /* SOCK_STREAM or SOCK_DGRAM */
    int      bound;
    int      listening;
    int      connected;                 /* UDP default peer or TCP connected */
    uint32_t laddr;                     /* local IPv4, host byte order */
    uint16_t lport;                     /* local port, host byte order */
    uint32_t raddr;                     /* remote IPv4, host byte order */
    uint16_t rport;                     /* remote port, host byte order */
    int      backlog;
    int      acceptq[ISOCK_BACKLOG];
    int      acceptq_n;
    int      acceptq_head;
    int      peer;                      /* loopback TCP peer isock index, or -1 */
    int      peer_closed;
    int      shut_rd, shut_wr;
    int      nethandle;                 /* host net_* handle for external, or -1 */
    uint32_t head, count;               /* loopback TCP receive ring */
    uint8_t  buf[ISOCK_BUF];
    struct udp_pkt mq[ISOCK_UDPMQ];     /* loopback UDP receive queue */
    int      mq_head, mq_n;
};
static struct isock *isocks;            /* [ISOCK_MAX], kmalloc'd at init */
static uint16_t inet_ephem_port = 49152;

/* A shared open-file description: the offset state that several descriptors can
 * share. One is made per open(); dup and fork copy the pointer, not the offset,
 * and bump nref, so every sharer advances the same cursor. The pool is global
 * (like pipes and the 9P fid pool) because a fork shares it across processes,
 * while the fd tables are per process. Freed when the last fd closes (nref 0). */
struct ofile {
    int      nref;              /* fds across all processes pointing here */
    int      busy;              /* a 9P transfer owns the cursor (of_lock) */
    int      nwait;             /* threads asleep in of_lock */
    uint64_t pos;               /* read/write cursor, or 9P dir offset (phase 1) */
    int      d9done;            /* getdents: the 9P phase is finished */
    uint32_t dov;               /* getdents: overlay scan cursor */
    int      dsynth;            /* getdents: synthetic-entry cursor (/dev nodes,
                                 * and the "dev" entry listed in the root) */
    /* A directory's normalized key, for the overlay phase of getdents and for
     * resolving *at paths and fchdir against an open directory fd. Fixed at
     * open; lives here (not in struct lfd) so the per-process fd table stays
     * small enough to grow the fd count without overrunning the kernel image. */
    char     dpath[RAMFS_NAME];
};

/* One per concurrently open file or directory; dups and forks share, so this
 * need only cover distinct opens. Sized above the per-process fd cap times a
 * few busy processes, since the pool is global while the fd tables are not. */
#define LINUX_NOFILE 512
static struct ofile *ofiles;            /* [LINUX_NOFILE] */

static struct ofile *
ofile_alloc(void)
{
    for (int i = 0; i < LINUX_NOFILE; i++)
        if (ofiles[i].nref == 0) {
            memset(&ofiles[i], 0, sizeof ofiles[i]);
            ofiles[i].nref = 1;
            return &ofiles[i];
        }
    return NULL;
}

static void flock_release(struct ofile *of);

static void
ofile_unref(struct ofile *of)
{
    if (of && of->nref > 0) {
        if (--of->nref == 0)
            flock_release(of);
    }
}

/* Trapframe field offsets, mirrored in arch/x86_64_linuxsys.S as TF_*. The
 * SYSCALL assembly saves the user registers here on entry and restores them on
 * return, and fork copies the frame into the child so it resumes at the same
 * instruction with rax = 0. The checks below catch any layout drift. */
/* Process state shared by the threads of one process: the address space, file
 * table, and heap arena. fork makes a new one (a private copy); a thread
 * (clone with CLONE_VM) shares its parent's by pointer. refs counts the live
 * threads holding it; the address space and files are freed when refs hits 0. */
struct lshared {
    int      used;
    int      refs;              /* live threads sharing this process */
    vmspace_t vmspace;
    int      pid;
    int      parent;            /* pid of the parent, or 0 for the first process */
    int      main_task;         /* libOS task of the main thread, for wait4 reap */
    int      exited;            /* the process has terminated; status is set */
    long     exit_status;
    int      exit_sig;          /* if nonzero, terminated by this signal (wait4
                                 * reports WIFSIGNALED instead of WIFEXITED) */
    /* Signal dispositions are per process (shared by its threads); the pending
     * set here holds process-directed signals (kill). sa_handler is SIG_DFL,
     * SIG_IGN, or a user handler address (invoked at the syscall boundary by
     * deliver_signal). Inherited across fork, reset to default (ignored kept)
     * across execve. */
    struct ksigaction {
        uint64_t handler;
        uint64_t flags;
        uint64_t restorer;
        uint64_t mask;
    } sigact[NSIG];
    uint64_t sig_pending;       /* process-directed signals awaiting action */
    /* ITIMER_REAL: a per-process interval timer that raises SIGALRM. The deadline
     * is a timer tick (0 disarmed); the interval, in ticks, re-arms it on expiry
     * (0 for a one-shot). The tick hook raises SIGALRM when the deadline passes. */
    uint64_t itimer_real_deadline;
    uint64_t itimer_real_interval;
    /* A posix_spawn child (clone with CLONE_VM|CLONE_VFORK) borrows its parent's
     * address space until it execs its own, so execve and wait4 must not destroy
     * it. While vforking, the parent is blocked on vfork_waiter and the child
     * wakes it at exec or exit. */
    int      vm_borrowed;
    int      vforking;
    int      vfork_waiter;      /* task id of the blocked parent */
    struct lfd fdtab[LINUX_NFD];
    /* The current working directory, as a normalized overlay key (bundle-relative,
     * no leading slash; "" is the root). Relative paths resolve against it. It is
     * per-process: shared by a process's threads, copied on fork and on the
     * posix_spawn child, and preserved across execve. */
    char     cwd[RAMFS_NAME];
    /* Process credentials: real, effective, and saved user/group IDs.
     * Inherited across fork/vfork/execve; 0 is root. */
    uint32_t uid, euid, suid;
    uint32_t gid, egid, sgid;
#define LINUX_NGROUPS 32
    uint32_t groups[LINUX_NGROUPS];
    uint8_t  ngroups;
    uint8_t  dumpable;          /* 1 = dumpable (default), 0 = cleared on cred change */
    /* Process group and session IDs for tty job control. */
    int      pgid;
    uint32_t umask;             /* file mode creation mask */
    int      sid;
    /* Process identity and memory layout metadata for /proc/<pid>/. */
    char     comm[16];          /* basename of executable, truncated to 15 chars */
    char     exe[RAMFS_NAME];   /* absolute guest path of executable */
    char    *cmdline;           /* NUL-separated argv snapshot (kmalloc'd) */
    uint32_t cmdline_len;
    char    *environ;           /* NUL-separated envp snapshot (kmalloc'd) */
    uint32_t environ_len;
    uint64_t start_ns;          /* monotonic ns at process creation */
    uint64_t img_lo, img_hi;    /* loaded ELF address range */
    uint64_t interp_lo, interp_hi; /* loaded PT_INTERP address range */
    char     interp_path[128];  /* PT_INTERP path, if any */
};

/* A thread: one schedulable context. Its trapframe (the arch's user register
 * set) is first so the trap assembly reaches it by fixed offsets, with the
 * kstack_top right after it (the assembly's TF_KSTACK), and lproc_cur the
 * running thread. Everything it shares with its peers lives in sh. */
struct lproc {
    struct trapframe tf;    /* arch backend; offset 0, size feeds TF_KSTACK */
    uint64_t kstack_top;    /* top of the per-thread syscall handler stack */
    /* --- fields below are never touched by the assembly --- */
    struct lshared *sh;     /* the process this thread belongs to */
    unsigned char *kstack;  /* kmalloc base of the handler stack */
    int used;
    int tid;                /* thread id; for the main thread, equals sh->pid */
    int ismain;             /* the process's first thread */
    int task_id;            /* libOS task running this thread */
    int exited;
    long exit_status;
    uint64_t tls;           /* thread pointer (FS base / TPIDR), restored on switch */
    void    *ubuf;          /* see ubuf_get */
    uint64_t clear_ctid;    /* CLONE_CHILD_CLEARTID: zero + futex-wake on exit */
    /* The signal mask is per thread; sig_pending holds thread-directed signals
     * (tgkill). The alt stack is used when an SA_ONSTACK handler is delivered. */
    uint64_t sig_blocked;   /* blocked (masked) signals, inherited on clone */
    uint64_t sig_pending;   /* thread-directed signals awaiting action */
    uint64_t ss_sp, ss_size;
    int      ss_flags;
    uint64_t sleep_deadline;/* nonzero: this thread sleeps until this timer tick */
    void    *wait_chan;     /* nonzero: object this thread is blocked on */
    long cur_nr;            /* syscall this thread is currently in (spin watchdog) */
};

_Static_assert(__builtin_offsetof(struct lproc, tf) == 0, "trapframe first");
_Static_assert(__builtin_offsetof(struct lproc, kstack_top) == sizeof(struct trapframe),
               "kstack_top follows the trapframe (the assembly's TF_KSTACK)");

static struct lshared *shareds;         /* [LINUX_NPROC], heap, see linux_tables_init */
static struct lproc *procs;             /* [LINUX_NPROC] */

/* The running thread. Set by the resume hook before the scheduler runs a thread
 * task, and read by the assembly at offset 0 of struct percpu. All the do_*
 * syscall helpers reach their file table and arena through it. */
#define lproc_cur (*(struct lproc **)arch_get_percpu())
static vmspace_t kernel_as;
static void to_kernel_as(void) { if (kernel_as) vmspace_switch(kernel_as); }

/* Reach the running process's shared state by the bare names the helpers use. */
#define fds       (lproc_cur->sh->fdtab)
#define ranges    (vmspace_ranges(cur_vmspace))   /* also right mid-execve */
#define cwd_key   (lproc_cur->sh->cwd)

/* Identify the faulting process for the arm64 fatal-fault report: its pid and
 * thread, the syscall it last entered, and where its heap and mmap arena sit, so
 * a faulting PC can be placed (program image below heap_base, the heap, or the
 * mmap region). Called from arm64_fault_report. */
void
linux_fault_ident(void)
{
    struct lproc *p = lproc_cur;
    if (!p || !p->sh)
        return;
    con_puts("\n  pid=");
    put_dec(p->sh->pid);
    con_puts(" tid=");
    put_dec(p->tid);
    con_puts(" cur_nr=");
    put_dec(p->cur_nr);
    struct vranges *t = vmspace_ranges(p->sh->vmspace);
    con_puts(" heap=[");
    put_hex(t ? t->brk_base : 0);
    con_putc(',');
    put_hex(t ? t->brk : 0);
    con_puts(") kstack=[");
    put_hex((uint64_t)(uintptr_t)p->kstack);
    con_putc(',');
    put_hex(p->kstack_top);
    con_putc(')');
}

static long do_execve(const char *path, uint64_t uargv, uint64_t uenvp);
#define ACC_X 1
#define ACC_W 2
#define ACC_R 4
static int may_access(uint32_t fuid, uint32_t fgid, uint32_t fmode, int isdir,
                      int want, int use_real);
static int may_search_path(const char *key, int use_real);
static uint64_t dirc_gen;               /* see dir_meta */
static int walk_key(char *key, size_t n, int follow, int use_real);
static int is_owner(uint32_t fuid);
static int in_supp_groups(const struct lshared *sh, uint32_t gid);
static uint32_t fd_file_mode(struct lfd *f, uint32_t *uid, uint32_t *gid);
static int may_parent_write(const char *key, uint32_t *puid, uint32_t *pmode);
static int may_sticky_remove(uint32_t dir_uid, uint32_t dir_mode, uint32_t ent_uid);
static struct lfd *fd_get(long fd);
static void __attribute__((noreturn)) do_exit(long code, int group);
static vmspace_t linux_vmspace_setup(void);
/* Signals: take_fatal_signal reports the lowest pending signal whose action is
 * to terminate (or 0), consuming any pending signal that is ignored.
 * signal_killpoint acts on it by terminating the process; it is called at the
 * syscall boundary and after each cooperative sleep, so a thread blocked in a
 * syscall is killable. Defined with the signal code below. */
static int take_fatal_signal(void);
static void signal_killpoint(void);
/* next_caught_signal reports the lowest pending, unblocked signal that has a user
 * handler installed; signal_deliverable is the boolean form blocking syscalls
 * poll to break out so the handler runs at the dispatch boundary. */
static int signal_deliverable(void);
static void deliver_signal(int sig, long result, int restart, int si_code,
                           uint64_t si_addr);
static struct lshared *proc_by_pid(int pid);
static void wake_process_threads(const struct lshared *sh);
/* linux_jump is declared by the arch backend (linux_arch.h); linux_resume takes
 * struct lproc, which is defined here, so it is declared here. */
extern void linux_resume(struct lproc *p) __attribute__((noreturn));

/* Called from the CPU fault path (x86_64_fault.S) when a process faults in
 * CPL 3. The fault path saves the faulting user context into lproc_cur->tf and
 * redirects its IRETQ here, in ring 0 on the process's handler stack, with the
 * trap vector and the faulting address. It runs a handler if one is installed
 * for the signal, else terminates just that process instead of halting the
 * guest. Defined with the signal code below. */
void linux_fault_entry(long vec, uint64_t addr) __attribute__((noreturn));

/* The giant lock for the Linux syscall layer. The scheduler is preemptive and
 * SMP-capable, but the syscall handlers share mutable tables (the fd table, the
 * mmap arena, the writable overlay, the futex wait set) with no finer-grained
 * locking. Without serialisation the timer can switch Linux tasks in the middle
 * of a handler, so two threads of one process interleave on those tables, and
 * the futex compare-and-park can lose a wakeup. One lock, held across each
 * syscall dispatch, makes a handler body run to a well-defined point before any
 * other Linux syscall starts.
 *
 * It is dropped around every voluntary sleep (lx_block / lx_yield) so a parked
 * task never shuts the others out: a task that waits on a pipe, a child, or a
 * futex must let the task it is waiting for take the lock and make progress.
 * The acquire path yields on contention rather than spinning hard, so a holder
 * that the timer preempted is rescheduled and finishes instead of deadlocking a
 * single vcpu. 9P data transfers also drop it around the host doorbell (p9.c
 * hooks, below): the channel lock serializes the transfer itself, and the fd
 * paths pin their fid and open-file description across the drop. Metadata
 * operations (walk/open/stat/...) keep the lock, so multi-step opens stay
 * atomic against other opens. */
static volatile int giant_held;

static void
giant_lock(void)
{
    while (__atomic_exchange_n(&giant_held, 1, __ATOMIC_ACQUIRE)) {
        /* Poll incoming TLB shootdowns before yielding: the holder may be
         * in x86_tlb_shootdown() waiting for this cpu's ack, and with
         * interrupts off here the IPI cannot be delivered — only the poll
         * in arch_cpu_relax() clears it. Yielding without polling deadlocks
         * (holder waits for ack, waiter never polls) on SMP. */
        arch_cpu_relax();
        task_yield();           /* contended: let the holder run, then retry */
    }
}

static void
giant_unlock(void)
{
    __atomic_store_n(&giant_held, 0, __ATOMIC_RELEASE);
}

/* Retake the giant lock after a 9P doorbell drop (p9.c's take hook). This
 * must spin without yielding: yielding here would run another task on this
 * cpu mid-syscall, and that task's lx_block/lx_yield would clear the lock
 * it never held, corrupting ownership while the real holder (on another
 * cpu, perhaps waiting for the channel lock we just released) still has it.
 * Spinning is safe: the holder runs on another cpu (or nowhere, on one cpu)
 * and reaches a drop point or the end of its syscall without needing this
 * cpu, since kernel tasks are cooperative and never preempted in ring 0. */
static void
giant_take_spin(void)
{
    while (__atomic_exchange_n(&giant_held, 1, __ATOMIC_ACQUIRE))
        arch_cpu_relax();
}

/* Sleep from inside a syscall: drop the giant lock before parking so the task
 * that will wake us (or that we are waiting on) can take it, then reacquire on
 * the way out. A plain task_block/task_yield here would keep the lock held
 * across the sleep and deadlock whoever has to run to wake us. */
static void
lx_block(void)
{
    giant_unlock();
    task_block();
    giant_lock();
}

#define WAIT_POLL ((void *)1)

/* Park the running thread on chan until another thread calls lx_wake_chan(chan)
 * (or a signal arrives). Guarded by the giant lock. */
static void
lx_sleep_on(void *chan)
{
    lproc_cur->wait_chan = chan;
    lx_block();
    lproc_cur->wait_chan = NULL;
}

static void
lx_wake_chan(void *chan)
{
    for (int i = 0; i < LINUX_NPROC; i++) {
        struct lproc *p = &procs[i];
        if (p->used && (p->wait_chan == chan || p->wait_chan == WAIT_POLL))
            task_wake(p->task_id);
    }
}

/* Own an open-file description's cursor across a 9P transfer, which drops the
 * giant lock: processes sharing the description (a fork's inherited stdout)
 * must not read or write at the same offset. The caller holds the giant lock
 * and a reference on of. */
static void
of_lock(struct ofile *of)
{
    while (of->busy) {
        of->nwait++;
        lx_sleep_on(of);
        of->nwait--;
    }
    of->busy = 1;
}

static void
of_unlock(struct ofile *of)
{
    of->busy = 0;
    if (of->nwait)
        lx_wake_chan(of);
}

static void lx_yield(void);

/* Block a poll/select/epoll waiter: sleep on WAIT_POLL when waiting
 * indefinitely or when the host timer can wake us at timeout_ms; fall back to
 * yielding for a finite timeout when no host timer is configured. */
static void
lx_poll_wait(long timeout_ms)
{
    if (timeout_ms < 0) {
        lx_sleep_on(WAIT_POLL);
        return;
    }
    uint64_t hz = boot_timer_hz();
    if (hz == 0) {
        lx_yield();
        return;
    }
    uint64_t ticks = ((uint64_t)timeout_ms * hz + 999ULL) / 1000ULL;
    if (ticks == 0)
        ticks = 1;
    lproc_cur->sleep_deadline = boot_timer_ticks() + ticks;
    lx_sleep_on(WAIT_POLL);
    lproc_cur->sleep_deadline = 0;
}

/* Yields since any syscall last completed. A syscall that finishes resets it
 * (lx_progress, called from the dispatch wrapper). If it climbs without bound
 * the cooperative set is livelocked: every runnable thread is yielding and none
 * is completing work, so a thread is waiting on a condition nothing will make
 * true. The watchdog dumps the task table and each stuck thread's syscall once,
 * to turn a silent 100%-CPU hang into a diagnosable one. */
static long g_yields_since_progress;

static void
lx_progress(void)
{
    g_yields_since_progress = 0;
}

static void
lx_yield(void)
{
    if (++g_yields_since_progress == 8000000) {
        con_puts("[bin] SPIN watchdog: tid ");
        put_dec(lproc_cur->tid);
        con_puts(" in syscall ");
        put_dec(lproc_cur->cur_nr);
        con_putc('\n');
        task_dump();
        /* Each live Linux thread and the syscall it is parked in. */
        for (int i = 0; i < LINUX_NPROC; i++) {
            struct lproc *p = &procs[i];
            if (!p->used)
                continue;
            con_puts("  lproc pid ");
            put_dec(p->sh ? p->sh->pid : -1);
            con_puts(" tid ");
            put_dec(p->tid);
            con_puts(p->ismain ? " main" : " thr ");
            con_puts(" syscall ");
            put_dec(p->cur_nr);
            con_puts(p->exited ? " exited" : "");
            con_putc('\n');
        }
    }
    giant_unlock();
    task_yield();
    giant_lock();
}

/* User-pointer access.
 *
 * A pointer a process passes to a syscall is untrusted: it may point at kernel memory,
 * the physmap, the page tables, or off the end of the address space. These
 * helpers are the single gate the kernel uses to touch user memory. Each one
 * range-checks the whole span against the user window [VM_USER_LO, VM_USER_HI)
 * and refuses anything outside it with EFAULT, so a process can never steer a
 * kernel read or write at a kernel address (the classic confused-deputy write,
 * where a bad output-buffer pointer turns a syscall into an arbitrary poke).
 *
 * The copies themselves are in uaccess.h's routines. They run with the user page's
 * own permissions and stop at a fault, so a bad page inside the window is
 * EFAULT too. Nothing else in the kernel may dereference a user address: PAN
 * (arm64) and SMAP (x86-64) make that fatal. */

/* True if [va, va+n) lies wholly inside the user window. Overflow-safe: the span
 * test is written so va+n cannot wrap past the top. n == 0 always passes (an
 * empty access touches nothing). Whether the span is mapped, and allows the
 * access, is for the copy to find out. */
static int
user_ok(uint64_t va, uint64_t n)
{
    return va >= VM_USER_LO && va < VM_USER_HI && n <= VM_USER_HI - va;
}

/* Copy n bytes from a user buffer into the kernel. Returns 0, or -LERR_FAULT if
 * the user range is out of bounds (and copies nothing in that case). */
static long
copy_from_user(void *dst, uint64_t usrc, uint64_t n)
{
    if (!user_ok(usrc, n))
        return -LERR_FAULT;
    return arch_user_read(dst, usrc, n) ? -LERR_FAULT : 0;
}

/* Copy n bytes from the kernel into a user buffer. Returns 0, or -LERR_FAULT. */
static long
copy_to_user(uint64_t udst, const void *src, uint64_t n)
{
    if (!user_ok(udst, n))
        return -LERR_FAULT;
    return arch_user_write(udst, src, n) ? -LERR_FAULT : 0;
}

/* Zero n bytes of a user buffer. Returns 0, or -LERR_FAULT. */
static long
clear_user(uint64_t udst, uint64_t n)
{
    if (!user_ok(udst, n))
        return -LERR_FAULT;
    return arch_user_zero(udst, n) ? -LERR_FAULT : 0;
}

/* Copy a NUL-terminated string from user space into dst, at most max bytes
 * including the terminator. Returns the string length (not counting the NUL) on
 * success, -LERR_FAULT if the pointer leaves the window before a NUL is found,
 * or -LERR_NOMEM if the string does not fit in max. Reads in runs that stop at a
 * page boundary, so it never touches a page the string does not reach. */
static long
strncpy_from_user(char *dst, uint64_t usrc, uint64_t max)
{
    if (max == 0)
        return -LERR_NOMEM;
    for (uint64_t i = 0; i < max; ) {
        uint64_t va = usrc + i;
        uint64_t n = PAGE_SIZE - (va & (PAGE_SIZE - 1));
        if (n > 256)
            n = 256;
        if (n > max - i)
            n = max - i;
        if (copy_from_user(dst + i, va, n) < 0)
            return -LERR_FAULT;
        for (uint64_t k = 0; k < n; k++)
            if (dst[i + k] == '\0')
                return (long)(i + k);
        i += n;
    }
    return -LERR_NOMEM;              /* no terminator within max bytes */
}

/* The bounce buffer for the syscall in progress. Backend read and write ops see
 * only kernel memory; the data crosses to user space here. The pointer lives in
 * the thread so that do_exit can free it when a signal ends a blocked call. */
#define UBUF_MAX 65536ul

static void *
ubuf_get(unsigned long n)
{
    return lproc_cur->ubuf = kmalloc(n);
}

static void
ubuf_put(void)
{
    if (lproc_cur->ubuf)
        kfree(lproc_cur->ubuf);
    lproc_cur->ubuf = NULL;
}

/* The longest user path the syscall layer accepts. Paths normalize to overlay
 * keys of at most RAMFS_NAME, so a longer raw path could never resolve anyway;
 * doubling that leaves room for a cwd-relative path before normalization. */
#define UPATH_MAX (RAMFS_NAME * 2)

/* Bounce a user path argument into a kernel buffer of UPATH_MAX bytes. Returns
 * kbuf on success, or NULL with *err set (EFAULT for a bad pointer,
 * ENAMETOOLONG for one that overruns the buffer). Every path-taking syscall
 * copies through here at the dispatcher boundary, so the path readers below
 * (resolve_path, at_path, norm_key) only ever walk kernel memory. This is also
 * why those readers cannot do the check themselves: at_path hands an absolute
 * path straight back to its caller, and do_open then resolves either that user
 * string or an internal kernel buffer, so only the dispatcher knows which
 * pointers came from user space. */
static const char *
user_path(uint64_t uptr, char *kbuf, long *err)
{
    long n = strncpy_from_user(kbuf, uptr, UPATH_MAX);
    if (n < 0) {
        *err = (n == -LERR_NOMEM) ? -LERR_NAMETOOLONG : n;
        return NULL;
    }
    *err = 0;
    return kbuf;
}

static int map_user(uint64_t lo, uint64_t hi, int prot, int tag);
static int protect_user(uint64_t lo, uint64_t hi, int prot);

/* Finish the address space of a freshly loaded image: the stack, the signal
 * return page, and an empty brk heap. The heap starts at the first page past the
 * highest loaded segment, so it never overlaps the executable or its interpreter;
 * mmap places mappings downward from LINUX_MMAP_TOP. The band between that and
 * the stack stays unmapped, so an overflowing stack faults. Returns 0 or -1. */
static int
arena_init(const struct elf_info *exe, uint64_t image_top)
{
    uint64_t base = (image_top + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    if (base < LINUX_HEAP_BASE)
        base = LINUX_HEAP_BASE;         /* a small image still gets a sane floor */
    ranges->brk_base = ranges->brk = base;

    int prot = PROT_READ | PROT_WRITE | (exe->exec_stack ? PROT_EXEC : 0);
    if (map_user(LINUX_STACK_BOTTOM, LINUX_USTACK_TOP, prot, VR_STACK) != 0)
        return -1;
#ifdef ARCH_SIGTRAMP
    static const uint32_t tramp[] = ARCH_SIGTRAMP;
    if (map_user(LINUX_SIGPAGE, LINUX_SIGPAGE + PAGE_SIZE,
                 PROT_READ | PROT_WRITE, VR_SIGPAGE) != 0 ||
        copy_to_user(LINUX_SIGPAGE, tramp, sizeof tramp) < 0 ||
        protect_user(LINUX_SIGPAGE, LINUX_SIGPAGE + PAGE_SIZE,
                     PROT_READ | PROT_EXEC) != 0)
        return -1;
#endif
    return 0;
}

/* The highest address occupied by the loaded image: the executable's end, or
 * the interpreter's when the executable has one (the interpreter loads above
 * the executable). The test is the executable's has_interp, not the
 * interpreter's: the interpreter itself has no PT_INTERP, so its has_interp is
 * always zero. Getting this wrong placed the heap at the executable's end,
 * below the interpreter, so a large executable's heap grew up through the
 * interpreter's code. */
static uint64_t
image_top(const struct elf_info *exe, const struct elf_info *interp)
{
    uint64_t top = exe->load_end;
    if (exe->has_interp && interp->load_end > top)
        top = interp->load_end;
    return top;
}

/* System V shared memory.
 *
 * A segment owns one reference on each of its frames, taken when it is created,
 * so its contents outlive every process that attaches it. Attaching maps those
 * frames as VR_SHARED pages, which fork shares and never copies. shmatts records
 * who has what mapped, as Linux does with its VMAs: a fork duplicates the
 * records, and unmapping part of an attachment trims or splits one. The count of
 * records naming a segment is its shm_nattch. All under the giant lock. */
#define SHM_NSEG    128                 /* shmmni */
#define SHM_SEQ_MAX (0x7fffffff / SHM_NSEG)

#define IPC_CREAT   01000
#define IPC_EXCL    02000
#define IPC_RMID    0
#define IPC_SET     1
#define IPC_STAT    2
#define IPC_INFO    3
#define IPC_64      0x100               /* accepted and implied */
#define SHM_LOCK    11
#define SHM_UNLOCK  12
#define SHM_STAT    13
#define SHM_INFO    14
#define SHM_STAT_ANY 15
#define SHM_RDONLY  010000
#define SHM_RND     020000
#define SHM_REMAP   040000
#define SHM_EXEC    0100000
#define SHM_DEST    01000               /* mode bit: removed, waiting for detaches */
#define SHM_LOCKED  02000               /* mode bit: recorded; nothing here swaps */

struct shmseg {
    int       used;
    int       key;                      /* 0 (IPC_PRIVATE) once removed */
    int       name;                     /* the key it was made with, for maps */
    uint32_t  seq;                      /* makes a reused slot a different id */
    uint32_t  uid, gid, cuid, cgid;
    uint32_t  mode;                     /* 0777 plus SHM_DEST, SHM_LOCKED */
    uint64_t  size;                     /* as requested; the mapping is whole pages */
    uint64_t  npages;
    uint64_t *frames;
    uint32_t  nattch;
    int       cpid, lpid;
    uint64_t  atime, dtime, ctime;
};
static struct shmseg shmsegs[SHM_NSEG];

struct shmatt {
    vmspace_t as;
    uint64_t  base;                     /* what shmat returned; shmdt's key */
    uint64_t  lo, hi;                   /* the part still mapped */
    int       seg;
    int       rdonly;                   /* mprotect may not add write */
};
static struct shmatt *shmatts;
static int nshmatt, shmatt_cap;

static int
shm_id(int i)
{
    return (int)(shmsegs[i].seq * SHM_NSEG) + i;
}

/* The slot id names, or -1. */
static int
shm_find(long id)
{
    id = (long)(int)id;
    if (id < 0)
        return -1;
    int i = (int)(id % SHM_NSEG);
    return shmsegs[i].used && shm_id(i) == id ? i : -1;
}

/* Whether the caller has the access in want (ACC_* bits) to s. The creator
 * counts as an owner, and root passes, execute included. */
static int
shm_may(const struct shmseg *s, int want)
{
    const struct lshared *sh = lproc_cur->sh;
    uint32_t m = s->mode;

    if (sh->euid == 0)
        return 1;
    if (sh->euid == s->uid || sh->euid == s->cuid)
        m >>= 6;
    else if (sh->egid == s->gid || sh->egid == s->cgid ||
             in_supp_groups(sh, s->gid) || in_supp_groups(sh, s->cgid))
        m >>= 3;
    return (want & ~(int)(m & 7)) == 0;
}

static int
shm_owner(const struct shmseg *s)
{
    uint32_t euid = lproc_cur->sh->euid;
    return euid == 0 || euid == s->uid || euid == s->cuid;
}

/* Release the segment's own references. Attached pages keep theirs. */
static void
shm_free(struct shmseg *s)
{
    for (uint64_t i = 0; i < s->npages; i++)
        phys_free(s->frames[i]);
    kfree(s->frames);
    s->frames = NULL;
    s->used = 0;
}

/* Make room for n more records, so that adding them cannot fail. */
static int
shmatt_reserve(int n)
{
    if (nshmatt + n <= shmatt_cap)
        return 0;
    int cap = shmatt_cap ? shmatt_cap : 32;
    while (cap < nshmatt + n)
        cap *= 2;
    struct shmatt *a = kmalloc((size_t)cap * sizeof *a);
    if (!a)
        return -1;
    if (nshmatt)
        memcpy(a, shmatts, (size_t)nshmatt * sizeof *a);
    if (shmatts)
        kfree(shmatts);
    shmatts = a;
    shmatt_cap = cap;
    return 0;
}

/* Delete record i (the last one takes its place), and the segment with it if
 * that was the last attachment of a removed one. */
static void
shmatt_del(int i)
{
    struct shmseg *s = &shmsegs[shmatts[i].seg];

    shmatts[i] = shmatts[--nshmatt];
    s->nattch--;
    s->dtime = fs_stamp();
    s->lpid = lproc_cur->sh->pid;
    if (s->nattch == 0 && (s->mode & SHM_DEST))
        shm_free(s);
}

/* [lo, hi) of the running space is about to be unmapped or replaced. The caller
 * has reserved a record: a hole splits one attachment in two, and at most one
 * attachment can contain the whole of the range with room on both sides. */
static void
shm_unmapped(uint64_t lo, uint64_t hi)
{
    for (int i = nshmatt - 1; i >= 0; i--) {
        struct shmatt *a = &shmatts[i];
        if (a->as != cur_vmspace || hi <= a->lo || lo >= a->hi)
            continue;
        if (lo <= a->lo && hi >= a->hi) {
            shmatt_del(i);
        } else if (lo <= a->lo) {
            a->lo = hi;
        } else if (hi >= a->hi) {
            a->hi = lo;
        } else {
            struct shmatt *b = &shmatts[nshmatt++];
            *b = *a;
            b->lo = hi;
            a->hi = lo;
            shmsegs[a->seg].nattch++;
        }
    }
}

/* A forked child has everything its parent has. */
static int
shm_fork(vmspace_t from, vmspace_t to)
{
    int n = 0, had = nshmatt;

    for (int i = 0; i < had; i++)
        n += shmatts[i].as == from;
    if (n == 0)
        return 0;
    if (shmatt_reserve(n) != 0)
        return -1;
    for (int i = 0; i < had; i++)
        if (shmatts[i].as == from) {
            shmatts[nshmatt] = shmatts[i];
            shmatts[nshmatt++].as = to;
            shmsegs[shmatts[i].seg].nattch++;
        }
    return 0;
}

/* as is going away: at exit, exec, or a failed fork. */
static void
shm_detach_all(vmspace_t as)
{
    for (int i = nshmatt - 1; i >= 0; i--)
        if (shmatts[i].as == as)
            shmatt_del(i);
}

/* Whether [lo, hi) touches a read-only attachment, which stays that way. */
static int
shm_rdonly_in(uint64_t lo, uint64_t hi)
{
    for (int i = 0; i < nshmatt; i++)
        if (shmatts[i].as == cur_vmspace && shmatts[i].rdonly &&
            lo < shmatts[i].hi && hi > shmatts[i].lo)
            return 1;
    return 0;
}

/* The segment mapped at va in as, or NULL. For /proc/<pid>/maps. */
static const struct shmseg *
shm_at(vmspace_t as, uint64_t va)
{
    for (int i = 0; i < nshmatt; i++)
        if (shmatts[i].as == as && va >= shmatts[i].lo && va < shmatts[i].hi)
            return &shmsegs[shmatts[i].seg];
    return NULL;
}

/* Drop the page at va. Faults on other cpus do not take the giant lock, so the
 * table's lock is what keeps one from replacing the frame (COW) underneath. */
static void
unmap_page(uint64_t va)
{
    struct vranges *t = ranges;

    vr_lock(t);
    vmspace_unmap(cur_vmspace, va);
    vr_unlock(t);
}

/* Map [lo, hi) empty, replacing what was there: pages fault in zeroed. */
static int
map_user(uint64_t lo, uint64_t hi, int prot, int tag)
{
    int fresh = vr_empty(ranges, lo, hi);

    if ((!fresh && shmatt_reserve(1) != 0) ||
        vr_set(ranges, lo, hi, prot, tag) != 0)
        return -1;
    if (!fresh)
        shm_unmapped(lo, hi);
    /* The old pages may be filled again before they are all dropped, by a thread
     * using memory that is being replaced under it. It gets either content. */
    for (uint64_t p = lo; !fresh && p < hi; p += PAGE_SIZE)
        unmap_page(p);
    return 0;
}

/* Unmap [lo, hi). The range goes first, so no fault can bring a page back. */
static int
unmap_user(uint64_t lo, uint64_t hi)
{
    if (vr_empty(ranges, lo, hi))
        return 0;
    if (shmatt_reserve(1) != 0 || vr_clear(ranges, lo, hi) != 0)
        return -1;
    shm_unmapped(lo, hi);
    for (uint64_t p = lo; p < hi; p += PAGE_SIZE)
        unmap_page(p);
    return 0;
}

/* Change the protection of [lo, hi), all of which must be mapped. */
static int
protect_user(uint64_t lo, uint64_t hi, int prot)
{
    if (vr_protect(ranges, lo, hi, prot) != 0)
        return -1;
    struct vranges *t = ranges;
    vr_lock(t);                         /* see unmap_page */
    vmspace_protect(cur_vmspace, lo, hi, prot);
    vr_unlock(t);
    return 0;
}

static long
do_brk(uint64_t want)
{
    struct vranges *t = ranges;

    if (want < t->brk_base || want > LINUX_MMAP_TOP)
        return (long)t->brk;            /* a query, or refused */
    uint64_t old = (t->brk + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    uint64_t new = (want + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    if (new > old) {
        if (!vr_empty(t, old, new) ||   /* the caller falls back to mmap */
            map_user(old, new, PROT_READ | PROT_WRITE, VR_HEAP) != 0)
            return (long)t->brk;
    } else if (new < old && unmap_user(new, old) != 0) {
        /* Shrinking frees the pages, so a heap that regrows reads as zero. glibc
         * relies on that. */
        return (long)t->brk;
    }
    t->brk = want;
    return (long)want;
}

/* Defined with the fid pool below; pinned across 9P data transfers. */
static int fd_mode_ok(const struct lfd *f, int writing);
static long pread_core(struct lfd *f, void *buf, unsigned long count, uint64_t off);
static void p9_pin(uint32_t fid);
static void p9_unpin(uint32_t fid);

/* Whether fd can be mapped. */
static long
mmap_file_ok(long fd)
{
    struct lfd *f = fd_get(fd);
    if (!f || (f->kind != FD_RAM && f->kind != FD_9P && f->kind != FD_PROC &&
               f->kind != FD_DEV))
        return -LERR_BADF;
    return fd_mode_ok(f, 0) ? 0 : -LERR_ACCES;
}

/* Copy [off, off+len) of the file open on fd into guest VAs [va, va+len), which
 * the caller has mapped writable. The writes fault each page in via pf_handle (a zeroed frame), so the tail of the
 * last page past end-of-file is already zero: that is the implicit .bss fill a
 * file mapping gets for the part of the final page beyond the file. There is no
 * lazy file paging and no copy-on-write; the mapping is a private eager copy,
 * which suits a run-once program and matches how elf_load_fid loads. */
static long
mmap_fill(long fd, uint64_t va, uint64_t off, uint64_t len)
{
    struct lfd *f = fd_get(fd);
    uint8_t *k = ubuf_get(UBUF_MAX);
    if (!k)
        return -LERR_NOMEM;
    long rc = 0;
    uint64_t done = 0;
    uint32_t fid = f->kind == FD_9P ? f->p9fid : 0;
    if (fid)
        p9_pin(fid);                    /* each 9P read drops the giant lock, so
                                         * a concurrent close must not clunk it */
    while (done < len) {
        uint64_t want = len - done < UBUF_MAX ? len - done : UBUF_MAX;
        long n = fid ? p9_read(fid, off + done, k, (uint32_t)want)
                     : pread_core(f, k, want, off + done);
        if (n <= 0)
            break;                      /* short file: the rest stays zero */
        if (copy_to_user(va + done, k, (uint64_t)n) < 0) {
            rc = -LERR_NOMEM;
            break;
        }
        /* Often library text. Where the icache is not coherent (Apple Silicon)
         * it may hold lines from this frame's previous life as other code. A
         * heavy fork/exec load hits this deterministically. No-op on x86. */
        arch_sync_icache((void *)(uintptr_t)(va + done), (size_t)n);
        done += (uint64_t)n;
    }
    if (fid)
        p9_unpin(fid);
    ubuf_put();
    return rc;
}

#define GFID_MAX 1024                   /* concurrent 9P-backed opens; the host
                                         * server (P9_MAXFID) must cover this
                                         * plus the interp and scratch fids */
static uint8_t gfidref[GFID_MAX];

/* Active file-backed MAP_SHARED mappings: used to share live physical frames
 * across processes mapping the same ramfs/memfd file and to flush dirty pages
 * back to ramfs or writable 9P files on msync, munmap, and exit. */
#define SHMAP_MAX 64
struct shared_map {
    int       used;
    vmspace_t as;
    uint64_t  va, len;                  /* page-aligned [va, va + len) */
    uint64_t  off;                      /* file offset */
    int       kind;                     /* FD_RAM or FD_9P */
    int       ridx;                     /* ramfs index when FD_RAM */
    uint32_t  p9fid;                    /* refcounted 9P fid when FD_9P */
    uint64_t  file_len;                 /* bytes of file covered */
};
static struct shared_map shmaps[SHMAP_MAX];

static void
shmap_flush_one(struct shared_map *m, uint64_t lo, uint64_t hi)
{
    if (lo < m->va) lo = m->va;
    if (hi > m->va + m->len) hi = m->va + m->len;
    if (lo >= hi)
        return;
    if (m->kind == FD_RAM) {
        struct ramfile *rf = &ramfs[m->ridx];
        if (!rf->used || !rf->data)
            return;
        for (uint64_t p = lo; p < hi; p += PAGE_SIZE) {
            uint64_t foff = m->off + (p - m->va);
            if (foff >= rf->len)
                break;
            uint64_t frame = vmspace_lookup(m->as, p);
            if (!frame)
                continue;
            uint64_t n = rf->len - foff;
            if (n > PAGE_SIZE) n = PAGE_SIZE;
            if (m->as == cur_vmspace)
                (void)copy_from_user(rf->data + foff, p, (size_t)n);
            else
                memcpy(rf->data + foff, phys_to_virt(frame), (size_t)n);
        }
        rf->mtime = fs_stamp();
    } else if (m->kind == FD_9P && m->p9fid) {
        uint8_t kbuf[4096];
        for (uint64_t p = lo; p < hi; p += PAGE_SIZE) {
            uint64_t foff = m->off + (p - m->va);
            if (foff >= m->file_len)
                break;
            uint64_t frame = vmspace_lookup(m->as, p);
            if (!frame)
                continue;
            uint64_t rem = m->file_len - foff;
            if (rem > PAGE_SIZE) rem = PAGE_SIZE;
            for (uint64_t d = 0; d < rem; d += sizeof kbuf) {
                uint64_t chunk = rem - d < sizeof kbuf ? rem - d : sizeof kbuf;
                if (m->as == cur_vmspace) {
                    if (copy_from_user(kbuf, p + d, (size_t)chunk) < 0)
                        break;
                } else {
                    memcpy(kbuf, (uint8_t *)phys_to_virt(frame) + d, (size_t)chunk);
                }
                p9_pin(m->p9fid);
                (void)p9_write(m->p9fid, foff + d, (const char *)kbuf, (uint32_t)chunk);
                p9_unpin(m->p9fid);
            }
        }
    }
}

static void
shmap_release(struct shared_map *m)
{
    if (!m->used)
        return;
    if (m->kind == FD_RAM) {
        struct ramfile *rf = &ramfs[m->ridx];
        if (rf->nref > 0)
            rf->nref--;
        if (rf->nref == 0 && rf->unlinked) {
            if (rf->data) kfree(rf->data);
            rf->data = NULL;
            rf->used = 0;
        }
    } else if (m->kind == FD_9P && m->p9fid) {
        uint32_t slot = m->p9fid - LINUX_FID_BASE;
        if (slot < GFID_MAX && gfidref[slot] > 0 && --gfidref[slot] == 0) {
            p9_clunk(m->p9fid);
        }
    }
    m->used = 0;
}

static void
shmap_flush_range(vmspace_t as, uint64_t lo, uint64_t hi)
{
    for (int i = 0; i < SHMAP_MAX; i++)
        if (shmaps[i].used && shmaps[i].as == as)
            shmap_flush_one(&shmaps[i], lo, hi);
}

static void
shmap_drop_range(vmspace_t as, uint64_t lo, uint64_t hi)
{
    for (int i = 0; i < SHMAP_MAX; i++) {
        struct shared_map *m = &shmaps[i];
        if (!m->used || m->as != as)
            continue;
        if (lo <= m->va && hi >= m->va + m->len) {
            shmap_flush_one(m, m->va, m->va + m->len);
            shmap_release(m);
        }
    }
}

static void
shmap_drop_as(vmspace_t as)
{
    for (int i = 0; i < SHMAP_MAX; i++) {
        struct shared_map *m = &shmaps[i];
        if (m->used && m->as == as) {
            shmap_flush_one(m, m->va, m->va + m->len);
            shmap_release(m);
        }
    }
}

/* Free an address space no thread runs in, with what is recorded against it. */
static void
space_free(vmspace_t as)
{
    shmap_drop_as(as);
    shm_detach_all(as);
    vmspace_destroy(as);
}

static long
do_msync(uint64_t addr, uint64_t len, int flags)
{
    if ((addr & (PAGE_SIZE - 1)) || (flags & ~7))
        return -LERR_INVAL;
    if (len == 0)
        return 0;
    if (len > VM_USER_HI || addr > VM_USER_HI - len)
        return -LERR_NOMEM;
    uint64_t hi = (addr + len + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    shmap_flush_range(cur_vmspace, addr, hi);
    return 0;
}

/* munmap(addr, len): works on any part of the user window. */
static long
do_munmap(uint64_t addr, uint64_t len)
{
    if (addr & (PAGE_SIZE - 1) || len == 0 || len > VM_USER_HI ||
        addr > VM_USER_HI - len)
        return -LERR_INVAL;
    uint64_t hi = (addr + len + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    if (addr < VM_USER_LO)
        addr = VM_USER_LO;              /* nothing of the process is below */
    if (addr < hi)
        shmap_drop_range(cur_vmspace, addr, hi);
    return addr < hi && unmap_user(addr, hi) != 0 ? -LERR_NOMEM : 0;
}

/* mprotect(addr, len, prot). */
static long
do_mprotect(uint64_t addr, uint64_t len, uint64_t prot)
{
    int down = (prot & PROT_GROWSDOWN) != 0;

    prot &= ~(uint64_t)PROT_GROWSDOWN;
    if (addr & (PAGE_SIZE - 1) ||
        prot & ~(uint64_t)(PROT_READ | PROT_WRITE | PROT_EXEC | PROT_SEM))
        return -LERR_INVAL;
    if (len == 0)
        return 0;
    if (addr < VM_USER_LO || len > VM_USER_HI || addr > VM_USER_HI - len)
        return -LERR_NOMEM;
    uint64_t hi = (addr + len + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    if (down && addr >= LINUX_STACK_BOTTOM)
        addr = LINUX_STACK_BOTTOM;      /* a loader making the stack executable */
    if ((prot & PROT_WRITE) && shm_rdonly_in(addr, hi))
        return -LERR_ACCES;
    return protect_user(addr, hi, (int)(prot & ~(uint64_t)PROT_SEM)) != 0
               ? -LERR_NOMEM : 0;
}

/* mmap(addr, len, prot, flags, fd, off). MAP_FIXED maps at the exact address,
 * replacing what is there (the dynamic linker overlays each file segment onto a
 * span it first reserved); otherwise the highest free span is used and addr is
 * ignored. Anonymous pages need nothing more: they fault in zeroed. A file is
 * copied in, so a shared mapping behaves as a private one. */
static long
do_mmap(uint64_t addr, uint64_t len, uint64_t prot, uint64_t flags,
        long fd, uint64_t off)
{
    if (len == 0 || !(flags & MAP_TYPE) || off & (PAGE_SIZE - 1))
        return -LERR_INVAL;
    if (len > VM_USER_HI)
        return MMAP_FAILED;
    uint64_t n = (len + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    int want = (int)(prot & (PROT_READ | PROT_WRITE | PROT_EXEC));
    int file = !(flags & MAP_ANONYMOUS);

    /* Check the file before MAP_FIXED drops the old mapping. */
    if (file) {
        long e = mmap_file_ok(fd);
        if (e < 0)
            return e;
    }

    uint64_t va;
    if (flags & (MAP_FIXED | MAP_FIXED_NOREPLACE)) {
        va = addr;
        if (va & (PAGE_SIZE - 1))
            return -LERR_INVAL;
        if (va < VM_USER_LO || va >= VM_USER_HI || n > VM_USER_HI - va)
            return MMAP_FAILED;
        if ((flags & MAP_FIXED_NOREPLACE) && !vr_empty(ranges, va, va + n))
            return -LERR_EXIST;
    } else {
        uint64_t floor = (ranges->brk + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
        va = vr_gap(ranges, floor, LINUX_MMAP_TOP, n);
        if (va == 0)
            return MMAP_FAILED;
    }

    int shared = (flags & MAP_SHARED) != 0;
    if (map_user(va, va + n, file ? PROT_READ | PROT_WRITE : want,
                 shared ? VR_SHARED : VR_MMAP) != 0)
        return MMAP_FAILED;
    if (!file && shared) {
        /* Back every page of a shared anonymous mapping up front so a fork
         * before either side touches the page still shares the same frame. */
        for (uint64_t p = va; p < va + n; p += PAGE_SIZE) {
            uint64_t f = phys_alloc();
            if (!f || vmspace_map(cur_vmspace, p, f, want) != 0) {
                if (f)
                    phys_free(f);
                (void)unmap_user(va, va + n);
                return MMAP_FAILED;
            }
        }
    }
    if (file) {
        struct lfd *lf = fd_get(fd);
        if (shared && lf && lf->kind == FD_RAM) {
            struct ramfile *rf = &ramfs[lf->ridx];
            for (uint64_t p = va; p < va + n; p += PAGE_SIZE) {
                uint64_t foff = off + (p - va);
                uint64_t existing = 0;
                for (int i = 0; i < SHMAP_MAX; i++) {
                    struct shared_map *m = &shmaps[i];
                    if (m->used && m->kind == FD_RAM && m->ridx == lf->ridx &&
                        foff >= m->off && foff < m->off + m->len) {
                        uint64_t mva = m->va + (foff - m->off);
                        uint64_t fr = vmspace_lookup(m->as, mva);
                        if (fr) {
                            existing = fr;
                            break;
                        }
                    }
                }
                if (existing) {
                    if (phys_ref(existing) != 0 ||
                        vmspace_map(cur_vmspace, p, existing, want) != 0) {
                        (void)unmap_user(va, va + n);
                        return MMAP_FAILED;
                    }
                } else {
                    uint64_t nf = phys_alloc();
                    if (!nf || vmspace_map(cur_vmspace, p, nf,
                                           PROT_READ | PROT_WRITE) != 0) {
                        if (nf) phys_free(nf);
                        (void)unmap_user(va, va + n);
                        return MMAP_FAILED;
                    }
                    if (rf->data && foff < rf->len) {
                        uint64_t avail = rf->len - foff;
                        uint64_t cp = avail < PAGE_SIZE ? avail : PAGE_SIZE;
                        if (copy_to_user(p, rf->data + foff, (size_t)cp) < 0) {
                            (void)unmap_user(va, va + n);
                            return -LERR_FAULT;
                        }
                    }
                    if (want != (PROT_READ | PROT_WRITE))
                        vmspace_protect(cur_vmspace, p, p + PAGE_SIZE, want);
                }
            }
            for (int i = 0; i < SHMAP_MAX; i++) {
                if (!shmaps[i].used) {
                    shmaps[i].used = 1;
                    shmaps[i].as = cur_vmspace;
                    shmaps[i].va = va;
                    shmaps[i].len = n;
                    shmaps[i].off = off;
                    shmaps[i].kind = FD_RAM;
                    shmaps[i].ridx = lf->ridx;
                    shmaps[i].p9fid = 0;
                    shmaps[i].file_len = rf->len;
                    rf->nref++;
                    break;
                }
            }
        } else {
            long r = mmap_fill(fd, va, off, len);
            if (r == 0 && protect_user(va, va + n, want) != 0)
                r = MMAP_FAILED;
            if (r < 0) {
                (void)unmap_user(va, va + n);
                return r;
            }
            if (shared && (want & PROT_WRITE) && lf && lf->kind == FD_9P &&
                lf->p9fid && (lf->oflags & 3) != O_RDONLY) {
                uint32_t slot = lf->p9fid - LINUX_FID_BASE;
                for (int i = 0; i < SHMAP_MAX; i++) {
                    if (!shmaps[i].used) {
                        shmaps[i].used = 1;
                        shmaps[i].as = cur_vmspace;
                        shmaps[i].va = va;
                        shmaps[i].len = n;
                        shmaps[i].off = off;
                        shmaps[i].kind = FD_9P;
                        shmaps[i].ridx = -1;
                        shmaps[i].p9fid = lf->p9fid;
                        shmaps[i].file_len = lf->size;
                        if (slot < GFID_MAX)
                            gfidref[slot]++;
                        break;
                    }
                }
            }
        }
    }
    return (long)va;
}

static uint64_t
guest_ram(void)
{
    uint64_t ram = boot_ram_size();
    return ram < VM_RAM_SIZE ? VM_RAM_SIZE : ram;
}

static long
do_shmget(long key, uint64_t size, long flags)
{
    int slot = -1;

    key = (long)(int)key;
    for (int i = 0; i < SHM_NSEG; i++) {
        struct shmseg *s = &shmsegs[i];
        if (!s->used) {
            if (slot < 0)
                slot = i;
            continue;
        }
        if (key == 0 || s->key != key)
            continue;
        if ((flags & IPC_CREAT) && (flags & IPC_EXCL))
            return -LERR_EXIST;
        if (size > s->size)
            return -LERR_INVAL;
        if (!shm_may(s, (int)((flags >> 6 | flags >> 3 | flags) & 7)))
            return -LERR_ACCES;
        return shm_id(i);
    }
    if (key != 0 && !(flags & IPC_CREAT))
        return -LERR_NOENT;
    if (size == 0 || size > guest_ram())
        return -LERR_INVAL;
    if (slot < 0)
        return -LERR_NOSPC;

    /* Every frame is allocated now, zeroed, so that all attachments find the
     * same one. Refuse a size that cannot fit before draining the pool for it. */
    uint64_t np = (size + PAGE_SIZE - 1) / PAGE_SIZE;
    if (np > phys_free_pages())
        return -LERR_NOMEM;
    uint64_t *fr = kmalloc(np * sizeof *fr);
    if (!fr)
        return -LERR_NOMEM;
    for (uint64_t i = 0; i < np; i++) {
        fr[i] = phys_alloc();
        if (!fr[i]) {
            while (i-- > 0)
                phys_free(fr[i]);
            kfree(fr);
            return -LERR_NOMEM;
        }
    }

    const struct lshared *sh = lproc_cur->sh;
    struct shmseg *s = &shmsegs[slot];
    uint32_t seq = s->ctime ? (s->seq + 1) % SHM_SEQ_MAX : 0;
    memset(s, 0, sizeof *s);
    s->used = 1;
    s->key = s->name = (int)key;
    s->seq = seq;
    s->uid = s->cuid = sh->euid;
    s->gid = s->cgid = sh->egid;
    s->mode = (uint32_t)flags & 0777;
    s->size = size;
    s->npages = np;
    s->frames = fr;
    s->cpid = sh->pid;
    s->ctime = fs_stamp();
    return shm_id(slot);
}

static long
do_shmat(long id, uint64_t addr, long flags)
{
    int rdonly = (flags & SHM_RDONLY) != 0;
    int prot = PROT_READ | (rdonly ? 0 : PROT_WRITE);
    int want = ACC_R | (rdonly ? 0 : ACC_W);
    int i = shm_find(id);

    if (i < 0)
        return -LERR_INVAL;
    struct shmseg *s = &shmsegs[i];
    if (flags & SHM_EXEC) {
        prot |= PROT_EXEC;
        want |= ACC_X;
    }
    if (addr & (PAGE_SIZE - 1)) {
        if (!(flags & SHM_RND))
            return -LERR_INVAL;
        addr &= ~(PAGE_SIZE - 1);
    }
    if (addr == 0 && (flags & SHM_REMAP))
        return -LERR_INVAL;
    if (!shm_may(s, want))
        return -LERR_ACCES;

    uint64_t n = s->npages * PAGE_SIZE;
    if (addr) {
        if (addr < VM_USER_LO || addr >= LINUX_MMAP_TOP ||
            n > LINUX_MMAP_TOP - addr)
            return -LERR_INVAL;
        if (!(flags & SHM_REMAP) && !vr_empty(ranges, addr, addr + n))
            return -LERR_INVAL;
    } else {
        uint64_t floor = (ranges->brk + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
        addr = vr_gap(ranges, floor, LINUX_MMAP_TOP, n);
        if (addr == 0)
            return -LERR_NOMEM;
    }

    /* Two records: this attachment, and a split if SHM_REMAP punches a hole. The
     * new one counts first, so replacing the last attachment of a removed segment
     * with another of the same segment does not free it. */
    if (shmatt_reserve(2) != 0)
        return -LERR_NOMEM;
    s->nattch++;
    if (flags & SHM_REMAP)
        shmap_drop_range(cur_vmspace, addr, addr + n);
    int bad = map_user(addr, addr + n, prot, VR_SHARED) != 0;
    shmatts[nshmatt++] = (struct shmatt){ cur_vmspace, addr, addr, addr + n, i,
                                          rdonly };
    for (uint64_t p = 0; !bad && p < s->npages; p++) {
        if (phys_ref(s->frames[p]) != 0) {
            bad = 1;
        } else if (vmspace_map(cur_vmspace, addr + p * PAGE_SIZE, s->frames[p],
                               prot) != 0) {
            phys_unref(s->frames[p]);
            bad = 1;
        }
    }
    if (bad) {
        /* If even this fails the pages stay, and so must the record. */
        (void)unmap_user(addr, addr + n);
        return -LERR_NOMEM;
    }
    s->atime = fs_stamp();
    s->lpid = lproc_cur->sh->pid;
    return (long)addr;
}

/* Detach what shmat returned as addr, or as much of it as is still mapped. */
static long
do_shmdt(uint64_t addr)
{
    int found = 0;

    for (int i = nshmatt - 1; i >= 0; i--) {
        if (i >= nshmatt || shmatts[i].as != cur_vmspace || shmatts[i].base != addr)
            continue;
        found = 1;
        if (unmap_user(shmatts[i].lo, shmatts[i].hi) != 0)
            return -LERR_NOMEM;
    }
    return found ? 0 : -LERR_INVAL;
}

/* struct shmid64_ds, the same on both arches. */
struct lshmid_ds {
    int32_t  key;
    uint32_t uid, gid, cuid, cgid, mode;
    uint16_t seq, pad0;
    uint32_t pad1;
    uint64_t unused0[2];
    uint64_t segsz;
    int64_t  atime, dtime, ctime;
    int32_t  cpid, lpid;
    uint64_t nattch;
    uint64_t unused1[2];
};
_Static_assert(sizeof(struct lshmid_ds) == 112, "shmid64_ds layout");

static long
do_shmctl(long id, int cmd, uint64_t ubuf)
{
    cmd &= ~IPC_64;

    if (cmd == IPC_INFO || cmd == SHM_INFO) {
        int top = 0, count = 0;
        uint64_t pages = 0;
        for (int i = 0; i < SHM_NSEG; i++)
            if (shmsegs[i].used) {
                top = i;
                count++;
                pages += shmsegs[i].npages;
            }
        /* shminfo64: shmmax, shmmin, shmmni, shmseg, shmall, 4 unused.
         * shm_info: used_ids, shm_tot, shm_rss, shm_swp, 2 unused. */
        uint64_t lim[9] = { guest_ram(), 1, SHM_NSEG, SHM_NSEG,
                            guest_ram() / PAGE_SIZE };
        uint64_t use[6] = { (uint64_t)count, pages, pages };
        long e = cmd == IPC_INFO ? copy_to_user(ubuf, lim, sizeof lim)
                                 : copy_to_user(ubuf, use, sizeof use);
        return e < 0 ? e : top;
    }

    int stat_index = cmd == SHM_STAT || cmd == SHM_STAT_ANY;
    int i = stat_index ? (int)id : shm_find(id);
    if (i < 0 || i >= SHM_NSEG || !shmsegs[i].used)
        return -LERR_INVAL;
    struct shmseg *s = &shmsegs[i];
    struct lshmid_ds ds;

    switch (cmd) {
    case IPC_STAT:
    case SHM_STAT:
    case SHM_STAT_ANY: {
        if (cmd != SHM_STAT_ANY && !shm_may(s, ACC_R))
            return -LERR_ACCES;
        memset(&ds, 0, sizeof ds);
        ds.key = s->key;
        ds.uid = s->uid;
        ds.gid = s->gid;
        ds.cuid = s->cuid;
        ds.cgid = s->cgid;
        ds.mode = s->mode;
        ds.seq = (uint16_t)s->seq;
        ds.segsz = s->size;
        ds.atime = (int64_t)s->atime;
        ds.dtime = (int64_t)s->dtime;
        ds.ctime = (int64_t)s->ctime;
        ds.cpid = s->cpid;
        ds.lpid = s->lpid;
        ds.nattch = s->nattch;
        long e = copy_to_user(ubuf, &ds, sizeof ds);
        return e < 0 ? e : stat_index ? shm_id(i) : 0;
    }
    case IPC_SET: {
        long e = copy_from_user(&ds, ubuf, sizeof ds);
        if (e < 0)
            return e;
        if (!shm_owner(s))
            return -LERR_PERM;
        if (ds.uid == (uint32_t)-1 || ds.gid == (uint32_t)-1)
            return -LERR_INVAL;
        s->uid = ds.uid;
        s->gid = ds.gid;
        s->mode = (s->mode & ~0777u) | (ds.mode & 0777);
        s->ctime = fs_stamp();
        return 0;
    }
    case IPC_RMID:
        if (!shm_owner(s))
            return -LERR_PERM;
        /* Gone from the key space now; the memory goes with the last detach. */
        s->key = 0;
        s->mode |= SHM_DEST;
        if (s->nattch == 0)
            shm_free(s);
        return 0;
    case SHM_LOCK:
    case SHM_UNLOCK:
        if (!shm_owner(s))
            return -LERR_PERM;
        s->mode = cmd == SHM_LOCK ? s->mode | SHM_LOCKED : s->mode & ~SHM_LOCKED;
        return 0;
    default:
        return -LERR_INVAL;
    }
}

/* fds 0,1,2 are the console; higher fds are 9P-backed. */
static struct lfd *
fd_get(long fd)
{
    if (fd < 0 || fd >= LINUX_NFD || !fds[fd].used)
        return NULL;
    return &fds[fd];
}

static int
fd_alloc(void)
{
    for (int i = 3; i < LINUX_NFD; i++)
        if (!fds[i].used)
            return i;
    return -1;
}

/* Open bundle files draw a 9P fid from a single global pool, refcounted in
 * gfidref (declared above) so dup and fork can share one fid. */

/* A free pool fid, reserved (count 1) for the caller, or 0 if the pool is
 * exhausted. The reservation is the caller's first reference: a successful
 * open keeps it as the fd's reference, and any other outcome must release it
 * with fid_release after clunking. Reserving at allocation matters now that
 * data transfers drop the giant lock mid-operation: no other open can be
 * handed the same fid in that window. */
static uint32_t
fid_alloc(void)
{
    for (int i = 0; i < GFID_MAX; i++)
        if (gfidref[i] == 0) {
            gfidref[i] = 1;
            return LINUX_FID_BASE + (uint32_t)i;
        }
    return 0;
}

/* Drop a fid's reservation/reference without clunking (the caller clunks
 * separately, or the server already did, as Tremove does). */
static void
fid_release(uint32_t fid)
{
    if (fid >= LINUX_FID_BASE && fid < LINUX_FID_BASE + GFID_MAX)
        gfidref[fid - LINUX_FID_BASE] = 0;
}

/* Pin a pool fid across a data transfer that drops the giant lock: a
 * concurrent close drops its own reference but cannot clunk the fid while
 * the pin is held. p9_unpin drops the pin, clunking if it was the last
 * reference. Both are called with the giant lock held; fids outside the
 * pool (the boot loader's LINUX_FID) are not pinned. */
static void
p9_pin(uint32_t fid)
{
    if (fid >= LINUX_FID_BASE && fid < LINUX_FID_BASE + GFID_MAX)
        gfidref[fid - LINUX_FID_BASE]++;
}

static void
p9_unpin(uint32_t fid)
{
    if (fid < LINUX_FID_BASE || fid >= LINUX_FID_BASE + GFID_MAX)
        return;
    uint32_t slot = fid - LINUX_FID_BASE;
    if (gfidref[slot] && --gfidref[slot] == 0)
        p9_clunk(fid);
}

/* Copy src into fd slot dst, taking a reference on whatever backs it so a later
 * close releases it exactly once. Used by dup/dup2/dup3. */
static void
clone_fd(int dst, struct lfd *src)
{
    fds[dst] = *src;
    fds[dst].used = 1;
    fds[dst].cloexec = 0;               /* dup clears close-on-exec; the F_DUPFD_
                                         * CLOEXEC and dup3 callers set it back */
    /* Take one reference on the backend (the shared offset, pipe end, 9P fid,
     * epoll/eventfd/socket object) so a later close releases it exactly once. A
     * console or device fd has no backing and no ref op. */
    if (fds[dst].ops && fds[dst].ops->ref)
        fds[dst].ops->ref(&fds[dst]);
}

static void
fds_init(void)
{
    memset(fds, 0, sizeof(lproc_cur->sh->fdtab));
    for (int i = 0; i < 3; i++) {                   /* stdin/out/err: console */
        fds[i].used = 1;
        fd_set_kind(&fds[i], FD_CON);
        fds[i].oflags = O_RDWR;                     /* readable and writable */
    }
}

/* Normalize a path to an overlay key: strip leading slashes, drop "."
 * components, resolve ".." by popping, and join with single slashes. The root
 * is the empty string. Keeps keys canonical so create/find/stat/list all agree
 * (e.g. "/tmp/./x" and "tmp/x" map to the same entry). */
static void
norm_key(const char *path, char *out, size_t n)
{
    const char *p = path;
    size_t w = 0;

    out[0] = 0;
    while (*p == '/')
        p++;
    while (*p) {
        const char *s = p;
        while (*p && *p != '/')
            p++;
        size_t clen = (size_t)(p - s);
        while (*p == '/')
            p++;
        if (clen == 1 && s[0] == '.')
            continue;
        if (clen == 2 && s[0] == '.' && s[1] == '.') {
            while (w > 0 && out[w - 1] != '/')
                w--;
            if (w > 0)
                w--;                    /* drop the trailing slash */
            out[w] = 0;
            continue;
        }
        if (w > 0 && w < n - 1)
            out[w++] = '/';
        for (size_t i = 0; i < clen && w < n - 1; i++)
            out[w++] = s[i];
        out[w] = 0;
    }
}

/* Resolve a userspace path to a normalized overlay key, applying the current
 * working directory to a relative path. An absolute path (leading slash), or any
 * path when the cwd is the root, normalizes directly; otherwise the cwd is
 * prepended before normalization so "." and ".." resolve against it. This is the
 * path boundary for the syscall layer; internal helpers that already hold a key
 * use norm_key, which is idempotent on a key. */
static void
resolve_path(const char *path, char *out, size_t n)
{
    if (path[0] == '/' || cwd_key[0] == 0) {
        norm_key(path, out, n);
        return;
    }
    char tmp[RAMFS_NAME * 2];
    size_t w = 0;
    for (const char *s = cwd_key; *s && w < sizeof tmp - 1; s++)
        tmp[w++] = *s;
    if (w < sizeof tmp - 1)
        tmp[w++] = '/';
    for (const char *s = path; *s && w < sizeof tmp - 1; s++)
        tmp[w++] = *s;
    tmp[w] = 0;
    norm_key(tmp, out, n);
}

/****************************************************************
 * A synthetic /dev. These character devices are emulated entirely inside the
 * guest: no request reaches the host, so the sandbox presents the same /dev on
 * any host OS. This is part of making the guest a self-contained Linux
 * emulation rather than a pass-through to a Linux host.
 ****************************************************************/

enum {
    DEV_NULL = 1, DEV_ZERO, DEV_FULL, DEV_RANDOM, DEV_URANDOM,
    DEV_TTY, DEV_CONSOLE,
};

/* Synthetic inode numbers for /dev, in a range clear of the ramfs (0x10000),
 * pipe (0x20000) ranges so identities never collide. */
#define DEV_INO_BASE 0x30000ULL

/* Synthetic inode base for bound AF_UNIX socket paths, clear of the ranges
 * above. A bound socket has a filesystem name but no file behind it. */
#define SOCK_INO_BASE 0x40000ULL

static const struct devnode {
    const char *name;           /* leaf name under /dev */
    int         kind;           /* a DEV_* value */
} devtab[] = {
    { "null",    DEV_NULL },    { "zero",    DEV_ZERO },
    { "full",    DEV_FULL },    { "random",  DEV_RANDOM },
    { "urandom", DEV_URANDOM }, { "tty",     DEV_TTY },
    { "console", DEV_CONSOLE },
};
#define NDEV ((int)(sizeof devtab / sizeof devtab[0]))

/* The device kind at a normalized key ("dev/null" -> DEV_NULL), or 0 when the
 * key does not name a known /dev node. */
static int
dev_lookup(const char *key)
{
    if (key[0] != 'd' || key[1] != 'e' || key[2] != 'v' || key[3] != '/')
        return 0;
    const char *leaf = key + 4;
    for (int i = 0; i < NDEV; i++)
        if (strcmp(leaf, devtab[i].name) == 0)
            return devtab[i].kind;
    return 0;
}

/* True when the key names the synthetic /dev directory itself. */
static int
dev_is_dir(const char *key)
{
    return key[0] == 'd' && key[1] == 'e' && key[2] == 'v' && key[3] == 0;
}

/* Bind a fresh fd to a /dev character device. These carry no offset, no 9P fid,
 * and no overlay entry: read and write are computed on the fly by kind. */
static long
open_dev(int kind, long flags)
{
    int fd = fd_alloc();
    if (fd < 0)
        return -LERR_NOMEM;
    memset(&fds[fd], 0, sizeof fds[fd]);
    fds[fd].used = 1;
    fd_set_kind(&fds[fd], FD_DEV);
    fds[fd].devno = kind;
    fds[fd].ino = DEV_INO_BASE + (uint64_t)kind;
    fds[fd].oflags = (int)(flags & (O_ACCMODE | O_APPEND));
    return fd;
}

/* read() from a /dev node. zero and full yield an endless run of zero bytes;
 * random and urandom yield the guest's cryptographic random stream; the rest
 * are at end of file. */
static long
dev_read(int kind, void *buf, unsigned long count)
{
    switch (kind) {
    case DEV_ZERO:
    case DEV_FULL:
        memset(buf, 0, count);
        return (long)count;
    case DEV_RANDOM:
    case DEV_URANDOM:
        random_bytes(buf, count);
        return (long)count;
    default:                    /* null, tty, console, and anything else */
        return 0;               /* EOF */
    }
}

/* write() to a /dev node. The console-like nodes echo to the UART; full reports
 * a disk-full error; the rest silently swallow the bytes. */
static long
dev_write(int kind, const char *buf, unsigned long len)
{
    switch (kind) {
    case DEV_FULL:
        return -LERR_NOSPC;
    case DEV_TTY:
    case DEV_CONSOLE:
        for (unsigned long i = 0; i < len; i++)
            con_putc(buf[i]);
        return (long)len;
    default:                    /* null, zero, random, urandom: discard */
        return (long)len;
    }
}

/* The /dev kind that implements a character device number, or 0 for one this
 * kernel has no driver for. Lets a node an image carries under any name work. */
static int
dev_of_rdev(uint32_t rdev)
{
    switch (rdev) {
    case P9_MKDEV(1, 3): return DEV_NULL;
    case P9_MKDEV(1, 5): return DEV_ZERO;
    case P9_MKDEV(1, 7): return DEV_FULL;
    case P9_MKDEV(1, 8): return DEV_RANDOM;
    case P9_MKDEV(1, 9): return DEV_URANDOM;
    case P9_MKDEV(5, 0): return DEV_TTY;
    case P9_MKDEV(5, 1): return DEV_CONSOLE;
    default:             return 0;
    }
}

/* The canonical Linux device number for a synthetic /dev kind, so stat and
 * statx report the real major/minor (1,3 for null and so on) rather than 0,0.
 * The inverse of dev_of_rdev. */
static uint32_t
rdev_of_dev(int kind)
{
    switch (kind) {
    case DEV_NULL:    return P9_MKDEV(1, 3);
    case DEV_ZERO:    return P9_MKDEV(1, 5);
    case DEV_FULL:    return P9_MKDEV(1, 7);
    case DEV_RANDOM:  return P9_MKDEV(1, 8);
    case DEV_URANDOM: return P9_MKDEV(1, 9);
    case DEV_TTY:     return P9_MKDEV(5, 0);
    case DEV_CONSOLE: return P9_MKDEV(5, 1);
    default:          return 0;
    }
}

/* Open a special file served over 9P. Devices are implemented here, never by
 * the host. A fifo has no rendezvous behind it and a socket cannot be opened. */
static long
open_special(const struct p9_stat *st, long flags)
{
    int kind = st->ftype == P9_FT_CHR ? dev_of_rdev(st->rdev) : 0;
    return kind ? open_dev(kind, flags) : -LERR_NXIO;
}

static int
ramfs_find(const char *name)
{
    char key[RAMFS_NAME];
    norm_key(name, key, sizeof key);
    for (int i = 0; i < RAMFS_MAX; i++)
        if (ramfs[i].used && !ramfs[i].unlinked &&
            strcmp(ramfs[i].name, key) == 0)
            return i;
    return -1;
}

/* Writable host-mount prefixes (normalized keys, no leading slash), delivered
 * by the host in the boot block. A create or write under one of these goes to
 * the host over 9P instead of to the in-RAM overlay, so a build's output lands
 * on the host filesystem. Everything else keeps the overlay as its writable
 * layer. */
#define RWMOUNT_MAX JOTUN_BOOT_RWMOUNT_MAX
static char rwmounts[RWMOUNT_MAX][RAMFS_NAME];
static int  nrwmounts;

static void
linux_rwmount_init(void)
{
    nrwmounts = 0;
    int n = boot_nrwmount();
    for (int i = 0; i < n && nrwmounts < RWMOUNT_MAX; i++) {
        const char *p = boot_rwmount(i);
        if (!p)
            continue;
        norm_key(p, rwmounts[nrwmounts], RAMFS_NAME);
        if (rwmounts[nrwmounts][0])     /* ignore "/" (the whole root) */
            nrwmounts++;
    }
}

/* True when key equals a writable-mount prefix or is nested under one. */
static int
under_rw_mount(const char *key)
{
    for (int i = 0; i < nrwmounts; i++) {
        size_t l = strlen(rwmounts[i]);
        if (strncmp(key, rwmounts[i], l) == 0 && (key[l] == 0 || key[l] == '/'))
            return 1;
    }
    return 0;
}

/* True when key sits under an immutable content-addressed bundle mount
 * (signaled out-of-band in jotun_bootinfo, never on the 9P2000.L wire). */
static int
key_under_prefix(const char *key, const char *pref)
{
    if (*key == '/')
        key++;
    if (*pref == '/')
        pref++;
    size_t l = strlen(pref);
    return l > 0 && strncmp(key, pref, l) == 0 && (key[l] == 0 || key[l] == '/');
}

static int
under_imm_mount(const char *key)
{
    if (key_under_prefix(key, "/net"))
        return 0;
    for (int i = 0; i < boot_nimmmount(); i++) {
        const char *p = boot_immmount(i);
        if (p && key_under_prefix(key, p))
            return 1;
    }
    for (int i = 0; i < boot_nmutmount(); i++) {
        const char *p = boot_mutmount(i);
        if (p && key_under_prefix(key, p))
            return 0;
    }
    return boot_imm_root();
}

/****************************************************************
 * Synthetic /proc filesystem (procfs). Always mounted at /proc, with file
 * contents generated on open into a refcounted snapshot buffer.
 ****************************************************************/

#define PROC_INO_BASE    0x50000ULL
#define PROC_CMDLINE_MAX 4096u
#define PROC_ENVIRON_MAX 8192u

static int con_fg_pgrp;

enum {
    PROC_NONE = 0,
    PROC_DIR,
    PROC_REG,
    PROC_LNK,
};

static void
sh_free_meta(struct lshared *sh)
{
    if (sh->cmdline) {
        kfree(sh->cmdline);
        sh->cmdline = NULL;
    }
    sh->cmdline_len = 0;
    if (sh->environ) {
        kfree(sh->environ);
        sh->environ = NULL;
    }
    sh->environ_len = 0;
}

static void
sh_copy_meta(struct lshared *dst, const struct lshared *src)
{
    memcpy(dst->comm, src->comm, sizeof dst->comm);
    memcpy(dst->exe, src->exe, sizeof dst->exe);
    dst->start_ns = guest_mono_ns();
    dst->img_lo = src->img_lo;
    dst->img_hi = src->img_hi;
    dst->interp_lo = src->interp_lo;
    dst->interp_hi = src->interp_hi;
    memcpy(dst->interp_path, src->interp_path, sizeof dst->interp_path);
    dst->cmdline = NULL;
    dst->cmdline_len = 0;
    if (src->cmdline && src->cmdline_len > 0) {
        dst->cmdline = kmalloc(src->cmdline_len);
        if (dst->cmdline) {
            memcpy(dst->cmdline, src->cmdline, src->cmdline_len);
            dst->cmdline_len = src->cmdline_len;
        }
    }
    dst->environ = NULL;
    dst->environ_len = 0;
    if (src->environ && src->environ_len > 0) {
        dst->environ = kmalloc(src->environ_len);
        if (dst->environ) {
            memcpy(dst->environ, src->environ, src->environ_len);
            dst->environ_len = src->environ_len;
        }
    }
}

static char *
pack_nul_vec(const char *const *vec, int n, uint32_t cap, uint32_t *out_len)
{
    uint32_t total = 0;
    for (int i = 0; i < n && total < cap; i++) {
        if (!vec[i])
            continue;
        size_t l = strlen(vec[i]) + 1;
        if (total + l > cap)
            l = cap - total;
        total += (uint32_t)l;
    }
    if (total == 0) {
        *out_len = 0;
        return NULL;
    }
    char *buf = kmalloc(total);
    if (!buf) {
        *out_len = 0;
        return NULL;
    }
    uint32_t w = 0;
    for (int i = 0; i < n && w < total; i++) {
        if (!vec[i])
            continue;
        size_t l = strlen(vec[i]) + 1;
        if (w + l > total)
            l = total - w;
        memcpy(buf + w, vec[i], l);
        w += (uint32_t)l;
    }
    buf[total - 1] = '\0';
    *out_len = total;
    return buf;
}

static void
sh_set_meta(struct lshared *sh, const char *exe_key,
            const struct elf_info *exe, const struct elf_info *interp,
            const char *const *argv, int argc,
            const char *const *envp, int envc)
{
    if (exe_key[0] == '/') {
        strlcpy(sh->exe, exe_key, sizeof sh->exe);
    } else {
        sh->exe[0] = '/';
        strlcpy(sh->exe + 1, exe_key, sizeof sh->exe - 1);
    }
    const char *base = sh->exe;
    for (const char *p = sh->exe; *p; p++)
        if (*p == '/')
            base = p + 1;
    strlcpy(sh->comm, base[0] ? base : "init", sizeof sh->comm);

    sh->img_lo = exe->bias ? exe->bias : LINUX_PROG_BASE;
    sh->img_hi = exe->load_end;
    if (exe->has_interp) {
        sh->interp_lo = interp->bias;
        sh->interp_hi = interp->load_end;
        strlcpy(sh->interp_path, exe->interp, sizeof sh->interp_path);
    } else {
        sh->interp_lo = 0;
        sh->interp_hi = 0;
        sh->interp_path[0] = '\0';
    }
    sh_free_meta(sh);
    sh->cmdline = pack_nul_vec(argv, argc, PROC_CMDLINE_MAX, &sh->cmdline_len);
    sh->environ = pack_nul_vec(envp, envc, PROC_ENVIRON_MAX, &sh->environ_len);
}

static int
proc_is_key(const char *key)
{
    return (key[0] == 'p' && key[1] == 'r' && key[2] == 'o' && key[3] == 'c' &&
            (key[4] == '\0' || key[4] == '/'));
}

/* The classic /dev aliases for a process's own descriptors. /dev/fd and
 * /dev/fd/<n> name /proc/self/fd (shell process substitution and friends open
 * files through it), and /dev/stdin, /dev/stdout, /dev/stderr name fd 0, 1, 2
 * there. Rewriting them in place to the procfs spelling routes every caller
 * (open, stat, readlink) through the one fd-link implementation, so opening
 * /dev/stdin reopens whatever fd 0 is, as the Linux symlinks do, instead of a
 * dead synthetic node. */
static int
devfd_std(const char *key)
{
    if (strcmp(key, "dev/stdin") == 0)
        return 0;
    if (strcmp(key, "dev/stdout") == 0)
        return 1;
    if (strcmp(key, "dev/stderr") == 0)
        return 2;
    return -1;
}

static int
devfd_is_key(const char *key)
{
    return (strncmp(key, "dev/fd", 6) == 0 && (key[6] == '\0' || key[6] == '/'))
           || devfd_std(key) >= 0;
}

static void
devfd_to_proc(char *key, size_t cap)
{
    char tmp[RAMFS_NAME];
    int std = devfd_std(key);

    if (std >= 0) {
        snprintf(tmp, sizeof tmp, "proc/self/fd/%d", std);
        strlcpy(key, tmp, cap);
        return;
    }
    if (strncmp(key, "dev/fd", 6) == 0 && (key[6] == '\0' || key[6] == '/')) {
        snprintf(tmp, sizeof tmp, "proc/self/fd%s", key + 6);
        strlcpy(key, tmp, cap);
    }
}

static int
proc_parse_pos(const char *s, const char **rest)
{
    if (!s || *s < '0' || *s > '9')
        return -1;
    long v = 0;
    while (*s >= '0' && *s <= '9') {
        v = v * 10 + (*s - '0');
        if (v > 1000000)
            return -1;
        s++;
    }
    if (*s != '\0' && *s != '/')
        return -1;
    if (rest)
        *rest = (*s == '/') ? s + 1 : s;
    return (int)v;
}

static struct lshared *
proc_find_sh(int pid)
{
    if (pid <= 0)
        return NULL;
    for (int i = 0; i < LINUX_NPROC; i++)
        if (shareds[i].used && shareds[i].pid == pid)
            return &shareds[i];
    return NULL;
}

static struct lproc *
proc_find_thr(struct lshared *sh, int tid)
{
    if (!sh || tid <= 0)
        return NULL;
    for (int i = 0; i < LINUX_NPROC; i++)
        if (procs[i].used && !procs[i].exited && procs[i].sh == sh &&
            procs[i].tid == tid)
            return &procs[i];
    return NULL;
}

static void
proc_fd_target(struct lshared *sh, int fd, char *out, size_t cap)
{
    struct lfd *f = &sh->fdtab[fd];
    switch (f->kind) {
    case FD_CON:
        strlcpy(out, "/dev/console", cap);
        return;
    case FD_DEV:
        for (int i = 0; i < NDEV; i++) {
            if (devtab[i].kind == f->devno) {
                snprintf(out, cap, "/dev/%s", devtab[i].name);
                return;
            }
        }
        strlcpy(out, "/dev/null", cap);
        return;
    case FD_PIPE:
        snprintf(out, cap, "pipe:[%llu]", (unsigned long long)(0x20000 + f->pidx));
        return;
    case FD_SOCK:
        snprintf(out, cap, "socket:[%llu]",
                 (unsigned long long)(SOCK_INO_BASE + (uint64_t)f->sidx));
        return;
    case FD_INET:
        snprintf(out, cap, "socket:[%llu]",
                 (unsigned long long)(SOCK_INO_BASE + USOCK_MAX + (uint64_t)f->sidx));
        return;
    case FD_EVENTFD:
        strlcpy(out, "anon_inode:[eventfd]", cap);
        return;
    case FD_EPOLL:
        strlcpy(out, "anon_inode:[eventpoll]", cap);
        return;
    default:
        if (f->of && f->of->dpath[0])
            snprintf(out, cap, "/%s", f->of->dpath);
        else
            strlcpy(out, "/", cap);
        return;
    }
}

static uint64_t
proc_hash_ino(const char *key)
{
    uint64_t h = 1469598103934665603ULL;
    for (const char *p = key; *p; p++)
        h = (h ^ (uint8_t)*p) * 1099511628211ULL;
    return PROC_INO_BASE + (h & 0xFFFFULL) + 1;
}

/* Classify a normalized proc key (without following a final symlink).
 * Returns PROC_NONE if absent, else PROC_DIR / PROC_REG / PROC_LNK. */
static int
proc_stat_leaf(const char *key, uint64_t *ino, char *linkbuf, size_t linkcap)
{
    if (!proc_is_key(key))
        return PROC_NONE;
    if (ino)
        *ino = proc_hash_ino(key);
    if (key[4] == '\0') {
        if (ino)
            *ino = PROC_INO_BASE;
        return PROC_DIR;
    }
    const char *sub = key + 5;

    if (strcmp(sub, "self") == 0) {
        if (linkbuf && lproc_cur)
            snprintf(linkbuf, linkcap, "%d", lproc_cur->sh->pid);
        return PROC_LNK;
    }
    if (strcmp(sub, "thread-self") == 0) {
        if (linkbuf && lproc_cur)
            snprintf(linkbuf, linkcap, "%d/task/%d",
                     lproc_cur->sh->pid, lproc_cur->tid);
        return PROC_LNK;
    }
    if (strcmp(sub, "mounts") == 0) {
        if (linkbuf)
            strlcpy(linkbuf, "self/mounts", linkcap);
        return PROC_LNK;
    }
    if (strcmp(sub, "cmdline") == 0 || strcmp(sub, "cpuinfo") == 0 ||
        strcmp(sub, "meminfo") == 0 || strcmp(sub, "stat") == 0 ||
        strcmp(sub, "uptime") == 0 || strcmp(sub, "loadavg") == 0 ||
        strcmp(sub, "version") == 0 || strcmp(sub, "filesystems") == 0)
        return PROC_REG;

    if (strcmp(sub, "sys") == 0 || strcmp(sub, "sys/kernel") == 0 ||
        strcmp(sub, "sysvipc") == 0)
        return PROC_DIR;
    if (strcmp(sub, "sysvipc/shm") == 0)
        return PROC_REG;
    if (strncmp(sub, "sys/kernel/", 11) == 0) {
        const char *k = sub + 11;
        if (strcmp(k, "ostype") == 0 || strcmp(k, "osrelease") == 0 ||
            strcmp(k, "hostname") == 0 || strcmp(k, "pid_max") == 0 ||
            strcmp(k, "ngroups_max") == 0 || strcmp(k, "shmmax") == 0 ||
            strcmp(k, "shmall") == 0 || strcmp(k, "shmmni") == 0)
            return PROC_REG;
        return PROC_NONE;
    }

    const char *rest = NULL;
    int pid = proc_parse_pos(sub, &rest);
    if (pid <= 0)
        return PROC_NONE;
    struct lshared *sh = proc_find_sh(pid);
    if (!sh)
        return PROC_NONE;
    if (!*rest)
        return PROC_DIR;

    /* Optional task/<tid>/ prefix. */
    if (strcmp(rest, "task") == 0)
        return PROC_DIR;
    if (strncmp(rest, "task/", 5) == 0) {
        const char *trest = NULL;
        int tid = proc_parse_pos(rest + 5, &trest);
        if (tid <= 0 || !proc_find_thr(sh, tid))
            return PROC_NONE;
        if (!*trest)
            return PROC_DIR;
        rest = trest;
    }

    if (strcmp(rest, "stat") == 0 || strcmp(rest, "status") == 0 ||
        strcmp(rest, "cmdline") == 0 || strcmp(rest, "comm") == 0 ||
        strcmp(rest, "environ") == 0 || strcmp(rest, "statm") == 0 ||
        strcmp(rest, "maps") == 0 || strcmp(rest, "mounts") == 0)
        return PROC_REG;
    if (strcmp(rest, "exe") == 0) {
        if (linkbuf)
            strlcpy(linkbuf, sh->exe[0] ? sh->exe : "/", linkcap);
        return PROC_LNK;
    }
    if (strcmp(rest, "cwd") == 0) {
        if (linkbuf) {
            if (sh->cwd[0])
                snprintf(linkbuf, linkcap, "/%s", sh->cwd);
            else
                strlcpy(linkbuf, "/", linkcap);
        }
        return PROC_LNK;
    }
    if (strcmp(rest, "root") == 0) {
        if (linkbuf)
            strlcpy(linkbuf, "/", linkcap);
        return PROC_LNK;
    }
    if (strcmp(rest, "fd") == 0)
        return PROC_DIR;
    if (strncmp(rest, "fd/", 3) == 0) {
        const char *frest = NULL;
        int fd = proc_parse_pos(rest + 3, &frest);
        if (fd < 0 || fd >= LINUX_NFD || *frest != '\0' || !sh->fdtab[fd].used)
            return PROC_NONE;
        if (linkbuf)
            proc_fd_target(sh, fd, linkbuf, linkcap);
        return PROC_LNK;
    }
    return PROC_NONE;
}

/* Linux ptrace-read access check for sensitive /proc/<pid> entries
 * (environ, maps, fd/, exe, cwd, root): same process, root, or matching
 * uid/euid/suid and gid/egid/sgid on a dumpable target. */
static int
proc_may_access(const struct lshared *target)
{
    if (!lproc_cur || !target)
        return 0;
    const struct lshared *me = lproc_cur->sh;
    if (me == target || me->euid == 0)
        return 1;
    if (target->dumpable &&
        me->euid == target->uid && me->euid == target->euid &&
        me->euid == target->suid &&
        me->egid == target->gid && me->egid == target->egid &&
        me->egid == target->sgid)
        return 1;
    return 0;
}

/* Resolve procfs symlinks in key (both interior components like proc/self/stat
 * and, when follow_final is set, a final symlink like proc/self/exe).
 * Returns 0 on success or -LERR_ACCES if traversing a restricted /proc/<pid>
 * symlink is denied. */
static int
proc_resolve_links(char *key, size_t cap, int follow_final)
{
    if (!lproc_cur)
        return 0;
    for (int depth = 0; depth < 16 && proc_is_key(key); depth++) {
        if (key[4] == '\0')
            return 0;
        const char *sub = key + 5;
        char target[RAMFS_NAME];
        const char *tail = NULL;

        if (strncmp(sub, "self", 4) == 0 && (sub[4] == '\0' || sub[4] == '/')) {
            if (sub[4] == '\0' && !follow_final)
                return 0;
            snprintf(target, sizeof target, "/proc/%d", lproc_cur->sh->pid);
            tail = (sub[4] == '/') ? sub + 5 : NULL;
        } else if (strncmp(sub, "thread-self", 11) == 0 &&
                   (sub[11] == '\0' || sub[11] == '/')) {
            if (sub[11] == '\0' && !follow_final)
                return 0;
            snprintf(target, sizeof target, "/proc/%d/task/%d",
                     lproc_cur->sh->pid, lproc_cur->tid);
            tail = (sub[11] == '/') ? sub + 12 : NULL;
        } else if (strcmp(sub, "mounts") == 0) {
            if (!follow_final)
                return 0;
            snprintf(target, sizeof target, "/proc/%d/mounts", lproc_cur->sh->pid);
        } else {
            const char *rest = NULL;
            int pid = proc_parse_pos(sub, &rest);
            struct lshared *sh = proc_find_sh(pid);
            if (!sh || !*rest)
                return 0;
            if (strncmp(rest, "task/", 5) == 0) {
                const char *trest = NULL;
                int tid = proc_parse_pos(rest + 5, &trest);
                if (tid <= 0 || !proc_find_thr(sh, tid) || !*trest)
                    return 0;
                rest = trest;
            }
            if (strncmp(rest, "exe", 3) == 0 && (rest[3] == '\0' || rest[3] == '/')) {
                if (rest[3] == '\0' && !follow_final)
                    return 0;
                if (!proc_may_access(sh))
                    return -LERR_ACCES;
                strlcpy(target, sh->exe[0] ? sh->exe : "/", sizeof target);
                tail = (rest[3] == '/') ? rest + 4 : NULL;
            } else if (strncmp(rest, "cwd", 3) == 0 &&
                       (rest[3] == '\0' || rest[3] == '/')) {
                if (rest[3] == '\0' && !follow_final)
                    return 0;
                if (!proc_may_access(sh))
                    return -LERR_ACCES;
                if (sh->cwd[0])
                    snprintf(target, sizeof target, "/%s", sh->cwd);
                else
                    strlcpy(target, "/", sizeof target);
                tail = (rest[3] == '/') ? rest + 4 : NULL;
            } else if (strncmp(rest, "root", 4) == 0 &&
                       (rest[4] == '\0' || rest[4] == '/')) {
                if (rest[4] == '\0' && !follow_final)
                    return 0;
                if (!proc_may_access(sh))
                    return -LERR_ACCES;
                strlcpy(target, "/", sizeof target);
                tail = (rest[4] == '/') ? rest + 5 : NULL;
            } else if (strncmp(rest, "fd/", 3) == 0) {
                const char *frest = NULL;
                int fd = proc_parse_pos(rest + 3, &frest);
                if (fd < 0 || fd >= LINUX_NFD || !sh->fdtab[fd].used)
                    return 0;
                if (*frest == '\0' && !follow_final)
                    return 0;
                if (!proc_may_access(sh))
                    return -LERR_ACCES;
                /* A console or synthetic-device fd is duplicated as a
                 * descriptor, not reopened by path: the /dev/console path
                 * would lose the console read side. Leave the fd key for
                 * open_proc to clone. */
                if (sh->fdtab[fd].kind == FD_CON || sh->fdtab[fd].kind == FD_DEV)
                    return 0;
                proc_fd_target(sh, fd, target, sizeof target);
                if (target[0] != '/')
                    return 0;           /* pipe:[...], socket:[...]: not a path */
                tail = (*frest != '\0') ? frest : NULL;
            } else {
                return 0;
            }
        }

        char joined[UPATH_MAX];
        if (tail && *tail)
            snprintf(joined, sizeof joined, "%s/%s", target, tail);
        else
            strlcpy(joined, target, sizeof joined);
        norm_key(joined, key, cap);
    }
    return 0;
}

struct pgen {
    char    *buf;
    uint32_t len;
    uint32_t cap;
};

static int
pgen_reserve(struct pgen *g, uint32_t add)
{
    if (g->len + add <= g->cap)
        return 0;
    uint32_t ncap = g->cap ? g->cap : 512;
    while (ncap < g->len + add)
        ncap *= 2;
    char *nb = kmalloc(ncap);
    if (!nb)
        return -1;
    if (g->len)
        memcpy(nb, g->buf, g->len);
    if (g->buf)
        kfree(g->buf);
    g->buf = nb;
    g->cap = ncap;
    return 0;
}

static void
pgen_append(struct pgen *g, const void *data, uint32_t n)
{
    if (n == 0 || pgen_reserve(g, n) < 0)
        return;
    memcpy(g->buf + g->len, data, n);
    g->len += n;
}

static void
pgen_printf(struct pgen *g, const char *fmt, ...)
{
    char tmp[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n <= 0)
        return;
    if ((size_t)n >= sizeof tmp)
        n = (int)(sizeof tmp - 1);
    pgen_append(g, tmp, (uint32_t)n);
}

static char
proc_state_char(struct lshared *sh, struct lproc *thr)
{
    if (sh->exited)
        return 'Z';
    if (thr)
        return task_is_blocked(thr->task_id) ? 'S' : 'R';
    return task_is_blocked(sh->main_task) ? 'S' : 'R';
}

static int
proc_thread_count(struct lshared *sh)
{
    int n = 0;
    for (int i = 0; i < LINUX_NPROC; i++)
        if (procs[i].used && !procs[i].exited && procs[i].sh == sh)
            n++;
    return n ? n : 1;
}

static uint64_t
proc_vsize_bytes(struct lshared *sh)
{
    uint64_t sz = 0;
    const struct vranges *t = sh->exited ? NULL : vmspace_ranges(sh->vmspace);
    for (int i = 0; t && i < t->n; i++)
        sz += t->r[i].hi - t->r[i].lo;
    return sz;
}

static void
proc_gen_mounts(struct pgen *g)
{
    pgen_printf(g, "9p / 9p ro 0 0\n");
    pgen_printf(g, "proc /proc proc rw,nosuid,nodev,noexec 0 0\n");
    pgen_printf(g, "devtmpfs /dev devtmpfs rw 0 0\n");
    for (int i = 0; i < nrwmounts; i++)
        pgen_printf(g, "9p /%s 9p rw 0 0\n", rwmounts[i]);
}

static int
proc_generate(const char *key, struct pgen *g)
{
    memset(g, 0, sizeof *g);
    if (!proc_is_key(key) || key[4] != '/')
        return -LERR_NOENT;
    const char *sub = key + 5;

    if (strcmp(sub, "cmdline") == 0) {
        uint32_t clen = 0;
        const char *cl = boot_cmdline(&clen);
        if (clen)
            pgen_append(g, cl, clen);
        pgen_append(g, "\n", 1);
        return 0;
    }
    if (strcmp(sub, "version") == 0) {
        pgen_printf(g, "Linux version 6.0.0-jotun (jotun@jotun) #1 jotun\n");
        return 0;
    }
    if (strcmp(sub, "filesystems") == 0) {
        pgen_printf(g, "nodev\tproc\nnodev\ttmpfs\nnodev\tdevtmpfs\nnodev\t9p\n");
        return 0;
    }
    if (strcmp(sub, "uptime") == 0) {
        uint64_t ns = guest_mono_ns();
        uint64_t sec = ns / 1000000000ULL;
        uint64_t cs = (ns % 1000000000ULL) / 10000000ULL;
        pgen_printf(g, "%llu.%02llu 0.00\n",
                    (unsigned long long)sec, (unsigned long long)cs);
        return 0;
    }
    if (strcmp(sub, "loadavg") == 0) {
        int running = 0, total = 0, last_pid = 1;
        for (int i = 0; i < LINUX_NPROC; i++) {
            if (procs[i].used && !procs[i].exited) {
                total++;
                if (!task_is_blocked(procs[i].task_id))
                    running++;
            }
            if (shareds[i].used && shareds[i].pid > last_pid)
                last_pid = shareds[i].pid;
        }
        pgen_printf(g, "0.00 0.00 0.00 %d/%d %d\n", running, total, last_pid);
        return 0;
    }
    if (strcmp(sub, "meminfo") == 0) {
        uint64_t total_kb = guest_ram() / 1024ULL;
        uint64_t free_kb = (phys_free_pages() * VM_PAGE) / 1024ULL;
        if (free_kb > total_kb)
            free_kb = total_kb;
        pgen_printf(g, "MemTotal:       %8llu kB\n", (unsigned long long)total_kb);
        pgen_printf(g, "MemFree:        %8llu kB\n", (unsigned long long)free_kb);
        pgen_printf(g, "MemAvailable:   %8llu kB\n", (unsigned long long)free_kb);
        pgen_printf(g, "Buffers:               0 kB\n");
        pgen_printf(g, "Cached:                0 kB\n");
        pgen_printf(g, "SwapTotal:             0 kB\n");
        pgen_printf(g, "SwapFree:              0 kB\n");
        return 0;
    }
    if (strcmp(sub, "cpuinfo") == 0) {
        int ncpu = task_ncpu();
        if (ncpu < 1)
            ncpu = 1;
        for (int i = 0; i < ncpu; i++) {
#if defined(__aarch64__)
            pgen_printf(g, "processor\t: %d\n"
                           "BogoMIPS\t: 100.00\n"
                           "Features\t: fp asimd\n"
                           "CPU implementer\t: 0x00\n"
                           "CPU architecture: 8\n\n", i);
#elif defined(__riscv)
            pgen_printf(g, "processor\t: %d\n"
                           "hart\t\t: %d\n"
                           "isa\t\t: rv64imafdc\n"
                           "mmu\t\t: sv39\n\n", i, i);
#else
            pgen_printf(g, "processor\t: %d\n"
                           "vendor_id\t: Jotun\n"
                           "model name\t: Jotun Virtual CPU\n"
                           "cpu MHz\t\t: 1000.000\n\n", i);
#endif
        }
        return 0;
    }
    if (strcmp(sub, "stat") == 0) {
        int ncpu = task_ncpu();
        if (ncpu < 1)
            ncpu = 1;
        int running = 0, blocked = 0, total = 0;
        for (int i = 0; i < LINUX_NPROC; i++) {
            if (procs[i].used && !procs[i].exited) {
                total++;
                if (task_is_blocked(procs[i].task_id))
                    blocked++;
                else
                    running++;
            }
        }
        pgen_printf(g, "cpu  0 0 0 0 0 0 0 0 0 0\n");
        for (int i = 0; i < ncpu; i++)
            pgen_printf(g, "cpu%d 0 0 0 0 0 0 0 0 0 0\n", i);
        pgen_printf(g, "intr 0\nctxt 0\nbtime %llu\nprocesses %d\n"
                       "procs_running %d\nprocs_blocked %d\n",
                    (unsigned long long)guest_epoch(), total, running, blocked);
        return 0;
    }
    if (strcmp(sub, "sysvipc/shm") == 0) {
        pgen_printf(g, "       key      shmid perms                  size  cpid  lpid "
                       "nattch   uid   gid  cuid  cgid      atime      dtime      "
                       "ctime                   rss                  swap\n");
        for (int i = 0; i < SHM_NSEG; i++) {
            const struct shmseg *s = &shmsegs[i];
            if (!s->used)
                continue;
            pgen_printf(g, "%10d %10d  %4o %21llu %5u %5u  %5u %5u %5u %5u %5u ",
                        s->key, shm_id(i), s->mode, (unsigned long long)s->size,
                        (unsigned)s->cpid, (unsigned)s->lpid, s->nattch,
                        s->uid, s->gid, s->cuid, s->cgid);
            pgen_printf(g, "%10llu %10llu %10llu %21llu %21u\n",
                        (unsigned long long)s->atime, (unsigned long long)s->dtime,
                        (unsigned long long)s->ctime,
                        (unsigned long long)(s->npages * PAGE_SIZE), 0u);
        }
        return 0;
    }
    if (strncmp(sub, "sys/kernel/", 11) == 0) {
        const char *k = sub + 11;
        if (strcmp(k, "ostype") == 0) {
            pgen_printf(g, "Linux\n");
            return 0;
        }
        if (strcmp(k, "osrelease") == 0) {
            pgen_printf(g, "6.0.0-jotun\n");
            return 0;
        }
        if (strcmp(k, "hostname") == 0) {
            pgen_printf(g, "jotun\n");
            return 0;
        }
        if (strcmp(k, "pid_max") == 0) {
            pgen_printf(g, "32768\n");
            return 0;
        }
        if (strcmp(k, "ngroups_max") == 0) {
            pgen_printf(g, "65536\n");
            return 0;
        }
        if (strcmp(k, "shmmax") == 0) {
            pgen_printf(g, "%llu\n", (unsigned long long)guest_ram());
            return 0;
        }
        if (strcmp(k, "shmall") == 0) {
            pgen_printf(g, "%llu\n", (unsigned long long)(guest_ram() / PAGE_SIZE));
            return 0;
        }
        if (strcmp(k, "shmmni") == 0) {
            pgen_printf(g, "%d\n", SHM_NSEG);
            return 0;
        }
        return -LERR_NOENT;
    }

    const char *rest = NULL;
    int pid = proc_parse_pos(sub, &rest);
    struct lshared *sh = proc_find_sh(pid);
    if (!sh || !*rest)
        return -LERR_NOENT;

    struct lproc *thr = NULL;
    if (strncmp(rest, "task/", 5) == 0) {
        const char *trest = NULL;
        int tid = proc_parse_pos(rest + 5, &trest);
        thr = proc_find_thr(sh, tid);
        if (!thr || !*trest)
            return -LERR_NOENT;
        rest = trest;
    }

    if (strcmp(rest, "mounts") == 0) {
        proc_gen_mounts(g);
        return 0;
    }
    if (strcmp(rest, "comm") == 0) {
        pgen_printf(g, "%s\n", sh->comm[0] ? sh->comm : "init");
        return 0;
    }
    if (strcmp(rest, "cmdline") == 0) {
        if (sh->cmdline && sh->cmdline_len)
            pgen_append(g, sh->cmdline, sh->cmdline_len);
        return 0;
    }
    if (strcmp(rest, "environ") == 0) {
        if (!proc_may_access(sh))
            return -LERR_ACCES;
        if (sh->environ && sh->environ_len)
            pgen_append(g, sh->environ, sh->environ_len);
        return 0;
    }
    if (strcmp(rest, "stat") == 0) {
        char st = proc_state_char(sh, thr);
        int id = thr ? thr->tid : sh->pid;
        int nthr = proc_thread_count(sh);
        uint64_t vsize = proc_vsize_bytes(sh);
        uint64_t rss = sh->exited ? 0 : vmspace_resident(sh->vmspace);
        uint64_t start_ticks = sh->start_ns / 10000000ULL;
        pgen_printf(g, "%d (%s) %c %d %d %d 0 %d 0 0 0 0 0 0 0 0 0 20 0 %d 0 "
                       "%llu %llu %llu 18446744073709551615 0 0 0 0 0 0 0 0 0 "
                       "0 0 0 17 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n",
                    id, sh->comm[0] ? sh->comm : "init", st,
                    sh->parent, sh->pgid, sh->sid, con_fg_pgrp, nthr,
                    (unsigned long long)start_ticks,
                    (unsigned long long)vsize, (unsigned long long)rss);
        return 0;
    }
    if (strcmp(rest, "status") == 0) {
        char st = proc_state_char(sh, thr);
        const char *stname = (st == 'Z') ? "zombie" :
                             (st == 'S') ? "sleeping" : "running";
        int id = thr ? thr->tid : sh->pid;
        uint64_t vsize_kb = proc_vsize_bytes(sh) / 1024ULL;
        uint64_t rss_kb = sh->exited ? 0 :
                          (vmspace_resident(sh->vmspace) * VM_PAGE) / 1024ULL;
        uint64_t sigign = 0, sigcgt = 0;
        for (int s = 0; s < NSIG; s++) {
            if (sh->sigact[s].handler == SIG_IGN)
                sigign |= (1ULL << s);
            else if (sh->sigact[s].handler != SIG_DFL)
                sigcgt |= (1ULL << s);
        }
        uint64_t sigblk = thr ? thr->sig_blocked : 0;
        pgen_printf(g, "Name:\t%s\n"
                       "State:\t%c (%s)\n"
                       "Tgid:\t%d\n"
                       "Pid:\t%d\n"
                       "PPid:\t%d\n"
                       "Uid:\t%u\t%u\t%u\t%u\n"
                       "Gid:\t%u\t%u\t%u\t%u\n"
                       "Threads:\t%d\n"
                       "VmSize:\t%8llu kB\n"
                       "VmRSS:\t%8llu kB\n"
                       "SigPnd:\t%016llx\n"
                       "SigBlk:\t%016llx\n"
                       "SigIgn:\t%016llx\n"
                       "SigCgt:\t%016llx\n",
                    sh->comm[0] ? sh->comm : "init", st, stname,
                    sh->pid, id, sh->parent,
                    sh->uid, sh->euid, sh->suid, sh->euid,
                    sh->gid, sh->egid, sh->sgid, sh->egid,
                    proc_thread_count(sh),
                    (unsigned long long)vsize_kb, (unsigned long long)rss_kb,
                    (unsigned long long)sh->sig_pending,
                    (unsigned long long)sigblk,
                    (unsigned long long)sigign,
                    (unsigned long long)sigcgt);
        return 0;
    }
    if (strcmp(rest, "statm") == 0) {
        uint64_t size_p = proc_vsize_bytes(sh) / VM_PAGE;
        uint64_t rss_p = sh->exited ? 0 : vmspace_resident(sh->vmspace);
        uint64_t text_p = (sh->img_hi > sh->img_lo) ?
                          (sh->img_hi - sh->img_lo + VM_PAGE - 1) / VM_PAGE : 0;
        pgen_printf(g, "%llu %llu 0 %llu 0 %llu 0\n",
                    (unsigned long long)size_p, (unsigned long long)rss_p,
                    (unsigned long long)text_p, (unsigned long long)size_p);
        return 0;
    }
    if (strcmp(rest, "maps") == 0) {
        if (!proc_may_access(sh))
            return -LERR_ACCES;
        const struct vranges *t = sh->exited ? NULL : vmspace_ranges(sh->vmspace);
        for (int i = 0; t && i < t->n; i++) {
            const struct vrange *v = &t->r[i];
            const char *name = "";
            char sysv[32];
            const struct shmseg *seg = v->tag == VR_SHARED
                                           ? shm_at(sh->vmspace, v->lo) : NULL;
            if (seg) {
                /* Linux backs these with an unlinked file, hence "deleted". */
                snprintf(sysv, sizeof sysv, "/SYSV%08x (deleted)",
                         (unsigned)seg->name);
                name = sysv;
            } else if (v->tag == VR_IMAGE)
                name = sh->interp_hi > sh->interp_lo && v->lo >= sh->interp_lo
                           ? sh->interp_path : sh->exe;
            else if (v->tag == VR_HEAP)
                name = "[heap]";
            else if (v->tag == VR_STACK)
                name = "[stack]";
            else if (v->tag == VR_SIGPAGE)
                name = "[sigpage]";
            pgen_printf(g, "%08llx-%08llx %c%c%c%c 00000000 00:00 0 %s%s\n",
                        (unsigned long long)v->lo, (unsigned long long)v->hi,
                        v->prot & PROT_READ ? 'r' : '-',
                        v->prot & PROT_WRITE ? 'w' : '-',
                        v->prot & PROT_EXEC ? 'x' : '-',
                        v->tag == VR_SHARED ? 's' : 'p',
                        name[0] ? "         " : "", name);
        }
        return 0;
    }
    return -LERR_NOENT;
}

static long
open_proc(const char *key, long flags)
{
    uint64_t ino = PROC_INO_BASE;
    int pt = proc_stat_leaf(key, &ino, NULL, 0);
    if (pt == PROC_NONE)
        return -LERR_NOENT;
    if (pt == PROC_LNK) {
        /* Opening /proc/<pid>/fd/<n> (or /dev/fd/<n>, rewritten to it)
         * duplicates the underlying descriptor, matching Linux semantics for
         * the fds that have no path: a pipe end, socket, console, or device.
         * (A path-backed file was already rewritten to its path by
         * proc_resolve_links and reopens normally.) The new fd takes the
         * requested access mode, subject to the source fd's own mode: a
         * read-only source cannot be opened for writing, nor the reverse.
         * O_CREAT/O_TRUNC, which a shell redirection adds, are ignored here:
         * there is no directory entry to create or truncate. */
        const char *rest = NULL;
        int pid = proc_parse_pos(key + 5, &rest);
        struct lshared *sh = proc_find_sh(pid);
        if (sh && rest) {
            if (strncmp(rest, "task/", 5) == 0) {
                const char *trest = NULL;
                int tid = proc_parse_pos(rest + 5, &trest);
                if (proc_find_thr(sh, tid))
                    rest = trest;
            }
            if (strncmp(rest, "fd/", 3) == 0) {
                if (!proc_may_access(sh))
                    return -LERR_ACCES;
                const char *frest = NULL;
                int tfd = proc_parse_pos(rest + 3, &frest);
                if (tfd >= 0 && tfd < LINUX_NFD && *frest == '\0' &&
                    sh->fdtab[tfd].used) {
                    struct lfd *src = &sh->fdtab[tfd];
                    int req = (int)(flags & O_ACCMODE);
                    int sm = src->oflags & O_ACCMODE;
                    if ((req == O_WRONLY && sm == O_RDONLY) ||
                        (req == O_RDONLY && sm == O_WRONLY))
                        return -LERR_ACCES;
                    if (req == O_RDWR && src->kind == FD_PIPE)
                        return -LERR_ACCES;     /* one end cannot do both */
                    if ((flags & O_DIRECTORY) && src->kind != FD_DIR)
                        return -LERR_NOTDIR;
                    int nfd = fd_alloc();
                    if (nfd < 0)
                        return -LERR_NOMEM;
                    clone_fd(nfd, src);
                    fds[nfd].oflags = (int)(flags & (O_ACCMODE | O_APPEND));
                    if (flags & O_NONBLOCK)
                        fds[nfd].oflags |= O_NONBLOCK;
                    return nfd;
                }
            }
        }
        return -LERR_NOENT;
    }
    if (flags & (O_WRONLY | O_RDWR | O_CREAT | O_TRUNC))
        return -LERR_ACCES;
    if (pt == PROC_DIR) {
        if (key[4] == '/') {
            const char *rest = NULL;
            int pid = proc_parse_pos(key + 5, &rest);
            struct lshared *sh = proc_find_sh(pid);
            if (sh && rest) {
                if (strncmp(rest, "task/", 5) == 0) {
                    const char *trest = NULL;
                    int tid = proc_parse_pos(rest + 5, &trest);
                    if (proc_find_thr(sh, tid))
                        rest = trest;
                }
                if (strcmp(rest, "fd") == 0 && !proc_may_access(sh))
                    return -LERR_ACCES;
            }
        }
        int fd = fd_alloc();
        if (fd < 0)
            return -LERR_NOMEM;
        struct ofile *of = ofile_alloc();
        if (!of)
            return -LERR_NOMEM;
        memset(&fds[fd], 0, sizeof fds[fd]);
        fds[fd].used = 1;
        fd_set_kind(&fds[fd], FD_DIR);
        fds[fd].ino = ino;
        fds[fd].of = of;
        fds[fd].oflags = (int)(flags & (O_ACCMODE | O_APPEND));
        strlcpy(of->dpath, key, sizeof of->dpath);
        of->d9done = 1;
        of->dov = RAMFS_MAX;
        return fd;
    }
    if (flags & O_DIRECTORY)
        return -LERR_NOTDIR;

    struct pgen g;
    int rc = proc_generate(key, &g);
    if (rc < 0)
        return rc;
    struct proc_buf *pb = kmalloc(sizeof *pb + g.len);
    if (!pb) {
        if (g.buf)
            kfree(g.buf);
        return -LERR_NOMEM;
    }
    pb->nref = 1;
    pb->len = g.len;
    if (g.len)
        memcpy(pb->data, g.buf, g.len);
    if (g.buf)
        kfree(g.buf);

    int fd = fd_alloc();
    if (fd < 0) {
        kfree(pb);
        return -LERR_NOMEM;
    }
    struct ofile *of = ofile_alloc();
    if (!of) {
        kfree(pb);
        return -LERR_NOMEM;
    }
    memset(&fds[fd], 0, sizeof fds[fd]);
    fds[fd].used = 1;
    fd_set_kind(&fds[fd], FD_PROC);
    fds[fd].pbuf = pb;
    fds[fd].size = pb->len;
    fds[fd].ino = ino;
    fds[fd].of = of;
    fds[fd].oflags = (int)(flags & (O_ACCMODE | O_APPEND));
    strlcpy(of->dpath, key, sizeof of->dpath);
    return fd;
}

/* Follow an overlay symlink at the final path component. If key names an
 * overlay symlink, replace it in place with the link's target resolved to a
 * key, repeating for a chain of links up to a small limit. An absolute target
 * re-normalizes from the root; a relative target resolves against the link's
 * parent directory. This is leaf-only: a symlink in an interior component is
 * not followed, which suits the overlay (it holds only the links a program
 * creates, and those are the tail of the path, e.g. out/tools/bin/python). A
 * non-link key, a bundle path, or a chain that exceeds the limit is left as is.
 * Callers that must act on the link itself (lstat, readlink, symlink, unlink)
 * do not call this. */
static int follow_link_once(char *key, size_t n);

static void
follow_link_key(char *key, size_t n)
{
    for (int depth = 0; depth < 16; depth++)
        if (!follow_link_once(key, n))
            return;
}

/* One hop of follow_link_key. Returns 1 when key was a link and was replaced. */
static int
follow_link_once(char *key, size_t n)
{
    int ri = ramfs_find(key);
    if (ri < 0 || !ramfs[ri].is_link)
        return 0;
    char target[UPATH_MAX];
    uint32_t tl = ramfs[ri].len;
    if (tl >= sizeof target)
        tl = sizeof target - 1;
    memcpy(target, ramfs[ri].data, tl);
    target[tl] = 0;
    if (target[0] == '/') {
        norm_key(target, key, n);
    } else {
        /* Join the target onto the link's parent directory (key up to its
         * last slash), then normalize so "." and ".." resolve. */
        char joined[UPATH_MAX];
        size_t cut = strlen(key);
        while (cut > 0 && key[cut - 1] != '/')
            cut--;
        if (cut > 0)
            cut--;                      /* drop the slash */
        size_t w = 0;
        for (size_t i = 0; i < cut && w < sizeof joined - 1; i++)
            joined[w++] = key[i];
        if (w < sizeof joined - 1)
            joined[w++] = '/';
        for (size_t i = 0; target[i] && w < sizeof joined - 1; i++)
            joined[w++] = target[i];
        joined[w] = 0;
        norm_key(joined, key, n);
    }
    return 1;
}

/* Release a destroyed slot's backing buffer and mark it free. The buffer is
 * kmalloc'd by ram_grow, so it must be returned here; leaving it attached to a
 * freed slot leaks it, since ramfs_create clears data without freeing. */
static void
ramfs_free_slot(int i)
{
    if (ramfs[i].is_dir || ramfs[i].is_link)
        dirc_gen++;
    if (ramfs[i].data)
        kfree(ramfs[i].data);
    ramfs[i].data = NULL;
    ramfs[i].len = 0;
    ramfs[i].cap = 0;
    ramfs[i].unlinked = 0;
    ramfs[i].used = 0;
}

/* Drop one open reference to overlay entry ri; free the slot once the last fd
 * on an unlinked entry closes (open-unlink semantics: the inode outlives the
 * name). */
static void
ramfs_unref(int ri)
{
    if (ri < 0 || !ramfs[ri].used)
        return;
    if (ramfs[ri].nref > 0)
        ramfs[ri].nref--;
    if (ramfs[ri].nref == 0 && ramfs[ri].unlinked)
        ramfs_free_slot(ri);
}

static int
ramfs_create(const char *name, int is_dir)
{
    char key[RAMFS_NAME];
    norm_key(name, key, sizeof key);
    for (int i = 0; i < RAMFS_MAX; i++) {
        if (!ramfs[i].used) {
            size_t n = 0;
            while (key[n] && n < RAMFS_NAME - 1) {
                ramfs[i].name[n] = key[n];
                n++;
            }
            ramfs[i].name[n] = 0;
            ramfs[i].used = 1;
            ramfs[i].is_dir = is_dir;
            ramfs[i].is_link = 0;
            ramfs[i].unlinked = 0;
            ramfs[i].nref = 0;
            ramfs[i].data = NULL;
            ramfs[i].len = 0;
            ramfs[i].cap = 0;
            ramfs[i].mtime = fs_stamp();
            ramfs[i].mode = is_dir ? (strcmp(key, "tmp") == 0 ? 01777 : 0755) : 0644;
            ramfs[i].uid = lproc_cur ? lproc_cur->sh->euid : 0;
            ramfs[i].gid = lproc_cur ? lproc_cur->sh->egid : 0;
            return i;
        }
    }
    return -1;
}

/* Remove an overlay entry by name. Returns 0 if one was removed, -1 if absent.
 * An entry with open fds is kept (marked unlinked, its name no longer resolves)
 * so the fds keep reading and the slot is not reused under them; the slot and
 * its buffer free when the last fd closes. */
static int
ramfs_remove(const char *name)
{
    int i = ramfs_find(name);
    if (i < 0)
        return -1;
    if (ramfs[i].nref > 0) {
        ramfs[i].unlinked = 1;          /* free deferred to the last close */
        return 0;
    }
    ramfs_free_slot(i);
    return 0;
}

/* If entry name `nm` is a direct child of normalized directory key `dk`, return
 * a pointer to its leaf name; otherwise NULL. The root (dk == "") parents every
 * top-level name (one with no slash). */
static const char *
ramfs_child_leaf(const char *nm, const char *dk)
{
    size_t dl = strlen(dk);
    const char *leaf;

    if (dl == 0) {
        if (nm[0] == 0)
            return NULL;
        leaf = nm;
    } else {
        if (strncmp(nm, dk, dl) != 0 || nm[dl] != '/')
            return NULL;
        leaf = nm + dl + 1;
        if (*leaf == 0)
            return NULL;
    }
    for (const char *q = leaf; *q; q++)
        if (*q == '/')
            return NULL;                /* deeper descendant, not a direct child */
    return leaf;
}

/* Does any overlay entry live under directory key `dk` (at any depth)? Used to
 * recognize an implicit directory and to refuse removing a non-empty one. */
static int
ramfs_has_desc(const char *dk)
{
    size_t dl = strlen(dk);
    for (int i = 0; i < RAMFS_MAX; i++) {
        if (!ramfs[i].used || ramfs[i].unlinked)
            continue;
        if (dl == 0) {
            if (ramfs[i].name[0])
                return 1;
        } else if (strncmp(ramfs[i].name, dk, dl) == 0 && ramfs[i].name[dl] == '/') {
            return 1;
        }
    }
    return 0;
}

/* Is normalized key `key` a directory in the overlay? The root always is; an
 * explicit entry reports its kind; otherwise a key with descendants is an
 * implicit directory (a file was created below it without an explicit mkdir). */
static int
ramfs_is_dir_key(const char *key)
{
    if (key[0] == 0)
        return 1;
    for (int i = 0; i < RAMFS_MAX; i++)
        if (ramfs[i].used && !ramfs[i].unlinked &&
            strcmp(ramfs[i].name, key) == 0)
            return ramfs[i].is_dir;
    return ramfs_has_desc(key);
}

/* Ensure a ramfile's buffer holds at least `need` bytes, doubling as needed. */
static int
ramfs_grow(struct ramfile *rf, uint32_t need)
{
    if (need <= rf->cap)
        return 0;
    if (need > RAMFS_FILE_MAX)
        return -1;
    uint32_t ncap = rf->cap ? rf->cap : 256;
    while (ncap < need)
        ncap *= 2;
    if (ncap > RAMFS_FILE_MAX)
        ncap = RAMFS_FILE_MAX;
    uint8_t *nd = kmalloc(ncap);
    if (!nd)
        return -1;
    if (rf->len)
        memcpy(nd, rf->data, rf->len);
    if (rf->data)
        kfree(rf->data);
    rf->data = nd;
    rf->cap = ncap;
    return 0;
}

static long do_close(long fd);

/* Create a pipe: a reader fd in pfd[0] and a writer fd in pfd[1]. */
static long
do_pipe2(uint64_t upfd, int flags)
{
    int pidx = -1;
    for (int i = 0; i < LINUX_NPIPE; i++)
        if (!pipes[i].used) {
            pidx = i;
            break;
        }
    if (pidx < 0)
        return -LERR_NOMEM;

    int rfd = fd_alloc();
    if (rfd < 0)
        return -LERR_NOMEM;
    fds[rfd].used = 1;                   /* reserve so the writer gets a new slot */
    int wfd = fd_alloc();
    if (wfd < 0) {
        fds[rfd].used = 0;
        return -LERR_NOMEM;
    }

    uint8_t *ring = kmalloc(PIPE_CAP);   /* the ring lives only while the pipe does */
    if (!ring) {
        fds[rfd].used = 0;
        return -LERR_NOMEM;
    }

    memset(&pipes[pidx], 0, sizeof pipes[pidx]);
    pipes[pidx].used = 1;
    pipes[pidx].readers = 1;
    pipes[pidx].writers = 1;
    pipes[pidx].buf = ring;

    memset(&fds[rfd], 0, sizeof fds[rfd]);
    memset(&fds[wfd], 0, sizeof fds[wfd]);
    fds[rfd].used = fds[wfd].used = 1;
    fd_set_kind(&fds[rfd], FD_PIPE);
    fd_set_kind(&fds[wfd], FD_PIPE);
    fds[rfd].pidx = fds[wfd].pidx = pidx;
    fds[rfd].wr = 0;
    fds[wfd].wr = 1;
    fds[rfd].oflags = O_RDONLY;
    fds[wfd].oflags = O_WRONLY;

    fds[rfd].cloexec = fds[wfd].cloexec = (flags & O_CLOEXEC) ? 1 : 0;

    int pfd[2] = { rfd, wfd };
    if (copy_to_user(upfd, pfd, sizeof pfd) < 0) {
        do_close(rfd);
        do_close(wfd);
        return -LERR_FAULT;
    }
    return 0;
}

static long
pipe_read(struct lpipe *p, void *buf, unsigned long count)
{
    uint8_t *out = buf;
    unsigned long n = 0;

    while (n < count && p->count > 0) {
        out[n++] = p->buf[p->head];
        p->head = (p->head + 1) % PIPE_CAP;
        p->count--;
    }
    if (n > 0)
        lx_wake_chan(p);
    return (long)n;                     /* 0 when empty: no blocking here */
}

static long
pipe_write(struct lpipe *p, const void *buf, unsigned long count)
{
    const uint8_t *in = buf;
    unsigned long n = 0;

    while (n < count && p->count < PIPE_CAP) {
        uint32_t tail = (p->head + p->count) % PIPE_CAP;
        p->buf[tail] = in[n++];
        p->count++;
    }
    if (n > 0)
        lx_wake_chan(p);
    return (long)n;                     /* short write when the ring fills */
}

/* Strip leading slashes: bundle paths are relative to the 9P root, and musl
 * passes absolute paths. An empty result means the root itself. */
static const char *
bundle_path(const char *p)
{
    while (*p == '/')
        p++;
    return p;
}

/* Whether the descriptor was opened for this direction. Only the kinds a path
 * open produces carry an access mode; pipes check their own end, and sockets
 * and eventfds go both ways. */
static int
fd_mode_ok(const struct lfd *f, int writing)
{
    if (f->kind != FD_RAM && f->kind != FD_9P && f->kind != FD_DEV &&
        f->kind != FD_PROC)
        return 1;
    int acc = f->oflags & O_ACCMODE;
    return acc == O_RDWR || acc == (writing ? O_WRONLY : O_RDONLY);
}

static long eventfd_read(struct lfd *f, void *buf, unsigned long count);
static long eventfd_write(struct lfd *f, const void *buf, unsigned long count);

/* Whether fd still names the file *was described. A backend op may drop the
 * giant lock, and another thread may close or reuse the slot meanwhile. */
static int
fd_same(const struct lfd *f, const struct lfd *was)
{
    return f->used && f->kind == was->kind && f->of == was->of &&
           f->p9fid == was->p9fid && f->ridx == was->ridx;
}

static long pwrite_core(struct lfd *f, const void *buf, unsigned long count,
                        uint64_t off);

/* Move count bytes between user memory and a descriptor through a kernel buffer,
 * a chunk at a time: at *off when given, else through the backend ops (con_*,
 * pipe_*, ram_*, p9_*, dev_*, eventfd_*, sock_*, chosen by fd_set_kind). A
 * transfer that has moved something reports that, not a later error. */
static long
fd_write_user(struct lfd *f, uint64_t ubuf, unsigned long count,
              const uint64_t *off)
{
    if (count && !user_ok(ubuf, count))
        return -LERR_FAULT;
    char small[256];
    unsigned long cap = count < UBUF_MAX ? count : UBUF_MAX;
    char *k = cap <= sizeof small ? small : ubuf_get(cap);
    if (!k)
        return -LERR_NOMEM;
    struct lfd was = *f;
    unsigned long done = 0;
    long rc = 0;
    do {
        unsigned long want = count - done < cap ? count - done : cap;
        unsigned long have = want - arch_user_read(k, ubuf + done, want);
        if (have == 0 && want) {
            rc = -LERR_FAULT;
            break;
        }
        rc = off ? pwrite_core(f, k, have, *off + done) : f->ops->write(f, k, have);
        if (rc <= 0)
            break;
        done += (unsigned long)rc;
        if ((unsigned long)rc < want)
            break;
    } while (done < count && fd_same(f, &was));
    if (k != small)
        ubuf_put();
    return done ? (long)done : rc;
}

/* The mirror. A stream (pipe, socket, console, eventfd) is read once, since a
 * second read could block with data in hand; a file is read until it is short. */
static long
fd_read_user(struct lfd *f, uint64_t ubuf, unsigned long count,
             const uint64_t *off)
{
    if (count && !user_ok(ubuf, count))
        return -LERR_FAULT;
    /* Stop short of memory that cannot take the data, before a pipe or socket
     * has handed any over. */
    if (count && !(count = vr_span(ranges, ubuf, count, PROT_WRITE)))
        return -LERR_FAULT;
    char small[256];
    unsigned long cap = count < UBUF_MAX ? count : UBUF_MAX;
    char *k = cap <= sizeof small ? small : ubuf_get(cap);
    if (!k)
        return -LERR_NOMEM;
    int again = off || f->kind == FD_RAM || f->kind == FD_9P ||
                f->kind == FD_PROC || f->kind == FD_DEV;
    struct lfd was = *f;
    unsigned long done = 0;
    long rc = 0;
    do {
        unsigned long want = count - done < cap ? count - done : cap;
        rc = off ? pread_core(f, k, want, *off + done) : f->ops->read(f, k, want);
        if (rc <= 0)
            break;
        unsigned long left = arch_user_write(ubuf + done, k, (uint64_t)rc);
        done += (unsigned long)rc - left;
        if (left) {
            if (!off && was.of && fd_same(f, &was))
                was.of->pos -= left;    /* not delivered: leave it unread */
            rc = -LERR_FAULT;
            break;
        }
        if ((unsigned long)rc < want)
            break;
    } while (again && done < count && fd_same(f, &was));
    if (k != small)
        ubuf_put();
    return done ? (long)done : rc;
}

static long
do_write(long fd, uint64_t ubuf, unsigned long len)
{
    struct lfd *f = fd_get(fd);

    if (!f || !fd_mode_ok(f, 1))
        return -LERR_BADF;
    return fd_write_user(f, ubuf, len, NULL);
}

static long do_read(long fd, uint64_t ubuf, unsigned long count);

static long
do_readv(long fd, uint64_t uiov, long cnt)
{
    long total = 0;

    if (cnt < 0 || cnt > 1024)          /* UIO_MAXIOV */
        return -LERR_INVAL;
    for (long i = 0; i < cnt; i++) {
        struct iovec v;
        long n = copy_from_user(&v, uiov + (uint64_t)i * sizeof v, sizeof v);
        if (n == 0)
            n = do_read(fd, (uint64_t)(uintptr_t)v.base, v.len);
        if (n < 0)
            return total ? total : n;
        total += n;
        if ((unsigned long)n < v.len)
            break;
    }
    return total;
}

static long
do_writev(long fd, uint64_t uiov, long cnt)
{
    long total = 0;

    if (cnt < 0 || cnt > 1024)          /* UIO_MAXIOV */
        return -LERR_INVAL;
    for (long i = 0; i < cnt; i++) {
        struct iovec v;
        long n = copy_from_user(&v, uiov + (uint64_t)i * sizeof v, sizeof v);
        if (n == 0)
            n = do_write(fd, (uint64_t)(uintptr_t)v.base, v.len);
        if (n < 0)
            return total ? total : n;
        total += n;
        if ((unsigned long)n < v.len)
            break;
    }
    return total;
}

/* Bind a free fd to ramfile ri, positioned per O_APPEND. */
static long
open_ram(int ri, long flags)
{
    int fd = fd_alloc();
    if (fd < 0)
        return -LERR_NOMEM;
    struct ofile *of = ofile_alloc();
    if (!of)
        return -LERR_NOMEM;
    memset(&fds[fd], 0, sizeof fds[fd]);
    fds[fd].used = 1;
    fd_set_kind(&fds[fd], FD_RAM);
    fds[fd].ridx = ri;
    fds[fd].of = of;
    fds[fd].oflags = (int)(flags & (O_ACCMODE | O_APPEND));
    strlcpy(of->dpath, ramfs[ri].name, sizeof of->dpath);
    of->pos = (flags & O_APPEND) ? ramfs[ri].len : 0;
    ramfs[ri].nref++;
    return fd;
}

/* Record a directory's normalized key on its open-file description, for the
 * overlay phase of getdents. d9done starts set when there is no 9P side to
 * enumerate. */
static void
fd_set_dir(struct lfd *f, const char *key)
{
    size_t i = 0;
    while (key[i] && i < RAMFS_NAME - 1) {
        f->of->dpath[i] = key[i];
        i++;
    }
    f->of->dpath[i] = 0;
    f->of->d9done = f->p9fid ? 0 : 1;
    f->of->dov = 0;
}

/* Rewrite a *at (dirfd, path) pair into a path the do_* helpers can resolve.
 * An absolute path, or a relative one with dirfd AT_FDCWD, is returned
 * unchanged (the do_* helpers resolve it against the cwd). Otherwise the path
 * is taken relative to the directory already open on dirfd, built as an
 * absolute "/<dir key>/<path>" in buf. coreutils removes a tree this way: it
 * opens each directory and calls unlinkat(dirfd, "name"), never chdir. On a bad
 * dirfd *err is set and NULL returned. */
static const char *
at_path(long dirfd, const char *path, char *buf, size_t n, long *err)
{
    /* dirfd is a 32-bit int; a caller passing AT_FDCWD (-100) may set only the
     * low 32 bits, so sign-extend before comparing or looking it up. */
    dirfd = (long)(int)dirfd;
    *err = 0;
    if (!path || path[0] == '/' || dirfd == AT_FDCWD)
        return path;
    struct lfd *f = fd_get(dirfd);
    if (!f) {
        *err = -LERR_BADF;
        return NULL;
    }
    if (f->kind != FD_DIR || !f->of) {
        *err = -LERR_NOTDIR;
        return NULL;
    }
    size_t w = 0;
    buf[w++] = '/';
    for (const char *s = f->of->dpath; *s && w < n - 1; s++)
        buf[w++] = *s;
    if (w > 1 && w < n - 1)             /* a slash only when the key was nonempty */
        buf[w++] = '/';
    for (const char *s = path; *s && w < n - 1; s++)
        buf[w++] = *s;
    buf[w] = 0;
    return buf;
}

/* Open a file on a writable host mount over 9P: Topen an existing file (with
 * OTRUNC when asked), or Tcreate a new one in its parent directory. The fd is
 * is9w, so do_read/do_write go to the host, not the overlay. Returns the fd or
 * a negative errno. */
static long
open_9p_write(const char *key, long flags, long mode)
{
    /* Split key into its parent directory and leaf name. */
    char parent[RAMFS_NAME];
    size_t kl = strlen(key), cut = kl;
    while (cut > 0 && key[cut - 1] != '/')
        cut--;
    const char *leaf = key + cut;
    size_t plen = cut > 0 ? cut - 1 : 0;        /* drop the slash */
    memcpy(parent, key, plen);
    parent[plen] = '\0';
    if (leaf[0] == '\0')
        return -LERR_ISDIR;                     /* a trailing slash is not a file */

    int fd = fd_alloc();
    if (fd < 0)
        return -LERR_NOMEM;
    uint32_t p9fid = fid_alloc();
    if (p9fid == 0)
        return -LERR_NOMEM;

    uint64_t size = 0, ino = p9fid;
    uint32_t perm = 0;
    int exists = 0, isdir9 = 0;
    if (ns_walk(key, p9fid) == 0) {
        struct p9_stat st;
        if (p9_stat(p9fid, &st) == 0) {
            exists = 1;
            isdir9 = (st.qid.type & P9_QTDIR) != 0;
            size = st.length;
            ino = st.qid.path;
            perm = st.mode & 0777;
        }
    }

    if (exists && isdir9) {
        p9_clunk(p9fid);
        fid_release(p9fid);
        return -LERR_ISDIR;
    }
    if (exists) {
        if (flags & O_EXCL) {
            p9_clunk(p9fid);
            fid_release(p9fid);
            return -LERR_EXIST;
        }
        uint32_t mode = P9_O_RDWR | ((flags & O_TRUNC) ? P9_O_TRUNC : 0u);
        if (p9_open_mode(p9fid, mode) != 0) {
            p9_clunk(p9fid);
            fid_release(p9fid);
            return -LERR_ACCES;
        }
        if (flags & O_TRUNC)
            size = 0;
    } else {
        if (!(flags & O_CREAT)) {
            p9_clunk(p9fid);
            fid_release(p9fid);
            return -LERR_NOENT;
        }
        /* The failed walk left p9fid unallocated server-side, so reuse it to
         * walk the parent directory, then create the leaf (Tcreate leaves the
         * fid on the new file, open for writing). */
        if (ns_walk(parent, p9fid) != 0) {
            p9_clunk(p9fid);
            fid_release(p9fid);
            return -LERR_NOENT;
        }
        /* Honor the caller's mode (masked to permission bits) so an executable
         * created here, which the linker opens 0777, keeps its execute bits on
         * the host. */
        perm = (uint32_t)mode & 0777 & ~lproc_cur->sh->umask;
        if (p9_create(p9fid, leaf, perm) != 0) {
            p9_clunk(p9fid);
            fid_release(p9fid);
            return -LERR_ACCES;
        }
        size = 0;
    }

    struct ofile *of = ofile_alloc();
    if (!of) {
        p9_clunk(p9fid);
        fid_release(p9fid);
        return -LERR_NOMEM;
    }
    memset(&fds[fd], 0, sizeof fds[fd]);
    fds[fd].used = 1;
    fd_set_kind(&fds[fd], FD_9P);
    fds[fd].is9w = 1;
    fds[fd].mode = perm;
    fds[fd].p9fid = p9fid;
    fds[fd].of = of;
    fds[fd].size = size;
    fds[fd].ino = ino;
    fds[fd].oflags = (int)(flags & (O_ACCMODE | O_APPEND));
    strlcpy(of->dpath, key, sizeof of->dpath);
    of->pos = (flags & O_APPEND) ? size : 0;
    gfidref[p9fid - LINUX_FID_BASE] = 1;
    return fd;
}

/* Create a directory on a writable host mount over 9P: walk its parent and
 * Tcreate the leaf with the directory bit. Returns 0 or a negative errno. */
static long
create_9p_dir(const char *key, uint32_t mode)
{
    char parent[RAMFS_NAME];
    size_t kl = strlen(key), cut = kl;
    while (cut > 0 && key[cut - 1] != '/')
        cut--;
    const char *leaf = key + cut;
    size_t plen = cut > 0 ? cut - 1 : 0;
    memcpy(parent, key, plen);
    parent[plen] = '\0';
    if (leaf[0] == '\0')
        return -LERR_EXIST;

    uint32_t fid = fid_alloc();
    if (fid == 0)
        return -LERR_NOMEM;
    if (ns_walk(parent, fid) != 0) {
        p9_clunk(fid);
        fid_release(fid);
        return -LERR_NOENT;
    }
    if (p9_mkdir(fid, leaf, mode & 0777) != 0) {
        p9_clunk(fid);
        fid_release(fid);
        return -LERR_ACCES;
    }
    p9_clunk(fid);
    fid_release(fid);
    return 0;
}

/* Remove a file or empty directory on a writable host mount over 9P. The key is
 * already normalized and known to be under a writable mount. Tremove clunks the
 * fid on the server, so no clunk follows. A build removes its own intermediate
 * files (gyp drops each .o.d.raw after folding it into the .o.d), and those live
 * on the host mount, not the overlay, so the overlay remove path cannot reach
 * them. */
static long
remove_9p(const char *key)
{
    uint32_t fid = fid_alloc();
    if (fid == 0)
        return -LERR_NOMEM;
    if (ns_walk(key, fid) != 0) {
        p9_clunk(fid);
        fid_release(fid);
        return -LERR_NOENT;
    }
    dirc_gen++;
    long rc = p9_remove(fid) == 0 ? 0 : -LERR_ACCES;   /* Tremove clunks */
    fid_release(fid);
    return rc;
}

/* Split a normalized key into its parent directory and leaf name. parent is
 * written to buf (the root maps to ""); the returned pointer is the leaf within
 * key. */
static const char *
split_parent(const char *key, char *buf, size_t cap)
{
    size_t kl = strlen(key), cut = kl;
    while (cut > 0 && key[cut - 1] != '/')
        cut--;
    size_t plen = cut > 0 ? cut - 1 : 0;
    if (plen >= cap)
        plen = cap - 1;
    memcpy(buf, key, plen);
    buf[plen] = '\0';
    return key + cut;
}

/* Rename a file on a writable host mount over 9P: walk both parent directories
 * and issue Trename. Both keys are normalized and known to be under a writable
 * mount. A build writes most files as a temp then renames it into place (conf
 * writes .config this way), and those live on the host mount, not the overlay,
 * so the overlay rename path cannot reach them. */
static long
rename_9p(const char *oldkey, const char *newkey)
{
    char oparent[RAMFS_NAME], nparent[RAMFS_NAME];
    const char *oleaf = split_parent(oldkey, oparent, sizeof oparent);
    const char *nleaf = split_parent(newkey, nparent, sizeof nparent);
    if (oleaf[0] == '\0' || nleaf[0] == '\0')
        return -LERR_INVAL;

    uint32_t of = fid_alloc();
    if (of == 0)
        return -LERR_NOMEM;
    if (ns_walk(oparent, of) != 0) {     /* ns_walk releases the fid on failure */
        p9_clunk(of);
        fid_release(of);
        return -LERR_NOENT;
    }
    uint32_t nf = fid_alloc();
    if (nf == 0) {
        p9_clunk(of);
        fid_release(of);
        return -LERR_NOMEM;
    }
    if (ns_walk(nparent, nf) != 0) {
        p9_clunk(of);
        fid_release(of);
        p9_clunk(nf);
        fid_release(nf);
        return -LERR_NOENT;
    }
    long rc = p9_rename(of, nf, oleaf, nleaf) == 0 ? 0 : -LERR_XDEV;
    dirc_gen++;
    p9_clunk(of);
    fid_release(of);
    p9_clunk(nf);
    fid_release(nf);
    return rc;
}

/* Walk key's 9P entry into fid without following a symlink in the last place.
 * Returns 0 with the fid held, or -1 with it released. */
static int
lwalk_9p(const char *key, uint32_t fid)
{
    return ns_lwalk(key, fid);
}

/* Stat key's 9P entry, following a final symlink or not. Returns 0 or -1. The
 * overlay, /dev, and socket names are the caller's to check first. */
static int
stat_9p(const char *key, int follow, struct p9_stat *st)
{
    uint32_t fid = fid_alloc();          /* reserved pool fid: concurrent stats
                                          * must not share a scratch fid now
                                          * that transfers drop the giant lock */
    if (fid == 0)
        return -1;

    int rc = -1;
    if ((follow ? ns_walk(key, fid) : lwalk_9p(key, fid)) == 0)
        rc = p9_stat(fid, st);
    p9_clunk(fid);
    fid_release(fid);
    return rc;
}

static long
do_open(const char *path, long flags, long mode)
{
    char key[RAMFS_NAME];
    resolve_path(path, key, sizeof key);
    devfd_to_proc(key, sizeof key);
    if (!(flags & O_NOFOLLOW)) {
        int prc = proc_resolve_links(key, sizeof key, 1);
        if (prc < 0)
            return prc;
        int sr = walk_key(key, sizeof key, 1, 0);
        if (sr < 0)
            return sr;
    } else {
        int prc = proc_resolve_links(key, sizeof key, 0);
        if (prc < 0)
            return prc;
    }
    int writing = (flags & (O_WRONLY | O_RDWR)) != 0;

    /* Synthetic /proc filesystem: served from the guest, never the overlay or 9P. */
    if (proc_is_key(key)) {
        if ((flags & O_NOFOLLOW) && proc_stat_leaf(key, NULL, NULL, 0) == PROC_LNK)
            return -LERR_LOOP;
        return open_proc(key, flags);
    }

    /* A /dev character device is served from the guest, never the overlay or a
     * mount, so it must be caught before either path. */
    int dk = dev_lookup(key);
    if (dk)
        return open_dev(dk, flags);
    int isdevdir = dev_is_dir(key);

    int sr = may_search_path(key, 0);
    if (sr < 0)
        return sr;

    int want = 0;
    int acc = (int)(flags & O_ACCMODE);
    if (acc == O_RDONLY || acc == O_RDWR)
        want |= ACC_R;
    if (acc == O_WRONLY || acc == O_RDWR || (flags & O_TRUNC))
        want |= ACC_W;

    /* A write or create under a writable host mount goes to the host over 9P,
     * not to the in-RAM overlay, so build output lands on the host filesystem. */
    if ((writing || (flags & O_CREAT)) && under_rw_mount(key)) {
        struct p9_stat st;
        if (stat_9p(key, !(flags & O_NOFOLLOW), &st) == 0) {
            if (!may_access(st.uid, st.gid, st.mode,
                            (st.qid.type & P9_QTDIR) != 0, want, 0))
                return -LERR_ACCES;
        } else if (flags & O_CREAT) {
            int pr = may_parent_write(key, NULL, NULL);
            if (pr < 0)
                return pr;
        }
        return open_9p_write(key, flags, mode);
    }

    int ri = ramfs_find(key);               /* overlay entry (file or dir) */
    int is_ovl_dir = (ri >= 0 && ramfs[ri].is_dir);

    /* A special file in the image, checked before the write path so that writing
     * to a device reaches the device rather than an overlay file over it. */
    if (ri < 0 && (writing || (flags & (O_CREAT | O_NOFOLLOW)))) {
        struct p9_stat st;
        if (stat_9p(key, !(flags & O_NOFOLLOW), &st) == 0 && st.ftype) {
            if ((flags & O_CREAT) && (flags & O_EXCL))
                return -LERR_EXIST;
            if (st.ftype == P9_FT_LNK)
                return -LERR_LOOP;
            return open_special(&st, flags);
        }
    }

    /* Writing or creating a plain file lands in the writable overlay. */
    if (writing || (flags & O_CREAT)) {
        if (is_ovl_dir || (ri < 0 && ramfs_is_dir_key(key)))
            return -LERR_ISDIR;
        /* O_EXCL demands the create make a new file. When the name already
         * exists in the overlay, fail with EEXIST so a caller like mkstemp
         * retries with a fresh name instead of aliasing an existing entry. */
        if (ri >= 0 && (flags & O_CREAT) && (flags & O_EXCL))
            return -LERR_EXIST;
        if (ri < 0) {
            /* An existing bundle file is shadowed by an overlay file that
             * keeps its owner and mode; only a new name needs a writable
             * directory. */
            struct p9_stat st;
            int have = stat_9p(key, 1, &st) == 0;
            if (have) {
                if ((flags & O_CREAT) && (flags & O_EXCL))
                    return -LERR_EXIST;
                if (!may_access(st.uid, st.gid, st.mode, 0, want, 0))
                    return -LERR_ACCES;
            }
            if (!(flags & O_CREAT))
                return have ? -LERR_ROFS : -LERR_NOENT;
            int pr = have ? 0 : may_parent_write(key, NULL, NULL);
            if (pr < 0)
                return pr;
            ri = ramfs_create(key, 0);
            if (ri < 0)
                return -LERR_NOMEM;
            ramfs[ri].mode = (uint32_t)mode & 07777 & ~lproc_cur->sh->umask;
            if (have) {
                ramfs[ri].mode = st.mode & 07777;
                ramfs[ri].uid = st.uid;
                ramfs[ri].gid = st.gid;
            }
        } else {
            if (!may_access(ramfs[ri].uid, ramfs[ri].gid, ramfs[ri].mode, 0,
                            want, 0))
                return -LERR_ACCES;
        }
        if (flags & O_TRUNC)
            ramfs[ri].len = 0;
        return open_ram(ri, flags);
    }

    /* Read-only: an overlay file shadows the bundle. */
    if (ri >= 0 && !ramfs[ri].is_dir) {
        if (!may_access(ramfs[ri].uid, ramfs[ri].gid, ramfs[ri].mode, 0,
                        want, 0))
            return -LERR_ACCES;
        return open_ram(ri, flags);
    }

    /* A directory, or a bundle/host file. Probe the 9P side. */
    int fd = fd_alloc();
    if (fd < 0)
        return -LERR_NOMEM;
    uint32_t p9fid = fid_alloc();
    if (p9fid == 0)
        return -LERR_NOMEM;

    int have9 = 0, isdir9 = 0;
    uint32_t mode9 = 0, uid9 = 0, gid9 = 0;
    uint64_t size = 0, ino = p9fid;
    if (ns_walk(key, p9fid) == 0) {
        struct p9_stat st;
        if (p9_stat(p9fid, &st) == 0) {
            if (st.ftype) {
                p9_clunk(p9fid);
                fid_release(p9fid);
                return open_special(&st, flags);
            }
            have9 = 1;
            mode9 = st.mode & 07777;
            uid9 = st.uid;
            gid9 = st.gid;
            isdir9 = (st.qid.type & P9_QTDIR) != 0;
            size = st.length;
            ino = st.qid.path;
            if (!may_access(st.uid, st.gid, mode9, isdir9, want, 0)) {
                p9_clunk(p9fid);
                fid_release(p9fid);
                return -LERR_ACCES;
            }
        }
    }
    if (!have9 && is_ovl_dir) {
        if (!may_access(ramfs[ri].uid, ramfs[ri].gid, ramfs[ri].mode, 1,
                        want, 0)) {
            p9_clunk(p9fid);
            fid_release(p9fid);
            return -LERR_ACCES;
        }
    }
    int isdir = is_ovl_dir || ramfs_is_dir_key(key) || (have9 && isdir9)
                || isdevdir;

    if (!isdir && !have9) {
        p9_clunk(p9fid);
        fid_release(p9fid);
        return -LERR_NOENT;
    }
    if ((flags & O_DIRECTORY) && !isdir) {
        p9_clunk(p9fid);
        fid_release(p9fid);
        return -LERR_NOTDIR;
    }

    struct ofile *of = ofile_alloc();
    if (!of) {
        p9_clunk(p9fid);
        fid_release(p9fid);
        return -LERR_NOMEM;
    }
    memset(&fds[fd], 0, sizeof fds[fd]);
    fds[fd].used = 1;
    fd_set_kind(&fds[fd], isdir ? FD_DIR : FD_9P);
    fds[fd].mode = mode9;
    fds[fd].uid = uid9;
    fds[fd].gid = gid9;
    fds[fd].size = size;
    fds[fd].ino = ino;
    fds[fd].of = of;
    fds[fd].oflags = (int)(flags & (O_ACCMODE | O_APPEND));
    /* Keep a 9P fid open when there is a 9P file to read, or a 9P directory to
     * enumerate; an overlay-only directory needs none. */
    if (have9 && (!isdir || isdir9)) {
        if (p9_open(p9fid) != 0) {
            p9_clunk(p9fid);
            fid_release(p9fid);
            fds[fd].used = 0;
            ofile_unref(of);
            return -LERR_ACCES;
        }
        if (!isdir && under_imm_mount(key))
            p9_fid_set_immutable(p9fid);
        fds[fd].p9fid = p9fid;
        gfidref[p9fid - LINUX_FID_BASE] = 1;
    } else {
        p9_clunk(p9fid);
        fid_release(p9fid);
    }
    if (isdir)
        fd_set_dir(&fds[fd], key);
    else
        strlcpy(of->dpath, key, sizeof of->dpath);
    return fd;
}

/* poll(2) event bits. POLLHUP, POLLERR, and POLLNVAL are output only: poll
 * reports them in revents whether or not the caller asked for them. */
#define POLLIN   0x001
#define POLLPRI  0x002
#define POLLOUT  0x004
#define POLLERR  0x008
#define POLLHUP  0x010
#define POLLNVAL 0x020

struct pollfd {
    int   fd;
    short events;
    short revents;
};

/* The readiness of one descriptor for poll. A read or write that would not
 * block counts as ready. The only descriptor that can block is a pipe: its
 * read end is readable once it holds data or every writer has closed (EOF, a
 * read that returns 0), and its write end is writable while the ring has room.
 * The console, ram files, 9P files, and directories never block, so they are
 * always ready for whichever direction the caller asked about. */
static short
poll_ready(struct lfd *f, short events)
{
    if (!f)
        return POLLNVAL;
    return f->ops->poll(f, events);
}

/* poll(fds, nfds, timeout_ms). Cooperative: scan the set, and if nothing is
 * ready yet drop the giant lock and yield so a writer or child can make a pipe
 * ready, then rescan. timeout 0 is a non-blocking single scan; a negative
 * timeout waits indefinitely; a positive timeout is bounded with the cycle
 * counter (about 1 GHz, the same rough clock the time syscalls use), since
 * there is no real timer. Returns the number of ready descriptors, 0 on
 * timeout. */
static long
do_poll(uint64_t ufds, uint64_t nfds, long timeout_ms)
{
    if (nfds > 1024)
        return -LERR_INVAL;             /* far past anything the guest needs */
    struct pollfd *pf = NULL;
    uint64_t sz = nfds * sizeof *pf;
    if (nfds) {
        pf = kmalloc(sz);
        if (!pf)
            return -LERR_NOMEM;
        if (copy_from_user(pf, ufds, sz) < 0) {
            kfree(pf);
            return -LERR_FAULT;
        }
    }

    uint64_t deadline = 0;
    if (timeout_ms > 0)
        deadline = guest_mono_ns() + (uint64_t)timeout_ms * 1000000ULL;

    long ready;
    int interrupted = 0;
    for (;;) {
        ready = 0;
        for (uint64_t i = 0; i < nfds; i++) {
            pf[i].revents = 0;
            if (pf[i].fd < 0)
                continue;               /* a negative fd is skipped, revents 0 */
            short re = poll_ready(fd_get(pf[i].fd), pf[i].events);
            if (re) {
                pf[i].revents = re;
                ready++;
            }
        }
        if (ready > 0 || timeout_ms == 0)
            break;
        if (timeout_ms > 0 && guest_mono_ns() >= deadline)
            break;                      /* timed out with nothing ready */
        lx_poll_wait(timeout_ms);       /* block until a descriptor or timer wakes us */
        signal_killpoint();             /* a fatal signal unblocks and terminates */
        if (signal_deliverable()) {     /* a caught signal: run its handler */
            interrupted = 1;
            break;
        }
    }

    if (nfds) {
        copy_to_user(ufds, pf, sz);     /* write back revents */
        kfree(pf);
    }
    return interrupted ? -LERR_RESTARTSYS : ready;
}

/* ppoll(fds, nfds, tmo_p, sigmask, sigsetsize): poll with a timespec timeout and
 * an optional signal mask applied for the wait. AArch64 has no poll or pause
 * syscall, so musl routes both poll() and pause() (ppoll with no fds) through
 * here. The timeout is a timespec by pointer, or NULL to wait indefinitely. */
static long
do_ppoll(uint64_t ufds, uint64_t nfds, uint64_t tmo_ptr, uint64_t sigmask_ptr)
{
    long timeout_ms = -1;               /* NULL timespec: wait indefinitely */
    if (tmo_ptr) {
        uint64_t ts[2];                 /* tv_sec, tv_nsec */
        long e = copy_from_user(ts, tmo_ptr, sizeof ts);
        if (e < 0)
            return e;
        if (ts[1] >= 1000000000ULL)
            return -LERR_INVAL;
        /* Round the nanoseconds up to a whole millisecond so a sub-millisecond
         * timeout still polls at least once rather than returning at once. */
        timeout_ms = (long)(ts[0] * 1000ULL + (ts[1] + 999999ULL) / 1000000ULL);
    }

    /* Apply the caller's signal mask for the wait so a signal it unblocks can
     * interrupt the poll, then restore it before returning, so a delivered
     * handler runs under the thread's original mask. The atomic pselect-style
     * guarantee for a signal unblocked only by this temporary mask is not
     * modelled; the common callers (a NULL mask, as in pause and plain poll)
     * do not need it. */
    uint64_t saved = lproc_cur->sig_blocked;
    int swapped = 0;
    if (sigmask_ptr) {
        uint64_t m;
        long e = copy_from_user(&m, sigmask_ptr, sizeof m);
        if (e < 0)
            return e;
        lproc_cur->sig_blocked = m;
        swapped = 1;
    }

    long r = do_poll(ufds, nfds, timeout_ms);

    if (swapped)
        lproc_cur->sig_blocked = saved;
    return r;
}

/* select/pselect6 over the poll readiness machinery. nfds is the highest file
 * descriptor to examine plus one; readfds, writefds, and exceptfds are bitmaps
 * by pointer, each NULL to ignore that set. The three sets are rewritten in
 * place to the descriptors that are ready and the count of ready (descriptor,
 * set) pairs is returned. timeout_ms is <0 to wait indefinitely, 0 to test once
 * and return, or a positive bound. The cooperative wait mirrors do_poll. */
#define SELECT_MAXFD 1024

static long
do_select(int nfds, uint64_t rp, uint64_t wp, uint64_t ep, long timeout_ms)
{
    if (nfds < 0 || nfds > SELECT_MAXFD)
        return -LERR_INVAL;
    size_t words = ((size_t)nfds + 63) / 64;
    size_t bytes = words * sizeof(uint64_t);
    uint64_t rfds[SELECT_MAXFD / 64];
    uint64_t wfds[SELECT_MAXFD / 64];
    uint64_t efds[SELECT_MAXFD / 64];
    memset(rfds, 0, sizeof rfds);
    memset(wfds, 0, sizeof wfds);
    memset(efds, 0, sizeof efds);
    if (rp && copy_from_user(rfds, rp, bytes) < 0)
        return -LERR_FAULT;
    if (wp && copy_from_user(wfds, wp, bytes) < 0)
        return -LERR_FAULT;
    if (ep && copy_from_user(efds, ep, bytes) < 0)
        return -LERR_FAULT;

    /* One pollfd per descriptor requested in any set. */
    struct pollfd *pf = kmalloc((size_t)nfds * sizeof *pf + 1);
    if (!pf)
        return -LERR_NOMEM;
    int npf = 0;
    for (int fd = 0; fd < nfds; fd++) {
        short ev = 0;
        if (rp && ((rfds[fd / 64] >> (fd & 63)) & 1))
            ev |= POLLIN;
        if (wp && ((wfds[fd / 64] >> (fd & 63)) & 1))
            ev |= POLLOUT;
        if (ep && ((efds[fd / 64] >> (fd & 63)) & 1))
            ev |= POLLPRI;
        if (!ev)
            continue;
        pf[npf].fd = fd;
        pf[npf].events = ev;
        pf[npf].revents = 0;
        npf++;
    }

    uint64_t deadline = 0;
    if (timeout_ms > 0)
        deadline = guest_mono_ns() + (uint64_t)timeout_ms * 1000000ULL;
    long ready;
    int interrupted = 0;
    for (;;) {
        ready = 0;
        for (int i = 0; i < npf; i++) {
            pf[i].revents = poll_ready(fd_get(pf[i].fd), pf[i].events);
            if (pf[i].revents)
                ready++;
        }
        if (ready > 0 || timeout_ms == 0)
            break;
        if (timeout_ms > 0 && guest_mono_ns() >= deadline)
            break;
        lx_poll_wait(timeout_ms);       /* block until a descriptor or timer wakes us */
        signal_killpoint();
        if (signal_deliverable()) {     /* a caught signal interrupts the wait */
            interrupted = 1;
            break;
        }
    }
    if (interrupted) {
        kfree(pf);
        return -LERR_RESTARTSYS;
    }

    /* Rewrite the sets to the ready descriptors. A descriptor ready for both
     * reading and writing counts in each set, as select specifies. The
     * readable condition includes a hangup or error, the writable condition an
     * error, matching how select reports a half-closed or failed descriptor. */
    memset(rfds, 0, sizeof rfds);
    memset(wfds, 0, sizeof wfds);
    memset(efds, 0, sizeof efds);
    long count = 0;
    for (int i = 0; i < npf; i++) {
        int fd = pf[i].fd;
        short re = pf[i].revents;
        if (rp && (re & (POLLIN | POLLHUP | POLLERR))) {
            rfds[fd / 64] |= 1ULL << (fd & 63);
            count++;
        }
        if (wp && (re & (POLLOUT | POLLERR))) {
            wfds[fd / 64] |= 1ULL << (fd & 63);
            count++;
        }
        if (ep && (re & POLLPRI)) {
            efds[fd / 64] |= 1ULL << (fd & 63);
            count++;
        }
    }
    kfree(pf);
    if (rp)
        copy_to_user(rp, rfds, bytes);
    if (wp)
        copy_to_user(wp, wfds, bytes);
    if (ep)
        copy_to_user(ep, efds, bytes);
    return count;
}

/* pselect6(nfds, r, w, e, timeout_ts, sigmask6). The timeout is a timespec by
 * pointer (NULL to wait forever) and is not updated on return, as Linux
 * specifies. sigmask6, when non-NULL, points at { const sigset_t *ss; size_t }:
 * ss is applied for the wait so a signal it unblocks interrupts the call, the
 * same temporary-mask handling as do_ppoll (the atomic guarantee is not
 * modelled). GNU make's -j jobserver waits on its pipe here, unblocking SIGCHLD
 * through ss so a child's exit breaks the wait. */
static long
do_pselect6(int nfds, uint64_t rp, uint64_t wp, uint64_t ep,
            uint64_t tsp, uint64_t sigmask6)
{
    long timeout_ms = -1;
    if (tsp) {
        uint64_t ts[2];                 /* tv_sec, tv_nsec */
        long e = copy_from_user(ts, tsp, sizeof ts);
        if (e < 0)
            return e;
        if (ts[1] >= 1000000000ULL)
            return -LERR_INVAL;
        timeout_ms = (long)(ts[0] * 1000ULL + (ts[1] + 999999ULL) / 1000000ULL);
    }

    uint64_t saved = lproc_cur->sig_blocked;
    int swapped = 0;
    if (sigmask6) {
        uint64_t head[2];               /* { ss pointer, ss length } */
        if (copy_from_user(head, sigmask6, sizeof head) < 0)
            return -LERR_FAULT;
        if (head[0]) {
            uint64_t m;
            if (copy_from_user(&m, head[0], sizeof m) < 0)
                return -LERR_FAULT;
            lproc_cur->sig_blocked = m;
            swapped = 1;
        }
    }

    long r = do_select(nfds, rp, wp, ep, timeout_ms);

    if (swapped)
        lproc_cur->sig_blocked = saved;
    return r;
}

/* select(nfds, r, w, e, timeout_tv): the legacy x86-64 call, timeout by a
 * timeval pointer (NULL to wait forever). Linux rewrites the timeval with the
 * time left; that update is not modelled, since the common callers pass NULL or
 * do not read it back. */
static long
do_select_tv(int nfds, uint64_t rp, uint64_t wp, uint64_t ep, uint64_t tvp)
{
    long timeout_ms = -1;
    if (tvp) {
        uint64_t tv[2];                 /* tv_sec, tv_usec */
        if (copy_from_user(tv, tvp, sizeof tv) < 0)
            return -LERR_FAULT;
        timeout_ms = (long)(tv[0] * 1000ULL + (tv[1] + 999ULL) / 1000ULL);
    }
    return do_select(nfds, rp, wp, ep, timeout_ms);
}

/* epoll. The event bits below the output-only ones match the poll bits exactly
 * (EPOLLIN==POLLIN, EPOLLOUT==POLLOUT, ...), so epoll readiness reuses
 * poll_ready. EPOLLET (edge-triggered) is accepted but treated as level, which
 * is correct but may wake more often than a strict edge; EPOLLONESHOT disables
 * an entry after one report until a later EPOLL_CTL_MOD re-arms it. On x86-64
 * struct epoll_event is packed (12 bytes); on aarch64 it is naturally aligned
 * (16 bytes), so the layout is selected by arch. */
#define EPOLLONESHOT 0x40000000u
#define EPOLLET      0x80000000u
#define EPOLL_CTL_ADD 1
#define EPOLL_CTL_DEL 2
#define EPOLL_CTL_MOD 3
#define EPOLL_CLOEXEC 02000000          /* == O_CLOEXEC */

#if defined(__x86_64__)
struct epoll_event {
    uint32_t events;
    uint64_t data;
} __attribute__((packed));
#else
struct epoll_event {
    uint32_t events;
    uint32_t _pad;
    uint64_t data;
};
#endif

static long
do_epoll_create1(long flags)
{
    int ei = -1;
    for (int i = 0; i < EPOLL_MAX; i++)
        if (!epolls[i].used) {
            ei = i;
            break;
        }
    if (ei < 0)
        return -LERR_NOMEM;             /* EMFILE-ish: no instance free */
    int fd = fd_alloc();
    if (fd < 0)
        return -LERR_NOMEM;
    struct epoll *ep = &epolls[ei];
    memset(ep, 0, sizeof *ep);
    ep->used = 1;
    ep->nref = 1;
    memset(&fds[fd], 0, sizeof fds[fd]);
    fds[fd].used = 1;
    fd_set_kind(&fds[fd], FD_EPOLL);
    fds[fd].epidx = ei;
    fds[fd].cloexec = (flags & EPOLL_CLOEXEC) ? 1 : 0;
    return fd;
}

/* Find the interest entry for a watched fd, or NULL. */
static struct epitem *
ep_find(struct epoll *ep, int fd)
{
    for (int i = 0; i < EPOLL_NINT; i++)
        if (ep->items[i].used && ep->items[i].fd == fd)
            return &ep->items[i];
    return NULL;
}

static long
do_epoll_ctl(long epfd, long op, long fd, uint64_t uev)
{
    struct lfd *ef = fd_get(epfd);
    if (!ef || ef->kind != FD_EPOLL)
        return -LERR_BADF;
    if (!fd_get(fd))
        return -LERR_BADF;              /* the watched fd must be open */
    if (fd == epfd)
        return -LERR_INVAL;             /* an epoll cannot watch itself here */
    struct epoll *ep = &epolls[ef->epidx];

    struct epoll_event ev;
    if (op == EPOLL_CTL_ADD || op == EPOLL_CTL_MOD) {
        if (!uev)
            return -LERR_FAULT;
        if (copy_from_user(&ev, uev, sizeof ev) < 0)
            return -LERR_FAULT;
    }

    struct epitem *it = ep_find(ep, (int)fd);
    switch (op) {
    case EPOLL_CTL_ADD:
        if (it)
            return -LERR_EXIST;
        for (int i = 0; i < EPOLL_NINT; i++)
            if (!ep->items[i].used) {
                ep->items[i].used = 1;
                ep->items[i].fd = (int)fd;
                ep->items[i].armed = 1;
                ep->items[i].events = ev.events;
                ep->items[i].data = ev.data;
                return 0;
            }
        return -LERR_NOMEM;             /* interest list full */
    case EPOLL_CTL_MOD:
        if (!it)
            return -LERR_NOENT;
        it->events = ev.events;
        it->data = ev.data;
        it->armed = 1;                  /* a MOD re-arms a ONESHOT entry */
        return 0;
    case EPOLL_CTL_DEL:
        if (!it)
            return -LERR_NOENT;
        it->used = 0;
        return 0;
    default:
        return -LERR_INVAL;
    }
}

/* One scan of an epoll's interest list into the caller's event array. Returns
 * the number of ready descriptors written (at most maxevents). A closed watched
 * fd reports EPOLLHUP|EPOLLERR, as Linux does, rather than being skipped. */
static int
ep_scan(struct epoll *ep, struct epoll_event *out, int maxevents)
{
    int n = 0;
    for (int i = 0; i < EPOLL_NINT && n < maxevents; i++) {
        struct epitem *it = &ep->items[i];
        if (!it->used || !it->armed)
            continue;
        struct lfd *f = fd_get(it->fd);
        short want = (short)(it->events & (POLLIN | POLLPRI | POLLOUT));
        short re;
        if (!f)
            re = POLLHUP | POLLERR;     /* the watched fd was closed */
        else
            re = poll_ready(f, want);
        if (!re)
            continue;
        out[n].events = (uint32_t)(re & 0xffff);
        out[n].data = it->data;
        n++;
        if (it->events & EPOLLONESHOT)
            it->armed = 0;              /* disabled until a later MOD re-arms */
    }
    return n;
}

static long
do_epoll_wait(long epfd, uint64_t uevents, long maxevents, long timeout_ms)
{
    struct lfd *ef = fd_get(epfd);
    if (!ef || ef->kind != FD_EPOLL)
        return -LERR_BADF;
    if (maxevents <= 0)
        return -LERR_INVAL;
    if (maxevents > EPOLL_NINT)
        maxevents = EPOLL_NINT;
    struct epoll *ep = &epolls[ef->epidx];

    /* The output buffer is kmalloc'd, not on the stack: this runs atop the giant
     * -O0 syscall-dispatch frame, and a kilobytes-wide array here could overflow
     * the syscall kstack under a preemption interrupt. */
    uint64_t sz = (uint64_t)maxevents * sizeof(struct epoll_event);
    struct epoll_event *evs = kmalloc(sz);
    if (!evs)
        return -LERR_NOMEM;
    memset(evs, 0, sz);                 /* zero the aarch64 pad as the kernel does */

    uint64_t deadline = 0;
    if (timeout_ms > 0)
        deadline = guest_mono_ns() + (uint64_t)timeout_ms * 1000000ULL;

    int interrupted = 0;
    int n;
    for (;;) {
        n = ep_scan(ep, evs, (int)maxevents);
        if (n > 0 || timeout_ms == 0)
            break;
        if (timeout_ms > 0 && guest_mono_ns() >= deadline)
            break;                      /* timed out with nothing ready */
        lx_poll_wait(timeout_ms);       /* block until a descriptor or timer wakes us */
        signal_killpoint();
        if (signal_deliverable()) {
            interrupted = 1;
            break;
        }
    }
    long rc = n;
    if (interrupted)
        rc = -LERR_RESTARTSYS;
    else if (n > 0 && copy_to_user(uevents, evs, (uint64_t)n * sizeof evs[0]) < 0)
        rc = -LERR_FAULT;
    kfree(evs);
    return rc;
}

/* Advisory whole-file locks (flock). Keyed by the normalized path's FNV-1a
 * hash and owned by the open file description (struct ofile *), so dups and
 * forks share one lock and closing the last fd drops it. */
#define FLOCK_MAX 64
struct flock_ent {
    struct ofile *of;
    uint64_t      key;
    int           mode;                 /* 1=LOCK_SH, 2=LOCK_EX */
};
static struct flock_ent flocks[FLOCK_MAX];
static int flock_wait_chan;

static uint64_t
flock_hash(const char *s)
{
    uint64_t h = 14695981039346656037ULL;
    while (*s) {
        h ^= (unsigned char)*s++;
        h *= 1099511628211ULL;
    }
    return h ? h : 1;
}

static void
flock_release(struct ofile *of)
{
    int woke = 0;
    for (int i = 0; i < FLOCK_MAX; i++)
        if (flocks[i].of == of) {
            flocks[i].of = NULL;
            flocks[i].mode = 0;
            woke = 1;
        }
    if (woke)
        lx_wake_chan(&flock_wait_chan);
}

static long
do_flock(long fd, int op)
{
    enum { LOCK_SH = 1, LOCK_EX = 2, LOCK_NB = 4, LOCK_UN = 8 };
    struct lfd *f = fd_get(fd);
    if (!f || !f->of)
        return -LERR_BADF;
    int cmd = op & ~LOCK_NB;
    if (cmd != LOCK_SH && cmd != LOCK_EX && cmd != LOCK_UN)
        return -LERR_INVAL;
    if (cmd == LOCK_UN) {
        flock_release(f->of);
        return 0;
    }
    const char *path = f->of->dpath;
    if (f->kind == FD_RAM)
        path = ramfs[f->ridx].name;
    uint64_t key = path[0] ? flock_hash(path) : (uint64_t)f->p9fid + 2;

    for (;;) {
        int conflict = 0, mine = -1, free_i = -1;
        for (int i = 0; i < FLOCK_MAX; i++) {
            if (!flocks[i].of) {
                if (free_i < 0)
                    free_i = i;
                continue;
            }
            if (flocks[i].of == f->of) {
                mine = i;
                continue;
            }
            if (flocks[i].key == key &&
                (cmd == LOCK_EX || flocks[i].mode == LOCK_EX))
                conflict = 1;
        }
        if (!conflict) {
            int idx = mine >= 0 ? mine : free_i;
            if (idx < 0)
                return -LERR_NOMEM;
            flocks[idx].of = f->of;
            flocks[idx].key = key;
            flocks[idx].mode = cmd;
            lx_wake_chan(&flock_wait_chan);
            return 0;
        }
        if (op & LOCK_NB)
            return -LERR_AGAIN;
        lx_sleep_on(&flock_wait_chan);
        signal_killpoint();
        if (signal_deliverable())
            return -LERR_RESTARTSYS;
    }
}

/* timerfd: monotonic/realtime expiration counter, readable as uint64_t and
 * pollable via poll/epoll. */
#define TIMERFD_MAX 32
struct ltimerfd {
    int      used;
    int      nref;
    int      clockid;                   /* 0=REALTIME, 1=MONOTONIC */
    uint64_t next_ns;                   /* 0 = disarmed; monotonic ns base */
    uint64_t interval_ns;
};
static struct ltimerfd timerfds[TIMERFD_MAX];

static uint64_t
timerfd_check(struct ltimerfd *t, int consume)
{
    if (!t->next_ns)
        return 0;
    uint64_t now = guest_mono_ns();
    if (now < t->next_ns)
        return 0;
    uint64_t exp = 1;
    if (t->interval_ns)
        exp += (now - t->next_ns) / t->interval_ns;
    if (consume) {
        if (t->interval_ns)
            t->next_ns += exp * t->interval_ns;
        else
            t->next_ns = 0;
    }
    return exp;
}

static long
timerfd_read(struct lfd *f, void *buf, unsigned long count)
{
    struct ltimerfd *t = &timerfds[f->tfdidx];
    if (count < sizeof(uint64_t))
        return -LERR_INVAL;
    for (;;) {
        uint64_t exp = timerfd_check(t, 1);
        if (exp) {
            memcpy(buf, &exp, sizeof exp);
            return (long)sizeof exp;
        }
        if (f->oflags & O_NONBLOCK)
            return -LERR_AGAIN;
        lx_block();
        signal_killpoint();
        if (signal_deliverable())
            return -LERR_RESTARTSYS;
    }
}

static short
timerfd_poll(struct lfd *f, short ev)
{
    return (ev & POLLIN) && timerfd_check(&timerfds[f->tfdidx], 0) ? POLLIN : 0;
}

static void
timerfd_ref(struct lfd *f)
{
    timerfds[f->tfdidx].nref++;
}

static void
timerfd_close(struct lfd *f)
{
    struct ltimerfd *t = &timerfds[f->tfdidx];
    if (t->nref > 0 && --t->nref == 0)
        t->used = 0;
}

static long
do_timerfd_create(int clockid, int flags)
{
    enum { TFD_CLOEXEC = 02000000, TFD_NONBLOCK = 04000 };
    if (clockid != 0 && clockid != 1)   /* CLOCK_REALTIME, CLOCK_MONOTONIC */
        return -LERR_INVAL;
    int ti = -1;
    for (int i = 0; i < TIMERFD_MAX; i++)
        if (!timerfds[i].used) {
            ti = i;
            break;
        }
    if (ti < 0)
        return -LERR_NOMEM;
    int fd = fd_alloc();
    if (fd < 0)
        return -LERR_NOMEM;
    memset(&timerfds[ti], 0, sizeof timerfds[ti]);
    timerfds[ti].used = 1;
    timerfds[ti].nref = 1;
    timerfds[ti].clockid = clockid;
    memset(&fds[fd], 0, sizeof fds[fd]);
    fds[fd].used = 1;
    fd_set_kind(&fds[fd], FD_TIMERFD);
    fds[fd].tfdidx = ti;
    fds[fd].oflags = O_RDONLY | ((flags & TFD_NONBLOCK) ? O_NONBLOCK : 0);
    if (flags & TFD_CLOEXEC)
        fds[fd].cloexec = 1;
    return fd;
}

static void
timerfd_fill_old(struct ltimerfd *t, int64_t out[4])
{
    uint64_t rem = 0;
    if (t->next_ns) {
        uint64_t now = guest_mono_ns();
        rem = t->next_ns > now ? t->next_ns - now : 1;
    }
    out[0] = (int64_t)(t->interval_ns / 1000000000ULL);
    out[1] = (int64_t)(t->interval_ns % 1000000000ULL);
    out[2] = (int64_t)(rem / 1000000000ULL);
    out[3] = (int64_t)(rem % 1000000000ULL);
}

static long
do_timerfd_settime(long fd, int flags, uint64_t unew, uint64_t uold)
{
    struct lfd *f = fd_get(fd);
    if (!f)
        return -LERR_BADF;
    if (f->kind != FD_TIMERFD)
        return -LERR_INVAL;
    int64_t nv[4];                      /* it_interval.{sec,nsec}, it_value.{sec,nsec} */
    if (copy_from_user(nv, unew, sizeof nv) < 0)
        return -LERR_FAULT;
    if (nv[0] < 0 || nv[1] < 0 || nv[1] >= 1000000000LL ||
        nv[2] < 0 || nv[3] < 0 || nv[3] >= 1000000000LL)
        return -LERR_INVAL;
    struct ltimerfd *t = &timerfds[f->tfdidx];
    if (uold) {
        int64_t ov[4];
        timerfd_fill_old(t, ov);
        if (copy_to_user(uold, ov, sizeof ov) < 0)
            return -LERR_FAULT;
    }
    uint64_t val_ns = (uint64_t)nv[2] * 1000000000ULL + (uint64_t)nv[3];
    t->interval_ns = (uint64_t)nv[0] * 1000000000ULL + (uint64_t)nv[1];
    if (val_ns == 0) {
        t->next_ns = 0;
    } else if (flags & 1) {             /* TFD_TIMER_ABSTIME */
        if (t->clockid == 0) {          /* REALTIME -> monotonic */
            uint64_t epoch_ns = guest_epoch() * 1000000000ULL;
            t->next_ns = val_ns > epoch_ns ? val_ns - epoch_ns : 1;
        } else {
            t->next_ns = val_ns;
        }
    } else {
        t->next_ns = guest_mono_ns() + val_ns;
    }
    return 0;
}

static long
do_timerfd_gettime(long fd, uint64_t ucur)
{
    struct lfd *f = fd_get(fd);
    if (!f)
        return -LERR_BADF;
    if (f->kind != FD_TIMERFD)
        return -LERR_INVAL;
    int64_t ov[4];
    timerfd_fill_old(&timerfds[f->tfdidx], ov);
    if (copy_to_user(ucur, ov, sizeof ov) < 0)
        return -LERR_FAULT;
    return 0;
}

/* Allocate an eventfd with an initial counter value. flags take EFD_SEMAPHORE,
 * EFD_NONBLOCK and EFD_CLOEXEC. */
static long
do_eventfd(unsigned initval, int flags)
{
    int ei = -1;
    for (int i = 0; i < EVENTFD_MAX; i++)
        if (!eventfds[i].used) {
            ei = i;
            break;
        }
    if (ei < 0)
        return -LERR_NOMEM;
    int fd = fd_alloc();
    if (fd < 0)
        return -LERR_NOMEM;
    memset(&eventfds[ei], 0, sizeof eventfds[ei]);
    eventfds[ei].used = 1;
    eventfds[ei].nref = 1;
    eventfds[ei].semaphore = (flags & EFD_SEMAPHORE) ? 1 : 0;
    eventfds[ei].count = initval;
    memset(&fds[fd], 0, sizeof fds[fd]);
    fds[fd].used = 1;
    fd_set_kind(&fds[fd], FD_EVENTFD);
    fds[fd].efdidx = ei;
    fds[fd].oflags = O_RDWR;
    if (flags & EFD_NONBLOCK)
        fds[fd].oflags |= O_NONBLOCK;
    if (flags & EFD_CLOEXEC)
        fds[fd].cloexec = 1;
    return fd;
}

/* capget: no capability model, so report an empty set, which is the honest
 * answer for an unprivileged process and what node/libuv expect when they probe
 * during init. The data is two __user_cap_data_struct words addressed by a v3
 * header (effective/permitted/inheritable); zero them. A helper, not an inline
 * case, so its buffer stays off the one -O0 syscall-dispatch stack frame. */
static long
do_capget(uint64_t udata)
{
    uint32_t zero[6] = {0};

    if (udata && copy_to_user(udata, zero, sizeof zero) < 0)
        return -LERR_FAULT;
    return 0;
}

/* clock_getres: report a 1 ns resolution for every clock. Callers use it only to
 * size sleeps and timers; the guest clock is coarser but nothing needs the true
 * grain. A helper for the same stack reason as do_capget. */
static long
do_clock_getres(uint64_t ures)
{
    struct { int64_t sec; int64_t nsec; } ts = { 0, 1 };

    if (ures && copy_to_user(ures, &ts, sizeof ts) < 0)
        return -LERR_FAULT;
    return 0;
}

/* eventfd read: deliver the counter (the whole value, or 1 in semaphore mode)
 * into an 8-byte buffer, blocking while it is zero unless the fd is non-blocking. */
static long
eventfd_read(struct lfd *f, void *buf, unsigned long count)
{
    struct leventfd *e = &eventfds[f->efdidx];

    if (count < sizeof(uint64_t))
        return -LERR_INVAL;
    while (e->count == 0) {
        if (f->oflags & O_NONBLOCK)
            return -LERR_AGAIN;
        lx_sleep_on(e);                 /* empty: wait for a writer */
        signal_killpoint();
        if (signal_deliverable())
            return -LERR_RESTARTSYS;
    }
    uint64_t v = e->semaphore ? 1 : e->count;
    e->count = e->semaphore ? e->count - 1 : 0;
    lx_wake_chan(e);
    memcpy(buf, &v, sizeof v);
    return (long)sizeof v;
}

/* eventfd write: add an 8-byte value to the counter, blocking (or EAGAIN when
 * non-blocking) if it would exceed the Linux cap. A write of ULLONG_MAX is the
 * documented error. */
static long
eventfd_write(struct lfd *f, const void *buf, unsigned long count)
{
    struct leventfd *e = &eventfds[f->efdidx];
    uint64_t add;

    if (count < sizeof(uint64_t))
        return -LERR_INVAL;
    memcpy(&add, buf, sizeof add);
    if (add == 0xffffffffffffffffULL)
        return -LERR_INVAL;
    while (e->count + add > EVENTFD_MAXVAL) {
        if (f->oflags & O_NONBLOCK)
            return -LERR_AGAIN;
        lx_sleep_on(e);                 /* full: wait for a reader */
        signal_killpoint();
        if (signal_deliverable())
            return -LERR_RESTARTSYS;
    }
    e->count += add;
    lx_wake_chan(e);
    return (long)sizeof add;
}

/* ------------------------------------------------------------------------- *
 * Backend ops. Each descriptor kind provides read/write/poll and, when it has
 * backing state, ref/close. fd_set_kind binds a kind to its table. The generic
 * do_read/do_write/do_close/poll_ready/clone_fd/fork paths dispatch here.
 * ------------------------------------------------------------------------- */

/* A kind with no real read or write side rejects it rather than crashing. */
static long rd_einval(struct lfd *f, void *b, unsigned long n)
{ (void)f; (void)b; (void)n; return -LERR_INVAL; }
static long wr_ebadf(struct lfd *f, const void *b, unsigned long n)
{ (void)f; (void)b; (void)n; return -LERR_BADF; }

/* Files and devices never block a poll: they are always reported ready. */
static short dflt_poll(struct lfd *f, short ev)
{
    (void)f;
    short r = 0;
    if (ev & POLLIN)  r |= POLLIN;
    if (ev & POLLOUT) r |= POLLOUT;
    return r;
}

/* ------------------------------------------------------------------------- *
 * Console tty discipline. On an interactive guest the host puts its terminal
 * in raw mode and feeds keystrokes into the UART; this gives the init program a
 * line discipline over that byte stream: canonical-mode line editing with echo
 * by default, raw mode when a program (a shell's line editor) clears ICANON. A
 * non-interactive console still reads as EOF, exactly as before.
 *
 * There is no terminal translation: bytes pass through untouched, so the guest
 * emits escape sequences for the host's own terminal (its TERM is passed in).
 * A host terminal that is not xterm-compatible may therefore mis-render some
 * sequences; a translating line discipline is future work.
 * ------------------------------------------------------------------------- */

/* The kernel termios ABI, as TCGETS/TCSETS exchange it. */
struct linux_termios {
    uint32_t c_iflag;
    uint32_t c_oflag;
    uint32_t c_cflag;
    uint32_t c_lflag;
    uint8_t  c_line;
    uint8_t  c_cc[19];
};

struct linux_winsize {
    uint16_t ws_row, ws_col, ws_xpixel, ws_ypixel;
};

/* c_iflag */
#define T_ICRNL     0x0100
#define T_IXON      0x0400
/* c_oflag */
#define T_OPOST     0x0001
#define T_ONLCR     0x0004
/* c_cflag */
#define T_B38400    0x000f
#define T_CS8       0x0030
#define T_CREAD     0x0080
/* c_lflag */
#define T_ISIG      0x0001
#define T_ICANON    0x0002
#define T_ECHO      0x0008
#define T_ECHOE     0x0010
#define T_ECHOK     0x0020
#define T_IEXTEN    0x8000
/* c_cc indices */
#define T_VINTR     0
#define T_VQUIT     1
#define T_VERASE    2
#define T_VKILL     3
#define T_VEOF      4
#define T_VMIN      6

/* ioctl requests (same values on the architectures this guest targets). */
#define T_TCGETS        0x5401
#define T_TCSETS        0x5402
#define T_TCSETSW       0x5403
#define T_TCSETSF       0x5404
#define T_TIOCGPGRP     0x540F
#define T_TIOCSPGRP     0x5410
#define T_TIOCGWINSZ    0x5413

static int con_interactive;             /* mirror of the boot block flag */
static struct linux_termios con_tio;    /* current console line settings */
static struct linux_winsize con_ws = { 24, 80, 0, 0 };

/* Parked console readers, mirroring net.c's waiter model: the event hook wakes
 * them on any device event and each rechecks the UART, reblocking if still dry.
 * No lost wakeup: a reader sets its flag before testing the UART, so input that
 * races in is caught by the next hook, which task_wake records as pending. */
static volatile int con_waiting[TASK_MAX];

#define CON_INJ_SIZE 256u
static uint8_t  con_inj_buf[CON_INJ_SIZE];
static unsigned con_inj_head;
static unsigned con_inj_tail;

static void
con_wake_waiters(void)
{
    for (int i = 0; i < TASK_MAX; i++)
        if (con_waiting[i])
            task_wake(i);
}

void
con_input_push(uint8_t c)
{
    unsigned h = __atomic_load_n(&con_inj_head, __ATOMIC_RELAXED);
    unsigned t = __atomic_load_n(&con_inj_tail, __ATOMIC_ACQUIRE);
    if (h - t < CON_INJ_SIZE) {
        con_inj_buf[h % CON_INJ_SIZE] = c;
        __atomic_store_n(&con_inj_head, h + 1, __ATOMIC_RELEASE);
    }
    con_interactive = 1;
    con_wake_waiters();
}

static int
con_getc_any(void)
{
    unsigned t = __atomic_load_n(&con_inj_tail, __ATOMIC_RELAXED);
    unsigned h = __atomic_load_n(&con_inj_head, __ATOMIC_ACQUIRE);
    if (t != h) {
        int c = (int)con_inj_buf[t % CON_INJ_SIZE];
        __atomic_store_n(&con_inj_tail, t + 1, __ATOMIC_RELEASE);
        return c;
    }
    return con_raw_getc();
}

/* Default the console to a cooked tty: CR to NL on input, output post-processed
 * to CR+LF, canonical line editing with echo. Registers the wake hook once. */
static void
con_tty_init(void)
{
    con_interactive = boot_console_interactive();
    con_tio.c_iflag = T_ICRNL | T_IXON;
    con_tio.c_oflag = T_OPOST | T_ONLCR;
    con_tio.c_cflag = T_B38400 | T_CS8 | T_CREAD;
    con_tio.c_lflag = T_ISIG | T_ICANON | T_ECHO | T_ECHOE | T_ECHOK | T_IEXTEN;
    con_tio.c_cc[T_VINTR] = 3;          /* ^C */
    con_tio.c_cc[T_VQUIT] = 28;         /* ^\ */
    con_tio.c_cc[T_VERASE] = 127;       /* DEL */
    con_tio.c_cc[T_VKILL] = 21;         /* ^U */
    con_tio.c_cc[T_VEOF] = 4;           /* ^D */
    con_tio.c_cc[T_VMIN] = 1;
    if (con_interactive)
        task_add_event_hook(con_wake_waiters);
}

/* Block until the UART has a byte and return it (0-255), or -1 when a signal
 * becomes deliverable while parked so the caller can report EINTR. */
static int
con_getc_blocking(void)
{
    int me = task_self();

    __atomic_store_n(&con_waiting[me], 1, __ATOMIC_SEQ_CST);
    for (;;) {
        int c = con_getc_any();
        if (c >= 0) {
            __atomic_store_n(&con_waiting[me], 0, __ATOMIC_SEQ_CST);
            return c;
        }
        if (signal_deliverable()) {
            __atomic_store_n(&con_waiting[me], 0, __ATOMIC_SEQ_CST);
            return -1;
        }
        task_block();
    }
}

static void
con_echo(char c)
{
    if (con_tio.c_lflag & T_ECHO)
        con_putc(c);
}

/* Raw-mode read: return as soon as one byte is available (the VMIN=1 case),
 * draining whatever else is already buffered, up to n. */
static long
con_read_raw(char *buf, unsigned long n)
{
    unsigned long got = 0;
    int c;

    if (n == 0)
        return 0;
    c = con_getc_blocking();
    if (c < 0)
        return -LERR_RESTARTSYS;
    buf[got++] = (char)c;
    con_echo((char)c);
    while (got < n) {
        c = con_getc_any();
        if (c < 0)
            break;
        buf[got++] = (char)c;
        con_echo((char)c);
    }
    return (long)got;
}

/* Canonical read: gather one line, echoing and honouring erase, kill, and EOF,
 * and return it (newline included) once Return is pressed. ^D returns the
 * partial line, or 0 (EOF) at the start of a line. */
static long
con_read_canon(char *buf, unsigned long n)
{
    unsigned long got = 0;

    for (;;) {
        int ci = con_getc_blocking();
        char c;
        if (ci < 0)
            return got ? (long)got : -LERR_RESTARTSYS;
        c = (char)ci;

        if (c == '\r' && (con_tio.c_iflag & T_ICRNL))
            c = '\n';
        if (c == '\n') {
            con_putc('\n');
            if (got < n)
                buf[got++] = '\n';
            return (long)got;
        }
        if ((unsigned char)c == con_tio.c_cc[T_VERASE] || c == 8) {
            if (got > 0) {
                got--;
                if (con_tio.c_lflag & T_ECHOE)
                    con_puts("\b \b");
            }
            continue;
        }
        if ((unsigned char)c == con_tio.c_cc[T_VKILL]) {
            while (got > 0) {
                got--;
                if (con_tio.c_lflag & T_ECHOK)
                    con_puts("\b \b");
            }
            continue;
        }
        if ((unsigned char)c == con_tio.c_cc[T_VEOF])
            return (long)got;
        if (got < n) {
            buf[got++] = c;
            con_echo(c);
        }
    }
}

/* Service an ioctl on the console. Returns 0 (or a negative error) when the
 * request is a tty request, or -LERR_NOTTY when it is not, so a non-interactive
 * console and unknown requests behave as a non-tty. */
static int con_fg_pgrp = 1;

static long
con_ioctl(unsigned long req, uint64_t arg)
{
    if (!con_interactive)
        return -LERR_NOTTY;
    switch (req) {
    case T_TCGETS:
        return copy_to_user(arg, &con_tio, sizeof con_tio) < 0
            ? -LERR_FAULT : 0;
    case T_TCSETS:
    case T_TCSETSW:
    case T_TCSETSF:
        return copy_from_user(&con_tio, arg, sizeof con_tio) < 0
            ? -LERR_FAULT : 0;
    case T_TIOCGWINSZ:
        return copy_to_user(arg, &con_ws, sizeof con_ws) < 0
            ? -LERR_FAULT : 0;
    case T_TIOCGPGRP:
        return copy_to_user(arg, &con_fg_pgrp, sizeof con_fg_pgrp) < 0
            ? -LERR_FAULT : 0;
    case T_TIOCSPGRP: {
        int pg = 0;
        if (copy_from_user(&pg, arg, sizeof pg) < 0)
            return -LERR_FAULT;
        if (pg <= 0)
            return -LERR_INVAL;
        con_fg_pgrp = pg;
        return 0;
    }
    default:
        return -LERR_NOTTY;
    }
}

/* Console. */
static long con_read(struct lfd *f, void *buf, unsigned long n)
{
    (void)f;
    if (!con_interactive)
        return 0;                   /* no terminal attached: EOF, as before */
    if (con_tio.c_lflag & T_ICANON)
        return con_read_canon(buf, n);
    return con_read_raw(buf, n);
}
static long con_write(struct lfd *f, const void *buf, unsigned long n)
{
    (void)f;
    const char *b = buf;
    for (unsigned long i = 0; i < n; i++)
        con_putc(b[i]);
    return (long)n;
}

/* Pipe. */
static long pipe_fd_read(struct lfd *f, void *buf, unsigned long count)
{
    if (f->wr)
        return -LERR_BADF;
    struct lpipe *p = &pipes[f->pidx];
    while (p->count == 0 && p->writers > 0) {
        lx_sleep_on(p);
        signal_killpoint();
        if (signal_deliverable())
            return -LERR_RESTARTSYS;
    }
    return pipe_read(p, buf, count);
}
static long pipe_fd_write(struct lfd *f, const void *buf, unsigned long len)
{
    if (!f->wr)
        return -LERR_BADF;
    struct lpipe *p = &pipes[f->pidx];
    unsigned long done = 0;
    while (done < len) {
        if (p->readers == 0) {
            if (done)
                return (long)done;
            if (lproc_cur->sh->sigact[SIGPIPE - 1].handler == SIG_DFL) {
                lproc_cur->sh->exit_sig = SIGPIPE;
                do_exit(0, 1);
            }
            return -LERR_PIPE;
        }
        long n = pipe_write(p, (const uint8_t *)buf + done, len - done);
        done += (unsigned long)n;
        if (done < len)
            lx_sleep_on(p);
        signal_killpoint();
    }
    return (long)done;
}
static short pipe_poll(struct lfd *f, short ev)
{
    struct lpipe *p = &pipes[f->pidx];
    short r = 0;
    if (f->wr) {
        if (p->readers == 0)
            r |= POLLERR;
        if (p->count < PIPE_CAP)
            r |= (short)(ev & POLLOUT);
    } else {
        if (p->count > 0)
            r |= (short)(ev & POLLIN);
        if (p->writers == 0)
            r |= POLLHUP;
    }
    return r;
}
static void pipe_ref(struct lfd *f)
{
    struct lpipe *p = &pipes[f->pidx];
    if (f->wr) p->writers++; else p->readers++;
}
static void pipe_close(struct lfd *f)
{
    struct lpipe *p = &pipes[f->pidx];
    if (f->wr && p->writers > 0) p->writers--;
    else if (!f->wr && p->readers > 0) p->readers--;
    lx_wake_chan(p);
    if (p->readers == 0 && p->writers == 0) {
        kfree(p->buf);
        p->buf = NULL;
        p->used = 0;
    }
}

/* Overlay (ramfs) file. */
static long ram_read(struct lfd *f, void *buf, unsigned long count)
{
    struct ramfile *rf = &ramfs[f->ridx];
    if (f->of->pos >= rf->len)
        return 0;
    uint32_t avail = rf->len - (uint32_t)f->of->pos;
    uint32_t n = count < avail ? (uint32_t)count : avail;
    memcpy(buf, rf->data + f->of->pos, n);
    f->of->pos += n;
    return n;
}
static long ram_write(struct lfd *f, const void *buf, unsigned long len)
{
    struct ramfile *rf = &ramfs[f->ridx];
    uint64_t end = f->of->pos + len;
    if (end < f->of->pos || end > RAMFS_FILE_MAX ||
        ramfs_grow(rf, (uint32_t)end) < 0)
        return -LERR_NOMEM;
    if (f->of->pos > rf->len)
        memset(rf->data + rf->len, 0, (size_t)(f->of->pos - rf->len));
    memcpy(rf->data + f->of->pos, buf, len);
    f->of->pos += len;
    if (f->of->pos > rf->len)
        rf->len = (uint32_t)f->of->pos;
    rf->mtime = fs_stamp();
    return (long)len;
}
static void ram_ref(struct lfd *f)
{
    ramfs[f->ridx].nref++;
    if (f->of) f->of->nref++;
}
static void ram_close(struct lfd *f)
{
    ramfs_unref(f->ridx);
    ofile_unref(f->of);
}

/* 9P-backed file (also the ref/close for a directory, which shares the fid and
 * open-file description). */
static long p9_fd_read(struct lfd *f, void *buf, unsigned long count)
{
    /* Fill the whole request from successive 9P chunks (each capped by the
     * transport msize), stopping at EOF. A regular file on Linux returns the
     * full count in one read(), and tools such as the kernel's fixdep assume
     * that, so a single short chunk would break them. The fid and ofile are
     * pinned across the loop: each chunk drops the giant lock around its
     * doorbell, and a concurrent close must not clunk the fid or recycle
     * the ofile underneath us. */
    struct ofile *of = f->of;
    uint32_t fid = f->p9fid;
    p9_pin(fid);
    if (of) {
        of->nref++;
        of_lock(of);
    }
    uint64_t pos = of ? of->pos : 0;
    unsigned long done = 0;
    long rc;
    for (;;) {
        if (done >= count) {
            rc = (long)done;
            break;
        }
        long n = p9_read(fid, pos, (char *)buf + done,
                         (uint32_t)(count - done));
        if (n < 0) {
            rc = done ? (long)done : -LERR_INVAL;
            break;
        }
        if (n == 0) {
            rc = (long)done;            /* EOF */
            break;
        }
        pos += (uint64_t)n;
        done += (unsigned long)n;
    }
    if (of) {
        of->pos = pos;
        of_unlock(of);
        ofile_unref(of);
    }
    p9_unpin(fid);
    return rc;
}
static long p9_fd_write(struct lfd *f, const void *buf, unsigned long len)
{
    if (!f->is9w)
        return -LERR_BADF;              /* a read-only bundle file */
    struct ofile *of = f->of;           /* pinned as in p9_fd_read */
    uint32_t fid = f->p9fid;
    p9_pin(fid);
    if (of) {
        of->nref++;
        of_lock(of);
    }
    uint64_t pos = of ? of->pos : 0;
    unsigned long done = 0;
    while (done < len) {
        long n = p9_write(fid, pos, (const char *)buf + done,
                          (uint32_t)(len - done));
        if (n <= 0)
            break;
        pos += (uint64_t)n;
        done += (unsigned long)n;
    }
    if (of) {
        of->pos = pos;
        of_unlock(of);
        ofile_unref(of);
    }
    p9_unpin(fid);
    return done == 0 && len > 0 ? -LERR_ROFS : (long)done;
}
static void p9_ref(struct lfd *f)
{
    if (f->p9fid) gfidref[f->p9fid - LINUX_FID_BASE]++;
    if (f->of) f->of->nref++;
}
static void p9_close(struct lfd *f)
{
    if (f->p9fid) {
        uint32_t slot = f->p9fid - LINUX_FID_BASE;
        if (gfidref[slot] && --gfidref[slot] == 0)
            p9_clunk(f->p9fid);
    }
    ofile_unref(f->of);
}

/* Synthetic /dev character device. */
static long dev_fd_read(struct lfd *f, void *buf, unsigned long n)
{ return dev_read(f->devno, buf, n); }
static long dev_fd_write(struct lfd *f, const void *buf, unsigned long n)
{ return dev_write(f->devno, (const char *)buf, n); }

/* epoll instance. */
static void epoll_ref(struct lfd *f) { epolls[f->epidx].nref++; }
static void epoll_close(struct lfd *f)
{
    struct epoll *ep = &epolls[f->epidx];
    if (ep->nref > 0 && --ep->nref == 0)
        ep->used = 0;
}

/* eventfd counter. */
static short eventfd_poll(struct lfd *f, short ev)
{
    struct leventfd *e = &eventfds[f->efdidx];
    short r = 0;
    if (e->count > 0) r |= (short)(ev & POLLIN);
    if (e->count < EVENTFD_MAXVAL) r |= (short)(ev & POLLOUT);
    return r;
}
static void eventfd_ref(struct lfd *f) { eventfds[f->efdidx].nref++; }
static void eventfd_close(struct lfd *f)
{
    struct leventfd *e = &eventfds[f->efdidx];
    if (e->nref > 0 && --e->nref == 0)
        e->used = 0;
}

/* AF_UNIX socket. A connected endpoint reads from its own receive ring and
 * writes into the peer's; a listener holds an accept queue. */
static long
sock_read(struct lfd *f, void *buf, unsigned long count)
{
    struct usock *s = &usocks[f->sidx];
    if (s->listening)
        return -LERR_INVAL;
    int nb = (f->oflags & O_NONBLOCK) != 0;
    while (s->count == 0) {
        if (s->peer < 0 || s->peer_closed || s->shut_rd ||
            usocks[s->peer].shut_wr)
            return 0;                   /* EOF */
        if (nb)
            return -LERR_AGAIN;
        lx_sleep_on(s);
        signal_killpoint();
        if (signal_deliverable())
            return -LERR_RESTARTSYS;
    }
    uint8_t *out = buf;
    unsigned long n = 0;
    while (n < count && s->count > 0) {
        out[n++] = s->buf[s->head];
        s->head = (s->head + 1) % USOCK_BUF;
        s->count--;
    }
    if (n > 0)
        lx_wake_chan(s);
    return (long)n;
}
static long
sock_write(struct lfd *f, const void *buf, unsigned long count)
{
    struct usock *s = &usocks[f->sidx];
    if (s->listening)
        return -LERR_INVAL;
    int nb = (f->oflags & O_NONBLOCK) != 0;
    const uint8_t *in = buf;
    unsigned long done = 0;
    while (done < count) {
        if (s->peer < 0 || s->peer_closed || s->shut_wr ||
            usocks[s->peer].shut_rd) {
            if (done)
                return (long)done;
            if (lproc_cur->sh->sigact[SIGPIPE - 1].handler == SIG_DFL) {
                lproc_cur->sh->exit_sig = SIGPIPE;
                do_exit(0, 1);
            }
            return -LERR_PIPE;
        }
        struct usock *peer = &usocks[s->peer];
        unsigned long before = done;
        while (done < count && peer->count < USOCK_BUF) {
            uint32_t tail = (peer->head + peer->count) % USOCK_BUF;
            peer->buf[tail] = in[done++];
            peer->count++;
        }
        if (done > before)
            lx_wake_chan(peer);
        if (done < count) {             /* peer buffer full */
            if (nb)
                return done ? (long)done : -LERR_AGAIN;
            lx_sleep_on(peer);
            signal_killpoint();
            if (signal_deliverable())
                return done ? (long)done : -LERR_RESTARTSYS;
        }
    }
    return (long)done;
}
static short
sock_poll(struct lfd *f, short ev)
{
    struct usock *s = &usocks[f->sidx];
    short r = 0;
    if (s->listening) {
        if (s->acceptq_n > 0)
            r |= (short)(ev & POLLIN);
        return r;
    }
    if (s->count > 0)
        r |= (short)(ev & POLLIN);
    if (s->peer < 0 || s->peer_closed) {
        r |= POLLHUP;                   /* readable: a read returns EOF */
        r |= (short)(ev & POLLIN);
    } else {
        if (usocks[s->peer].shut_wr || s->shut_rd)
            r |= (short)(ev & POLLIN);  /* half-closed: a read returns EOF */
        if (usocks[s->peer].count < USOCK_BUF)
            r |= (short)(ev & POLLOUT);
    }
    return r;
}
static void sock_ref(struct lfd *f) { usocks[f->sidx].nref++; }
static void
sock_close(struct lfd *f)
{
    struct usock *s = &usocks[f->sidx];
    if (s->nref > 0)
        s->nref--;
    if (s->nref > 0)
        return;                         /* other descriptors still hold it */
    if (s->listening) {                 /* drop connections queued but unaccepted */
        for (int k = 0; k < s->acceptq_n; k++) {
            int qi = s->acceptq[(s->acceptq_head + k) % USOCK_BACKLOG];
            struct usock *q = &usocks[qi];
            if (q->peer >= 0) {
                usocks[q->peer].peer_closed = 1;
                usocks[q->peer].peer = -1;
            }
            q->used = 0;
        }
    }
    if (s->peer >= 0) {                 /* tell the peer we are gone (its read EOFs) */
        struct usock *peer = &usocks[s->peer];
        peer->peer_closed = 1;
        peer->peer = -1;
        lx_wake_chan(peer);
    }
    for (int k = 0; k < s->rights_n; k++) {
        if (s->rights[k].ops && s->rights[k].ops->close)
            s->rights[k].ops->close(&s->rights[k]);
    }
    s->rights_n = 0;
    lx_wake_chan(s);
    s->used = 0;
}

static const struct fd_ops con_ops = {
    "con", con_read, con_write, dflt_poll, NULL, NULL,
};
static const struct fd_ops pipe_ops = {
    "pipe", pipe_fd_read, pipe_fd_write, pipe_poll, pipe_ref, pipe_close,
};
static const struct fd_ops ram_ops = {
    "ram", ram_read, ram_write, dflt_poll, ram_ref, ram_close,
};
static const struct fd_ops p9_ops = {
    "9p", p9_fd_read, p9_fd_write, dflt_poll, p9_ref, p9_close,
};
static const struct fd_ops dir_ops = {
    "dir", rd_einval, wr_ebadf, dflt_poll, p9_ref, p9_close,
};
static const struct fd_ops dev_ops = {
    "dev", dev_fd_read, dev_fd_write, dflt_poll, NULL, NULL,
};
static const struct fd_ops epoll_ops = {
    "epoll", rd_einval, wr_ebadf, dflt_poll, epoll_ref, epoll_close,
};
static const struct fd_ops eventfd_ops = {
    "eventfd", eventfd_read, eventfd_write, eventfd_poll, eventfd_ref, eventfd_close,
};
static const struct fd_ops timerfd_ops = {
    "timerfd", timerfd_read, wr_ebadf, timerfd_poll, timerfd_ref, timerfd_close,
};
static long
proc_fd_read(struct lfd *f, void *buf, unsigned long count)
{
    struct proc_buf *pb = f->pbuf;
    if (!pb || f->of->pos >= pb->len)
        return 0;
    uint32_t avail = pb->len - (uint32_t)f->of->pos;
    uint32_t n = count < avail ? (uint32_t)count : avail;
    memcpy(buf, pb->data + f->of->pos, n);
    f->of->pos += n;
    return (long)n;
}
static void
proc_fd_ref(struct lfd *f)
{
    if (f->pbuf)
        f->pbuf->nref++;
    if (f->of)
        f->of->nref++;
}
static void
proc_fd_close(struct lfd *f)
{
    if (f->pbuf && f->pbuf->nref > 0 && --f->pbuf->nref == 0)
        kfree(f->pbuf);
    f->pbuf = NULL;
    ofile_unref(f->of);
}

static const struct fd_ops sock_ops = {
    "sock", sock_read, sock_write, sock_poll, sock_ref, sock_close,
};

/* AF_INET (TCP/UDP) socket helpers and fd_ops. Loopback (127.x.x.x / 0.0.0.0)
 * is handled entirely in-guest; non-loopback destinations fall through to the
 * host net_* RPC channel. */
static int
isock_alloc(void)
{
    for (int i = 0; i < ISOCK_MAX; i++)
        if (!isocks[i].used)
            return i;
    return -1;
}

static int
isock_is_loopback(uint32_t addr)
{
    return addr == 0 || (addr >> 24) == 127;
}

static uint16_t
inet_alloc_ephem(int type)
{
    for (int tries = 0; tries < 16384; tries++) {
        uint16_t p = inet_ephem_port++;
        if (inet_ephem_port < 49152)
            inet_ephem_port = 49152;
        int clash = 0;
        for (int i = 0; i < ISOCK_MAX; i++)
            if (isocks[i].used && isocks[i].type == type && isocks[i].lport == p) {
                clash = 1;
                break;
            }
        if (!clash)
            return p;
    }
    return 49152;
}

static long
read_sin(uint64_t uaddr, uint64_t addrlen, uint32_t *addr_out, uint16_t *port_out)
{
    if (addrlen < 16)
        return -LERR_INVAL;
    uint8_t b[16];
    if (copy_from_user(b, uaddr, 16) < 0)
        return -LERR_FAULT;
    uint16_t fam = (uint16_t)b[0] | ((uint16_t)b[1] << 8);
    if (fam != AF_INET)
        return -LERR_AFNOSUPPORT;
    *port_out = ((uint16_t)b[2] << 8) | (uint16_t)b[3];
    *addr_out = ((uint32_t)b[4] << 24) | ((uint32_t)b[5] << 16) |
                ((uint32_t)b[6] << 8)  | (uint32_t)b[7];
    return 0;
}

static long
write_sin(uint64_t uaddr, uint64_t ulenptr, uint32_t addr, uint16_t port)
{
    if (!uaddr || !ulenptr)
        return 0;
    uint8_t b[16];
    memset(b, 0, sizeof b);
    b[0] = AF_INET & 0xff;
    b[1] = (AF_INET >> 8) & 0xff;
    b[2] = (uint8_t)(port >> 8);
    b[3] = (uint8_t)(port & 0xff);
    b[4] = (uint8_t)(addr >> 24);
    b[5] = (uint8_t)(addr >> 16);
    b[6] = (uint8_t)(addr >> 8);
    b[7] = (uint8_t)(addr & 0xff);
    uint32_t want;
    if (copy_from_user(&want, ulenptr, sizeof want) < 0)
        return -LERR_FAULT;
    uint32_t n = want < 16 ? want : 16;
    if (n && copy_to_user(uaddr, b, n) < 0)
        return -LERR_FAULT;
    uint32_t full = 16;
    if (copy_to_user(ulenptr, &full, sizeof full) < 0)
        return -LERR_FAULT;
    return 0;
}

static void
inet_fmt_ipv4(char *out, size_t cap, const char *prefix, uint32_t addr, uint16_t port)
{
    if (prefix)
        snprintf(out, cap, "%s!%u.%u.%u.%u!%u", prefix,
                 (addr >> 24) & 0xff, (addr >> 16) & 0xff,
                 (addr >> 8) & 0xff, addr & 0xff, (unsigned)port);
    else
        snprintf(out, cap, "%u.%u.%u.%u!%u",
                 (addr >> 24) & 0xff, (addr >> 16) & 0xff,
                 (addr >> 8) & 0xff, addr & 0xff, (unsigned)port);
}

static int
inet_parse_src(const char *src, uint32_t *addr_out, uint16_t *port_out)
{
    unsigned o[4] = {0, 0, 0, 0}, p = 0;
    const char *s = src;
    for (int i = 0; i < 4; i++) {
        if (*s < '0' || *s > '9')
            return -1;
        unsigned v = 0;
        while (*s >= '0' && *s <= '9') { v = v * 10 + (unsigned)(*s - '0'); s++; }
        if (v > 255)
            return -1;
        o[i] = v;
        if (i < 3) {
            if (*s != '.')
                return -1;
            s++;
        }
    }
    if (*s != '!')
        return -1;
    s++;
    while (*s >= '0' && *s <= '9') { p = p * 10 + (unsigned)(*s - '0'); s++; }
    *addr_out = (o[0] << 24) | (o[1] << 16) | (o[2] << 8) | o[3];
    *port_out = (uint16_t)p;
    return 0;
}

static long
inet_udp_send(struct isock *s, const void *buf, unsigned long len,
              uint32_t daddr, uint16_t dport)
{
    if (!s->bound) {
        s->laddr = 0x7f000001U;
        s->lport = inet_alloc_ephem(SOCK_DGRAM);
        s->bound = 1;
    }
    if (isock_is_loopback(daddr)) {
        uint32_t saddr = s->laddr ? s->laddr : 0x7f000001U;
        for (int i = 0; i < ISOCK_MAX; i++) {
            struct isock *dst = &isocks[i];
            if (!dst->used || dst->type != SOCK_DGRAM || !dst->bound)
                continue;
            if (dst->lport != dport)
                continue;
            if (dst->laddr != 0 && daddr != 0 && dst->laddr != daddr)
                continue;
            if (dst->mq_n >= ISOCK_UDPMQ)
                return (long)len;       /* UDP drops on overflow */
            uint8_t *cp = len ? kmalloc(len) : NULL;
            if (len && !cp)
                return -LERR_NOMEM;
            if (len)
                memcpy(cp, buf, len);
            int idx = (dst->mq_head + dst->mq_n) % ISOCK_UDPMQ;
            dst->mq[idx].saddr = saddr;
            dst->mq[idx].sport = s->lport;
            dst->mq[idx].len = (uint32_t)len;
            dst->mq[idx].data = cp;
            dst->mq_n++;
            lx_wake_chan(dst);
            return (long)len;
        }
        return (long)len;               /* UDP to unbound loopback port: silent drop */
    }
    if (s->nethandle < 0) {
        int h = net_udp();
        if (h < 0)
            return -LERR_CONNREFUSED;
        s->nethandle = h;
    }
    char dststr[64];
    inet_fmt_ipv4(dststr, sizeof dststr, NULL, daddr, dport);
    long r = net_sendto(s->nethandle, dststr, buf, len);
    return r < 0 ? -LERR_IO : r;
}

static long
inet_udp_recv(struct lfd *f, struct isock *s, void *buf, unsigned long count,
              int nb, uint32_t *saddr_out, uint16_t *sport_out)
{
    while (s->mq_n == 0) {
        if (s->nethandle >= 0) {
            char srcstr[64];
            long r = net_recvfrom(s->nethandle, srcstr, sizeof srcstr, buf, count);
            if (r < 0)
                return -LERR_IO;
            if (saddr_out && sport_out) {
                uint32_t sa = 0; uint16_t sp = 0;
                if (inet_parse_src(srcstr, &sa, &sp) == 0) {
                    *saddr_out = sa;
                    *sport_out = sp;
                }
            }
            return r;
        }
        if (nb)
            return -LERR_AGAIN;
        lx_sleep_on(s);
        signal_killpoint();
        if (signal_deliverable())
            return -LERR_RESTARTSYS;
    }
    struct udp_pkt *p = &s->mq[s->mq_head];
    unsigned long n = p->len < count ? p->len : count;
    if (n && p->data)
        memcpy(buf, p->data, n);
    if (saddr_out) *saddr_out = p->saddr;
    if (sport_out) *sport_out = p->sport;
    if (p->data)
        kfree(p->data);
    p->data = NULL;
    s->mq_head = (s->mq_head + 1) % ISOCK_UDPMQ;
    s->mq_n--;
    return (long)n;
}

static long
inet_read(struct lfd *f, void *buf, unsigned long count)
{
    struct isock *s = &isocks[f->sidx];
    int nb = (f->oflags & O_NONBLOCK) != 0;
    if (s->type == SOCK_DGRAM)
        return inet_udp_recv(f, s, buf, count, nb, NULL, NULL);
    if (s->listening)
        return -LERR_INVAL;
    if (s->nethandle >= 0) {
        long r = net_read(s->nethandle, buf, count);
        return r < 0 ? -LERR_IO : r;
    }
    while (s->count == 0) {
        if (s->peer < 0 || s->peer_closed || s->shut_rd ||
            isocks[s->peer].shut_wr)
            return 0;
        if (nb)
            return -LERR_AGAIN;
        lx_sleep_on(s);
        signal_killpoint();
        if (signal_deliverable())
            return -LERR_RESTARTSYS;
    }
    uint8_t *out = buf;
    unsigned long n = 0;
    while (n < count && s->count > 0) {
        out[n++] = s->buf[s->head];
        s->head = (s->head + 1) % ISOCK_BUF;
        s->count--;
    }
    if (n > 0)
        lx_wake_chan(s);
    return (long)n;
}

static long
inet_write(struct lfd *f, const void *buf, unsigned long count)
{
    struct isock *s = &isocks[f->sidx];
    if (s->type == SOCK_DGRAM) {
        if (!s->connected)
            return -LERR_NOTCONN;
        return inet_udp_send(s, buf, count, s->raddr, s->rport);
    }
    if (s->listening)
        return -LERR_INVAL;
    if (s->nethandle >= 0) {
        long r = net_write(s->nethandle, buf, count);
        return r < 0 ? -LERR_IO : r;
    }
    int nb = (f->oflags & O_NONBLOCK) != 0;
    const uint8_t *in = buf;
    unsigned long done = 0;
    while (done < count) {
        if (s->peer < 0 || s->peer_closed || s->shut_wr ||
            isocks[s->peer].shut_rd) {
            if (done)
                return (long)done;
            if (lproc_cur->sh->sigact[SIGPIPE - 1].handler == SIG_DFL) {
                lproc_cur->sh->exit_sig = SIGPIPE;
                do_exit(0, 1);
            }
            return -LERR_PIPE;
        }
        struct isock *peer = &isocks[s->peer];
        unsigned long before = done;
        while (done < count && peer->count < ISOCK_BUF) {
            uint32_t tail = (peer->head + peer->count) % ISOCK_BUF;
            peer->buf[tail] = in[done++];
            peer->count++;
        }
        if (done > before)
            lx_wake_chan(peer);
        if (done < count) {
            if (nb)
                return done ? (long)done : -LERR_AGAIN;
            lx_sleep_on(peer);
            signal_killpoint();
            if (signal_deliverable())
                return done ? (long)done : -LERR_RESTARTSYS;
        }
    }
    return (long)done;
}

static short
inet_poll(struct lfd *f, short ev)
{
    struct isock *s = &isocks[f->sidx];
    short r = 0;
    if (s->type == SOCK_DGRAM) {
        if (s->mq_n > 0)
            r |= (short)(ev & POLLIN);
        r |= (short)(ev & POLLOUT);
        return r;
    }
    if (s->listening) {
        if (s->acceptq_n > 0)
            r |= (short)(ev & POLLIN);
        return r;
    }
    if (s->nethandle >= 0) {
        r |= (short)(ev & (POLLIN | POLLOUT));
        return r;
    }
    if (s->count > 0)
        r |= (short)(ev & POLLIN);
    if (s->peer < 0 || s->peer_closed) {
        r |= POLLHUP;
        r |= (short)(ev & POLLIN);
    } else {
        if (isocks[s->peer].shut_wr || s->shut_rd)
            r |= (short)(ev & POLLIN);
        if (isocks[s->peer].count < ISOCK_BUF)
            r |= (short)(ev & POLLOUT);
    }
    return r;
}

static void inet_ref(struct lfd *f) { isocks[f->sidx].nref++; }

static void
inet_close(struct lfd *f)
{
    struct isock *s = &isocks[f->sidx];
    if (s->nref > 0)
        s->nref--;
    if (s->nref > 0)
        return;
    if (s->nethandle >= 0) {
        net_close(s->nethandle);
        s->nethandle = -1;
    }
    if (s->listening) {
        for (int k = 0; k < s->acceptq_n; k++) {
            int qi = s->acceptq[(s->acceptq_head + k) % ISOCK_BACKLOG];
            struct isock *q = &isocks[qi];
            if (q->peer >= 0) {
                isocks[q->peer].peer_closed = 1;
                isocks[q->peer].peer = -1;
            }
            q->used = 0;
        }
    }
    if (s->peer >= 0) {
        struct isock *peer = &isocks[s->peer];
        peer->peer_closed = 1;
        peer->peer = -1;
        lx_wake_chan(peer);
    }
    for (int k = 0; k < s->mq_n; k++) {
        int idx = (s->mq_head + k) % ISOCK_UDPMQ;
        if (s->mq[idx].data)
            kfree(s->mq[idx].data);
        s->mq[idx].data = NULL;
    }
    s->mq_n = 0;
    lx_wake_chan(s);
    s->used = 0;
}

static const struct fd_ops inet_ops = {
    "inet", inet_read, inet_write, inet_poll, inet_ref, inet_close,
};
static const struct fd_ops proc_ops = {
    "proc", proc_fd_read, wr_ebadf, dflt_poll, proc_fd_ref, proc_fd_close,
};

static void
fd_set_kind(struct lfd *f, enum fd_kind k)
{
    f->kind = k;
    switch (k) {
    case FD_CON:     f->ops = &con_ops;     break;
    case FD_PIPE:    f->ops = &pipe_ops;    break;
    case FD_RAM:     f->ops = &ram_ops;     break;
    case FD_9P:      f->ops = &p9_ops;      break;
    case FD_DIR:     f->ops = &dir_ops;     break;
    case FD_DEV:     f->ops = &dev_ops;     break;
    case FD_EPOLL:   f->ops = &epoll_ops;   break;
    case FD_EVENTFD: f->ops = &eventfd_ops; break;
    case FD_TIMERFD: f->ops = &timerfd_ops; break;
    case FD_SOCK:    f->ops = &sock_ops;    break;
    case FD_INET:    f->ops = &inet_ops;    break;
    case FD_PROC:    f->ops = &proc_ops;    break;
    default:         f->ops = NULL;         break;
    }
}

/* ---- AF_UNIX socket syscalls ---- */

static int
usock_alloc(void)
{
    for (int i = 0; i < USOCK_MAX; i++)
        if (!usocks[i].used)
            return i;
    return -1;
}

/* Parse a user sockaddr_un into a path key (its sun_path, NUL-terminated). */
static long
read_sun(uint64_t uaddr, uint64_t addrlen, char *out, size_t outsz)
{
    if (!uaddr || addrlen < 2)
        return -LERR_INVAL;
    uint8_t tmp[2 + USOCK_PATHMAX];
    uint64_t n = addrlen > sizeof tmp ? sizeof tmp : addrlen;
    if (copy_from_user(tmp, uaddr, n) < 0)
        return -LERR_FAULT;
    uint16_t fam = (uint16_t)(tmp[0] | (tmp[1] << 8));
    if (fam != AF_UNIX)
        return -LERR_INVAL;
    size_t pl = (size_t)n - 2;
    size_t i = 0;
    for (; i < pl && i < outsz - 1 && tmp[2 + i]; i++)
        out[i] = (char)tmp[2 + i];
    out[i] = '\0';
    return 0;
}

/* Fill a user sockaddr_un from a path and update its socklen_t in/out length. */
static long
write_sun(uint64_t uaddr, uint64_t ulenptr, const char *path)
{
    if (!uaddr || !ulenptr)
        return 0;                       /* the caller does not want the address */
    uint8_t tmp[2 + USOCK_PATHMAX];
    memset(tmp, 0, sizeof tmp);
    tmp[0] = AF_UNIX & 0xff;
    tmp[1] = (AF_UNIX >> 8) & 0xff;
    uint32_t pl = 0;
    if (path)
        while (path[pl] && pl < USOCK_PATHMAX - 1) {
            tmp[2 + pl] = (uint8_t)path[pl];
            pl++;
        }
    uint32_t full = 2 + pl + (pl ? 1 : 0);      /* include the NUL for a name */
    uint32_t want;
    if (copy_from_user(&want, ulenptr, sizeof want) < 0)
        return -LERR_FAULT;
    uint32_t n = want < full ? want : full;
    if (n && copy_to_user(uaddr, tmp, n) < 0)
        return -LERR_FAULT;
    if (copy_to_user(ulenptr, &full, sizeof full) < 0)
        return -LERR_FAULT;
    return 0;
}

static long do_close(long fd);

/* Install endpoint si on descriptor fd, with the SOCK_* flags of type. */
static void
sock_install(int fd, int si, int type)
{
    struct lfd *f = &fds[fd];
    memset(f, 0, sizeof *f);
    f->used = 1;
    fd_set_kind(f, FD_SOCK);
    f->sidx = si;
    f->oflags = O_RDWR | ((type & SOCK_NONBLOCK) ? O_NONBLOCK : 0);
    f->cloexec = (type & SOCK_CLOEXEC) ? 1 : 0;
}

static long
do_socket(int domain, int type, int protocol)
{
    int stype = type & SOCK_TYPE_MASK;
    (void)protocol;
    if (domain == AF_INET) {
        if (stype != SOCK_STREAM && stype != SOCK_DGRAM)
            return -LERR_SOCKTNOSUPPORT;
        int si = isock_alloc();
        if (si < 0)
            return -LERR_NOMEM;
        int fd = fd_alloc();
        if (fd < 0)
            return -LERR_NOMEM;
        struct isock *s = &isocks[si];
        memset(s, 0, sizeof *s);
        s->used = 1;
        s->nref = 1;
        s->type = stype;
        s->peer = -1;
        s->nethandle = -1;
        struct lfd *f = &fds[fd];
        memset(f, 0, sizeof *f);
        f->used = 1;
        fd_set_kind(f, FD_INET);
        f->sidx = si;
        f->oflags = O_RDWR | ((type & SOCK_NONBLOCK) ? O_NONBLOCK : 0);
        f->cloexec = (type & SOCK_CLOEXEC) ? 1 : 0;
        return fd;
    }
    if (domain != AF_UNIX)
        return -LERR_NOSYS;             /* only AF_UNIX/AF_INET; caller falls back */
    if (stype != SOCK_STREAM)
        return -LERR_NOSYS;
    int si = usock_alloc();
    if (si < 0)
        return -LERR_NOMEM;
    int fd = fd_alloc();
    if (fd < 0)
        return -LERR_NOMEM;
    struct usock *s = &usocks[si];
    memset(s, 0, sizeof *s);
    s->used = 1;
    s->nref = 1;
    s->peer = -1;
    sock_install(fd, si, type);
    return fd;
}

/* socketpair: two unnamed endpoints, already connected to each other. Streams
 * only; the ring keeps no message boundaries. */
static long
do_socketpair(int domain, int type, int protocol, uint64_t usv)
{
    if (domain != AF_UNIX)
        return -LERR_AFNOSUPPORT;
    if ((type & SOCK_TYPE_MASK) != SOCK_STREAM)
        return -LERR_SOCKTNOSUPPORT;
    if (type & ~(SOCK_TYPE_MASK | SOCK_NONBLOCK | SOCK_CLOEXEC))
        return -LERR_INVAL;
    if (protocol != 0 && protocol != AF_UNIX)
        return -LERR_INVAL;

    int si[2], sv[2];
    for (int i = 0; i < 2; i++) {
        si[i] = usock_alloc();
        sv[i] = si[i] < 0 ? -1 : fd_alloc();
        if (sv[i] < 0) {
            if (i == 1) {               /* undo the first half */
                fds[sv[0]].used = 0;
                usocks[si[0]].used = 0;
            }
            return -LERR_NOMEM;
        }
        struct usock *s = &usocks[si[i]];
        memset(s, 0, sizeof *s);
        s->used = 1;
        s->nref = 1;
        s->peer = -1;
        sock_install(sv[i], si[i], type);
    }
    usocks[si[0]].peer = si[1];
    usocks[si[1]].peer = si[0];
    if (copy_to_user(usv, sv, sizeof sv) < 0) {
        do_close(sv[0]);
        do_close(sv[1]);
        return -LERR_FAULT;
    }
    return 0;
}

static long
do_bind(long fd, uint64_t uaddr, uint64_t addrlen)
{
    struct lfd *f = fd_get(fd);
    if (!f)
        return -LERR_BADF;
    if (f->kind == FD_INET) {
        struct isock *s = &isocks[f->sidx];
        if (s->bound)
            return -LERR_INVAL;
        uint32_t addr;
        uint16_t port;
        long e = read_sin(uaddr, addrlen, &addr, &port);
        if (e < 0)
            return e;
        if (port == 0)
            port = inet_alloc_ephem(s->type);
        else {
            for (int i = 0; i < ISOCK_MAX; i++)
                if (isocks[i].used && isocks[i].bound &&
                    isocks[i].type == s->type && isocks[i].lport == port &&
                    (isocks[i].listening || s->type == SOCK_DGRAM))
                    return -LERR_ADDRINUSE;
        }
        s->laddr = addr;
        s->lport = port;
        s->bound = 1;
        return 0;
    }
    if (f->kind != FD_SOCK)
        return -LERR_NOTSOCK;
    struct usock *s = &usocks[f->sidx];
    if (s->bound)
        return -LERR_INVAL;
    char path[USOCK_PATHMAX];
    long e = read_sun(uaddr, addrlen, path, sizeof path);
    if (e < 0)
        return e;
    for (int i = 0; i < USOCK_MAX; i++)
        if (usocks[i].used && usocks[i].bound && strcmp(usocks[i].path, path) == 0)
            return -LERR_ADDRINUSE;
    char skey[RAMFS_NAME];
    resolve_path(path, skey, sizeof skey);
    int pr = may_parent_write(skey, NULL, NULL);
    if (pr < 0)
        return pr;
    size_t n = 0;
    while (path[n] && n < USOCK_PATHMAX - 1) { s->path[n] = path[n]; n++; }
    s->path[n] = '\0';
    s->bound = 1;
    s->mode = 0777 & ~lproc_cur->sh->umask;
    s->uid = lproc_cur->sh->euid;
    s->gid = lproc_cur->sh->egid;
    return 0;
}

/* Index of the bound AF_UNIX socket whose path normalizes to `key`, or -1.
 * bind records a path but creates no file, so this lets stat report S_IFSOCK at
 * that name (what `test -S` and a readiness poll look for) instead of ENOENT. */
static int
usock_bound_key(const char *key)
{
    for (int i = 0; i < USOCK_MAX; i++) {
        if (!usocks[i].used || !usocks[i].bound)
            continue;
        char k[RAMFS_NAME];
        norm_key(usocks[i].path, k, sizeof k);
        if (strcmp(k, key) == 0)
            return i;
    }
    return -1;
}

static long
do_listen(long fd, int backlog)
{
    struct lfd *f = fd_get(fd);
    if (!f)
        return -LERR_BADF;
    if (f->kind == FD_INET) {
        struct isock *s = &isocks[f->sidx];
        if (s->type != SOCK_STREAM)
            return -LERR_NOTSUP;
        if (!s->bound) {
            s->laddr = 0;
            s->lport = inet_alloc_ephem(SOCK_STREAM);
            s->bound = 1;
        }
        s->listening = 1;
        s->backlog = backlog < 1 ? 1
                   : (backlog > ISOCK_BACKLOG ? ISOCK_BACKLOG : backlog);
        return 0;
    }
    if (f->kind != FD_SOCK)
        return -LERR_NOTSOCK;
    struct usock *s = &usocks[f->sidx];
    if (!s->bound)
        return -LERR_INVAL;
    s->listening = 1;
    s->backlog = backlog < 1 ? 1
               : (backlog > USOCK_BACKLOG ? USOCK_BACKLOG : backlog);
    return 0;
}

static long
do_connect(long fd, uint64_t uaddr, uint64_t addrlen)
{
    struct lfd *f = fd_get(fd);
    if (!f)
        return -LERR_BADF;
    if (f->kind == FD_INET) {
        struct isock *s = &isocks[f->sidx];
        if (s->listening)
            return -LERR_INVAL;
        uint32_t addr;
        uint16_t port;
        long e = read_sin(uaddr, addrlen, &addr, &port);
        if (e < 0)
            return e;
        if (s->type == SOCK_DGRAM) {
            s->raddr = addr;
            s->rport = port;
            s->connected = 1;
            if (!s->bound) {
                s->laddr = 0x7f000001U;
                s->lport = inet_alloc_ephem(SOCK_DGRAM);
                s->bound = 1;
            }
            return 0;
        }
        if (s->peer >= 0 || s->nethandle >= 0)
            return -LERR_ISCONN;
        if (isock_is_loopback(addr)) {
            int li = -1;
            for (int i = 0; i < ISOCK_MAX; i++)
                if (isocks[i].used && isocks[i].type == SOCK_STREAM &&
                    isocks[i].listening && isocks[i].lport == port &&
                    (isocks[i].laddr == 0 || addr == 0 || isocks[i].laddr == addr)) {
                    li = i;
                    break;
                }
            if (li < 0)
                return -LERR_CONNREFUSED;
            struct isock *L = &isocks[li];
            if (L->acceptq_n >= L->backlog)
                return -LERR_CONNREFUSED;
            int sv = isock_alloc();
            if (sv < 0)
                return -LERR_CONNREFUSED;
            if (!s->bound) {
                s->laddr = 0x7f000001U;
                s->lport = inet_alloc_ephem(SOCK_STREAM);
                s->bound = 1;
            }
            struct isock *S = &isocks[sv];
            memset(S, 0, sizeof *S);
            S->used = 1;
            S->nref = 0;
            S->type = SOCK_STREAM;
            S->bound = 1;
            S->connected = 1;
            S->laddr = L->laddr ? L->laddr : 0x7f000001U;
            S->lport = L->lport;
            S->raddr = s->laddr;
            S->rport = s->lport;
            S->peer = f->sidx;
            S->nethandle = -1;
            s->raddr = S->laddr;
            s->rport = S->lport;
            s->connected = 1;
            s->peer = sv;
            L->acceptq[(L->acceptq_head + L->acceptq_n) % ISOCK_BACKLOG] = sv;
            L->acceptq_n++;
            lx_wake_chan(L);
            return 0;
        }
        char target[64];
        inet_fmt_ipv4(target, sizeof target, "tcp", addr, port);
        int h = net_dial(target);
        if (h < 0)
            return -LERR_CONNREFUSED;
        s->nethandle = h;
        s->raddr = addr;
        s->rport = port;
        s->connected = 1;
        return 0;
    }
    if (f->kind != FD_SOCK)
        return -LERR_NOTSOCK;
    struct usock *s = &usocks[f->sidx];
    if (s->listening)
        return -LERR_INVAL;
    if (s->peer >= 0)
        return -LERR_ISCONN;
    char path[USOCK_PATHMAX];
    long e = read_sun(uaddr, addrlen, path, sizeof path);
    if (e < 0)
        return e;
    int li = -1;
    for (int i = 0; i < USOCK_MAX; i++)
        if (usocks[i].used && usocks[i].listening && usocks[i].bound &&
            strcmp(usocks[i].path, path) == 0) {
            li = i;
            break;
        }
    if (li < 0)
        return -LERR_CONNREFUSED;
    struct usock *L = &usocks[li];
    char skey[RAMFS_NAME];
    resolve_path(path, skey, sizeof skey);
    int sr = may_search_path(skey, 0);
    if (sr < 0)
        return sr;
    if (!may_access(L->uid, L->gid, L->mode, 0, ACC_W, 0))
        return -LERR_ACCES;
    if (L->acceptq_n >= L->backlog)
        return -LERR_CONNREFUSED;
    int sv = usock_alloc();
    if (sv < 0)
        return -LERR_CONNREFUSED;
    struct usock *S = &usocks[sv];
    memset(S, 0, sizeof *S);
    S->used = 1;
    S->nref = 0;                        /* held by the accept queue until accept */
    S->peer = f->sidx;
    size_t n = 0;                       /* the accepted side's local name */
    while (L->path[n] && n < USOCK_PATHMAX - 1) { S->path[n] = L->path[n]; n++; }
    S->path[n] = '\0';
    s->peer = sv;
    L->acceptq[(L->acceptq_head + L->acceptq_n) % USOCK_BACKLOG] = sv;
    L->acceptq_n++;
    lx_wake_chan(L);
    return 0;
}

static long
do_accept(long fd, uint64_t uaddr, uint64_t uaddrlen, int flags)
{
    struct lfd *f = fd_get(fd);
    if (!f)
        return -LERR_BADF;
    if (f->kind == FD_INET) {
        struct isock *s = &isocks[f->sidx];
        if (!s->listening)
            return -LERR_INVAL;
        int nb = (f->oflags & O_NONBLOCK) || (flags & SOCK_NONBLOCK);
        while (s->acceptq_n == 0) {
            if (nb)
                return -LERR_AGAIN;
            lx_sleep_on(s);
            signal_killpoint();
            if (signal_deliverable())
                return -LERR_RESTARTSYS;
        }
        int sv = s->acceptq[s->acceptq_head];
        s->acceptq_head = (s->acceptq_head + 1) % ISOCK_BACKLOG;
        s->acceptq_n--;
        int nfd = fd_alloc();
        if (nfd < 0) {
            struct isock *S = &isocks[sv];
            if (S->peer >= 0) {
                isocks[S->peer].peer_closed = 1;
                isocks[S->peer].peer = -1;
            }
            S->used = 0;
            return -LERR_NOMEM;
        }
        isocks[sv].nref = 1;
        struct lfd *nf = &fds[nfd];
        memset(nf, 0, sizeof *nf);
        nf->used = 1;
        fd_set_kind(nf, FD_INET);
        nf->sidx = sv;
        nf->oflags = O_RDWR;
        if (flags & SOCK_NONBLOCK) nf->oflags |= O_NONBLOCK;
        if (flags & SOCK_CLOEXEC)  nf->cloexec = 1;
        write_sin(uaddr, uaddrlen, isocks[sv].raddr, isocks[sv].rport);
        return nfd;
    }
    if (f->kind != FD_SOCK)
        return -LERR_NOTSOCK;
    struct usock *s = &usocks[f->sidx];
    if (!s->listening)
        return -LERR_INVAL;
    int nb = (f->oflags & O_NONBLOCK) || (flags & SOCK_NONBLOCK);
    while (s->acceptq_n == 0) {
        if (nb)
            return -LERR_AGAIN;
        lx_sleep_on(s);
        signal_killpoint();
        if (signal_deliverable())
            return -LERR_RESTARTSYS;
    }
    int sv = s->acceptq[s->acceptq_head];
    s->acceptq_head = (s->acceptq_head + 1) % USOCK_BACKLOG;
    s->acceptq_n--;
    int nfd = fd_alloc();
    if (nfd < 0) {                      /* no fd: drop the connection */
        struct usock *S = &usocks[sv];
        if (S->peer >= 0) {
            usocks[S->peer].peer_closed = 1;
            usocks[S->peer].peer = -1;
        }
        S->used = 0;
        return -LERR_NOMEM;
    }
    usocks[sv].nref = 1;
    struct lfd *nf = &fds[nfd];
    memset(nf, 0, sizeof *nf);
    nf->used = 1;
    fd_set_kind(nf, FD_SOCK);
    nf->sidx = sv;
    nf->oflags = O_RDWR;
    if (flags & SOCK_NONBLOCK) nf->oflags |= O_NONBLOCK;
    if (flags & SOCK_CLOEXEC)  nf->cloexec = 1;
    write_sun(uaddr, uaddrlen, "");     /* the connecting peer is unnamed */
    return nfd;
}

static long
do_getsockname(long fd, uint64_t uaddr, uint64_t ulen)
{
    struct lfd *f = fd_get(fd);
    if (!f)
        return -LERR_BADF;
    if (f->kind == FD_INET) {
        struct isock *s = &isocks[f->sidx];
        return write_sin(uaddr, ulen, s->laddr, s->lport);
    }
    if (f->kind != FD_SOCK)
        return -LERR_NOTSOCK;
    return write_sun(uaddr, ulen, usocks[f->sidx].path);
}

static long
do_getpeername(long fd, uint64_t uaddr, uint64_t ulen)
{
    struct lfd *f = fd_get(fd);
    if (!f)
        return -LERR_BADF;
    if (f->kind == FD_INET) {
        struct isock *s = &isocks[f->sidx];
        if (!s->connected)
            return -LERR_NOTCONN;
        return write_sin(uaddr, ulen, s->raddr, s->rport);
    }
    if (f->kind != FD_SOCK)
        return -LERR_NOTSOCK;
    struct usock *s = &usocks[f->sidx];
    if (s->peer < 0)
        return -LERR_NOTCONN;
    return write_sun(uaddr, ulen, usocks[s->peer].path);
}

static long
do_shutdown(long fd, int how)
{
    struct lfd *f = fd_get(fd);
    if (!f)
        return -LERR_BADF;
    if (f->kind == FD_INET) {
        struct isock *s = &isocks[f->sidx];
        if (how == SHUT_RD || how == SHUT_RDWR) {
            s->shut_rd = 1;
            lx_wake_chan(s);
        }
        if (how == SHUT_WR || how == SHUT_RDWR) {
            s->shut_wr = 1;
            if (s->peer >= 0)
                lx_wake_chan(&isocks[s->peer]);
        }
        return 0;
    }
    if (f->kind != FD_SOCK)
        return -LERR_NOTSOCK;
    struct usock *s = &usocks[f->sidx];
    if (how == SHUT_RD || how == SHUT_RDWR) {
        s->shut_rd = 1;
        lx_wake_chan(s);
    }
    if (how == SHUT_WR || how == SHUT_RDWR) {
        s->shut_wr = 1;
        if (s->peer >= 0)               /* its reads EOF; its writes still work */
            lx_wake_chan(&usocks[s->peer]);
    }
    return 0;
}

static long
do_setsockopt(long fd, uint64_t optval, uint64_t optlen)
{
    struct lfd *f = fd_get(fd);
    (void)optval; (void)optlen;
    if (!f)
        return -LERR_BADF;
    if (f->kind != FD_SOCK && f->kind != FD_INET)
        return -LERR_NOTSOCK;
    return 0;                           /* accept and ignore every option */
}

static long
do_getsockopt(long fd, uint64_t optval, uint64_t optlenptr)
{
    struct lfd *f = fd_get(fd);
    if (!f)
        return -LERR_BADF;
    if (f->kind != FD_SOCK && f->kind != FD_INET)
        return -LERR_NOTSOCK;
    int val = 0;                        /* SO_ERROR and all others report 0 */
    uint32_t olen = 0;
    if (optlenptr && copy_from_user(&olen, optlenptr, sizeof olen) < 0)
        return -LERR_FAULT;
    uint32_t n = olen < sizeof val ? olen : sizeof val;
    if (optval && n && copy_to_user(optval, &val, n) < 0)
        return -LERR_FAULT;
    uint32_t full = sizeof val;
    if (optlenptr && copy_to_user(optlenptr, &full, sizeof full) < 0)
        return -LERR_FAULT;
    return 0;
}

struct linux_msghdr {
    uint64_t msg_name;
    uint32_t msg_namelen;
    uint32_t _pad0;
    uint64_t msg_iov;
    uint64_t msg_iovlen;
    uint64_t msg_control;
    uint64_t msg_controllen;
    uint32_t msg_flags;
    uint32_t _pad1;
};

struct linux_cmsghdr {
    uint64_t cmsg_len;
    int32_t  cmsg_level;
    int32_t  cmsg_type;
};

#define CMSG_ALIGN8(n) (((uint64_t)(n) + 7ULL) & ~7ULL)

static long
do_sendmsg(long fd, uint64_t umsg, int flags)
{
    struct lfd *f = fd_get(fd);
    if (!f)
        return -LERR_BADF;
    if (f->kind != FD_SOCK && f->kind != FD_INET)
        return -LERR_NOTSOCK;

    struct linux_msghdr mh;
    if (copy_from_user(&mh, umsg, sizeof mh) < 0)
        return -LERR_FAULT;
    if (mh.msg_iovlen > 1024)
        return -LERR_INVAL;

    if (f->kind == FD_INET) {
        struct isock *is = &isocks[f->sidx];
        if (is->type == SOCK_DGRAM) {
            uint32_t daddr = is->raddr;
            uint16_t dport = is->rport;
            if (mh.msg_name) {
                long e = read_sin(mh.msg_name, mh.msg_namelen, &daddr, &dport);
                if (e < 0)
                    return e;
            } else if (!is->connected) {
                return -LERR_NOTCONN;
            }
            unsigned long tot = 0;
            for (uint64_t i = 0; i < mh.msg_iovlen; i++) {
                uint64_t iov[2];
                if (copy_from_user(iov, mh.msg_iov + i * 16, sizeof iov) < 0)
                    return -LERR_FAULT;
                if (iov[1] > 65507 - tot)
                    return -LERR_INVAL;
                tot += (unsigned long)iov[1];
            }
            uint8_t *kbuf = tot ? kmalloc(tot) : NULL;
            if (tot && !kbuf)
                return -LERR_NOMEM;
            unsigned long off = 0;
            for (uint64_t i = 0; i < mh.msg_iovlen; i++) {
                uint64_t iov[2];
                if (copy_from_user(iov, mh.msg_iov + i * 16, sizeof iov) < 0 ||
                    (iov[1] && copy_from_user(kbuf + off, iov[0], (size_t)iov[1]) < 0)) {
                    if (kbuf) kfree(kbuf);
                    return -LERR_FAULT;
                }
                off += (unsigned long)iov[1];
            }
            long r = inet_udp_send(is, kbuf, tot, daddr, dport);
            if (kbuf) kfree(kbuf);
            return r;
        }
        int saved = f->oflags;
        if (flags & MSG_DONTWAIT)
            f->oflags |= O_NONBLOCK;
        long total = 0;
        for (uint64_t i = 0; i < mh.msg_iovlen; i++) {
            uint64_t iov[2];
            if (copy_from_user(iov, mh.msg_iov + i * 16, sizeof iov) < 0) {
                f->oflags = saved;
                return total > 0 ? total : -LERR_FAULT;
            }
            if (iov[1] == 0)
                continue;
            long r = fd_write_user(f, iov[0], (unsigned long)iov[1], NULL);
            if (r < 0) {
                f->oflags = saved;
                return total > 0 ? total : r;
            }
            total += r;
            if ((unsigned long)r < (unsigned long)iov[1])
                break;
        }
        f->oflags = saved;
        return total;
    }

    struct usock *s = &usocks[f->sidx];
    if (s->listening)
        return -LERR_INVAL;
    if (s->peer < 0 || s->peer_closed || s->shut_wr ||
        usocks[s->peer].shut_rd)
        return -LERR_PIPE;

    /* Parse optional SCM_RIGHTS control messages before sending data. */
    int pass_fds[USOCK_MAXFDS];
    int npass = 0;
    if (mh.msg_control && mh.msg_controllen >= sizeof(struct linux_cmsghdr)) {
        uint64_t off = 0;
        while (off + sizeof(struct linux_cmsghdr) <= mh.msg_controllen) {
            struct linux_cmsghdr ch;
            if (copy_from_user(&ch, mh.msg_control + off, sizeof ch) < 0)
                return -LERR_FAULT;
            if (ch.cmsg_len < sizeof ch || off + ch.cmsg_len > mh.msg_controllen)
                return -LERR_INVAL;
            if (ch.cmsg_level == SOL_SOCKET && ch.cmsg_type == SCM_RIGHTS) {
                uint64_t dlen = ch.cmsg_len - sizeof ch;
                uint64_t nf = dlen / sizeof(int32_t);
                if ((uint64_t)npass + nf > USOCK_MAXFDS)
                    return -LERR_INVAL;
                for (uint64_t k = 0; k < nf; k++) {
                    int32_t ufd;
                    if (copy_from_user(&ufd,
                                       mh.msg_control + off + sizeof ch + k * 4,
                                       sizeof ufd) < 0)
                        return -LERR_FAULT;
                    if (!fd_get(ufd))
                        return -LERR_BADF;
                    pass_fds[npass++] = ufd;
                }
            }
            off += CMSG_ALIGN8(ch.cmsg_len);
        }
    }

    struct usock *peer = &usocks[s->peer];
    if (npass > 0 && peer->rights_n + npass > USOCK_MAXFDS)
        return -LERR_AGAIN;

    int saved_oflags = f->oflags;
    if (flags & MSG_DONTWAIT)
        f->oflags |= O_NONBLOCK;

    long total = 0;
    for (uint64_t i = 0; i < mh.msg_iovlen; i++) {
        uint64_t iov[2];
        if (copy_from_user(iov, mh.msg_iov + i * 16, sizeof iov) < 0) {
            f->oflags = saved_oflags;
            return total > 0 ? total : -LERR_FAULT;
        }
        if (iov[1] == 0)
            continue;
        long r = fd_write_user(f, iov[0], (unsigned long)iov[1], NULL);
        if (r < 0) {
            f->oflags = saved_oflags;
            return total > 0 ? total : r;
        }
        total += r;
        if ((unsigned long)r < (unsigned long)iov[1])
            break;
    }
    f->oflags = saved_oflags;

    /* Attach passed fds to the peer's in-flight queue and bump their refs. */
    for (int i = 0; i < npass; i++) {
        struct lfd *sf = fd_get(pass_fds[i]);
        if (!sf)
            continue;
        struct lfd copy = *sf;
        copy.cloexec = 0;
        if (copy.ops && copy.ops->ref)
            copy.ops->ref(&copy);
        peer->rights[peer->rights_n++] = copy;
    }
    if (npass > 0)
        lx_wake_chan(peer);
    return total;
}

static long
do_recvmsg(long fd, uint64_t umsg, int flags)
{
    struct lfd *f = fd_get(fd);
    if (!f)
        return -LERR_BADF;
    if (f->kind != FD_SOCK && f->kind != FD_INET)
        return -LERR_NOTSOCK;

    struct linux_msghdr mh;
    if (copy_from_user(&mh, umsg, sizeof mh) < 0)
        return -LERR_FAULT;
    if (mh.msg_iovlen > 1024)
        return -LERR_INVAL;

    if (f->kind == FD_INET && isocks[f->sidx].type == SOCK_DGRAM) {
        struct isock *is = &isocks[f->sidx];
        int nb = (f->oflags & O_NONBLOCK) || (flags & MSG_DONTWAIT);
        unsigned long cap = 0;
        for (uint64_t i = 0; i < mh.msg_iovlen; i++) {
            uint64_t iov[2];
            if (copy_from_user(iov, mh.msg_iov + i * 16, sizeof iov) < 0)
                return -LERR_FAULT;
            if (iov[1] > 65536 - cap)
                cap = 65536;
            else
                cap += (unsigned long)iov[1];
        }
        uint8_t *kbuf = cap ? kmalloc(cap) : NULL;
        if (cap && !kbuf)
            return -LERR_NOMEM;
        uint32_t sa = 0;
        uint16_t sp = 0;
        long r = inet_udp_recv(f, is, kbuf, cap, nb, &sa, &sp);
        if (r < 0) {
            if (kbuf) kfree(kbuf);
            return r;
        }
        unsigned long rem = (unsigned long)r, off = 0;
        for (uint64_t i = 0; i < mh.msg_iovlen && rem > 0; i++) {
            uint64_t iov[2];
            if (copy_from_user(iov, mh.msg_iov + i * 16, sizeof iov) < 0) {
                if (kbuf) kfree(kbuf);
                return -LERR_FAULT;
            }
            unsigned long n = rem < (unsigned long)iov[1] ? rem : (unsigned long)iov[1];
            if (n && copy_to_user(iov[0], kbuf + off, n) < 0) {
                if (kbuf) kfree(kbuf);
                return -LERR_FAULT;
            }
            off += n;
            rem -= n;
        }
        if (kbuf) kfree(kbuf);
        if (mh.msg_name && mh.msg_namelen >= 16) {
            uint8_t b[16];
            memset(b, 0, sizeof b);
            b[0] = AF_INET & 0xff;
            b[1] = (AF_INET >> 8) & 0xff;
            b[2] = (uint8_t)(sp >> 8);
            b[3] = (uint8_t)(sp & 0xff);
            b[4] = (uint8_t)(sa >> 24);
            b[5] = (uint8_t)(sa >> 16);
            b[6] = (uint8_t)(sa >> 8);
            b[7] = (uint8_t)(sa & 0xff);
            if (copy_to_user(mh.msg_name, b, 16) < 0)
                return -LERR_FAULT;
            mh.msg_namelen = 16;
        }
        mh.msg_controllen = 0;
        mh.msg_flags = 0;
        if (copy_to_user(umsg, &mh, sizeof mh) < 0)
            return -LERR_FAULT;
        return r;
    }

    int saved_oflags = f->oflags;
    if (flags & MSG_DONTWAIT)
        f->oflags |= O_NONBLOCK;

    long total = 0;
    for (uint64_t i = 0; i < mh.msg_iovlen; i++) {
        uint64_t iov[2];
        if (copy_from_user(iov, mh.msg_iov + i * 16, sizeof iov) < 0) {
            f->oflags = saved_oflags;
            return total > 0 ? total : -LERR_FAULT;
        }
        if (iov[1] == 0)
            continue;
        long r = fd_read_user(f, iov[0], (unsigned long)iov[1], NULL);
        if (r < 0) {
            f->oflags = saved_oflags;
            return total > 0 ? total : r;
        }
        total += r;
        if (total > 0)
            break;                      /* stream socket: return available data */
        if (r == 0)
            break;
    }
    f->oflags = saved_oflags;

    /* Deliver any in-flight SCM_RIGHTS fds into msg_control (AF_UNIX only). */
    uint64_t out_clen = 0;
    uint32_t out_flags = 0;
    if (f->kind == FD_SOCK && usocks[f->sidx].rights_n > 0) {
        struct usock *s = &usocks[f->sidx];
        int delivered = 0;
        if (mh.msg_control &&
            mh.msg_controllen >= sizeof(struct linux_cmsghdr) + sizeof(int32_t)) {
            int max_fit = (int)((mh.msg_controllen - sizeof(struct linux_cmsghdr))
                                / sizeof(int32_t));
            int want = s->rights_n < max_fit ? s->rights_n : max_fit;
            int32_t newfds[USOCK_MAXFDS];
            for (int i = 0; i < want; i++) {
                int nfd = fd_alloc();
                if (nfd < 0)
                    break;
                fds[nfd] = s->rights[i];
                fds[nfd].used = 1;
                fds[nfd].cloexec = (flags & MSG_CMSG_CLOEXEC) ? 1 : 0;
                newfds[delivered++] = nfd;
            }
            if (delivered > 0) {
                struct linux_cmsghdr ch;
                ch.cmsg_len = sizeof ch + (uint64_t)delivered * sizeof(int32_t);
                ch.cmsg_level = SOL_SOCKET;
                ch.cmsg_type = SCM_RIGHTS;
                if (copy_to_user(mh.msg_control, &ch, sizeof ch) < 0 ||
                    copy_to_user(mh.msg_control + sizeof ch, newfds,
                                 (size_t)delivered * sizeof(int32_t)) < 0)
                    return -LERR_FAULT;
                out_clen = CMSG_ALIGN8(ch.cmsg_len);
                if (out_clen > mh.msg_controllen)
                    out_clen = ch.cmsg_len;
            }
        }
        if (delivered < s->rights_n) {
            out_flags |= MSG_CTRUNC;
            for (int i = delivered; i < s->rights_n; i++) {
                if (s->rights[i].ops && s->rights[i].ops->close)
                    s->rights[i].ops->close(&s->rights[i]);
            }
        }
        s->rights_n = 0;
    }

    mh.msg_controllen = out_clen;
    mh.msg_flags = out_flags;
    if (copy_to_user(umsg, &mh, sizeof mh) < 0)
        return -LERR_FAULT;
    return total;
}

static long
do_read(long fd, uint64_t ubuf, unsigned long count)
{
    struct lfd *f = fd_get(fd);

    if (!f || !fd_mode_ok(f, 0))
        return -LERR_BADF;
    return fd_read_user(f, ubuf, count, NULL);
}

/* Positioned read into a kernel-accessible buffer, on an already validated
 * non-pipe/non-console fd. do_pread wraps it with the fd and user-buffer checks;
 * splice reuses it for a seekable end with an explicit offset. */
static long
pread_core(struct lfd *f, void *buf, unsigned long count, uint64_t off)
{
    if (f->kind == FD_DEV)
        return dev_read(f->devno, buf, count);  /* char device: offset ignored */
    if (f->kind == FD_RAM) {
        struct ramfile *rf = &ramfs[f->ridx];
        if (off >= rf->len)
            return 0;
        uint32_t avail = rf->len - (uint32_t)off;
        uint32_t n = count < avail ? (uint32_t)count : avail;
        memcpy(buf, rf->data + off, n);
        return n;
    }
    if (f->kind == FD_PROC) {
        struct proc_buf *pb = f->pbuf;
        if (!pb || off >= pb->len)
            return 0;
        uint32_t avail = pb->len - (uint32_t)off;
        uint32_t n = count < avail ? (uint32_t)count : avail;
        memcpy(buf, pb->data + off, n);
        return (long)n;
    }
    /* Fill the whole request from successive 9P chunks, stopping at EOF, so a
     * positioned read of a regular file returns the full count as on Linux (see
     * p9_fd_read). The fid is pinned across the loop (see p9_fd_read). */
    unsigned long done = 0;
    long rc;
    p9_pin(f->p9fid);
    for (;;) {
        if (done >= count) {
            rc = (long)done;
            break;
        }
        long n = p9_read(f->p9fid, off + done, (char *)buf + done,
                         (uint32_t)(count - done));
        if (n < 0) {
            rc = done ? (long)done : -LERR_INVAL;
            break;
        }
        if (n == 0) {
            rc = (long)done;            /* EOF */
            break;
        }
        done += (unsigned long)n;
    }
    p9_unpin(f->p9fid);
    return rc;
}

/* Positioned write from a kernel-accessible buffer, the mirror of pread_core. */
static long
pwrite_core(struct lfd *f, const void *buf, unsigned long count, uint64_t off)
{
    if (f->kind == FD_DEV)
        return dev_write(f->devno, buf, count);  /* char device: offset ignored */
    if (f->kind == FD_RAM) {
        struct ramfile *rf = &ramfs[f->ridx];
        uint64_t end = off + count;
        if (end < off || end > RAMFS_FILE_MAX ||
            ramfs_grow(rf, (uint32_t)end) < 0)
            return -LERR_NOMEM;
        if (off > rf->len)
            memset(rf->data + rf->len, 0, (size_t)(off - rf->len));
        memcpy(rf->data + off, buf, count);
        if ((uint32_t)end > rf->len)
            rf->len = (uint32_t)end;
        rf->mtime = fs_stamp();
        return (long)count;
    }
    if (f->is9w) {
        unsigned long done = 0;         /* pin the fid across the loop, as
                                         * in pread_core */
        p9_pin(f->p9fid);
        while (done < count) {
            long n = p9_write(f->p9fid, off + done,
                              (const char *)buf + done, (uint32_t)(count - done));
            if (n <= 0)
                break;
            done += (unsigned long)n;
        }
        p9_unpin(f->p9fid);
        if (done == 0 && count > 0)
            return -LERR_ROFS;
        return (long)done;
    }
    return -LERR_BADF;                  /* read-only bundle file */
}

/* pread: read at an explicit offset without moving the fd cursor. The dynamic
 * linker reads library program headers this way. Pipes and the console have no
 * position, so they are rejected. */
static long
do_pread(long fd, uint64_t ubuf, unsigned long count, uint64_t off)
{
    struct lfd *f = fd_get(fd);

    if (!f || f->kind == FD_CON || f->kind == FD_PIPE || f->kind == FD_DIR)
        return -LERR_BADF;
    if (!fd_mode_ok(f, 0))
        return -LERR_BADF;
    return fd_read_user(f, ubuf, count, &off);
}

/* pwrite: write at an explicit offset without disturbing the fd's own
 * position, the mirror of do_pread. A ram file grows to fit; a writable 9P
 * file writes through to the host at off. Pipes, the console and directories
 * have no position, so they are rejected, as on Linux. */
static long
do_pwrite(long fd, uint64_t ubuf, unsigned long count, uint64_t off)
{
    struct lfd *f = fd_get(fd);

    if (!f || f->kind == FD_CON || f->kind == FD_PIPE || f->kind == FD_DIR)
        return -LERR_BADF;
    if (!fd_mode_ok(f, 1))
        return -LERR_BADF;
    return fd_write_user(f, ubuf, count, &off);
}

/* splice(fd_in, off_in, fd_out, off_out, len, flags): move up to len bytes
 * between two descriptors, one of which must be a pipe, without passing the
 * data through userspace. We bounce it through a kernel buffer: the stream end
 * (a NULL offset) reads or writes through its backend ops (so a pipe blocks and
 * reports EOF as a normal read does), and a non-NULL offset drives the seekable
 * end through pread_core/pwrite_core and is advanced in place. One chunk per
 * call, like Linux, which may return a short count; callers loop until 0. GNU
 * grep uses this to drain its input to /dev/null, and a real kernel always has
 * splice, so returning ENOSYS made grep treat it as a fatal input error. */
#define SPLICE_CHUNK 65536
static long
do_splice(long fd_in, uint64_t uoff_in, long fd_out, uint64_t uoff_out,
          unsigned long len, unsigned int flags)
{
    (void)flags;
    struct lfd *fin = fd_get(fd_in);
    struct lfd *fout = fd_get(fd_out);
    if (!fin || !fout || !fd_mode_ok(fin, 0) || !fd_mode_ok(fout, 1))
        return -LERR_BADF;
    if (fin->kind != FD_PIPE && fout->kind != FD_PIPE)
        return -LERR_INVAL;             /* splice needs one pipe end */
    if ((fin->kind == FD_PIPE && uoff_in) || (fout->kind == FD_PIPE && uoff_out))
        return -LERR_SPIPE;             /* an offset on the pipe end is ESPIPE */
    if (len == 0)
        return 0;
    if (len > SPLICE_CHUNK)
        len = SPLICE_CHUNK;

    int64_t in_off = -1, out_off = -1;
    if (uoff_in && copy_from_user(&in_off, uoff_in, sizeof in_off) != 0)
        return -LERR_FAULT;
    if (uoff_out && copy_from_user(&out_off, uoff_out, sizeof out_off) != 0)
        return -LERR_FAULT;

    char *buf = ubuf_get(len);
    if (!buf)
        return -LERR_NOMEM;

    long got = uoff_in ? pread_core(fin, buf, len, (uint64_t)in_off)
                       : fin->ops->read(fin, buf, len);
    if (got <= 0) {
        ubuf_put();
        return got;                     /* 0 at EOF, or a negative errno */
    }
    long put = uoff_out ? pwrite_core(fout, buf, (unsigned long)got, (uint64_t)out_off)
                        : fout->ops->write(fout, buf, (unsigned long)got);
    ubuf_put();
    if (put < 0)
        return put;
    if (uoff_in && put > 0) {
        in_off += put;
        copy_to_user(uoff_in, &in_off, sizeof in_off);
    }
    if (uoff_out && put > 0) {
        out_off += put;
        copy_to_user(uoff_out, &out_off, sizeof out_off);
    }
    return put;
}

/* sendfile(out_fd, in_fd, offset, count): copy up to count bytes from a
 * seekable in_fd to out_fd, like splice but with no pipe requirement. When
 * offset is non-NULL the copy starts there and advances it in place without
 * moving the file position; when NULL it reads from and advances in_fd's own
 * position. One chunk per call, as on Linux; callers loop. busybox cat and cp
 * use it, and it returned ENOSYS before. */
static long
do_sendfile(long out_fd, long in_fd, uint64_t uoff, unsigned long count)
{
    struct lfd *fin = fd_get(in_fd);
    struct lfd *fout = fd_get(out_fd);
    if (!fin || !fout || !fd_mode_ok(fin, 0) || !fd_mode_ok(fout, 1))
        return -LERR_BADF;
    if (fin->kind == FD_PIPE || fin->kind == FD_CON || fin->kind == FD_DIR)
        return -LERR_INVAL;             /* the source must be seekable */
    if (count == 0)
        return 0;
    if (count > SPLICE_CHUNK)
        count = SPLICE_CHUNK;

    int64_t off = 0;
    uint64_t pos;
    if (uoff) {
        if (copy_from_user(&off, uoff, sizeof off) != 0)
            return -LERR_FAULT;
        pos = (uint64_t)off;
    } else {
        pos = fin->of ? fin->of->pos : 0;
    }

    char *buf = ubuf_get(count);
    if (!buf)
        return -LERR_NOMEM;

    long got = pread_core(fin, buf, count, pos);
    if (got <= 0) {
        ubuf_put();
        return got;
    }
    long put = fout->ops->write(fout, buf, (unsigned long)got);
    ubuf_put();
    if (put < 0)
        return put;
    if (uoff) {
        off += put;
        copy_to_user(uoff, &off, sizeof off);
    } else if (fin->of) {
        fin->of->pos += (uint64_t)put;
    }
    return put;
}

static long
do_close(long fd)
{
    struct lfd *f = fd_get(fd);

    if (!f)
        return -LERR_BADF;
    if (f->ops && f->ops->close)
        f->ops->close(f);               /* drop one backend reference */
    f->used = 0;                        /* release the descriptor slot */
    return 0;
}

static long
do_lseek(long fd, long off, long whence)
{
    struct lfd *f = fd_get(fd);

    if (!f)
        return -LERR_BADF;
    /* A /dev character device has no meaningful position; a seek on it is a
     * no-op that reports offset 0, as /dev/null and friends do on Linux. */
    if (f->kind == FD_DEV)
        return 0;
    /* A pipe or the console is not seekable, whatever fd number it sits on.
     * A file-backed fd is seekable even when it has been moved onto 0, 1 or 2
     * by a redirect, which is exactly what grep does: lseek(0, 0, SEEK_CUR). */
    if (f->kind == FD_CON || f->kind == FD_PIPE)
        return -LERR_SPIPE;
    if (whence != SEEK_SET && whence != SEEK_CUR && whence != SEEK_END)
        return -LERR_INVAL;
    uint64_t end = f->kind == FD_RAM ? ramfs[f->ridx].len :
                   f->kind == FD_PROC ? (f->pbuf ? f->pbuf->len : 0) : f->size;
    struct ofile *of = f->of;
    of->nref++;
    of_lock(of);
    uint64_t base = (whence == SEEK_CUR) ? of->pos :
                    (whence == SEEK_END) ? end : 0;
    of->pos = base + (uint64_t)off;
    long pos = (long)of->pos;
    of_unlock(of);
    ofile_unref(of);
    return pos;
}

/* Set an overlay file's length to len, zero-filling an extension (ftruncate
 * semantics). The buffer only ever grows; a shrink just lowers len. */
static long
ramfs_set_len(struct ramfile *rf, uint64_t len)
{
    if (len > RAMFS_FILE_MAX)
        return -LERR_NOMEM;
    if ((uint32_t)len > rf->len) {
        if (ramfs_grow(rf, (uint32_t)len) < 0)
            return -LERR_NOMEM;
        memset(rf->data + rf->len, 0, (size_t)((uint32_t)len - rf->len));
    }
    rf->len = (uint32_t)len;
    rf->mtime = fs_stamp();
    return 0;
}

/* ftruncate(fd, len): resize an open regular file to len. An overlay file is
 * resized in memory; a writable host-mount file (FD_9P opened rw) is truncated
 * on the host over 9P. A linker and libelf (objtool's elf_update) call this to
 * size their output after writing it, so without it a kernel link fails with
 * "cannot write data to file". A read-only or non-regular fd cannot be sized. */
static long
do_ftruncate(long fd, uint64_t len)
{
    struct lfd *f = fd_get(fd);

    if (!f)
        return -LERR_BADF;
    if (!fd_mode_ok(f, 1))
        return -LERR_INVAL;
    if (f->kind == FD_RAM) {
        long r = ramfs_set_len(&ramfs[f->ridx], len);
        if (r == 0)
            f->size = len;
        return r;
    }
    if (f->kind == FD_9P && f->is9w) {
        if (p9_truncate(f->p9fid, len) != 0)
            return -LERR_INVAL;
        f->size = len;
        return 0;
    }
    /* A read-only file, a directory, a pipe, the console, a device or a socket
     * cannot be truncated; Linux returns EINVAL for a non-regular target. */
    return -LERR_INVAL;
}

/* truncate(path, len): the path-named form. Resolve against the overlay first,
 * then the host mount, mirroring ftruncate's two backends. */
static long
do_truncate(const char *path, uint64_t len)
{
    char key[RAMFS_NAME];
    resolve_path(path, key, sizeof key);
    int prc = proc_resolve_links(key, sizeof key, 1);
    if (prc < 0)
        return prc;
    if (proc_is_key(key))
        return -LERR_ACCES;
    int sr = walk_key(key, sizeof key, 1, 0);
    if (sr < 0)
        return sr;

    int ri = ramfs_find(key);
    if (ri >= 0 && !ramfs[ri].is_dir) {
        if (!may_access(ramfs[ri].uid, ramfs[ri].gid, ramfs[ri].mode, 0,
                        ACC_W, 0))
            return -LERR_ACCES;
        return ramfs_set_len(&ramfs[ri], len);
    }
    if (ri >= 0)
        return -LERR_ISDIR;
    struct p9_stat st;
    if (stat_9p(key, 1, &st) != 0)
        return -LERR_NOENT;
    if (st.qid.type & P9_QTDIR)
        return -LERR_ISDIR;
    if (!may_access(st.uid, st.gid, st.mode, 0, ACC_W, 0))
        return -LERR_ACCES;
    if (!under_rw_mount(key))
        return -LERR_ROFS;

    uint32_t fid = fid_alloc();
    if (fid == 0)
        return -LERR_NOMEM;
    if (ns_walk(key, fid) != 0) {
        p9_clunk(fid);
        fid_release(fid);
        return -LERR_NOENT;
    }
    long r = p9_truncate(fid, len) == 0 ? 0 : -LERR_INVAL;
    p9_clunk(fid);
    fid_release(fid);
    return r;
}

/* An overlay inode is 0x10000+ri, so recover a created file's own mtime from it;
 * bundle files and other objects report the epoch. */
static uint64_t
mtime_of_ino(uint64_t ino)
{
    if (ino >= 0x10000 && ino < 0x10000 + (uint64_t)RAMFS_MAX)
        return ramfs[ino - 0x10000].mtime;
    return guest_epoch();
}

static void
fill_stat(struct linux_stat *s, int isdir, uint64_t size, uint64_t ino,
          uint64_t mtime)
{
    uint64_t mt = mtime ? mtime : mtime_of_ino(ino);
    memset(s, 0, sizeof *s);
    s->st_mode = isdir ? (S_IFDIR | 0755) : (S_IFREG | 0644);
    s->st_nlink = 1;
    s->st_size = (int64_t)size;
    s->st_blksize = 4096;
    s->st_blocks = (int64_t)((size + 511) / 512);
    s->st_ino = ino;
    s->st_atime = s->st_mtime = s->st_ctime = mt;
}

/* A name's type and permission bits, and a device node's number. mode is 0 when
 * the lookup has nothing better than the caller's default. */
struct special {
    uint32_t mode;                      /* S_IFMT type and permission bits */
    uint32_t rdev;
    uint32_t uid;
    uint32_t gid;
};

/* The type and mode behind /proc/<pid>/fd/<n> when the descriptor has no path
 * for the link to resolve to. key is a link proc_resolve_links left in place. */
static uint32_t
proc_fd_mode(const char *key)
{
    const char *rest = NULL, *end = NULL;
    struct lshared *sh = proc_find_sh(proc_parse_pos(key + 5, &rest));
    if (sh && rest && strncmp(rest, "task/", 5) == 0) {
        proc_parse_pos(rest + 5, &end);
        rest = end;
    }
    if (!sh || !rest || strncmp(rest, "fd/", 3) != 0)
        return S_IFLNK | 0777;
    int fd = proc_parse_pos(rest + 3, &end);
    if (fd < 0 || fd >= LINUX_NFD)
        return S_IFLNK | 0777;
    switch (sh->fdtab[fd].kind) {
    case FD_CON:
    case FD_DEV:  return S_IFCHR | 0666;
    case FD_PIPE: return S_IFIFO | 0600;
    case FD_SOCK:
    case FD_INET: return S_IFSOCK | 0777;
    default:      return S_IFREG | 0600;    /* eventfd, epoll */
    }
}

/* Resolve a normalized key's metadata (a ramfs file shadows the bundle, else
 * 9P). Returns 0 and fills the out-params, or a negative errno. follow says
 * whether a 9P symlink in the last place is resolved or described itself. */
static long
meta_key_at(const char *key, int follow, int *isdir, uint64_t *size,
            uint64_t *ino, uint64_t *mtime, struct special *sp)
{
    sp->mode = 0;
    sp->rdev = 0;
    sp->uid = 0;
    sp->gid = 0;
    if (mtime)
        *mtime = 0;                     /* 0 means: fall back to mtime_of_ino */
    if (proc_is_key(key) || devfd_is_key(key)) {
        /* The /dev/fd and /dev/std* aliases are /proc/self/fd; rewrite into
         * pkey. No extra buffer here: this runs on the 8 KiB init task stack
         * while the init program is being loaded. */
        char pkey[RAMFS_NAME];
        strlcpy(pkey, key, sizeof pkey);
        devfd_to_proc(pkey, sizeof pkey);
        int prc = proc_resolve_links(pkey, sizeof pkey, follow);
        if (prc < 0)
            return prc;
        if (proc_is_key(pkey)) {
            uint64_t pino = PROC_INO_BASE;
            int pt = proc_stat_leaf(pkey, &pino, NULL, 0);
            if (pt == PROC_NONE)
                return -LERR_NOENT;
            *isdir = (pt == PROC_DIR);
            *size = 0;
            *ino = pino;
            if (pt == PROC_LNK)
                sp->mode = follow ? proc_fd_mode(pkey) : S_IFLNK | 0777;
            else if (pt == PROC_REG)
                sp->mode = S_IFREG | 0444;
            if (pkey[4] == '/') {
                const char *rest = NULL;
                int pid = proc_parse_pos(pkey + 5, &rest);
                struct lshared *sh = proc_find_sh(pid);
                if (sh && sh->dumpable) {
                    sp->uid = sh->euid;
                    sp->gid = sh->egid;
                }
            }
            return 0;
        }
        key = pkey;
        return meta_key_at(pkey, follow, isdir, size, ino, mtime, sp);
    }
    int dk = dev_lookup(key);           /* a /dev node, or the /dev directory */
    if (dk) {
        *isdir = 0;
        *size = 0;
        *ino = DEV_INO_BASE + (uint64_t)dk;
        return 0;
    }
    if (dev_is_dir(key)) {
        *isdir = 1;
        *size = 0;
        *ino = DEV_INO_BASE;
        return 0;
    }
    int ri = ramfs_find(key);
    if (ri >= 0) {
        *isdir = ramfs[ri].is_dir;
        *size = ramfs[ri].is_dir ? 0 : ramfs[ri].len;
        *ino = (uint64_t)(0x10000 + ri);
        sp->mode = ramfs[ri].is_link ? S_IFLNK | 0777
                 : (ramfs[ri].is_dir ? S_IFDIR : S_IFREG) | ramfs[ri].mode;
        sp->uid = ramfs[ri].uid;
        sp->gid = ramfs[ri].gid;
        return 0;
    }
    struct p9_stat st;
    /* The root, or a directory implied by overlay files created below it. */
    if (key[0] == 0 || ramfs_has_desc(key)) {
        *isdir = 1;
        *size = 0;
        *ino = 1;
        if (stat_9p(key, 1, &st) == 0 && (st.qid.type & P9_QTDIR)) {
            sp->mode = S_IFDIR | (st.mode & 07777);
            sp->uid = st.uid;
            sp->gid = st.gid;
        } else if (strcmp(key, "tmp") == 0) {
            sp->mode = S_IFDIR | 01777;
        }
        return 0;
    }
    int su = usock_bound_key(key);      /* a bound AF_UNIX socket name */
    if (su >= 0) {
        *isdir = 0;
        *size = 0;
        *ino = SOCK_INO_BASE + (uint64_t)su;
        sp->mode = S_IFSOCK | usocks[su].mode;
        sp->uid = usocks[su].uid;
        sp->gid = usocks[su].gid;
        return 0;
    }
    if (stat_9p(key, follow, &st) != 0) {
        if (strcmp(key, "tmp") != 0)
            return -LERR_NOENT;
        *isdir = 1;                     /* an image without /tmp still has one */
        *size = 0;
        *ino = 1;
        sp->mode = S_IFDIR | 01777;
        return 0;
    }
    *isdir = (st.qid.type & P9_QTDIR) != 0;
    *size = st.length;
    *ino = st.qid.path;
    if (mtime)
        *mtime = st.mtime;              /* real host mtime, Unix seconds */
    uint32_t pmode = st.mode & 07777;
    if (*isdir && strcmp(key, "tmp") == 0 && (pmode & 01000) == 0)
        pmode = 01777;
    sp->mode = (st.ftype ? st.ftype : *isdir ? S_IFDIR : S_IFREG) | pmode;
    sp->uid = st.uid;
    sp->gid = st.gid;
    if (st.ftype)
        sp->rdev = st.rdev;
    return 0;
}

/* --- File permission checks --- */
static int
in_supp_groups(const struct lshared *sh, uint32_t gid)
{
    for (int i = 0; i < sh->ngroups; i++)
        if (sh->groups[i] == gid)
            return 1;
    return 0;
}

/* Check whether the current process has `want` (ACC_R/W/X) on an object with
 * (fuid, fgid, fmode, isdir). use_real uses real uid/gid (for access(2)). */
static int
may_access(uint32_t fuid, uint32_t fgid, uint32_t fmode, int isdir,
           int want, int use_real)
{
    if (want == 0 || !lproc_cur)
        return 1;
    const struct lshared *sh = lproc_cur->sh;
    uint32_t cuid = use_real ? sh->uid : sh->euid;
    uint32_t cgid = use_real ? sh->gid : sh->egid;
    if (cuid == 0) {
        if ((want & ACC_X) && !isdir && (fmode & 0111) == 0)
            return 0;
        return 1;
    }
    uint32_t perms;
    if (cuid == fuid)
        perms = (fmode >> 6) & 7;
    else if (cgid == fgid || in_supp_groups(sh, fgid))
        perms = (fmode >> 3) & 7;
    else
        perms = fmode & 7;
    return ((int)perms & want) == want;
}

/* Owner and mode of a directory on a path, remembered briefly. Every open by an
 * unprivileged process checks each directory above the file, and each check is
 * a 9P walk, getattr and clunk, which doubled the time of a compile. A change
 * made in the guest bumps dirc_gen and drops everything; one made on the host
 * side of a mount is seen when the entry expires. */
#define DIRC_N       64
#define DIRC_TTL_NS  1000000000ULL
struct dirc {
    char     key[RAMFS_NAME];
    uint64_t gen, until;                /* until 0: unused */
    uint32_t uid, gid, mode;
};
static struct dirc *dirc;

/* Returns 0 with the owner and mode, -ENOTDIR for anything but a directory, or
 * the lookup's error. */
static int
dir_meta(const char *key, uint32_t *uid, uint32_t *gid, uint32_t *mode)
{
    uint32_t h = 2166136261u;
    for (const char *p = key; *p; p++)
        h = (h ^ (uint8_t)*p) * 16777619u;
    if (!dirc) {
        dirc = kmalloc(DIRC_N * sizeof *dirc);
        if (dirc)
            memset(dirc, 0, DIRC_N * sizeof *dirc);
    }
    struct dirc *d = dirc ? &dirc[h % DIRC_N] : NULL;
    uint64_t now = guest_mono_ns(), gen = dirc_gen;
    if (d && d->until > now && d->gen == gen && strcmp(d->key, key) == 0) {
        *uid = d->uid;
        *gid = d->gid;
        *mode = d->mode;
        return 0;
    }
    int isdir = 0;
    uint64_t sz, ino;
    struct special sp;
    long rc = meta_key_at(key, 1, &isdir, &sz, &ino, NULL, &sp);
    if (rc != 0)
        return (int)rc;
    if (!isdir)
        return -LERR_NOTDIR;
    *uid = sp.uid;
    *gid = sp.gid;
    *mode = sp.mode ? (sp.mode & 07777) : 0755;
    if (d && !proc_is_key(key) && !devfd_is_key(key)) {
        /* gen is from before the lookup, which may have dropped the lock */
        strlcpy(d->key, key, sizeof d->key);
        d->gen = gen;
        d->until = now + DIRC_TTL_NS;
        d->uid = *uid;
        d->gid = *gid;
        d->mode = *mode;
    }
    return 0;
}

/* Check search (ACC_X) permission on every parent directory component of key. */
static int
may_search_path(const char *key, int use_real)
{
    if (!lproc_cur || !key || !key[0])
        return 0;
    const struct lshared *sh = lproc_cur->sh;
    if ((use_real ? sh->uid : sh->euid) == 0)
        return 0;
    char pfx[RAMFS_NAME];
    for (size_t i = 0; key[i]; i++) {
        if (key[i] != '/')
            continue;
        if (i >= sizeof pfx)
            return -LERR_NAMETOOLONG;
        memcpy(pfx, key, i);
        pfx[i] = 0;
        uint32_t uid, gid, m;
        int rc = dir_meta(pfx, &uid, &gid, &m);
        if (rc == -LERR_NOTDIR)
            return rc;
        if (rc != 0)
            continue;                   /* missing: the lookup itself says so */
        if (!may_access(uid, gid, m, 1, ACC_X, use_real))
            return -LERR_ACCES;
    }
    return 0;
}

/* Resolve a final overlay symlink like follow_link_key, checking search
 * permission on the directories leading to every name on the way: the link's
 * own as well as its target's. follow=0 checks the name as given. */
static int
walk_key(char *key, size_t n, int follow, int use_real)
{
    for (int depth = 0; depth < 16; depth++) {
        int r = may_search_path(key, use_real);
        if (r < 0)
            return r;
        if (!follow || !follow_link_once(key, n))
            return 0;
    }
    return -LERR_LOOP;
}

/* Extract parent directory key of `key` into `out` (empty string for root). */
static void
parent_key(const char *key, char *out, size_t cap)
{
    const char *sl = NULL;
    for (const char *p = key; *p; p++)
        if (*p == '/')
            sl = p;
    if (!sl) {
        out[0] = 0;
        return;
    }
    size_t n = (size_t)(sl - key);
    if (n >= cap)
        n = cap - 1;
    memcpy(out, key, n);
    out[n] = 0;
}

/* Check search permission along the path to `key`'s parent and write+search
 * permission on the parent directory itself. Optionally returns parent uid/mode. */
static int
may_parent_write(const char *key, uint32_t *puid, uint32_t *pmode)
{
    if (puid) *puid = 0;
    if (pmode) *pmode = 0755;
    if (!lproc_cur)
        return 0;
    int sr = may_search_path(key, 0);
    if (sr < 0)
        return sr;
    char pkey[RAMFS_NAME];
    parent_key(key, pkey, sizeof pkey);
    uint32_t uid, gid, m;
    int rc = dir_meta(pkey, &uid, &gid, &m);
    if (rc != 0)
        return rc;
    if (puid) *puid = uid;
    if (pmode) *pmode = m;
    if (!may_access(uid, gid, m, 1, ACC_W | ACC_X, 0))
        return -LERR_ACCES;
    return 0;
}

/* Sticky bit check on unlink/rmdir/rename: if the parent directory has 01000,
 * only root, the directory owner, or the entry owner may remove/rename it. */
static int
may_sticky_remove(uint32_t dir_uid, uint32_t dir_mode, uint32_t ent_uid)
{
    if (!lproc_cur || lproc_cur->sh->euid == 0)
        return 0;
    if ((dir_mode & 01000) == 0)
        return 0;
    uint32_t me = lproc_cur->sh->euid;
    if (me == dir_uid || me == ent_uid)
        return 0;
    return -LERR_PERM;
}

/* Whether the caller may take key's name out of its directory (unlink, rmdir,
 * the source of a rename): the name must exist, and the directory must be
 * writable and, if sticky, the entry or the directory must be the caller's. */
static int
may_remove(const char *key)
{
    int sr = may_search_path(key, 0);
    if (sr < 0)
        return sr;
    int isdir;
    uint64_t sz, ino;
    struct special sp;
    long rc = meta_key_at(key, 0, &isdir, &sz, &ino, NULL, &sp);
    if (rc != 0)
        return (int)rc;
    uint32_t puid, pmode;
    int pr = may_parent_write(key, &puid, &pmode);
    return pr < 0 ? pr : may_sticky_remove(puid, pmode, sp.uid);
}

/* Whether the caller owns an object of owner fuid, or is root. */
static int
is_owner(uint32_t fuid)
{
    return lproc_cur->sh->euid == 0 || lproc_cur->sh->euid == fuid;
}

/* The common case: links followed, special files not told apart. Callers that
 * hold a raw userspace path use meta_path, which applies the cwd first. */
static long
meta_key(const char *key, int *isdir, uint64_t *size, uint64_t *ino,
         uint64_t *mtime)
{
    struct special sp;
    return meta_key_at(key, 1, isdir, size, ino, mtime, &sp);
}

/* meta_key for a call that acts on the name itself, such as unlink or rename: a
 * final symlink is not followed, so a link counts as present even if it dangles
 * and is never taken for the directory it points at. */
static long
meta_name(const char *key, int *isdir, uint64_t *size, uint64_t *ino)
{
    struct special sp;
    return meta_key_at(key, 0, isdir, size, ino, NULL, &sp);
}

/* Metadata for a raw userspace path: resolve the cwd, then meta_key. */
static long
meta_path(const char *path, int *isdir, uint64_t *size, uint64_t *ino,
          uint64_t *mtime)
{
    char key[RAMFS_NAME];
    resolve_path(path, key, sizeof key);
    return meta_key(key, isdir, size, ino, mtime);
}

/* stat a path. follow=1 (stat) resolves a final-component symlink to its
 * target; follow=0 (lstat) stats the link itself and reports it as S_IFLNK. */
static long
do_stat_path(const char *path, uint64_t uout, int follow)
{
    struct linux_stat st, *out = &st;
    char key[RAMFS_NAME];
    resolve_path(path, key, sizeof key);
    int sr = walk_key(key, sizeof key, follow, 0);
    if (sr < 0)
        return sr;
    int isdir = 0;
    uint64_t size = 0, ino = 1, mtime = 0;
    struct special sp;
    long rc = meta_key_at(key, follow, &isdir, &size, &ino, &mtime, &sp);

    if (rc == 0) {
        fill_stat(out, isdir, size, ino, mtime);
        out->st_uid = sp.uid;
        out->st_gid = sp.gid;
        if (sp.mode) {
            out->st_mode = sp.mode;
            out->st_rdev = sp.rdev;
        } else {
            int dk = dev_lookup(key);
            if (dk) {
                out->st_mode = S_IFCHR | 0666;  /* a /dev character device */
                out->st_rdev = rdev_of_dev(dk);
            }
        }
        rc = copy_to_user(uout, &st, sizeof st);
    }
    return rc;
}

/* Create an overlay symlink: a ramfile flagged is_link whose data holds the
 * target path string. The target is stored verbatim and not resolved, so a
 * dangling or absolute target is kept as given (readlink returns it as-is).
 * Node's configure makes out/tools/bin/python point at the real interpreter. */
static long
do_symlink(const char *target, const char *linkpath)
{
    char key[RAMFS_NAME];
    resolve_path(linkpath, key, sizeof key);
    if (key[0] == 0)
        return -LERR_EXIST;             /* the root always exists */
    if (proc_is_key(key))
        return -LERR_ACCES;
    int sr = may_search_path(key, 0);
    if (sr < 0)
        return sr;
    int isdir;
    uint64_t sz, ino;
    if (meta_name(key, &isdir, &sz, &ino) == 0)
        return -LERR_EXIST;             /* overlay entry or bundle name taken */
    int pr = may_parent_write(key, NULL, NULL);
    if (pr < 0)
        return pr;
    int ri = ramfs_create(key, 0);
    if (ri < 0)
        return -LERR_NOMEM;             /* overlay table full */
    size_t tl = strlen(target);
    if (ramfs_grow(&ramfs[ri], (uint32_t)tl + 1) < 0) {
        ramfs_free_slot(ri);
        return -LERR_NOMEM;
    }
    memcpy(ramfs[ri].data, target, tl + 1);
    ramfs[ri].len = (uint32_t)tl;
    ramfs[ri].is_link = 1;
    dirc_gen++;
    return 0;
}

/* readlink: copy a symlink's stored target into the user buffer, truncated to bufsiz (no terminator, as Linux specifies). Returns the byte
 * count, -LERR_INVAL for a non-symlink, or -LERR_NOENT if nothing resolves. */
static long
do_readlink(const char *path, char *ubuf, long bufsiz)
{
    if (bufsiz <= 0)
        return -LERR_INVAL;
    char key[RAMFS_NAME];
    resolve_path(path, key, sizeof key);
    devfd_to_proc(key, sizeof key);
    if (proc_is_key(key)) {
        int prc = proc_resolve_links(key, sizeof key, 0);
        if (prc < 0)
            return prc;
        if (proc_is_key(key)) {
            if (key[4] == '/') {
                const char *rest = NULL;
                int pid = proc_parse_pos(key + 5, &rest);
                struct lshared *sh = proc_find_sh(pid);
                if (sh && rest && !proc_may_access(sh))
                    return -LERR_ACCES;
            }
            char target[RAMFS_NAME];
            int pt = proc_stat_leaf(key, NULL, target, sizeof target);
            if (pt == PROC_NONE)
                return -LERR_NOENT;
            if (pt != PROC_LNK)
                return -LERR_INVAL;
            long n = (long)strlen(target);
            if (n > bufsiz)
                n = bufsiz;
            if (copy_to_user((uint64_t)(uintptr_t)ubuf, target, (size_t)n) != 0)
                return -LERR_FAULT;
            return n;
        }
    }
    int sr = may_search_path(key, 0);
    if (sr < 0)
        return sr;
    int ri = ramfs_find(key);
    if (ri < 0) {
        int isdir;
        uint64_t size, ino;
        struct special sp;
        long rc = meta_key_at(key, 0, &isdir, &size, &ino, NULL, &sp);
        if (rc != 0)
            return rc;
        if ((sp.mode & P9_FT_MASK) != P9_FT_LNK)
            return -LERR_INVAL;

        char target[UPATH_MAX];
        uint32_t fid = fid_alloc();
        if (fid == 0)
            return -LERR_NOMEM;
        if (lwalk_9p(key, fid) != 0) {
            fid_release(fid);           /* lwalk_9p clunked on its failure */
            return -LERR_NOENT;
        }
        long n = p9_readlink(fid, target, sizeof target);
        p9_clunk(fid);
        fid_release(fid);
        if (n < 0)
            return -LERR_NOENT;
        if (n > bufsiz)
            n = bufsiz;
        if (copy_to_user((uint64_t)(uintptr_t)ubuf, target, (size_t)n) != 0)
            return -LERR_FAULT;
        return n;
    }
    if (!ramfs[ri].is_link)
        return -LERR_INVAL;
    uint32_t n = ramfs[ri].len;
    if ((long)n > bufsiz)
        n = (uint32_t)bufsiz;
    if (copy_to_user((uint64_t)(uintptr_t)ubuf, ramfs[ri].data, n) != 0)
        return -LERR_FAULT;
    return (long)n;
}

/* mkdir: create a writable-overlay directory. Fails if anything already
 * resolves at the path (an overlay entry, a bundle path, or an implicit
 * directory). mkdir -p ignores the resulting EEXIST. */
static long
do_mkdir(const char *path, long mode)
{
    char key[RAMFS_NAME];
    resolve_path(path, key, sizeof key);
    if (key[0] == 0)
        return -LERR_EXIST;             /* the root always exists */
    if (proc_is_key(key))
        return strcmp(key, "proc") == 0 ? -LERR_EXIST : -LERR_ACCES;
    int sr = may_search_path(key, 0);
    if (sr < 0)
        return sr;
    int isdir;
    uint64_t sz, ino;
    if (meta_name(key, &isdir, &sz, &ino) == 0)
        return -LERR_EXIST;
    int pr = may_parent_write(key, NULL, NULL);
    if (pr < 0)
        return pr;
    uint32_t perm = (uint32_t)mode & 01777 & ~lproc_cur->sh->umask;
    if (under_rw_mount(key))            /* land the directory on the host */
        return create_9p_dir(key, perm);
    int ri = ramfs_create(key, 1);
    if (ri < 0)
        return -LERR_NOMEM;
    ramfs[ri].mode = perm;
    return 0;
}

/* Whether a chmod to mode would leave permission bits have as they are. A name
 * whose mode cannot be changed accepts such a call, since the caller gets what
 * it asked for (chmod 666 /dev/null, chmod 1777 on an image's /tmp). */
static int
same_perm(uint32_t have, long mode)
{
    return (have & 0777) == ((uint32_t)mode & 0777);
}

static long
ram_chmod(struct ramfile *rf, long mode)
{
    const struct lshared *sh = lproc_cur->sh;
    if (!is_owner(rf->uid))
        return -LERR_PERM;
    uint32_t nm = (uint32_t)mode & 07777;
    if (sh->euid != 0 && sh->egid != rf->gid && !in_supp_groups(sh, rf->gid))
        nm &= ~02000u;                  /* setgid only for one's own group */
    rf->mode = nm;
    dirc_gen++;
    return 0;
}

/* chmod a path, following links. Overlay entries and bound sockets hold their
 * mode here; a writable host mount is changed over 9P (Tsetattr), which carries
 * only the low nine bits. Everything else is read-only. */
static long
do_chmod(const char *path, long mode)
{
    char key[RAMFS_NAME];
    resolve_path(path, key, sizeof key);
    devfd_to_proc(key, sizeof key);
    int prc = proc_resolve_links(key, sizeof key, 1);
    if (prc < 0)
        return prc;
    int sr = walk_key(key, sizeof key, 1, 0);
    if (sr < 0)
        return sr;
    if (proc_is_key(key))
        return -LERR_PERM;
    if (dev_lookup(key))
        return is_owner(0) && same_perm(0666, mode) ? 0 : -LERR_PERM;
    if (dev_is_dir(key))
        return is_owner(0) && same_perm(0755, mode) ? 0 : -LERR_PERM;

    int ri = ramfs_find(key);
    if (ri >= 0) {
        if (ramfs[ri].is_link)
            return -LERR_LOOP;
        return ram_chmod(&ramfs[ri], mode);
    }
    int su = usock_bound_key(key);
    if (su >= 0) {
        if (lproc_cur->sh->euid != 0 && lproc_cur->sh->euid != usocks[su].uid)
            return -LERR_PERM;
        usocks[su].mode = (uint32_t)mode & 07777;
        return 0;
    }

    struct p9_stat st;
    if (stat_9p(key, 1, &st) != 0) {
        /* A directory implied by the overlay files below it: make it real. */
        if (key[0] != 0 && !ramfs_has_desc(key))
            return -LERR_NOENT;
        if (!is_owner(0))
            return -LERR_PERM;
        ri = ramfs_create(key, 1);
        if (ri < 0)
            return -LERR_NOMEM;
        ramfs[ri].mode = (uint32_t)mode & 07777;
        return 0;
    }
    if (!is_owner(st.uid))
        return -LERR_PERM;
    if (!under_rw_mount(key))
        return same_perm(st.mode, mode) ? 0 : -LERR_ROFS;
    uint32_t fid = fid_alloc();
    if (fid == 0)
        return -LERR_NOMEM;
    long rc = -LERR_NOENT;
    if (ns_walk(key, fid) == 0)
        rc = p9_chmod(fid, (uint32_t)mode & 0777) == 0 ? 0 : -LERR_PERM;
    dirc_gen++;
    p9_clunk(fid);
    fid_release(fid);
    return rc;
}

static long
do_umask(long mask)
{
    uint32_t old = lproc_cur->sh->umask;
    lproc_cur->sh->umask = (uint32_t)mask & 0777;
    return (long)old;
}

/* Only root gives a file away; its owner may move it to a group of theirs. A
 * change drops set-id bits, whoever makes it, except on a directory. */
static int
chown_apply(uint32_t *fuid, uint32_t *fgid, uint32_t *fmode, int isdir,
            uint32_t nuid, uint32_t ngid)
{
    const struct lshared *sh = lproc_cur->sh;
    int setu = nuid != (uint32_t)-1, setg = ngid != (uint32_t)-1;

    if (sh->euid != 0 && (setu || setg)) {
        if (sh->euid != *fuid || (setu && nuid != *fuid))
            return -LERR_PERM;
        if (setg && ngid != *fgid && ngid != sh->egid &&
            !in_supp_groups(sh, ngid))
            return -LERR_PERM;
    }
    if (setu)
        *fuid = nuid;
    if (setg)
        *fgid = ngid;
    if (!isdir)
        *fmode &= (*fmode & 010) ? ~06000u : ~04000u;
    dirc_gen++;
    return 0;
}

static long
do_chown(const char *path, uint32_t uid, uint32_t gid, int follow)
{
    char key[RAMFS_NAME];
    resolve_path(path, key, sizeof key);
    devfd_to_proc(key, sizeof key);
    int prc = proc_resolve_links(key, sizeof key, follow);
    if (prc < 0)
        return prc;
    int sr = walk_key(key, sizeof key, follow, 0);
    if (sr < 0)
        return sr;
    if (proc_is_key(key) || under_rw_mount(key))
        return -LERR_PERM;
    int ri = ramfs_find(key);
    if (ri >= 0)
        return chown_apply(&ramfs[ri].uid, &ramfs[ri].gid, &ramfs[ri].mode,
                           ramfs[ri].is_dir, uid, gid);
    int su = usock_bound_key(key);
    if (su >= 0)
        return chown_apply(&usocks[su].uid, &usocks[su].gid, &usocks[su].mode,
                           0, uid, gid);
    int isdir;
    uint64_t sz, ino;
    if (meta_name(key, &isdir, &sz, &ino) == 0)
        return -LERR_ROFS;
    return -LERR_NOENT;
}

static long
do_fchownat(long dirfd, uint64_t upath, uint32_t uid, uint32_t gid, long flags)
{
    char pb[UPATH_MAX], ab[RAMFS_NAME];
    long e;
    const char *up = user_path(upath, pb, &e);
    if (!up)
        return e;
    const char *p = at_path(dirfd, up, ab, sizeof ab, &e);
    if (e)
        return e;
    return do_chown(p, uid, gid, !(flags & 0x100)); /* AT_SYMLINK_NOFOLLOW */
}

static long
do_fchown(long fd, uint32_t uid, uint32_t gid)
{
    struct lfd *f = fd_get(fd);
    if (!f)
        return -LERR_BADF;
    if (f->kind == FD_RAM)
        return chown_apply(&ramfs[f->ridx].uid, &ramfs[f->ridx].gid,
                           &ramfs[f->ridx].mode, 0, uid, gid);
    if (f->kind == FD_SOCK)
        return chown_apply(&usocks[f->sidx].uid, &usocks[f->sidx].gid,
                           &usocks[f->sidx].mode, 0, uid, gid);
    if (f->kind == FD_DIR) {
        char p[RAMFS_NAME + 1];
        p[0] = '/';
        strlcpy(p + 1, f->of->dpath, sizeof p - 1);
        return do_chown(p, uid, gid, 1);
    }
    return -LERR_PERM;
}

static long
do_fchmodat(long dirfd, uint64_t upath, long mode)
{
    char pb[UPATH_MAX], ab[RAMFS_NAME];
    long e;
    const char *up = user_path(upath, pb, &e);
    if (!up)
        return e;
    if (!up[0])
        return -LERR_NOENT;
    const char *p = at_path(dirfd, up, ab, sizeof ab, &e);
    return e ? e : do_chmod(p, mode);
}

static long
do_fchmod(long fd, long mode)
{
    struct lfd *f = fd_get(fd);
    if (!f)
        return -LERR_BADF;
    if (f->kind == FD_RAM)
        return ram_chmod(&ramfs[f->ridx], mode);
    if (f->kind == FD_DIR) {
        char p[RAMFS_NAME + 1];
        p[0] = '/';
        strlcpy(p + 1, f->of->dpath, sizeof p - 1);
        return do_chmod(p, mode);
    }
    if (f->kind == FD_9P) {             /* by fid, so a renamed file still works */
        uint32_t uid, gid;
        fd_file_mode(f, &uid, &gid);
        if (!is_owner(uid))
            return -LERR_PERM;
        if (!under_rw_mount(f->of->dpath))
            return same_perm(f->mode, mode) ? 0 : -LERR_ROFS;
        return p9_chmod(f->p9fid, (uint32_t)mode & 0777) == 0 ? 0 : -LERR_PERM;
    }
    if (f->kind == FD_PROC)
        return -LERR_PERM;
    return 0;                           /* pipes, sockets, devices: no name to change */
}

/* rmdir: remove an empty writable-overlay directory. A non-empty one is
 * ENOTEMPTY; a read-only bundle directory is EROFS. */
static long
do_rmdir(const char *path)
{
    char key[RAMFS_NAME];
    resolve_path(path, key, sizeof key);
    if (key[0] == 0 || proc_is_key(key))
        return -LERR_ACCES;
    int pr = may_remove(key);
    if (pr < 0)
        return pr;
    if (ramfs_has_desc(key))
        return -LERR_NOTEMPTY;
    int ri = ramfs_find(key);
    if (ri >= 0 && ramfs[ri].is_dir) {
        ramfs_free_slot(ri);
        return 0;
    }
    int isdir;
    uint64_t sz, ino;
    if (meta_name(key, &isdir, &sz, &ino) != 0)
        return -LERR_NOENT;
    if (!isdir)
        return -LERR_NOTDIR;
    if (under_rw_mount(key))            /* remove the host-mount directory */
        return remove_9p(key);
    return -LERR_ROFS;
}

/* Overwrite entry index i's stored name with `name` (assumed normalized). */
static void
ramfs_rename_entry(int i, const char *name)
{
    size_t k = 0;
    while (name[k] && k < RAMFS_NAME - 1) {
        ramfs[i].name[k] = name[k];
        k++;
    }
    ramfs[i].name[k] = 0;
}

/* rename within the writable overlay. A directory carries its descendants
 * (their key prefix is rewritten). A read-only source cannot be renamed
 * (EXDEV), which leaves the caller to fall back to copy-and-delete. */
static long
do_rename(const char *oldp, const char *newp)
{
    char ok[RAMFS_NAME], nk[RAMFS_NAME];
    resolve_path(oldp, ok, sizeof ok);
    resolve_path(newp, nk, sizeof nk);
    if (ok[0] == 0 || nk[0] == 0 || proc_is_key(ok) || proc_is_key(nk))
        return -LERR_ACCES;

    int pr = may_remove(ok);
    if (pr < 0)
        return pr;
    int nisdir, oisdir;
    uint64_t sz, ino;
    struct special sp;
    /* The destination is an entry to remove if it exists, a new one if not. */
    pr = may_search_path(nk, 0);
    if (pr == 0)
        pr = meta_name(nk, &nisdir, &sz, &ino) == 0
                 ? may_remove(nk) : may_parent_write(nk, NULL, NULL);
    if (pr < 0)
        return pr;
    /* Moving a directory to a new parent rewrites its "..". */
    long rc = meta_key_at(ok, 0, &oisdir, &sz, &ino, NULL, &sp);
    if (rc != 0)
        return rc;
    if (oisdir) {
        char op[RAMFS_NAME], np[RAMFS_NAME];
        parent_key(ok, op, sizeof op);
        parent_key(nk, np, sizeof np);
        uint32_t m = sp.mode ? (sp.mode & 07777) : 0755;
        if (strcmp(op, np) != 0 && !may_access(sp.uid, sp.gid, m, 1, ACC_W, 0))
            return -LERR_ACCES;
    }

    int ri = ramfs_find(ok);
    if (ri < 0) {
        /* The source is on a backend, not the overlay. If both paths are on a
         * writable host mount, rename there over 9P; otherwise it is a move off
         * a read-only mount, which cannot be done. */
        if (under_rw_mount(ok) && under_rw_mount(nk))
            return rename_9p(ok, nk);
        return -LERR_XDEV;
    }

    int di = ramfs_find(nk);            /* overwrite an existing destination */
    if (di >= 0 && di != ri)
        ramfs_free_slot(di);

    if (ramfs[ri].is_dir) {             /* carry the subtree: rewrite prefixes */
        size_t ol = strlen(ok);
        for (int i = 0; i < RAMFS_MAX; i++) {
            if (!ramfs[i].used || ramfs[i].unlinked || i == ri)
                continue;
            if (strncmp(ramfs[i].name, ok, ol) != 0 || ramfs[i].name[ol] != '/')
                continue;
            char nn[RAMFS_NAME];
            size_t w = 0;
            for (size_t j = 0; nk[j] && w < RAMFS_NAME - 1; j++)
                nn[w++] = nk[j];
            for (const char *s = ramfs[i].name + ol; *s && w < RAMFS_NAME - 1; s++)
                nn[w++] = *s;
            nn[w] = 0;
            ramfs_rename_entry(i, nn);
        }
    }
    ramfs_rename_entry(ri, nk);
    dirc_gen++;
    return 0;
}

/* What a utimensat times argument asks for: 1 for "now" on both, 2 for a given
 * time, 0 for nothing (UTIME_OMIT twice), or -EFAULT. */
static int
utimes_kind(uint64_t utimes)
{
    int64_t ts[4];
    if (!utimes)
        return 1;
    if (copy_from_user(ts, utimes, sizeof ts) < 0)
        return -LERR_FAULT;
    if (ts[1] == 0x3ffffffe && ts[3] == 0x3ffffffe)     /* UTIME_OMIT */
        return 0;
    return ts[1] == 0x3fffffff && ts[3] == 0x3fffffff ? 1 : 2;  /* UTIME_NOW */
}

/* "Now" needs ownership or write permission; a given time needs ownership. */
static long
may_utimes(int kind, uint32_t uid, uint32_t gid, uint32_t mode)
{
    if (is_owner(uid))
        return 0;
    if (kind != 1)
        return -LERR_PERM;
    return may_access(uid, gid, mode & 07777, 0, ACC_W, 0) ? 0 : -LERR_ACCES;
}

/* utimensat/futimens: set a file's timestamps. A host-mount file keeps its own
 * host mtime (times are not pushed back over 9P), so for those this succeeds
 * without changing anything, which is all a build's `touch` of a freshly
 * written dependency file needs. An overlay file's mtime is stamped so a later
 * make still sees it as current. Both forms are accepted: the path form (a
 * dirfd and a user path pointer) and the fd form (a NULL user path, i.e.
 * futimens on the dirfd). The requested times are not honored precisely, only
 * "now". Kept out of the syscall dispatch so its path buffers do not add to
 * that function's single -O0 stack frame. */
static long
do_utimensat(long dirfd, uint64_t upath, uint64_t utimes, long flags)
{
    int kind = utimes_kind(utimes);
    if (kind <= 0)
        return kind;                            /* a fault, or nothing to set */
    if (upath == 0) {                           /* futimens(fd) */
        struct lfd *f = fd_get(dirfd);
        if (!f)
            return -LERR_BADF;
        if (f->kind == FD_RAM || f->kind == FD_9P || f->kind == FD_DIR) {
            uint32_t uid, gid, m = fd_file_mode(f, &uid, &gid);
            long r = may_utimes(kind, uid, gid, m);
            if (r < 0)
                return r;
        }
        if (f->kind == FD_RAM)
            ramfs[f->ridx].mtime = fs_stamp();
        return 0;
    }
    char pb[UPATH_MAX], ab[RAMFS_NAME], kb[RAMFS_NAME];
    long e;
    const char *up = user_path(upath, pb, &e);
    if (!up)
        return e;
    const char *p = at_path(dirfd, up, ab, sizeof ab, &e);
    if (e)
        return e;
    resolve_path(p, kb, sizeof kb);
    int sr = walk_key(kb, sizeof kb, !(flags & 0x100), 0); /* SYMLINK_NOFOLLOW */
    if (sr < 0)
        return sr;
    int isdir;
    uint64_t sz, ino;
    struct special sp;
    long rc = meta_key_at(kb, !(flags & 0x100), &isdir, &sz, &ino, NULL, &sp);
    if (rc != 0)
        return rc;
    uint32_t m = dev_lookup(kb) ? 0666 : sp.mode ? sp.mode & 07777
                                                 : isdir ? 0755 : 0644;
    rc = may_utimes(kind, sp.uid, sp.gid, m);
    if (rc < 0)
        return rc;
    int ri = ramfs_find(kb);
    if (ri >= 0)
        ramfs[ri].mtime = fs_stamp();
    return 0;                                   /* host/bundle files keep mtime */
}

/* access(2) on a path, with the real or the effective ids. */
static long
do_access(const char *path, int want, int use_real)
{
    char key[RAMFS_NAME];
    resolve_path(path, key, sizeof key);
    int sr = walk_key(key, sizeof key, 1, use_real);
    if (sr < 0)
        return sr;
    int isdir = 0;
    uint64_t size = 0, ino = 0;
    struct special sp;
    long r = meta_key_at(key, 1, &isdir, &size, &ino, NULL, &sp);
    if (r < 0)
        return r;
    uint32_t m = dev_lookup(key) ? 0666 : sp.mode ? sp.mode & 07777
                                                  : isdir ? 0755 : 0644;
    return may_access(sp.uid, sp.gid, m, isdir, want, use_real)
               ? 0 : -LERR_ACCES;
}

/* Whether key, once links are followed, is a directory the caller may enter. */
static long
may_enter_dir(char *key, size_t n)
{
    int sr = walk_key(key, n, 1, 0);
    if (sr < 0)
        return sr;
    int isdir;
    uint64_t size, ino;
    struct special sp;
    long r = meta_key_at(key, 1, &isdir, &size, &ino, NULL, &sp);
    if (r < 0)
        return r;
    if (!isdir)
        return -LERR_NOTDIR;
    return may_access(sp.uid, sp.gid, sp.mode ? sp.mode & 07777 : 0755, 1,
                      ACC_X, 0) ? 0 : -LERR_ACCES;
}

/* The subset of struct statx the basic-stats mask needs, padded to the kernel's
 * 256-byte record. glibc's stat/ls go through statx on current systems. */
struct statx_ts {
    int64_t  tv_sec;
    uint32_t tv_nsec;
    int32_t  __reserved;
};

struct linux_statx {
    uint32_t stx_mask;
    uint32_t stx_blksize;
    uint64_t stx_attributes;
    uint32_t stx_nlink;
    uint32_t stx_uid;
    uint32_t stx_gid;
    uint16_t stx_mode;
    uint16_t __spare0;
    uint64_t stx_ino;
    uint64_t stx_size;
    uint64_t stx_blocks;
    uint64_t stx_attributes_mask;
    struct statx_ts stx_atime;
    struct statx_ts stx_btime;
    struct statx_ts stx_ctime;
    struct statx_ts stx_mtime;
    uint32_t stx_rdev_major, stx_rdev_minor;
    uint32_t stx_dev_major, stx_dev_minor;
    uint64_t stx_mnt_id;
    uint64_t __spare2[13];
};

#define STATX_BASIC_STATS 0x000007ffu
#define AT_EMPTY_PATH     0x1000
#define AT_SYMLINK_NOFOLLOW 0x100

/* st_mode for an open file or directory. A file on a writable mount is asked
 * again, since a chmod by path or through another descriptor may have changed
 * it; elsewhere the mode cannot change after open. */
static uint32_t
fd_file_mode(struct lfd *f, uint32_t *uid, uint32_t *gid)
{
    *uid = *gid = 0;
    if (f->kind == FD_RAM) {
        *uid = ramfs[f->ridx].uid;
        *gid = ramfs[f->ridx].gid;
        return S_IFREG | ramfs[f->ridx].mode;
    }
    if (f->kind == FD_DIR) {
        int isdir;
        uint64_t size, ino;
        struct special sp;
        if (meta_key_at(f->of->dpath, 1, &isdir, &size, &ino, NULL, &sp) == 0 &&
            isdir && sp.mode) {
            *uid = sp.uid;
            *gid = sp.gid;
            return sp.mode;
        }
        return S_IFDIR | 0755;
    }
    struct p9_stat st;
    if (under_rw_mount(f->of->dpath) && p9_stat(f->p9fid, &st) == 0) {
        f->mode = st.mode & 0777;
        f->uid = st.uid;
        f->gid = st.gid;
    }
    *uid = f->uid;
    *gid = f->gid;
    return S_IFREG | f->mode;
}

static void
fill_statx(struct linux_statx *s, int isdir, uint64_t size, uint64_t ino,
           uint64_t mtime)
{
    uint64_t mt = mtime ? mtime : mtime_of_ino(ino);
    memset(s, 0, sizeof *s);
    s->stx_mask = STATX_BASIC_STATS;
    s->stx_blksize = 4096;
    s->stx_nlink = 1;
    s->stx_mode = (uint16_t)(isdir ? (S_IFDIR | 0755) : (S_IFREG | 0644));
    s->stx_ino = ino;
    s->stx_size = size;
    s->stx_blocks = (size + 511) / 512;
    s->stx_atime.tv_sec = s->stx_mtime.tv_sec = s->stx_ctime.tv_sec = (int64_t)mt;
    s->stx_btime.tv_sec = (int64_t)mt;
}

/* statx(dirfd, path, flags, mask, buf). An empty path with AT_EMPTY_PATH stats
 * the dirfd itself; otherwise the path (ramfs or bundle) is resolved. */
static long
do_statx(long dirfd, const char *path, long flags, uint64_t uout)
{
    struct linux_statx stx, *out = &stx;
    int isdir = 0, ischar = 0, issock = 0, devk = 0;
    uint64_t size = 0, ino = 1, mtime = 0;
    struct special sp = { 0, 0 };

    if (path && path[0]) {
        char key[RAMFS_NAME];
        resolve_path(path, key, sizeof key);
        int sr = walk_key(key, sizeof key, !(flags & AT_SYMLINK_NOFOLLOW), 0);
        if (sr < 0)
            return sr;
        long rc = meta_key_at(key, !(flags & AT_SYMLINK_NOFOLLOW), &isdir, &size,
                              &ino, &mtime, &sp);
        if (rc != 0)
            return rc;
        devk = dev_lookup(key);
        ischar = devk != 0;
    } else if (flags & AT_EMPTY_PATH) {
        struct lfd *f = fd_get(dirfd);
        if (!f)
            return -LERR_BADF;
        if (f->kind == FD_DEV) {
            ischar = 1;
            devk = f->devno;
            ino = f->ino;
        } else if (f->kind == FD_RAM) {
            size = ramfs[f->ridx].len;
            ino = (uint64_t)(0x10000 + f->ridx);
            sp.mode = fd_file_mode(f, &sp.uid, &sp.gid);
        } else if (f->kind == FD_PROC) {
            size = f->pbuf ? f->pbuf->len : 0;
            ino = f->ino;
        } else if (f->kind == FD_SOCK || f->kind == FD_INET) {
            issock = 1;
            ino = SOCK_INO_BASE + (uint64_t)f->sidx +
                  (f->kind == FD_INET ? USOCK_MAX : 0);
        } else {
            isdir = f->kind == FD_DIR;
            size = f->size;
            ino = f->ino;
            if (f->kind == FD_DIR || f->kind == FD_9P)
                sp.mode = fd_file_mode(f, &sp.uid, &sp.gid);
        }
    } else {
        return -LERR_NOENT;
    }
    fill_statx(out, isdir, size, ino, mtime);
    out->stx_uid = sp.uid;
    out->stx_gid = sp.gid;
    if (sp.mode) {
        out->stx_mode = (uint16_t)sp.mode;
        out->stx_rdev_major = (sp.rdev >> 8) & P9_MAJOR_MAX;
        out->stx_rdev_minor = (sp.rdev & 0xff) | ((sp.rdev >> 12) & 0xfff00);
    } else if (ischar) {
        uint32_t rd = rdev_of_dev(devk);
        out->stx_mode = S_IFCHR | 0666;
        out->stx_rdev_major = (rd >> 8) & P9_MAJOR_MAX;
        out->stx_rdev_minor = (rd & 0xff) | ((rd >> 12) & 0xfff00);
    } else if (issock)
        out->stx_mode = S_IFSOCK | 0755;
    return copy_to_user(uout, &stx, sizeof stx);
}

static void
fstat_fill(long fd, struct lfd *f, struct linux_stat *out)
{
    if (f->kind == FD_PIPE) {
        /* Report a FIFO so a tool copies with a read/write loop, not mmap. */
        memset(out, 0, sizeof *out);
        out->st_mode = S_IFIFO | 0644;
        out->st_nlink = 1;
        out->st_blksize = PIPE_CAP;
        out->st_ino = (uint64_t)(0x20000 + f->pidx);
        return;
    }
    if (f->kind == FD_DEV) {
        fill_stat(out, 0, 0, f->ino, 0);
        out->st_mode = S_IFCHR | 0666;              /* a /dev character device */
        out->st_rdev = rdev_of_dev(f->devno);
        return;
    }
    if (f->kind == FD_CON) {
        fill_stat(out, 0, 0, (uint64_t)fd, 0);      /* console: a plain reg */
        return;
    }
    if (f->kind == FD_RAM) {
        fill_stat(out, 0, ramfs[f->ridx].len, (uint64_t)(0x10000 + f->ridx), 0);
        out->st_mode = fd_file_mode(f, &out->st_uid, &out->st_gid);
        return;
    }
    if (f->kind == FD_PROC) {
        fill_stat(out, 0, f->pbuf ? f->pbuf->len : 0, f->ino, 0);
        out->st_mode = S_IFREG | 0444;
        return;
    }
    if (f->kind == FD_SOCK || f->kind == FD_INET) {
        fill_stat(out, 0, 0,
                  SOCK_INO_BASE + (uint64_t)f->sidx +
                      (f->kind == FD_INET ? USOCK_MAX : 0), 0);
        out->st_mode = S_IFSOCK | 0755;             /* a socket fd */
        return;
    }
    fill_stat(out, f->kind == FD_DIR, f->size, f->ino, 0);
    if (f->kind == FD_DIR || f->kind == FD_9P)
        out->st_mode = fd_file_mode(f, &out->st_uid, &out->st_gid);
}

static long
do_fstat(long fd, uint64_t uout)
{
    struct lfd *f = fd_get(fd);
    struct linux_stat st;

    if (!f)
        return -LERR_BADF;
    fstat_fill(fd, f, &st);
    return copy_to_user(uout, &st, sizeof st);
}

/* Pack one getdents64 record into buf at `used`. Returns the new `used`, or 0
 * if it would overflow `count` (the record is left for the next call). */
static unsigned long
dirent_emit(uint8_t *out, unsigned long used, unsigned long count,
            uint64_t ino, int64_t off, int dtype, const char *name)
{
    unsigned long nlen = strlen(name);
    unsigned long reclen = (19 + nlen + 1 + 7) & ~(unsigned long)7;
    if (used + reclen > count)
        return 0;
    struct linux_dirent64 *d = (struct linux_dirent64 *)(out + used);
    d->d_ino = ino ? ino : 1;
    d->d_off = off;
    d->d_reclen = (uint16_t)reclen;
    d->d_type = (uint8_t)dtype;
    memcpy(d->d_name, name, nlen);
    d->d_name[nlen] = 0;
    return used + reclen;
}

static long
proc_getdents(struct lfd *f, uint8_t *out, unsigned long used,
              unsigned long count)
{
    static const struct { const char *name; int dtype; } root_ents[] = {
        { "self", DT_LNK }, { "thread-self", DT_LNK }, { "mounts", DT_LNK },
        { "cmdline", DT_REG }, { "cpuinfo", DT_REG }, { "meminfo", DT_REG },
        { "stat", DT_REG }, { "uptime", DT_REG }, { "loadavg", DT_REG },
        { "version", DT_REG }, { "filesystems", DT_REG }, { "sys", DT_DIR },
        { "sysvipc", DT_DIR },
    };
    static const struct { const char *name; int dtype; } sys_ents[] = {
        { "kernel", DT_DIR },
    };
    static const struct { const char *name; int dtype; } sysk_ents[] = {
        { "ostype", DT_REG }, { "osrelease", DT_REG }, { "hostname", DT_REG },
        { "pid_max", DT_REG }, { "ngroups_max", DT_REG },
        { "shmmax", DT_REG }, { "shmall", DT_REG }, { "shmmni", DT_REG },
    };
    static const struct { const char *name; int dtype; } pid_ents[] = {
        { "stat", DT_REG }, { "status", DT_REG }, { "cmdline", DT_REG },
        { "comm", DT_REG }, { "environ", DT_REG }, { "statm", DT_REG },
        { "maps", DT_REG }, { "mounts", DT_REG }, { "exe", DT_LNK },
        { "cwd", DT_LNK }, { "root", DT_LNK }, { "fd", DT_DIR },
        { "task", DT_DIR },
    };
    static const struct { const char *name; int dtype; } tid_ents[] = {
        { "stat", DT_REG }, { "status", DT_REG }, { "cmdline", DT_REG },
        { "comm", DT_REG }, { "environ", DT_REG }, { "statm", DT_REG },
        { "maps", DT_REG }, { "mounts", DT_REG }, { "exe", DT_LNK },
        { "cwd", DT_LNK }, { "root", DT_LNK }, { "fd", DT_DIR },
    };

    const char *dpath = f->of->dpath;
    int idx = f->of->dsynth;
    int cur = 0;

    if (strcmp(dpath, "proc") == 0) {
        int nstatic = (int)(sizeof root_ents / sizeof root_ents[0]);
        for (int i = 0; i < nstatic; i++, cur++) {
            if (cur < idx)
                continue;
            unsigned long u = dirent_emit(out, used, count,
                                          PROC_INO_BASE + (uint64_t)(cur + 1),
                                          (int64_t)(cur + 1),
                                          root_ents[i].dtype, root_ents[i].name);
            if (u == 0) {
                f->of->dsynth = cur;
                return used ? (long)used : -LERR_INVAL;
            }
            used = u;
        }
        for (int i = 0; i < LINUX_NPROC; i++) {
            if (!shareds[i].used)
                continue;
            if (cur < idx) {
                cur++;
                continue;
            }
            char nbuf[16];
            snprintf(nbuf, sizeof nbuf, "%d", shareds[i].pid);
            unsigned long u = dirent_emit(out, used, count,
                                          PROC_INO_BASE + 0x1000ULL + (uint64_t)shareds[i].pid,
                                          (int64_t)(cur + 1), DT_DIR, nbuf);
            if (u == 0) {
                f->of->dsynth = cur;
                return used ? (long)used : -LERR_INVAL;
            }
            used = u;
            cur++;
        }
        f->of->dsynth = cur;
        return (long)used;
    }

    if (strcmp(dpath, "proc/sysvipc") == 0) {
        if (idx > 0)
            return (long)used;
        unsigned long u = dirent_emit(out, used, count, PROC_INO_BASE + 0x2100ULL,
                                      1, DT_REG, "shm");
        if (u == 0)
            return used ? (long)used : -LERR_INVAL;
        f->of->dsynth = 1;
        return (long)u;
    }

    if (strcmp(dpath, "proc/sys") == 0 || strcmp(dpath, "proc/sys/kernel") == 0) {
        int is_sys = (strcmp(dpath, "proc/sys") == 0);
        int n = is_sys ? 1 : (int)(sizeof sysk_ents / sizeof sysk_ents[0]);
        for (int i = idx; i < n; i++) {
            const char *nm = is_sys ? sys_ents[i].name : sysk_ents[i].name;
            int dt = is_sys ? sys_ents[i].dtype : sysk_ents[i].dtype;
            unsigned long u = dirent_emit(out, used, count,
                                          PROC_INO_BASE + 0x2000ULL + (uint64_t)i,
                                          (int64_t)(i + 1), dt, nm);
            if (u == 0) {
                f->of->dsynth = i;
                return used ? (long)used : -LERR_INVAL;
            }
            used = u;
        }
        f->of->dsynth = n;
        return (long)used;
    }

    const char *rest = NULL;
    int pid = proc_parse_pos(dpath + 5, &rest);
    struct lshared *sh = proc_find_sh(pid);
    if (!sh)
        return (long)used;

    int is_tid = 0;
    if (strncmp(rest, "task/", 5) == 0) {
        const char *trest = NULL;
        int tid = proc_parse_pos(rest + 5, &trest);
        if (!proc_find_thr(sh, tid))
            return (long)used;
        rest = trest;
        is_tid = 1;
    }

    if (*rest == '\0') {
        int n = is_tid ? (int)(sizeof tid_ents / sizeof tid_ents[0])
                       : (int)(sizeof pid_ents / sizeof pid_ents[0]);
        for (int i = idx; i < n; i++) {
            const char *nm = is_tid ? tid_ents[i].name : pid_ents[i].name;
            int dt = is_tid ? tid_ents[i].dtype : pid_ents[i].dtype;
            unsigned long u = dirent_emit(out, used, count,
                                          PROC_INO_BASE + 0x3000ULL + (uint64_t)i,
                                          (int64_t)(i + 1), dt, nm);
            if (u == 0) {
                f->of->dsynth = i;
                return used ? (long)used : -LERR_INVAL;
            }
            used = u;
        }
        f->of->dsynth = n;
        return (long)used;
    }

    if (strcmp(rest, "fd") == 0) {
        for (int i = idx; i < LINUX_NFD; i++) {
            if (!sh->fdtab[i].used)
                continue;
            char nbuf[16];
            snprintf(nbuf, sizeof nbuf, "%d", i);
            unsigned long u = dirent_emit(out, used, count,
                                          PROC_INO_BASE + 0x4000ULL + (uint64_t)i,
                                          (int64_t)(i + 1), DT_LNK, nbuf);
            if (u == 0) {
                f->of->dsynth = i;
                return used ? (long)used : -LERR_INVAL;
            }
            used = u;
        }
        f->of->dsynth = LINUX_NFD;
        return (long)used;
    }

    if (strcmp(rest, "task") == 0) {
        for (int i = idx; i < LINUX_NPROC; i++) {
            if (!procs[i].used || procs[i].exited || procs[i].sh != sh)
                continue;
            char nbuf[16];
            snprintf(nbuf, sizeof nbuf, "%d", procs[i].tid);
            unsigned long u = dirent_emit(out, used, count,
                                          PROC_INO_BASE + 0x5000ULL + (uint64_t)procs[i].tid,
                                          (int64_t)(i + 1), DT_DIR, nbuf);
            if (u == 0) {
                f->of->dsynth = i;
                return used ? (long)used : -LERR_INVAL;
            }
            used = u;
        }
        f->of->dsynth = LINUX_NPROC;
        return (long)used;
    }
    return (long)used;
}

/* getdents64 over a directory that may have both a read-only 9P side and a
 * writable overlay side. The 9P entries come first (phase 1, cursor in of->pos),
 * then the overlay's direct children (phase 2, cursor in of->dov). Each call
 * emits as many whole records as fit and resumes where it left off; a return of
 * 0 means the directory is exhausted. Overlay and 9P are not deduplicated, so a
 * created file that shadows a bundle file of the same name lists twice. */
static long
getdents_fill(struct lfd *f, uint8_t *out, unsigned long count)
{
    unsigned long used = 0;

    /* Phase 1: the 9P directory stream. The fid and ofile are pinned across
     * the read (it drops the giant lock around its doorbell), and the cursor
     * is owned until it has been advanced. */
    if (f->p9fid && !f->of->d9done) {
        uint8_t kbuf[4096];
        struct ofile *of = f->of;
        uint32_t fid = f->p9fid;
        of->nref++;
        p9_pin(fid);
        of_lock(of);
        uint64_t pos = of->pos;
        long got = p9_readdir(fid, pos, kbuf, sizeof kbuf);
        long early = 0;
        if (got > 0) {
            uint32_t off = 0;
            uint64_t next_pos = pos;
            struct p9_dirent_l e;
            while (p9_dirent_next(kbuf, (uint32_t)got, &off, &e)) {
                unsigned long u = dirent_emit(out, used, count,
                                              e.qid.path, (int64_t)e.offset,
                                              (int)e.type, e.name);
                if (u == 0)
                    break;              /* no room: leave for the next call */
                used = u;
                next_pos = e.offset;
            }
            if (used == 0 && off > 0)
                early = -LERR_INVAL;    /* a single entry too big for the buffer */
            else {
                of->pos = next_pos;
                if (used > 0)
                    early = (long)used; /* more 9P may remain; caller re-enters */
            }
        }
        if (early == 0)
            of->d9done = 1;             /* 9P stream exhausted */
        of_unlock(of);
        ofile_unref(of);
        p9_unpin(fid);
        if (early != 0)
            return early;
    }

    /* Phase 1.5: synthetic entries. A listing of /dev yields its character
     * nodes; a listing of /proc yields procfs entries; a listing of the root
     * yields "dev" and "proc" directories. */
    if (proc_is_key(f->of->dpath)) {
        return proc_getdents(f, out, used, count);
    } else if (dev_is_dir(f->of->dpath)) {
        for (int i = f->of->dsynth; i < NDEV; i++) {
            f->of->dsynth = i;
            unsigned long u = dirent_emit(out, used, count,
                                          DEV_INO_BASE + (uint64_t)devtab[i].kind,
                                          (int64_t)(i + 1), DT_CHR, devtab[i].name);
            if (u == 0)
                return used ? (long)used : -LERR_INVAL;
            used = u;
        }
        if (f->of->dsynth < NDEV)
            f->of->dsynth = NDEV;
        /* The fd aliases are symlinks into /proc/self/fd, not device nodes. */
        static const char *const devlinks[] = {
            "fd", "stdin", "stdout", "stderr",
        };
        int nlink = (int)(sizeof devlinks / sizeof devlinks[0]);
        for (int li = f->of->dsynth - NDEV; li >= 0 && li < nlink; li++) {
            unsigned long u = dirent_emit(out, used, count,
                                          DEV_INO_BASE + 0x100 + (uint64_t)li,
                                          (int64_t)(NDEV + li + 1), DT_LNK,
                                          devlinks[li]);
            if (u == 0)
                return used ? (long)used : -LERR_INVAL;
            used = u;
            f->of->dsynth = NDEV + li + 1;
        }
    } else if (f->of->dpath[0] == 0 && f->of->dsynth < 2) {
        if (f->of->dsynth == 0) {
            unsigned long u = dirent_emit(out, used, count, DEV_INO_BASE,
                                          1, DT_DIR, "dev");
            if (u == 0)
                return used ? (long)used : -LERR_INVAL;
            used = u;
            f->of->dsynth = 1;
        }
        if (f->of->dsynth == 1) {
            unsigned long u = dirent_emit(out, used, count, PROC_INO_BASE,
                                          2, DT_DIR, "proc");
            if (u == 0)
                return used ? (long)used : -LERR_INVAL;
            used = u;
            f->of->dsynth = 2;
        }
    }

    /* Phase 2: the writable overlay's direct children of this directory. */
    for (int i = (int)f->of->dov; i < RAMFS_MAX; i++) {
        f->of->dov = (uint32_t)i;
        if (!ramfs[i].used || ramfs[i].unlinked)
            continue;
        const char *leaf = ramfs_child_leaf(ramfs[i].name, f->of->dpath);
        if (!leaf)
            continue;
        unsigned long u = dirent_emit(out, used, count, (uint64_t)(0x10000 + i),
                                      (int64_t)(i + 1),
                                      ramfs[i].is_dir ? DT_DIR : DT_REG, leaf);
        if (u == 0)
            return used ? (long)used : -LERR_INVAL;     /* resume at i next call */
        used = u;
    }
    f->of->dov = RAMFS_MAX;             /* overlay exhausted */
    return (long)used;
}

static long
do_getdents64(long fd, uint64_t ubuf, unsigned long count)
{
    struct lfd *f = fd_get(fd);

    if (!f || fd < 3)
        return -LERR_BADF;
    if (f->kind != FD_DIR)
        return -LERR_NOTDIR;
    if (count && !user_ok(ubuf, count))
        return -LERR_FAULT;
    if (count > UBUF_MAX)
        count = UBUF_MAX;
    uint8_t *k = ubuf_get(count ? count : 1);
    if (!k)
        return -LERR_NOMEM;
    memset(k, 0, count);                /* records are padded: leak nothing */
    long n = getdents_fill(f, k, count);
    if (n > 0 && copy_to_user(ubuf, k, (uint64_t)n) < 0)
        n = -LERR_FAULT;
    ubuf_put();
    return n;
}

/****************************************************************
 * Processes: fork, wait, exit. Each Linux process is a libOS task with its own
 * address space and file table. They run cooperatively, switching only when a
 * syscall blocks (on a pipe, or in wait4).
 ****************************************************************/

/* clone flags we care about. */
#define CLONE_VFORK          0x00004000u    /* parent blocks until exec or exit */
#define CLONE_CHILD_CLEARTID 0x00200000u
#define CLONE_CHILD_SETTID   0x01000000u
#define CLONE_PARENT_SETTID  0x00100000u
#define CLONE_SETTLS         0x00080000u

/* One counter for both processes and threads: on Linux a tid is drawn from the
 * same number space as pids, so a thread's tid never equals any process's pid or
 * another thread's tid. Two counters here once let the first thread clone take
 * tid 1, colliding with the main thread (also tid 1); musl's __tl_lock keys its
 * recursive-acquire check on the owner tid, so the colliding child mistook the
 * parent's held lock for its own, skipped blocking, and unlinked a thread-list
 * node the parent had not linked yet (a null next/prev, SIGSEGV at exit). */
static int next_pid = 1;

/* The task function for a new thread or forked child: its trapframe was set so
 * it resumes with rax = 0 (fork/clone return 0 in the child). */
static void
process_entry(void)
{
    linux_resume(lproc_cur);            /* lproc_cur set by the resume hook */
}

/* Switch the active address space and TLS into the thread before its task runs
 * (registered with the scheduler as the resume hook). */
static void
linux_on_resume(void *vp)
{
    lproc_cur = (struct lproc *)vp;
    vmspace_switch(lproc_cur->sh->vmspace);
    arch_load_tls(lproc_cur->tls);
    /* A timer tick taken while this thread runs in user mode enters the kernel
     * through TSS.rsp0; point it at this thread's own handler stack so the
     * preemption frame lands there (private and idle while the thread is in
     * user mode), which makes the reschedule reentrant across threads. */
    arch_set_kstack(lproc_cur->kstack_top);
}

/* Threads that have exited but still hold a libOS task slot and kstack. They
 * cannot free their own kstack (they run on it), so another thread drains them:
 * reap the task, free the stack, release the slot. */
static struct lproc *zombie_thr[LINUX_NPROC];
static int n_zombie_thr;

static void
reap_zombie_threads(void)
{
    int kept = 0;
    for (int i = 0; i < n_zombie_thr; i++) {
        struct lproc *t = zombie_thr[i];
        if (task_reap(t->task_id) == 0) {   /* was a zombie: now reaped */
            if (t->kstack)
                kfree(t->kstack);
            t->used = 0;
        } else {
            zombie_thr[kept++] = t;         /* not finished yet; keep it */
        }
    }
    n_zombie_thr = kept;
}

static struct lshared *
sh_alloc(void)
{
    for (int i = 0; i < LINUX_NPROC; i++) {
        if (shareds[i].used)
            continue;
        memset(&shareds[i], 0, sizeof shareds[i]);
        shareds[i].used = 1;
        shareds[i].dumpable = 1;
        return &shareds[i];
    }
    return NULL;
}

static struct lproc *
thr_alloc(void)
{
    for (int i = 0; i < LINUX_NPROC; i++) {
        if (procs[i].used)
            continue;
        struct lproc *p = &procs[i];
        memset(p, 0, sizeof *p);
        p->kstack = kmalloc(LINUX_KSTACK);
        if (!p->kstack)
            return NULL;
        p->kstack_top = ((uint64_t)(uintptr_t)p->kstack + LINUX_KSTACK)
                        & ~(uint64_t)15;
        p->used = 1;
        return p;
    }
    return NULL;
}

/* A new process: a fresh shared block and its main thread (no address space
 * yet; the caller clones or builds one). */
static struct lproc *
proc_new(void)
{
    struct lshared *sh = sh_alloc();
    if (!sh)
        return NULL;
    struct lproc *t = thr_alloc();
    if (!t) {
        sh->used = 0;
        return NULL;
    }
    sh->refs = 1;
    sh->pid = next_pid++;
    sh->umask = 022;                    /* fork and spawn copy the parent's */
    sh->start_ns = guest_mono_ns();
    t->sh = sh;
    t->tid = sh->pid;                   /* main thread: tid == pid */
    t->ismain = 1;
    return t;
}

/* Release a process's open descriptors, dropping the shared pipe and 9P
 * references so a reader sees EOF once every writer is gone. */
static void
release_fds(struct lshared *sh)
{
    for (int i = 0; i < LINUX_NFD; i++) {
        struct lfd *f = &sh->fdtab[i];
        if (!f->used || f->kind == FD_CON)
            continue;
        ofile_unref(f->of);             /* drop this fd's share of the offset */
        if (f->kind == FD_PIPE) {
            struct lpipe *pp = &pipes[f->pidx];
            if (f->wr && pp->writers > 0)
                pp->writers--;
            else if (!f->wr && pp->readers > 0)
                pp->readers--;
            if (pp->readers == 0 && pp->writers == 0) {
                kfree(pp->buf);
                pp->buf = NULL;
                pp->used = 0;
            }
            lx_wake_chan(pp);
        } else if (f->kind == FD_RAM) {
            ramfs_unref(f->ridx);       /* drop this process's ramfile reference */
        } else if (f->kind == FD_PROC) {
            if (f->pbuf && f->pbuf->nref > 0 && --f->pbuf->nref == 0)
                kfree(f->pbuf);
            f->pbuf = NULL;
        } else if (f->kind == FD_SOCK || f->kind == FD_INET ||
                   f->kind == FD_EVENTFD || f->kind == FD_EPOLL ||
                   f->kind == FD_TIMERFD) {
            /* These share a global backend pool across fork and hold no ofile.
             * Their close op drops the reference, and for a socket it marks the
             * peer closed so a client blocked in read/recv gets EOF when the
             * server process exits. Missing this leaks the slot and hangs the
             * peer. */
            if (f->ops && f->ops->close)
                f->ops->close(f);
        } else if (f->p9fid) {
            uint32_t slot = f->p9fid - LINUX_FID_BASE;
            if (gfidref[slot] && --gfidref[slot] == 0)
                p9_clunk(f->p9fid);
        }
        f->used = 0;
    }
}

/* Futex: a small wait queue keyed by (process, user address). Enough for the
 * pthread primitives (mutex, cond, join), which use private futexes. */
#define FUTEX_WAIT        0
#define FUTEX_WAKE        1
#define FUTEX_WAIT_BITSET 9
#define FUTEX_WAKE_BITSET 10

struct fwaiter {
    int             used;
    struct lshared *sh;
    uint64_t        uaddr;
    int             task_id;
};
static struct fwaiter fwaiters[LINUX_NPROC * 2];

static long
futex_wake(uint64_t uaddr, int n)
{
    int woke = 0;
    for (int i = 0; i < (int)(sizeof fwaiters / sizeof fwaiters[0]) && woke < n;
         i++) {
        struct fwaiter *w = &fwaiters[i];
        if (w->used && w->sh == lproc_cur->sh && w->uaddr == uaddr) {
            w->used = 0;
            task_wake(w->task_id);
            woke++;
        }
    }
    return woke;
}

static long
do_futex(uint64_t uaddr, int op, int val)
{
    int cmd = op & 0x7f;                /* strip PRIVATE and CLOCK_REALTIME */

    if (uaddr & 3)
        return -LERR_INVAL;
    if (!user_ok(uaddr, sizeof(int)))
        return -LERR_FAULT;
    /* FUTEX_WAIT_BITSET/WAKE_BITSET carry a bit mask (and the WAIT form an
     * absolute rather than relative timeout). Callers that use them, including
     * abseil's thread pool that V8's concurrent builtin generation runs on, pass
     * FUTEX_BITSET_MATCH_ANY, so the mask selects every waiter and they reduce to
     * plain WAIT/WAKE. This layer already ignores the timeout and the mask (not
     * forwarded from the dispatch), so route them through the same paths; a
     * mismatch here is fatal to the caller (abseil RAW-logs and aborts on an
     * ENOSYS from a futex). */
    if (cmd == FUTEX_WAIT || cmd == FUTEX_WAIT_BITSET) {
        /* The compare and the enlisting both run under the giant lock, and so
         * does futex_wake, so a concurrent wake cannot slip between them: either
         * the waker's value store lands first and the compare fails here (no
         * block), or we are enlisted before the waker scans and it wakes us. The
         * lock is only dropped inside lx_block, after we are in the wait set,
         * and a wake in that final window is caught by task_block's wake_pending.
         * That closes the lost-wakeup race a bare compare-then-block would have. */
        uint32_t cur;
        if (arch_user_load32(&cur, uaddr))
            return -LERR_FAULT;
        if ((int)cur != val)
            return -LERR_AGAIN;         /* value changed: do not block */
        int slot = -1;
        for (int i = 0; i < (int)(sizeof fwaiters / sizeof fwaiters[0]); i++)
            if (!fwaiters[i].used) {
                slot = i;
                break;
            }
        if (slot < 0)
            return -LERR_AGAIN;
        int me = lproc_cur->task_id;
        fwaiters[slot].used = 1;
        fwaiters[slot].sh = lproc_cur->sh;
        fwaiters[slot].uaddr = uaddr;
        fwaiters[slot].task_id = me;
        lx_block();                     /* drops the giant lock while parked */
        signal_killpoint();             /* a fatal signal unblocks and terminates */
        /* Reclaim the slot, unless a wake already freed it and another waiter
         * has since taken it (then used is set with a different task_id, and
         * clearing it would strand that waiter). */
        if (fwaiters[slot].used && fwaiters[slot].task_id == me)
            fwaiters[slot].used = 0;
        if (signal_deliverable())       /* a caught signal interrupts the wait */
            return -LERR_RESTARTSYS;
        return 0;
    }
    if (cmd == FUTEX_WAKE || cmd == FUTEX_WAKE_BITSET)
        return futex_wake(uaddr, val);
    return -LERR_NOSYS;
}

/* Account for the descriptors a child inherits (fork and posix_spawn): one
 * backend reference each, through the same ops->ref a dup takes. */
static void
inherit_fds(struct lshared *csh)
{
    for (int i = 0; i < LINUX_NFD; i++) {
        struct lfd *f = &csh->fdtab[i];
        if (f->used && f->ops && f->ops->ref)
            f->ops->ref(f);
    }
}

/* fork: a child process that is a copy of the caller. The address space is an
 * eager copy; the main thread's trapframe is the parent's with rax = 0; the
 * open descriptors are the same objects (shared pipe buffers and 9P fids). */
static long
do_fork(void)
{
    struct lproc *parent = lproc_cur;
    struct lproc *child = proc_new();

    if (!child)
        return -LERR_NOMEM;
    struct lshared *csh = child->sh;
    csh->vmspace = vmspace_clone(parent->sh->vmspace);
    if (csh->vmspace && shm_fork(parent->sh->vmspace, csh->vmspace) != 0) {
        vmspace_destroy(csh->vmspace);
        csh->vmspace = 0;
    }
    if (!csh->vmspace) {
        kfree(child->kstack);
        child->used = 0;
        csh->used = 0;
        return -LERR_NOMEM;
    }
    csh->parent = parent->sh->pid;
    memcpy(csh->fdtab, parent->sh->fdtab, sizeof csh->fdtab);
    memcpy(csh->cwd, parent->sh->cwd, sizeof csh->cwd);
    csh->uid = parent->sh->uid;
    csh->euid = parent->sh->euid;
    csh->suid = parent->sh->suid;
    csh->gid = parent->sh->gid;
    csh->egid = parent->sh->egid;
    csh->sgid = parent->sh->sgid;
    csh->ngroups = parent->sh->ngroups;
    memcpy(csh->groups, parent->sh->groups,
           (size_t)csh->ngroups * sizeof csh->groups[0]);
    csh->dumpable = parent->sh->dumpable;
    csh->pgid = parent->sh->pgid;
    csh->sid = parent->sh->sid;
    csh->umask = parent->sh->umask;
    sh_copy_meta(csh, parent->sh);

    inherit_fds(csh);

    /* The main thread resumes at the fork() site on the cloned stack, rax = 0. */
    child->tf = parent->tf;
    tf_set_ret0(&child->tf);
    child->tls = parent->tls;
    /* Signal dispositions are inherited across fork; the child starts with no
     * pending signals and the parent's blocked mask. */
    memcpy(csh->sigact, parent->sh->sigact, sizeof csh->sigact);
    child->sig_blocked = parent->sig_blocked;

    /* The child resumes with the parent's FP state: capture the live vector
     * registers (still the caller's, untouched by this integer-only kernel)
     * before the child can be queued on another cpu. */
    uint8_t fpstate[ARCH_FPSTATE_SIZE] __attribute__((aligned(64)));

    arch_fpstate_save(fpstate);
    int tid = task_spawn_proc_fp("linux", process_entry, child, fpstate);
    if (tid < 0) {
        sh_free_meta(csh);
        release_fds(csh);
        space_free(csh->vmspace);
        kfree(child->kstack);
        child->used = 0;
        csh->used = 0;
        return -LERR_NOMEM;
    }
    child->task_id = tid;
    csh->main_task = tid;
    return csh->pid;                    /* the parent gets the child's pid */
}

/* clone for a thread (CLONE_VM): a new thread in the caller's process, sharing
 * the address space and files, running on child_stack with its own TLS. */
static long
do_clone_thread(uint64_t flags, uint64_t child_stack, uint64_t ptid,
                uint64_t ctid, uint64_t tls)
{
    struct lproc *parent = lproc_cur;
    struct lshared *sh = parent->sh;

    /* Validate the tid write targets before allocating, so a bad pointer fails
     * cleanly with EFAULT instead of leaking a half-built thread. */
    if ((flags & CLONE_CHILD_SETTID) && !user_ok(ctid, sizeof(int)))
        return -LERR_FAULT;
    if ((flags & CLONE_PARENT_SETTID) && !user_ok(ptid, sizeof(int)))
        return -LERR_FAULT;
    if ((flags & CLONE_CHILD_CLEARTID) && !user_ok(ctid, sizeof(int)))
        return -LERR_FAULT;

    struct lproc *t = thr_alloc();

    if (!t)
        return -LERR_NOMEM;
    sh->refs++;
    t->sh = sh;
    t->tid = next_pid++;                /* same space as pids; never collides */
    t->ismain = 0;

    /* Resume at the clone() site (rax = 0) on the new stack. */
    t->tf = parent->tf;
    tf_set_ret0(&t->tf);
    tf_set_sp(&t->tf, child_stack);
    t->tls = (flags & CLONE_SETTLS) ? tls : parent->tls;
    tf_set_tls(&t->tf, t->tls);         /* where the arch keeps TLS in the frame */
    t->sig_blocked = parent->sig_blocked;   /* a new thread inherits the mask */
    if (flags & CLONE_CHILD_SETTID)
        (void)copy_to_user(ctid, &t->tid, sizeof t->tid);
    if (flags & CLONE_PARENT_SETTID)
        (void)copy_to_user(ptid, &t->tid, sizeof t->tid);
    t->clear_ctid = (flags & CLONE_CHILD_CLEARTID) ? ctid : 0;

    uint8_t fpstate[ARCH_FPSTATE_SIZE] __attribute__((aligned(64)));

    arch_fpstate_save(fpstate);
    int tsk = task_spawn_proc_fp("thread", process_entry, t, fpstate);
    if (tsk < 0) {
        sh->refs--;
        kfree(t->kstack);
        t->used = 0;
        return -LERR_NOMEM;
    }
    t->task_id = tsk;
    return t->tid;                      /* the parent gets the child tid */
}

/* The libOS task of thread tid (0 is the caller), or -1. */
static int
tid_task(int tid)
{
    if (tid == 0)
        return lproc_cur->task_id;
    for (int i = 0; i < LINUX_NPROC; i++)
        if (procs[i].used && !procs[i].exited && procs[i].tid == tid)
            return procs[i].task_id;
    return -1;
}

/* sched_getaffinity: the CPUs a thread may run on, as one 64-bit word. nproc
 * and make -j size themselves from it. Returns the bytes written, as Linux. */
static long
do_getaffinity(int tid, uint64_t len, uint64_t umask)
{
    if (len < sizeof(uint64_t) || (len & (sizeof(uint64_t) - 1)))
        return -LERR_INVAL;
    int task = tid_task(tid);
    if (task < 0)
        return -LERR_SRCH;
    uint64_t mask = task_affinity(task);
    if (copy_to_user(umask, &mask, sizeof mask) < 0)
        return -LERR_FAULT;
    return sizeof mask;
}

/* sched_setaffinity: restrict a thread to the CPUs in the mask. CPUs that do
 * not exist are ignored; a mask with none that do is EINVAL. The scheduler
 * honours it, so a caller that excludes its own CPU moves before returning. */
static long
do_setaffinity(int tid, uint64_t len, uint64_t umask)
{
    uint64_t mask = 0;
    if (copy_from_user(&mask, umask, len < sizeof mask ? len : sizeof mask) < 0)
        return -LERR_FAULT;
    int task = tid_task(tid);
    if (task < 0)
        return -LERR_SRCH;
    if (task_set_affinity(task, mask) != 0)
        return -LERR_INVAL;
    if (task == lproc_cur->task_id && !(mask >> task_cpu() & 1))
        lx_yield();
    return 0;
}

/* clone with CLONE_VM|CLONE_VFORK: the posix_spawn path. The child is a new
 * process that borrows the parent's address space, runs the spawn trampoline on
 * the given stack (fd setup, then execve), and the parent is suspended until the
 * child execs its own image or exits. Because scheduling is cooperative, the
 * child runs first and the parent simply blocks until the child releases it. */
static long
do_spawn_vfork(uint64_t flags, uint64_t child_stack)
{
    (void)flags;
    struct lproc *parent = lproc_cur;
    struct lproc *child = proc_new();
    if (!child)
        return -LERR_NOMEM;
    struct lshared *csh = child->sh;

    /* Borrow the parent's address space; execve will give the child its own. */
    csh->vmspace = parent->sh->vmspace;
    csh->vm_borrowed = 1;
    csh->parent = parent->sh->pid;

    /* The child gets its own copy of the fd table (clone without CLONE_FILES),
     * so its file_actions dup2/close touch only its descriptors. */
    memcpy(csh->fdtab, parent->sh->fdtab, sizeof csh->fdtab);
    memcpy(csh->cwd, parent->sh->cwd, sizeof csh->cwd);
    csh->uid = parent->sh->uid;
    csh->euid = parent->sh->euid;
    csh->suid = parent->sh->suid;
    csh->gid = parent->sh->gid;
    csh->egid = parent->sh->egid;
    csh->sgid = parent->sh->sgid;
    csh->ngroups = parent->sh->ngroups;
    memcpy(csh->groups, parent->sh->groups,
           (size_t)csh->ngroups * sizeof csh->groups[0]);
    csh->dumpable = parent->sh->dumpable;
    csh->pgid = parent->sh->pgid;
    csh->sid = parent->sh->sid;
    csh->umask = parent->sh->umask;
    sh_copy_meta(csh, parent->sh);
    inherit_fds(csh);
    memcpy(csh->sigact, parent->sh->sigact, sizeof csh->sigact);
    child->sig_blocked = parent->sig_blocked;

    csh->vforking = 1;
    csh->vfork_waiter = parent->task_id;

    /* Resume at the clone site (rax = 0) on the spawn stack, sharing the VM. */
    child->tf = parent->tf;
    tf_set_ret0(&child->tf);
    if (child_stack)
        tf_set_sp(&child->tf, child_stack);
    child->tls = parent->tls;

    uint8_t fpstate[ARCH_FPSTATE_SIZE] __attribute__((aligned(64)));

    arch_fpstate_save(fpstate);
    int tid = task_spawn_proc_fp("spawn", process_entry, child, fpstate);
    if (tid < 0) {
        sh_free_meta(csh);
        release_fds(csh);
        kfree(child->kstack);
        child->used = 0;
        csh->used = 0;
        return -LERR_NOMEM;
    }
    child->task_id = tid;
    csh->main_task = tid;

    /* vfork: block until the child execs (new address space) or exits. The
     * giant lock is dropped while parked so the child can run its own syscalls
     * (its execve is what clears vforking and wakes us). */
    while (csh->vforking)
        lx_block();

    return csh->pid;
}

/* clone3(&args, size): parse the clone_args and route like clone. The struct is
 * a run of u64s; we read flags, the stack and its size, and tls. */
static long
do_clone3(uint64_t uargs, uint64_t size)
{
    if (size < 8 * 8)
        return -LERR_INVAL;
    uint64_t a[8];
    if (copy_from_user(a, uargs, sizeof a) < 0)
        return -LERR_FAULT;
    uint64_t flags = a[0];
    uint64_t ctid  = a[2];              /* child_tid */
    uint64_t ptid  = a[3];              /* parent_tid */
    uint64_t stack = a[5];
    uint64_t ssize = a[6];
    uint64_t tls   = a[7];
    uint64_t top = stack ? stack + ssize : 0;   /* clone3 gives base + size */

    if ((flags & CLONE_VM) && (flags & CLONE_VFORK))
        return do_spawn_vfork(flags, top);
    if (flags & CLONE_VM)
        return do_clone_thread(flags, top, ptid, ctid, tls);
    return do_fork();
}

/* wait4: reap a child process. Returns its pid and writes an exit-encoded
 * status. Yields while children still run so they can finish, unless WNOHANG is
 * set: then a run with no reapable child returns 0 at once instead of blocking.
 * A shell polling a background job (dash does this after a foreground command
 * completes) passes WNOHANG and must not be parked on the still-running job. */
#define LINUX_WNOHANG 1
static long
do_wait4(long pid, uint64_t ustatus, int options)
{
    struct lshared *mysh = lproc_cur->sh;

    /* pid is a pid_t (32-bit). A caller passing -1 (wait for any child) may set
     * only the low 32 bits, so sign-extend before the > 0 and match tests. */
    pid = (long)(int)pid;

    for (;;) {
        int haskid = 0;
        reap_zombie_threads();
        for (int i = 0; i < LINUX_NPROC; i++) {
            struct lshared *c = &shareds[i];
            if (!c->used || c->parent != mysh->pid)
                continue;
            if (pid > 0 && c->pid != pid)
                continue;
            haskid = 1;
            if (c->exited && c->refs == 0) {
                int rpid = c->pid;
                int status = c->exit_sig
                    ? (c->exit_sig & 0x7f)                      /* WIFSIGNALED */
                    : (int)((c->exit_status & 0xff) << 8);      /* WIFEXITED */
                int bad = ustatus &&
                          copy_to_user(ustatus, &status, sizeof status) < 0;
                task_reap(c->main_task);
                /* Destroy the child's own space, never a borrowed one (a
                 * posix_spawn child that died before exec still points at the
                 * parent's space). */
                if (c->vmspace && !c->vm_borrowed)
                    space_free(c->vmspace);
                sh_free_meta(c);
                c->used = 0;
                return bad ? -LERR_FAULT : rpid;    /* reaped either way */
            }
        }
        if (!haskid)
            return -LERR_CHILD;
        if (options & LINUX_WNOHANG)
            return 0;                   /* children live but none reapable yet */
        lx_block();                     /* block until a child exits or signal arrives */
        signal_killpoint();             /* a fatal signal unblocks and terminates */
        if (signal_deliverable())       /* a caught signal (e.g. SIGCHLD handler) */
            return -LERR_RESTARTSYS;
    }
}

/* waitid(idtype, id, infop, options): P_ALL(0), P_PID(1), P_PGID(2). */
static long
do_waitid(int idtype, long id, uint64_t uinfo, int options)
{
    struct lshared *mysh = lproc_cur->sh;
    enum { P_ALL = 0, P_PID = 1, P_PGID = 2 };
    enum { LINUX_WEXITED = 4, LINUX_WNOWAIT = 0x01000000 };

    if (idtype < P_ALL || idtype > P_PGID || !(options & LINUX_WEXITED))
        return -LERR_INVAL;
    id = (long)(int)id;

    for (;;) {
        int haskid = 0;
        reap_zombie_threads();
        for (int i = 0; i < LINUX_NPROC; i++) {
            struct lshared *c = &shareds[i];
            if (!c->used || c->parent != mysh->pid)
                continue;
            if (idtype == P_PID && c->pid != id)
                continue;
            if (idtype == P_PGID && c->pgid != id)
                continue;
            haskid = 1;
            if (c->exited && c->refs == 0) {
                uint8_t si[128];
                memset(si, 0, sizeof si);
                /* Linux siginfo_t: si_signo(0), si_errno(4), si_code(8),
                 * _sigchld: si_pid(16), si_uid(20), si_status(24). */
                int32_t *s32 = (int32_t *)si;
                s32[0] = 17;                                    /* SIGCHLD */
                s32[2] = c->exit_sig ? 2 : 1;                   /* CLD_KILLED : CLD_EXITED */
                s32[4] = c->pid;
                s32[5] = (int32_t)c->uid;
                s32[6] = c->exit_sig ? c->exit_sig : (c->exit_status & 0xff);
                int bad = uinfo && copy_to_user(uinfo, si, sizeof si) < 0;
                if (!(options & LINUX_WNOWAIT)) {
                    task_reap(c->main_task);
                    if (c->vmspace && !c->vm_borrowed)
                        space_free(c->vmspace);
                    sh_free_meta(c);
                    c->used = 0;
                }
                return bad ? -LERR_FAULT : 0;
            }
        }
        if (!haskid)
            return -LERR_CHILD;
        if (options & LINUX_WNOHANG) {
            if (uinfo) {
                uint8_t zero[128];
                memset(zero, 0, sizeof zero);
                if (copy_to_user(uinfo, zero, sizeof zero) < 0)
                    return -LERR_FAULT;
            }
            return 0;
        }
        lx_block();
        signal_killpoint();
        if (signal_deliverable())
            return -LERR_RESTARTSYS;
    }
}

/* exit a thread, or the whole process when group is set. The last thread to
 * leave frees the address space and files and leaves the shared block as a
 * zombie carrying the exit status for the parent's wait4. */
static void __attribute__((noreturn))
do_exit(long code, int group)
{
    struct lproc *t = lproc_cur;
    struct lshared *sh = t->sh;

    ubuf_put();
    /* A joined thread clears its tid word and wakes whoever waits on it. The
     * address was validated when clone/set_tid_address recorded it, but recheck
     * here so a later address-space change cannot turn it into a kernel write. */
    if (t->clear_ctid && !(t->clear_ctid & 3) &&
        user_ok(t->clear_ctid, sizeof(int)) &&
        arch_user_store32(t->clear_ctid, 0) == 0) {
        futex_wake(t->clear_ctid, 1);
    }
    t->exited = 1;
    if (group) {
        sh->exited = 1;
        sh->exit_status = code;
        /* exit_group terminates the whole thread group, not just this thread.
         * Mark the process exited (above) and rouse every other live thread so
         * it runs, reaches a killpoint (every blocking loop calls
         * signal_killpoint after a wake), sees sh->exited, and tears itself
         * down. Without this a worker parked in futex_wait never exits, the
         * process never reaches refs 0, and a waiting parent spins in wait4. */
        for (int i = 0; i < LINUX_NPROC; i++) {
            struct lproc *p = &procs[i];
            if (p->used && !p->exited && p->sh == sh && p != t)
                task_wake(p->task_id);
        }
    }

    /* A posix_spawn child that exits before exec (its exec failed) still has to
     * release the parent blocked in vfork. */
    if (sh->vforking) {
        sh->vforking = 0;
        task_wake(sh->vfork_waiter);
    }

    if (--sh->refs == 0) {
        if (!sh->exited) {
            sh->exited = 1;
            sh->exit_status = code;
        }
        release_fds(sh);
        if (!sh->vm_borrowed)
            shm_detach_all(sh->vmspace);    /* now, not when the parent reaps */
        if (boot_debug()) {
            con_puts("[bin] pid ");
            put_dec(sh->pid);
            con_puts(" exited, status=");
            put_dec(sh->exit_status);
            con_putc('\n');
        }
        /* Do not free the address space here: we are still running on it (CR3
         * points at these page tables). The parent's wait4, running under its
         * own CR3, destroys it; with no parent it is left until shutdown. The
         * slot lingers (used, exited) carrying the status for wait4. */

        /* Notify the parent that a child died. A shell reaping a background job
         * (dash does this from a SIGCHLD handler woken by sigsuspend) relies on
         * the signal, not just the zombie: it polls with WNOHANG, then blocks
         * for SIGCHLD. Post it process-directed and rouse the parent's threads
         * so a blocked wait or sigsuspend re-checks and the handler runs at the
         * next syscall boundary. */
        struct lshared *par = proc_by_pid(sh->parent);
        if (par) {
            par->sig_pending |= SIGBIT(SIGCHLD);
            wake_process_threads(par);
        }

        /* Reparent any surviving children to init (pid 1), as Linux does when a
         * parent dies: an orphan's parent becomes init, so its getppid reads 1
         * and its eventual exit belongs to init rather than a dead process. */
        for (int i = 0; i < LINUX_NPROC; i++)
            if (shareds[i].used && shareds[i].parent == sh->pid
                && shareds[i].pid != sh->pid)
                shareds[i].parent = 1;
    }

    /* This thread cannot free its own kstack (it runs on it); hand it to the
     * zombie-thread drainer, which another thread reaps. */
    if (n_zombie_thr < LINUX_NPROC)
        zombie_thr[n_zombie_thr++] = t;
    shmap_flush_range(cur_vmspace, VM_USER_LO, VM_USER_HI);
    to_kernel_as();
    giant_unlock();                     /* task_exits never returns to the dispatcher */
    task_exits(NULL);
}

/* Map a CPU exception vector to the signal and the fault si_code it raises. */
static int
fault_signal(long vec, int *si_code)
{
    switch (vec) {
    case 0:  *si_code = 1; return 8;    /* #DE  -> SIGFPE, FPE_INTDIV */
    case 6:  *si_code = 1; return 4;    /* #UD  -> SIGILL, ILL_ILLOPC */
    case 14: *si_code = 1; return 11;   /* #PF  -> SIGSEGV, SEGV_MAPERR (addr=cr2) */
    case 13: *si_code = 0x80; return 11;/* #GP  -> SIGSEGV, SI_KERNEL */
    default: *si_code = 0x80; return 11;/* anything else -> SIGSEGV */
    }
}

/* A CPU fault taken in CPL 3. The fault path (x86_64_fault.S) saves the full
 * faulting user context into lproc_cur->tf and redirects its IRETQ to land here,
 * in ring 0 on this process's handler stack, with the trap vector and the
 * faulting address (cr2) as arguments. We were in user mode when the fault hit,
 * so no syscall held the giant lock; take it.
 *
 * If the process has a handler installed for the fault's signal and has not
 * blocked it, the handler runs (deliver_signal builds its frame from the saved
 * context, with the fault address in the siginfo), then we resume into it. A
 * synchronous fault that is ignored, defaulted, or blocked is forced to
 * terminate (you cannot resume past a faulting instruction), which sets exit_sig
 * so the parent's wait4 reports WIFSIGNALED. do_exit releases the lock and
 * switches away, so one process faulting no longer halts the guest. */
void linux_fault_entry(long vec, uint64_t addr) __attribute__((noreturn));
void
linux_fault_entry(long vec, uint64_t addr)
{
    int si_code = 0;
    int sig = fault_signal(vec, &si_code);

    giant_lock();
    if (vec != 14)
        addr = 0;                       /* cr2 is only meaningful for a page fault */
    else if (vr_prot(ranges, addr) >= 0)
        si_code = 2;                    /* SEGV_ACCERR: mapped, but not for this */
    struct lproc *t = lproc_cur;
    uint64_t h = t->sh->sigact[sig - 1].handler;
    int caught = (h != SIG_DFL && h != SIG_IGN) && !(t->sig_blocked & SIGBIT(sig));
    if (caught) {
        /* The faulting return register is the context's own; preserve it. */
        deliver_signal(sig, (long)tf_retval(&t->tf), 0, si_code, addr);
        giant_unlock();
        linux_resume(t);                /* enter the handler; does not return */
    }

    con_puts("[bin] pid ");
    put_dec(t->sh->pid);
    con_puts(" killed by signal ");
    put_dec(sig);
    con_puts(" (trap ");
    put_dec(vec);
    con_puts(" rip ");
    put_hex(tf_pc(&t->tf));
    con_puts(" addr ");
    put_hex(addr);
    con_puts(")\n");
    t->sh->exit_sig = sig;
    do_exit(0, 1);                      /* noreturn: releases the lock, tears down */
}

/****************************************************************
 * Signals: disposition and mask state, generation (kill, tgkill), the default
 * terminate action (which makes a process killable even while blocked in a
 * syscall), and caught-signal delivery (building a handler frame at the syscall
 * boundary, and rt_sigreturn to resume the interrupted code).
 ****************************************************************/

/* The default action for a signal: 1 to terminate the process, 0 to ignore.
 * We have no stop state, so the stop signals are treated as ignored. */
static int
sig_default_terminates(int s)
{
    switch (s) {
    case SIGCHLD:                       /* 17 */
    case SIGCONT:                       /* 18 */
    case SIGSTOP:                       /* 19: cannot stop, so a no-op */
    case 20: case 21: case 22:          /* SIGTSTP/TTIN/TTOU: no stop state */
    case SIGURG:                        /* 23 */
    case SIGWINCH:                      /* 28 */
        return 0;                       /* default action is ignore */
    default:
        return 1;                       /* term or core (we terminate for both) */
    }
}

/* The lowest pending, unblocked signal whose action is to terminate the
 * process, or 0 if none. Any pending signal that is ignored (SIG_IGN or a
 * default-ignore disposition) is consumed here. A caught signal (a handler is
 * installed) is left pending for deliver_signal, not acted on here. SIGKILL
 * ignores the block mask and the disposition. */
static int
take_fatal_signal(void)
{
    struct lproc *t = lproc_cur;
    struct lshared *sh = t->sh;
    uint64_t pending = sh->sig_pending | t->sig_pending;
    uint64_t ready = (pending & ~t->sig_blocked) | (pending & SIGBIT(SIGKILL));

    for (int s = 1; s <= NSIG; s++) {
        if (!(ready & SIGBIT(s)))
            continue;
        if (s != SIGKILL && s != SIGSTOP) {
            uint64_t h = sh->sigact[s - 1].handler;
            if (h == SIG_IGN) {                 /* explicitly ignored: consume */
                sh->sig_pending &= ~SIGBIT(s);
                t->sig_pending &= ~SIGBIT(s);
                continue;
            }
            if (h != SIG_DFL)                   /* caught: delivered by deliver_signal */
                continue;
        }
        if (!sig_default_terminates(s)) {       /* default-ignore: consume */
            sh->sig_pending &= ~SIGBIT(s);
            t->sig_pending &= ~SIGBIT(s);
            continue;
        }
        return s;                               /* default action is terminate */
    }
    return 0;
}

/* Act on a pending fatal signal by terminating the process. Called at the
 * syscall boundary and after each cooperative sleep, so a thread blocked in a
 * syscall becomes killable. Returns normally when nothing is pending. */
static void
signal_killpoint(void)
{
    struct lproc *t = lproc_cur;

    /* A group exit started by another thread (exit_group) tears this one down
     * too. The process status is already recorded, so exit this thread alone. */
    if (t->sh->exited && !t->exited)
        do_exit(0, 0);                  /* noreturn: releases the lock, tears down */

    int s = take_fatal_signal();
    if (s) {
        t->sh->exit_sig = s;
        do_exit(0, 1);                  /* noreturn: releases the lock, tears down */
    }
}

/* The lowest pending, unblocked signal that has a user handler installed (a
 * caught signal), or 0 if none. Unlike take_fatal_signal this neither consumes
 * nor terminates; it only reports what is ready for handler delivery. SIGKILL
 * and SIGSTOP are never caught. */
static int
next_caught_signal(void)
{
    struct lproc *t = lproc_cur;
    struct lshared *sh = t->sh;
    uint64_t pending = sh->sig_pending | t->sig_pending;
    uint64_t ready = pending & ~t->sig_blocked;

    for (int s = 1; s <= NSIG; s++) {
        if (!(ready & SIGBIT(s)))
            continue;
        if (s == SIGKILL || s == SIGSTOP)
            continue;
        uint64_t h = sh->sigact[s - 1].handler;
        if (h != SIG_DFL && h != SIG_IGN)
            return s;                   /* a real handler address: deliver it */
    }
    return 0;
}

/* Whether a caught signal is ready to run. Blocking syscalls poll this to break
 * out (with LERR_RESTARTSYS) so the handler runs at the dispatch boundary. */
static int
signal_deliverable(void)
{
    return next_caught_signal() != 0;
}

/* Deliver one signal: build a handler frame on the user stack and re-point this
 * thread's trapframe at the handler. `result` is the syscall result the
 * interrupted code would otherwise return (or the preserved register for a
 * fault); `restart` arranges the trapped syscall to re-run after the handler
 * (used for SA_RESTART). si_code/si_addr fill the siginfo: 0 for a sent signal
 * (SI_USER), a fault code plus the fault address for a CPU fault. A bad user
 * stack turns into a fatal SIGSEGV, matching Linux. */
static void
deliver_signal(int sig, long result, int restart, int si_code, uint64_t si_addr)
{
    struct lproc *t = lproc_cur;
    struct ksigaction *ka = &t->sh->sigact[sig - 1];
    uint64_t flags = ka->flags;

    /* Pick the stack: the alternate stack if the handler asked for it and one is
     * installed, otherwise the interrupted user stack. */
    uint64_t sp;
    int onstack = 0;
    uint64_t altsp = 0, altsize = 0;
    if ((flags & SA_ONSTACK) && t->ss_sp && !(t->ss_flags & SS_DISABLE)) {
        sp = t->ss_sp + t->ss_size;
        altsp = t->ss_sp;
        altsize = t->ss_size;
        onstack = 1;
    } else {
        sp = tf_user_sp(&t->tf);
    }

    uint64_t restorer = ka->restorer;
#ifdef ARCH_SIGTRAMP
    if (!(flags & SA_RESTORER))
        restorer = LINUX_SIGPAGE;
#endif
    uint64_t frame = arch_sigframe_place(sp, onstack);
    struct linux_rt_sigframe kf;
    struct trapframe was = t->tf;
    arch_sigframe_build(&kf, frame, &t->tf, sig, ka->handler, flags, restorer,
                        (uint64_t)result, restart, t->sig_blocked,
                        altsp, altsize, si_code, 0, 0, si_addr);
    if (copy_to_user(frame, &kf, sizeof kf) < 0) {
        t->tf = was;
        t->sh->exit_sig = 11;           /* SIGSEGV: the handler stack is unusable */
        do_exit(0, 1);
    }

    /* Consume the signal and mask it (and the handler's sa_mask) for the handler,
     * unless SA_NODEFER. rt_sigreturn restores the saved mask. */
    t->sh->sig_pending &= ~SIGBIT(sig);
    t->sig_pending     &= ~SIGBIT(sig);
    t->sig_blocked |= ka->mask;
    if (!(flags & SA_NODEFER))
        t->sig_blocked |= SIGBIT(sig);
    t->sig_blocked &= ~(SIGBIT(SIGKILL) | SIGBIT(SIGSTOP));

    if (flags & SA_RESETHAND)           /* one-shot: back to the default action */
        ka->handler = SIG_DFL;
}

/* The caught-signal half of the syscall-return boundary (the fatal half is
 * signal_killpoint). `r` is the dispatcher's result. If a handler is ready, this
 * builds its frame so the return path enters the handler instead of the user's
 * next instruction. It also resolves the LERR_RESTARTSYS marker a blocking
 * syscall may have returned: restart the call for an SA_RESTART handler, else
 * report EINTR. Returns the value to put in the return register (immaterial once
 * a handler frame is in place, since the real result is saved in the frame). */
static long
maybe_deliver_signal(long r)
{
    int sig = next_caught_signal();
    if (!sig) {
        /* Nothing to deliver. A restart marker with no handler (the signal was a
         * default/ignored one consumed by signal_killpoint) becomes EINTR so the
         * blocking call still returns to the user. */
        return r == -LERR_RESTARTSYS ? -LERR_INTR : r;
    }

    int restart = 0;
    long result = r;
    if (r == -LERR_RESTARTSYS) {
        if (lproc_cur->sh->sigact[sig - 1].flags & SA_RESTART)
            restart = 1;
        else
            result = -LERR_INTR;
    }
    deliver_signal(sig, result, restart, 0 /* SI_USER */, 0);
    /* The return path stores this into the syscall's return register. On arm64
     * that register (x0) is also the handler's first argument, so it must be the
     * signal number; arch_sigframe_build has saved the interrupted call's real
     * result into the frame for rt_sigreturn to restore. On x86 the handler's
     * argument is a separate register, so there this value is only scratch. */
    return sig;
}

/* rt_sigreturn: restore the context a handler frame saved and resume the
 * interrupted code. The restorer left the user sp at the ucontext. */
static long
do_rt_sigreturn(void)
{
    struct lproc *t = lproc_cur;
    uint64_t ucaddr = arch_sigframe_ucaddr(&t->tf);
    struct linux_ucontext uc;
    if (copy_from_user(&uc, ucaddr, sizeof uc) < 0) {
        t->sh->exit_sig = 11;           /* a corrupt frame is fatal */
        do_exit(0, 1);
    }
    uint64_t mask = 0;
    long rax = (long)arch_sigframe_restore(&t->tf, &uc, &mask);
    t->sig_blocked = mask & ~(SIGBIT(SIGKILL) | SIGBIT(SIGSTOP));
    return rax;                         /* the interrupted call's saved result */
}

/* Block until a caught signal is ready (pause). Returns EINTR after the handler
 * is arranged; pause is never restarted, even under SA_RESTART. */
static long
do_pause(void)
{
    while (!signal_deliverable()) {
        lx_block();
        signal_killpoint();             /* a fatal signal terminates here */
    }
    return -LERR_INTR;
}

/* Timed sleep (nanosleep, clock_nanosleep). The clock is the host-maintained
 * tick counter, so a sleep is a wait until the counter reaches a deadline tick.
 * The sleeper parks (lx_block, dropping the giant lock) and sleep_wake_hook,
 * registered as a scheduler event hook, wakes it once the deadline passes; the
 * hook runs on each timer tick (a ring-3 preemption) and whenever the scheduler
 * idles, and the host rouses an idle vcpu each tick so a fully asleep guest still
 * wakes on time. Without a host timer (hz 0) there is no tick to wait on, so a
 * sleep returns at once, as it did before. */
static uint64_t
ns_to_deadline_tick(uint64_t target_ns)
{
    uint32_t hz = boot_timer_hz();
    uint64_t per_tick_ns = 1000000000ULL / hz;      /* hz != 0 checked by caller */
    /* Round up so the counter reaching the deadline means at least target_ns of
     * clock time has elapsed. */
    return (target_ns + per_tick_ns - 1) / per_tick_ns;
}

/* ITIMER_REAL, the only interval timer supported. The value and interval are
 * carried as timer ticks in the process's lshared; getitimer/setitimer convert
 * to and from the itimerval {it_interval, it_value} the user passes, each a
 * struct timeval {tv_sec, tv_usec} (two 64-bit words), so the whole structure is
 * four words. */
#define LINUX_ITIMER_REAL 0

static uint64_t
tv_to_ticks(uint64_t sec, uint64_t usec)
{
    uint32_t hz = boot_timer_hz();
    if (hz == 0)
        return 0;                       /* no clock: nothing to arm against */
    return sec * hz + (usec * hz) / 1000000ULL;
}

static void
ticks_to_tv(uint64_t ticks, uint64_t *sec, uint64_t *usec)
{
    uint32_t hz = boot_timer_hz();
    if (hz == 0) {
        *sec = 0;
        *usec = 0;
        return;
    }
    *sec = ticks / hz;
    *usec = ((ticks % hz) * 1000000ULL) / hz;
}

static long
do_getitimer(int which, uint64_t ucur)
{
    if (which != LINUX_ITIMER_REAL)
        return -LERR_INVAL;             /* VIRTUAL/PROF are not supported */
    struct lshared *sh = lproc_cur->sh;
    uint64_t now = boot_timer_ticks();
    uint64_t rem = sh->itimer_real_deadline > now
                 ? sh->itimer_real_deadline - now : 0;
    uint64_t tv[4];
    ticks_to_tv(sh->itimer_real_interval, &tv[0], &tv[1]);
    ticks_to_tv(rem, &tv[2], &tv[3]);
    if (ucur && copy_to_user(ucur, tv, sizeof tv) < 0)
        return -LERR_FAULT;
    return 0;
}

static long
do_setitimer(int which, uint64_t unew, uint64_t uold)
{
    if (which != LINUX_ITIMER_REAL)
        return -LERR_INVAL;
    struct lshared *sh = lproc_cur->sh;
    uint64_t now = boot_timer_ticks();

    /* Report the previous setting first: a caller may pass the same buffer for
     * old and new, so the old value is read before the new one overwrites it. */
    if (uold) {
        uint64_t rem = sh->itimer_real_deadline > now
                     ? sh->itimer_real_deadline - now : 0;
        uint64_t tv[4];
        ticks_to_tv(sh->itimer_real_interval, &tv[0], &tv[1]);
        ticks_to_tv(rem, &tv[2], &tv[3]);
        if (copy_to_user(uold, tv, sizeof tv) < 0)
            return -LERR_FAULT;
    }
    if (unew) {
        uint64_t tv[4];
        if (copy_from_user(tv, unew, sizeof tv) < 0)
            return -LERR_FAULT;
        if (tv[1] >= 1000000ULL || tv[3] >= 1000000ULL)
            return -LERR_INVAL;         /* tv_usec out of range */
        sh->itimer_real_interval = tv_to_ticks(tv[0], tv[1]);
        if ((tv[2] | tv[3]) == 0) {
            sh->itimer_real_deadline = 0;   /* it_value zero disarms the timer */
        } else {
            uint64_t v = tv_to_ticks(tv[2], tv[3]);
            sh->itimer_real_deadline = now + (v ? v : 1);  /* at least one tick */
        }
    }
    return 0;
}

/* Wake any thread whose sleep deadline has passed, and fire ITIMER_REAL. Runs
 * from the event ISR and at scheduler idle. */
static void
sleep_wake_hook(void)
{
    uint64_t now = boot_timer_ticks();
    for (int i = 0; i < LINUX_NPROC; i++) {
        struct lproc *t = &procs[i];
        if (t->used && t->sleep_deadline && now >= t->sleep_deadline)
            task_wake(t->task_id);
    }
    /* Raise SIGALRM on a process whose interval timer has elapsed, then re-arm
     * by its interval (or disarm a one-shot). Waking the main thread lets a
     * blocking syscall return so the signal is delivered at the boundary. */
    for (int i = 0; i < LINUX_NPROC; i++) {
        struct lshared *sh = &shareds[i];
        if (sh->used && sh->itimer_real_deadline &&
            now >= sh->itimer_real_deadline) {
            __atomic_fetch_or(&sh->sig_pending, SIGBIT(SIGALRM),
                              __ATOMIC_RELAXED);
            if (sh->itimer_real_interval)
                sh->itimer_real_deadline += sh->itimer_real_interval;
            else
                sh->itimer_real_deadline = 0;
            task_wake(sh->main_task);
        }
    }
}

/* Block until the clock reaches target_ns (in the monotonic nanosecond base), or
 * return 0 at once if there is no host timer. Returns 0 on completion; a fatal
 * signal terminates the thread inside the loop and never returns. */
static long
sleep_until_ns(uint64_t target_ns)
{
    if (boot_timer_hz() == 0) {
        while (guest_mono_ns() < target_ns) {
            lx_yield();
            signal_killpoint();
            if (signal_deliverable())
                return -LERR_RESTARTSYS;
        }
        return 0;
    }
    uint64_t deadline = ns_to_deadline_tick(target_ns);
    if (boot_timer_ticks() >= deadline)
        return 0;                       /* already elapsed */

    lproc_cur->sleep_deadline = deadline;
    while (boot_timer_ticks() < deadline) {
        lx_block();                     /* drops the giant lock while parked */
        signal_killpoint();             /* a fatal signal unblocks and terminates */
        if (signal_deliverable()) {     /* a caught signal cuts the sleep short */
            lproc_cur->sleep_deadline = 0;
            return -LERR_RESTARTSYS;
        }
    }
    lproc_cur->sleep_deadline = 0;
    return 0;
}

/* nanosleep / clock_nanosleep. relative requests (and nanosleep) sleep for req
 * past now; an absolute (TIMER_ABSTIME) request sleeps until req on its clock.
 * rem is left untouched: the only wakeups are the deadline or a fatal signal
 * (which terminates), so a short count is never reported. */
#define LINUX_TIMER_ABSTIME 1
static long
do_nanosleep(int clockid, int flags, uint64_t req_ptr)
{
    if (!req_ptr)
        return -LERR_INVAL;
    uint64_t ts[2];
    long e = copy_from_user(ts, req_ptr, sizeof ts);
    if (e < 0)
        return e;
    if (ts[1] >= 1000000000ULL)
        return -LERR_INVAL;
    uint64_t req_ns = ts[0] * 1000000000ULL + ts[1];

    uint64_t target_ns;
    if (flags & LINUX_TIMER_ABSTIME) {
        /* Absolute: req is on the named clock. Convert a realtime deadline into
         * the monotonic base the tick counter uses. */
        int realtime = (clockid == 0);          /* CLOCK_REALTIME */
        uint64_t epoch_ns = guest_epoch() * 1000000000ULL;
        target_ns = (realtime && req_ns > epoch_ns) ? req_ns - epoch_ns : req_ns;
    } else {
        target_ns = guest_mono_ns() + req_ns;
    }
    return sleep_until_ns(target_ns);
}

/* Find a live process by pid, or NULL. A zombie (exited, not yet reaped) still
 * counts as existing, so a signal to it is accepted and dropped. */
static struct lshared *
proc_by_pid(int pid)
{
    for (int i = 0; i < LINUX_NPROC; i++)
        if (shareds[i].used && shareds[i].pid == pid)
            return &shareds[i];
    return NULL;
}

/* Find a live thread by tid, or NULL. */
static struct lproc *
thread_by_tid(int tid)
{
    for (int i = 0; i < LINUX_NPROC; i++)
        if (procs[i].used && procs[i].tid == tid)
            return &procs[i];
    return NULL;
}

/* Wake every live thread of a process so a blocked one re-checks its signals. */
static void
wake_process_threads(const struct lshared *sh)
{
    for (int i = 0; i < LINUX_NPROC; i++)
        if (procs[i].used && !procs[i].exited && procs[i].sh == sh)
            task_wake(procs[i].task_id);
}

/* Linux signal-sending permission check (check_kill_permission):
 * root, same process, caller real or effective UID matches target real or
 * saved UID, or SIGCONT within the same session. */
static int
kill_may_signal(const struct lshared *target, int sig)
{
    const struct lshared *me = lproc_cur->sh;
    if (me == target || me->euid == 0)
        return 1;
    if (me->euid == target->uid || me->euid == target->suid ||
        me->uid  == target->uid || me->uid  == target->suid)
        return 1;
    if (sig == SIGCONT && me->sid == target->sid)
        return 1;
    return 0;
}

/* kill(pid, sig): post a process-directed signal. sig 0 is an existence probe.
 * Only pid > 0 (a specific process) is supported; process-group forms are
 * accepted as a no-op. */
static long
do_kill(int pid, int sig)
{
    if (sig < 0 || sig > NSIG)
        return -LERR_INVAL;
    if (pid <= 0)
        return 0;                       /* group/broadcast forms: accept, no-op */
    struct lshared *sh = proc_by_pid(pid);
    if (!sh)
        return -LERR_SRCH;
    if (!kill_may_signal(sh, sig))
        return -LERR_PERM;
    if (sig == 0)
        return 0;                       /* existence check only */
    sh->sig_pending |= SIGBIT(sig);
    wake_process_threads(sh);           /* a blocked thread re-checks and may die */
    return 0;
}

/* tgkill(tgid, tid, sig): post a thread-directed signal (raise and abort route
 * here). tgid <= 0 (tkill) skips the process cross-check. */
static long
do_tgkill(int tgid, int tid, int sig)
{
    if (sig < 0 || sig > NSIG)
        return -LERR_INVAL;
    struct lproc *t = thread_by_tid(tid);
    if (!t || t->exited)
        return -LERR_SRCH;
    if (tgid > 0 && t->sh->pid != tgid)
        return -LERR_SRCH;
    if (!kill_may_signal(t->sh, sig))
        return -LERR_PERM;
    if (sig == 0)
        return 0;
    t->sig_pending |= SIGBIT(sig);
    task_wake(t->task_id);
    return 0;
}

/* rt_sigaction(sig, act, oldact): store or retrieve a disposition. The x86-64
 * kernel struct sigaction is { handler, flags, restorer, mask }, matching
 * struct ksigaction. SIGKILL and SIGSTOP cannot be changed. */
static long
do_rt_sigaction(int sig, uint64_t act, uint64_t oldact)
{
    if (sig < 1 || sig > NSIG)
        return -LERR_INVAL;
    struct ksigaction *slot = &lproc_cur->sh->sigact[sig - 1];
    if (oldact) {
        if (copy_to_user(oldact, slot, sizeof *slot) < 0)
            return -LERR_FAULT;
    }
    if (act) {
        if (sig == SIGKILL || sig == SIGSTOP)
            return -LERR_INVAL;
        struct ksigaction ka;
        if (copy_from_user(&ka, act, sizeof ka) < 0)
            return -LERR_FAULT;
        *slot = ka;
    }
    return 0;
}

/* rt_sigprocmask(how, set, oldset): update the thread's blocked mask. SIGKILL
 * and SIGSTOP are never actually blocked. Only the low 64 bits matter. */
static long
do_rt_sigprocmask(int how, uint64_t set, uint64_t oldset)
{
    struct lproc *t = lproc_cur;
    if (oldset) {
        if (copy_to_user(oldset, &t->sig_blocked, sizeof t->sig_blocked) < 0)
            return -LERR_FAULT;
    }
    if (set) {
        uint64_t m;
        if (copy_from_user(&m, set, sizeof m) < 0)
            return -LERR_FAULT;
        switch (how) {
        case 0: t->sig_blocked |= m; break;             /* SIG_BLOCK */
        case 1: t->sig_blocked &= ~m; break;            /* SIG_UNBLOCK */
        case 2: t->sig_blocked = m; break;              /* SIG_SETMASK */
        default: return -LERR_INVAL;
        }
        t->sig_blocked &= ~(SIGBIT(SIGKILL) | SIGBIT(SIGSTOP));
    }
    return 0;
}

/* sigaltstack(ss, old): store the alternate signal stack, used once handler
 * delivery lands. Accepted and recorded now. */
static long
do_sigaltstack(uint64_t ss, uint64_t old)
{
    struct lproc *t = lproc_cur;
    if (old) {
        struct { uint64_t sp; int flags; uint64_t size; } o;
        memset(&o, 0, sizeof o);        /* clear the padding hole before the copy */
        o.sp = t->ss_sp;
        o.flags = t->ss_flags;
        o.size = t->ss_size;
        if (copy_to_user(old, &o, sizeof o) < 0)
            return -LERR_FAULT;
    }
    if (ss) {
        struct { uint64_t sp; int flags; uint64_t size; } n;
        if (copy_from_user(&n, ss, sizeof n) < 0)
            return -LERR_FAULT;
        t->ss_sp = n.sp;
        t->ss_flags = n.flags;
        t->ss_size = n.size;
    }
    return 0;
}

/* rt_sigsuspend(mask, sigsetsize): install mask as the blocked set, block until
 * a caught signal is deliverable, then return EINTR with the handler poised to
 * run at the syscall-return boundary (maybe_deliver_signal sees it under this
 * mask). A shell waiting for a background child suspends here with SIGCHLD
 * unblocked, so the SIGCHLD posted when the child exits wakes it and runs the
 * handler. The suspend mask is left in effect (rt_sigreturn keeps it across the
 * handler); callers that care, like dash, reset their mask explicitly on return,
 * which matches how they bracket the call. */
static long
do_rt_sigsuspend(uint64_t umask, uint64_t sigsetsize)
{
    if (sigsetsize != sizeof(uint64_t))
        return -LERR_INVAL;
    struct lproc *t = lproc_cur;
    uint64_t newmask;
    if (copy_from_user(&newmask, umask, sizeof newmask) < 0)
        return -LERR_FAULT;

    t->sig_blocked = newmask & ~(SIGBIT(SIGKILL) | SIGBIT(SIGSTOP));
    while (!signal_deliverable()) {
        lx_block();
        signal_killpoint();             /* a fatal signal terminates here */
    }
    return -LERR_INTR;
}

/* The body of the SYSCALL handler, run with the giant lock held (see
 * linux_sys_dispatch). Return value goes back in rax. */
static long
linux_sys_dispatch_inner(long nr, long a1, long a2, long a3, long a4, long a5)
{
    (void)a4;
    (void)a5;
    reap_zombie_threads();              /* free the slots of any exited threads */
    switch (nr) {
    case SYS_arch_prctl:
        if (a1 == ARCH_SET_FS) {
            lproc_cur->tls = (uint64_t)a2;          /* restored on a switch */
            arch_load_tls((uint64_t)a2);
            return 0;
        }
        return -LERR_NOSYS;
    case SYS_set_tid_address:
        lproc_cur->clear_ctid = (uint64_t)a1;   /* cleared and woken on exit */
        return lproc_cur->tid;
    case SYS_set_robust_list:
    case SYS_rseq:
        return 0;                       /* accept and ignore */
    case SYS_mprotect:
        return do_mprotect((uint64_t)a1, (uint64_t)a2, (uint64_t)a3);
    case SYS_pkey_mprotect:             /* only the default key exists */
        if (a4 != -1 && a4 != 0)
            return -LERR_INVAL;
        return do_mprotect((uint64_t)a1, (uint64_t)a2, (uint64_t)a3);
    case SYS_madvise: {
        uint64_t addr = (uint64_t)a1, len = (uint64_t)a2;
        if (addr & (PAGE_SIZE - 1))
            return -LERR_INVAL;
        if (len == 0)
            return 0;
        if (a3 == MADV_DONTNEED) {
            if (len > VM_USER_HI || addr > VM_USER_HI - len)
                return -LERR_NOMEM;
            uint64_t hi = (addr + len + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
            if (addr < VM_USER_LO)
                addr = VM_USER_LO;
            for (uint64_t va = addr; va < hi; va += PAGE_SIZE) {
                if (vr_prot(ranges, va) >= 0 &&
                    vr_tag_at(ranges, va) != VR_SHARED)
                    unmap_page(va);
            }
        }
        return 0;
    }
    case SYS_pkey_alloc:
        return -LERR_NOSYS;             /* no PKU; callers fall back to mprotect */
    case SYS_io_uring_setup:
        return -LERR_NOSYS;             /* no io_uring; libuv falls back to epoll */
    case SYS_pkey_free:
        return 0;
    case SYS_eventfd:
        return do_eventfd((unsigned)a1, 0);
    case SYS_eventfd2:
        return do_eventfd((unsigned)a1, (int)a2);
    case SYS_flock:
        return do_flock(a1, (int)a2);
    case SYS_timerfd_create:
        return do_timerfd_create((int)a1, (int)a2);
    case SYS_timerfd_settime:
        return do_timerfd_settime(a1, (int)a2, (uint64_t)a3, (uint64_t)a4);
    case SYS_timerfd_gettime:
        return do_timerfd_gettime(a1, (uint64_t)a2);
    case SYS_capget:
        return do_capget((uint64_t)a2);
    case SYS_clock_getres:
        return do_clock_getres((uint64_t)a2);
    case SYS_fadvise64:
        return 0;                       /* advisory only; accept and ignore */
    case SYS_copy_file_range:
        return -LERR_NOSYS;             /* cp/mv fall back to a read/write loop */
    case SYS_brk:
        return do_brk((uint64_t)a1);
    case SYS_mmap:
        /* The 6th argument (offset) is not in the dispatcher's register set;
         * read it from the saved trapframe. */
        return do_mmap((uint64_t)a1, (uint64_t)a2, (uint64_t)a3, (uint64_t)a4,
                       a5, tf_arg6(&lproc_cur->tf));
    case SYS_munmap:
        return do_munmap((uint64_t)a1, (uint64_t)a2);
    case SYS_shmget:
        return do_shmget(a1, (uint64_t)a2, a3);
    case SYS_shmat:
        return do_shmat(a1, (uint64_t)a2, a3);
    case SYS_shmdt:
        return do_shmdt((uint64_t)a1);
    case SYS_shmctl:
        return do_shmctl(a1, (int)a2, (uint64_t)a3);
    case SYS_msync:
        return do_msync((uint64_t)a1, (uint64_t)a2, (int)a3);
    case SYS_memfd_create: {
        unsigned int mflags = (unsigned int)a2;
        if (mflags & ~3U)               /* MFD_CLOEXEC(1) | MFD_ALLOW_SEALING(2) */
            return -LERR_INVAL;
        char nbuf[64];
        long e = 0;
        const char *up = user_path((uint64_t)a1, nbuf, &e);
        if (!up)
            return e;
        int ri = -1;
        for (int i = 0; i < RAMFS_MAX; i++)
            if (!ramfs[i].used) { ri = i; break; }
        if (ri < 0)
            return -LERR_NOMEM;
        int fd = fd_alloc();
        if (fd < 0)
            return -LERR_NOMEM;
        struct ofile *of = ofile_alloc();
        if (!of)
            return -LERR_NOMEM;
        struct ramfile *rf = &ramfs[ri];
        memset(rf, 0, sizeof *rf);
        rf->used = 1;
        rf->unlinked = 1;
        rf->nref = 1;
        rf->mode = 0600;
        rf->uid = lproc_cur->sh->euid;
        rf->gid = lproc_cur->sh->egid;
        rf->mtime = fs_stamp();
        snprintf(rf->name, sizeof rf->name, "memfd:%s", up[0] ? up : "anon");
        struct lfd *f = &fds[fd];
        memset(f, 0, sizeof *f);
        f->used = 1;
        fd_set_kind(f, FD_RAM);
        f->ridx = ri;
        f->of = of;
        f->oflags = O_RDWR;
        f->cloexec = (mflags & 1U) ? 1 : 0;
        return fd;
    }
    case SYS_time: {
        int64_t t = (int64_t)guest_now_sec();
        if (a1) {
            long e = copy_to_user((uint64_t)a1, &t, sizeof t);
            if (e < 0)
                return e;
        }
        return (long)t;
    }
    case SYS_clock_gettime: {
        /* The host preemption timer drives a real wall clock; without it this is
         * the cycle counter read as nanoseconds (approximate). It shares the
         * epoch with file mtimes (both the boot epoch + elapsed), so a fresh
         * build file is never in the future. A MONOTONIC request gets uptime from
         * the same source without the epoch offset. */
        uint64_t ns = guest_mono_ns();
        int monotonic = (a1 == 1 || a1 == 4);   /* MONOTONIC, MONOTONIC_RAW */
        uint64_t base = monotonic ? 0 : guest_epoch();
        if (a2) {                         /* struct timespec { sec; nsec; } */
            uint64_t ts[2];
            ts[0] = base + ns / 1000000000ULL;
            ts[1] = ns % 1000000000ULL;
            long e = copy_to_user((uint64_t)a2, ts, sizeof ts);
            if (e < 0)
                return e;
        }
        return 0;
    }
    case SYS_gettimeofday: {
        uint64_t ns = guest_mono_ns();
        if (a1) {                         /* struct timeval { sec; usec; } */
            uint64_t tv[2];
            tv[0] = guest_epoch() + ns / 1000000000ULL;
            tv[1] = (ns / 1000ULL) % 1000000ULL;
            long e = copy_to_user((uint64_t)a1, tv, sizeof tv);
            if (e < 0)
                return e;
        }
        return 0;
    }
    case SYS_socket:
        /* Only AF_UNIX is backed; do_socket returns ENOSYS for anything else,
         * which is the "not a socket" answer gcc's getpeername probe expects. */
        return do_socket((int)a1, (int)a2, (int)a3);
    case SYS_socketpair:
        return do_socketpair((int)a1, (int)a2, (int)a3, (uint64_t)a4);
    case SYS_bind:
        return do_bind(a1, (uint64_t)a2, (uint64_t)a3);
    case SYS_listen:
        return do_listen(a1, (int)a2);
    case SYS_connect:
        return do_connect(a1, (uint64_t)a2, (uint64_t)a3);
    case SYS_accept:
        return do_accept(a1, (uint64_t)a2, (uint64_t)a3, 0);
    case SYS_accept4:
        return do_accept(a1, (uint64_t)a2, (uint64_t)a3, (int)a4);
    case SYS_getsockname:
        return do_getsockname(a1, (uint64_t)a2, (uint64_t)a3);
    case SYS_getpeername:
        return do_getpeername(a1, (uint64_t)a2, (uint64_t)a3);
    case SYS_shutdown:
        return do_shutdown(a1, (int)a2);
    case SYS_setsockopt:
        return do_setsockopt(a1, (uint64_t)a4, (uint64_t)a5);
    case SYS_getsockopt:
        return do_getsockopt(a1, (uint64_t)a4, (uint64_t)a5);
    case SYS_sendto: {
        struct lfd *f = fd_get(a1);
        if (!f)
            return -LERR_BADF;
        if (f->kind == FD_INET) {
            struct isock *s = &isocks[f->sidx];
            if (s->type == SOCK_DGRAM) {
                uint32_t daddr = s->raddr;
                uint16_t dport = s->rport;
                if (a5) {
                    long e = read_sin((uint64_t)a5, (uint64_t)tf_arg6(&lproc_cur->tf),
                                      &daddr, &dport);
                    if (e < 0)
                        return e;
                } else if (!s->connected) {
                    return -LERR_NOTCONN;
                }
                unsigned long len = (unsigned long)a3;
                if (len > 65507)
                    return -LERR_INVAL;
                uint8_t *kbuf = len ? kmalloc(len) : NULL;
                if (len && !kbuf)
                    return -LERR_NOMEM;
                if (len && copy_from_user(kbuf, (uint64_t)a2, len) < 0) {
                    kfree(kbuf);
                    return -LERR_FAULT;
                }
                long r = inet_udp_send(s, kbuf, len, daddr, dport);
                if (kbuf)
                    kfree(kbuf);
                return r;
            }
            int saved = f->oflags;
            if ((int)a4 & MSG_DONTWAIT)
                f->oflags |= O_NONBLOCK;
            long r = fd_write_user(f, (uint64_t)a2, (unsigned long)a3, NULL);
            f->oflags = saved;
            return r;
        }
        if (f->kind != FD_SOCK)
            return -LERR_NOTSOCK;
        return fd_write_user(f, (uint64_t)a2, (unsigned long)a3, NULL);
    }
    case SYS_recvfrom: {
        struct lfd *f = fd_get(a1);
        if (!f)
            return -LERR_BADF;
        if (f->kind == FD_INET) {
            struct isock *s = &isocks[f->sidx];
            int nb = (f->oflags & O_NONBLOCK) || ((int)a4 & MSG_DONTWAIT);
            if (s->type == SOCK_DGRAM) {
                unsigned long len = (unsigned long)a3;
                if (len > 65536)
                    len = 65536;
                uint8_t *kbuf = len ? kmalloc(len) : NULL;
                if (len && !kbuf)
                    return -LERR_NOMEM;
                uint32_t sa = 0;
                uint16_t sp = 0;
                long r = inet_udp_recv(f, s, kbuf, len, nb, &sa, &sp);
                if (r > 0 && copy_to_user((uint64_t)a2, kbuf, (size_t)r) < 0) {
                    kfree(kbuf);
                    return -LERR_FAULT;
                }
                if (kbuf)
                    kfree(kbuf);
                uint64_t a6 = (uint64_t)tf_arg6(&lproc_cur->tf);
                if (r >= 0 && a5 && a6)
                    write_sin((uint64_t)a5, a6, sa, sp);
                return r;
            }
            int saved = f->oflags;
            if (nb)
                f->oflags |= O_NONBLOCK;
            long r = fd_read_user(f, (uint64_t)a2, (unsigned long)a3, NULL);
            f->oflags = saved;
            uint64_t a6 = (uint64_t)tf_arg6(&lproc_cur->tf);
            if (r >= 0 && a5 && a6)
                write_sin((uint64_t)a5, a6, s->raddr, s->rport);
            return r;
        }
        if (f->kind != FD_SOCK)
            return -LERR_NOTSOCK;
        return fd_read_user(f, (uint64_t)a2, (unsigned long)a3, NULL);
    }
    case SYS_sendmsg:
        return do_sendmsg(a1, (uint64_t)a2, (int)a3);
    case SYS_recvmsg:
        return do_recvmsg(a1, (uint64_t)a2, (int)a3);
    case SYS_getrandom: {
        /* getrandom(buf, len, flags): the generator never blocks, so
         * GRND_NONBLOCK and GRND_RANDOM change nothing; any other flag bit
         * is EINVAL, as on Linux. */
        uint8_t buf[256];
        unsigned long len = (unsigned long)a2;

        if (a3 & ~7ULL)
            return -LERR_INVAL;
        if (len && !user_ok((uint64_t)a1, len))
            return -LERR_FAULT;
        for (unsigned long d = 0, n; d < len; d += n) {
            n = len - d < sizeof buf ? len - d : sizeof buf;
            random_bytes(buf, n);
            if (copy_to_user((uint64_t)a1 + d, buf, n) < 0)
                return d ? (long)d : -LERR_FAULT;
        }
        return (long)len;
    }
    case SYS_getrlimit:
        return a2 ? ({ uint64_t r[2] = { a1 == 7 ? LINUX_NFD : ~0ULL,
                                         a1 == 7 ? LINUX_NFD : ~0ULL };
                       copy_to_user((uint64_t)a2, r, sizeof r) < 0
                           ? -LERR_FAULT : 0; })
                  : -LERR_FAULT;
    case SYS_setrlimit:
        return 0;
    case SYS_prlimit64: {
        /* prlimit64(pid, resource, new, old): report the descriptor cap
         * truthfully for RLIMIT_NOFILE(7) so a caller sizes fd arrays and
         * targets a valid high fd (bash moves its script fd just below this
         * limit); everything else is unbounded. The new limit is ignored. */
        if (a4) {                         /* old_limit: {rlim_cur, rlim_max} */
            uint64_t old[2];
            if (a2 == 7) {                /* RLIMIT_NOFILE */
                old[0] = LINUX_NFD;
                old[1] = LINUX_NFD;
            } else {
                old[0] = ~0ULL;           /* RLIM_INFINITY */
                old[1] = ~0ULL;
            }
            long e = copy_to_user((uint64_t)a4, old, sizeof old);
            if (e < 0)
                return e;
        }
        return 0;
    }
    case SYS_ioctl: {
        /* A console or /dev/tty descriptor gets the tty requests (so isatty,
         * job control, and a shell's line-editor setup work); everything else
         * is still "not a tty". */
        struct lfd *f = fd_get(a1);
        if (f && (f->kind == FD_CON ||
                  (f->kind == FD_DEV &&
                   (f->devno == DEV_TTY || f->devno == DEV_CONSOLE))))
            return con_ioctl((unsigned long)a2, (uint64_t)a3);
        return -LERR_NOTTY;
    }
    case SYS_poll:
        return do_poll((uint64_t)a1, (uint64_t)a2, (long)a3);
    case SYS_ppoll:
        return do_ppoll((uint64_t)a1, (uint64_t)a2, (uint64_t)a3, (uint64_t)a4);
    case SYS_pselect6:
        return do_pselect6((int)a1, (uint64_t)a2, (uint64_t)a3, (uint64_t)a4,
                           (uint64_t)a5, tf_arg6(&lproc_cur->tf));
    case SYS_select:
        return do_select_tv((int)a1, (uint64_t)a2, (uint64_t)a3, (uint64_t)a4,
                            (uint64_t)a5);
    case SYS_epoll_create:
        return do_epoll_create1(0);     /* legacy; the size hint is ignored */
    case SYS_epoll_create1:
        return do_epoll_create1((long)a1);
    case SYS_epoll_ctl:
        return do_epoll_ctl((long)a1, (long)a2, (long)a3, (uint64_t)a4);
    case SYS_epoll_wait:
        return do_epoll_wait((long)a1, (uint64_t)a2, (long)a3, (long)a4);
    case SYS_epoll_pwait: {
        /* Apply the caller's signal mask for the wait, as ppoll does, so a
         * signal it unblocks can interrupt epoll_wait; restore it after. */
        uint64_t saved = lproc_cur->sig_blocked;
        int swapped = 0;
        if (a5) {
            uint64_t m;
            if (copy_from_user(&m, (uint64_t)a5, sizeof m) < 0)
                return -LERR_FAULT;
            lproc_cur->sig_blocked = m;
            swapped = 1;
        }
        long r = do_epoll_wait((long)a1, (uint64_t)a2, (long)a3, (long)a4);
        if (swapped)
            lproc_cur->sig_blocked = saved;
        return r;
    }
    case SYS_read:
        return do_read(a1, (uint64_t)a2, (unsigned long)a3);
    case SYS_readv:
        return do_readv(a1, (uint64_t)a2, a3);
    case SYS_pread64:
        return do_pread(a1, (uint64_t)a2, (unsigned long)a3, (uint64_t)a4);
    case SYS_pwrite64:
        return do_pwrite(a1, (uint64_t)a2, (unsigned long)a3, (uint64_t)a4);
    case SYS_splice:
        return do_splice(a1, (uint64_t)a2, a3, (uint64_t)a4,
                         (unsigned long)a5, (unsigned int)tf_arg6(&lproc_cur->tf));
    case SYS_sendfile:
        return do_sendfile(a1, a2, (uint64_t)a3, (unsigned long)a4);
    case SYS_write:
        return do_write(a1, (uint64_t)a2, (unsigned long)a3);
    case SYS_writev:
        return do_writev(a1, (uint64_t)a2, a3);
    case SYS_open: {
        char pb[UPATH_MAX];
        long e;
        const char *up = user_path((uint64_t)a1, pb, &e);
        if (!up)
            return e;
        long fd = do_open(up, a2, a3);
        if (fd >= 0 && (a2 & O_CLOEXEC))
            fds[fd].cloexec = 1;
        return fd;
    }
    case SYS_openat: {
        /* A relative path is taken against dirfd's directory (AT_FDCWD means the
         * cwd); an absolute path ignores dirfd. */
        char pb[UPATH_MAX], ab[RAMFS_NAME];
        long e;
        const char *up = user_path((uint64_t)a2, pb, &e);
        if (!up)
            return e;
        const char *p = at_path(a1, up, ab, sizeof ab, &e);
        if (e)
            return e;
        long fd = do_open(p, a3, a4);
        if (fd >= 0 && (a3 & O_CLOEXEC))
            fds[fd].cloexec = 1;
        return fd;
    }
    case SYS_close:
        return do_close(a1);
    case SYS_close_range: {
        /* close_range(first, last, flags): close every open descriptor in
         * [first, last]. glibc's posix_spawn and CPython's subprocess use it in
         * the child to drop inherited descriptors before exec; without it the
         * child keeps a pipe's far end open, so the parent's close never yields
         * EOF and a reader like "gcc -E -" blocks on stdin forever. CLOSE_RANGE_
         * CLOEXEC (flags bit 0) would only mark them close-on-exec, but a plain
         * close is correct here and the child execs immediately. */
        uint64_t first = (uint64_t)a1, last = (uint64_t)a2;
        if (first > last)
            return -LERR_INVAL;
        if (last >= LINUX_NFD)
            last = LINUX_NFD - 1;
        for (uint64_t fd = first; fd <= last; fd++)
            if (fds[fd].used)
                do_close((long)fd);
        return 0;
    }
    case SYS_lseek:
        return do_lseek(a1, a2, a3);
    case SYS_ftruncate:
        return do_ftruncate(a1, (uint64_t)a2);
    case SYS_truncate: {
        char pb[UPATH_MAX];
        long e;
        const char *up = user_path((uint64_t)a1, pb, &e);
        if (!up)
            return e;
        return do_truncate(up, (uint64_t)a2);
    }
    case SYS_stat:
    case SYS_lstat: {
        char pb[UPATH_MAX];
        long e;
        const char *up = user_path((uint64_t)a1, pb, &e);
        if (!up)
            return e;
        return do_stat_path(up, (uint64_t)a2, nr == SYS_stat);
    }
    case SYS_newfstatat: {
        /* An empty path with AT_EMPTY_PATH means the dirfd itself (fstat);
         * otherwise resolve the path against dirfd. */
        char pb[UPATH_MAX], ab[RAMFS_NAME];
        long e;
        const char *up = user_path((uint64_t)a2, pb, &e);
        if (!up)
            return e;
        if (up[0] == 0 && (a4 & AT_EMPTY_PATH))
            return do_fstat(a1, (uint64_t)a3);
        const char *p = at_path(a1, up, ab, sizeof ab, &e);
        if (e)
            return e;
        return do_stat_path(p, (uint64_t)a3,
                            !(a4 & AT_SYMLINK_NOFOLLOW));
    }
    case SYS_fstat:
        return do_fstat(a1, (uint64_t)a2);
    case SYS_statx: {
        char pb[UPATH_MAX];
        long e;
        const char *up = user_path((uint64_t)a2, pb, &e);
        if (!up)
            return e;
        return do_statx(a1, up, a3, (uint64_t)a5);
    }
    case SYS_getdents64:
        return do_getdents64(a1, (uint64_t)a2, (unsigned long)a3);
    case SYS_pipe:
        return do_pipe2((uint64_t)a1, 0);
    case SYS_pipe2:
        return do_pipe2((uint64_t)a1, (int)a2);    /* O_CLOEXEC honored; O_NONBLOCK ignored */
    case SYS_setxattr:
    case SYS_lsetxattr:
    case SYS_fsetxattr:
    case SYS_getxattr:
    case SYS_lgetxattr:
    case SYS_fgetxattr:
        /* No extended attributes. ENOTSUP is what a filesystem without xattr
         * support returns, and it is what cp and install expect: they then copy
         * the file without its attributes instead of failing. Quiet, like the
         * other feature probes below. */
        return -LERR_NOTSUP;
    case SYS_fsync:
    case SYS_fdatasync: {
        struct lfd *f = fd_get(a1);
        if (!f)
            return -LERR_BADF;
        if (f->kind == FD_PIPE || f->kind == FD_SOCK ||
            f->kind == FD_EVENTFD || f->kind == FD_EPOLL ||
            f->kind == FD_TIMERFD)
            return -LERR_INVAL;
        return 0;                       /* 9P writes are synchronous; ramfs is in RAM */
    }
    case SYS_times: {
        /* 100 Hz USER_HZ ticks since boot. */
        int64_t ticks = (int64_t)(guest_mono_ns() / 10000000ULL);
        if (a1) {
            int64_t tms[4] = { ticks, 0, 0, 0 };
            if (copy_to_user((uint64_t)a1, tms, sizeof tms) < 0)
                return -LERR_FAULT;
        }
        return ticks;
    }
    case SYS_statfs:
    case SYS_fstatfs: {
        int64_t ftype = 0x01021994;     /* TMPFS_MAGIC */
        if (nr == SYS_statfs) {
            char pb[UPATH_MAX], key[RAMFS_NAME];
            long e;
            const char *up = user_path((uint64_t)a1, pb, &e);
            if (!up)
                return e;
            resolve_path(up, key, sizeof key);
            if (strcmp(key, "proc") == 0 || strncmp(key, "proc/", 5) == 0)
                ftype = 0x9fa0;         /* PROC_SUPER_MAGIC */
            else if (ramfs_find(key) < 0)
                ftype = 0x01021997;     /* V9FS_MAGIC */
        } else {
            struct lfd *f = fd_get(a1);
            if (!f)
                return -LERR_BADF;
            if (f->kind == FD_PROC)
                ftype = 0x9fa0;
            else if (f->kind == FD_9P)
                ftype = 0x01021997;
        }
        struct {
            int64_t  f_type;
            int64_t  f_bsize;
            uint64_t f_blocks;
            uint64_t f_bfree;
            uint64_t f_bavail;
            uint64_t f_files;
            uint64_t f_ffree;
            int32_t  f_fsid[2];
            int64_t  f_namelen;
            int64_t  f_frsize;
            int64_t  f_flags;
            int64_t  f_spare[4];
        } st;
        memset(&st, 0, sizeof st);
        st.f_type = ftype;
        st.f_bsize = VM_PAGE;
        st.f_blocks = guest_ram() / VM_PAGE;
        st.f_bfree = phys_free_pages();
        st.f_bavail = st.f_bfree;
        st.f_files = RAMFS_MAX;
        st.f_ffree = RAMFS_MAX;
        st.f_namelen = 255;
        st.f_frsize = VM_PAGE;
        if (copy_to_user((uint64_t)a2, &st, sizeof st) < 0)
            return -LERR_FAULT;
        return 0;
    }
    case SYS_mincore:
        /* Nothing to describe (no real filesystem; no page residency to report).
         * Report ENOSYS quietly: callers such as libselinux probing a filesystem
         * type, or a residency hint, fall back cleanly, and a logged "unhandled"
         * line here would pollute a tool's output stream. */
        return -LERR_NOSYS;
    case SYS_mount: {
        char tb[UPATH_MAX], fb[64], tkey[RAMFS_NAME];
        long et;
        const char *tgt = user_path((uint64_t)a2, tb, &et);
        if (!tgt)
            return et;
        long flen = strncpy_from_user(fb, (uint64_t)a3, sizeof fb);
        if (flen < 0)
            return (flen == -LERR_NOMEM) ? -LERR_INVAL : flen;
        resolve_path(tgt, tkey, sizeof tkey);
        if (strcmp(fb, "proc") == 0 && strcmp(tkey, "proc") == 0)
            return 0;                   /* /proc is already mounted */
        return -LERR_PERM;
    }
    case SYS_umount2: {
        char tb[UPATH_MAX], tkey[RAMFS_NAME];
        long et;
        const char *tgt = user_path((uint64_t)a1, tb, &et);
        if (!tgt)
            return et;
        resolve_path(tgt, tkey, sizeof tkey);
        return strcmp(tkey, "proc") == 0 ? -LERR_BUSY : -LERR_INVAL;
    }
    case SYS_mremap:
        /* glibc realloc grows a large (mmap-backed) block with mremap, and copies
         * into a fresh mapping itself when that is missing. */
        return -LERR_NOSYS;
    case SYS_getgroups: {
        int size = (int)a1;
        int n = lproc_cur->sh->ngroups;
        if (size == 0)
            return n;
        if (size < 0 || size < n)
            return -LERR_INVAL;
        if (n > 0 && copy_to_user((uint64_t)a2, lproc_cur->sh->groups,
                                  (size_t)n * sizeof(uint32_t)) < 0)
            return -LERR_FAULT;
        return n;
    }
    case SYS_getpgrp:
        return lproc_cur->sh->pgid;
    case SYS_getpgid: {
        if (a1 == 0)
            return lproc_cur->sh->pgid;
        struct lshared *sh = proc_by_pid((int)a1);
        return sh ? sh->pgid : -LERR_SRCH;
    }
    case SYS_getsid: {
        if (a1 == 0)
            return lproc_cur->sh->sid;
        struct lshared *sh = proc_by_pid((int)a1);
        return sh ? sh->sid : -LERR_SRCH;
    }
    case SYS_getrusage: {
        /* usage is the second argument; who (a1) is ignored. Zeroed counters:
         * no CPU-time accounting, which gcc and as query but tolerate. */
        if (a2) {                               /* struct rusage is 18 longs */
            long e = clear_user((uint64_t)a2, 18 * sizeof(uint64_t));
            if (e < 0)
                return e;
        }
        return 0;
    }
    case SYS_sysinfo: {
        /* Report the configured RAM as total, what is free now, and zero for
         * everything else. cc1 reads this to size its garbage collector; the
         * numbers need only be plausible. struct sysinfo layout: uptime, three
         * load averages, totalram, freeram, seven words left zero, mem_unit. */
        if (a1) {
            uint64_t si[14];
            for (int i = 0; i < 14; i++)
                si[i] = 0;
            si[4] = guest_ram();                /* totalram */
            si[5] = phys_free_pages() * VM_PAGE;/* freeram */
            si[13] = 1;                         /* mem_unit: bytes */
            long e = copy_to_user((uint64_t)a1, si, sizeof si);
            if (e < 0)
                return e;
        }
        return 0;
    }
    case SYS_sigaltstack:
        return do_sigaltstack((uint64_t)a1, (uint64_t)a2);
    case SYS_umask:
        return do_umask(a1);
    case SYS_chmod:
        return do_fchmodat(AT_FDCWD, (uint64_t)a1, a2);
    case SYS_fchmod:
        return do_fchmod(a1, a2);
    case SYS_fchmodat:
        return do_fchmodat(a1, (uint64_t)a2, a3);
#ifdef SYS_chown
    case SYS_chown:
        return do_fchownat(AT_FDCWD, (uint64_t)a1, (uint32_t)a2, (uint32_t)a3, 0);
#endif
    case SYS_fchown:
        return do_fchown(a1, (uint32_t)a2, (uint32_t)a3);
    case SYS_fchownat:
        return do_fchownat(a1, (uint64_t)a2, (uint32_t)a3, (uint32_t)a4, a5);
    case SYS_utimensat:
        /* The path buffers live in the helper's own frame, not this giant
         * dispatch function's (-O0 sums every case's locals onto one frame, so
         * an extra kilobyte here can overflow the syscall kstack under a
         * preemption interrupt). */
        return do_utimensat(a1, (uint64_t)a2, (uint64_t)a3, a4);
    case SYS_dup: {
        struct lfd *f = fd_get(a1);
        if (!f)
            return -LERR_BADF;
        /* dup of a std fd is legitimate: flex dup()s stdout to save it before
         * redirecting to its output file, then restores it. clone_fd handles a
         * console fd as the dup2/dup3 paths below already rely on. */
        int nfd = fd_alloc();
        if (nfd < 0)
            return -LERR_NOMEM;
        clone_fd(nfd, f);
        return nfd;
    }
    case SYS_dup2:
    case SYS_dup3: {
        struct lfd *f = fd_get(a1);
        if (!f)
            return -LERR_BADF;
        if (a2 < 0 || a2 >= LINUX_NFD)
            return -LERR_BADF;          /* a2 may be 0/1/2: a shell redirect */
        if (a1 == a2)
            return (nr == SYS_dup3) ? -LERR_INVAL : a2;
        if (fds[a2].used)
            do_close(a2);               /* release the old target, std fd or not:
                                         * a std fd may hold a refcounted pipe (a
                                         * pipeline stage's stdout), and dropping
                                         * it without a close leaks that writer so
                                         * the reader never sees EOF */
        clone_fd((int)a2, f);
        if (nr == SYS_dup3 && (a3 & O_CLOEXEC))
            fds[a2].cloexec = 1;        /* dup3 can set close-on-exec; dup2 clears it */
        return a2;
    }
    case SYS_getuid:
        return (long)lproc_cur->sh->uid;
    case SYS_geteuid:
        return (long)lproc_cur->sh->euid;
    case SYS_getgid:
        return (long)lproc_cur->sh->gid;
    case SYS_getegid:
        return (long)lproc_cur->sh->egid;
    case SYS_setuid: {
        struct lshared *sh = lproc_cur->sh;
        uint32_t id = (uint32_t)a1;
        uint32_t old = sh->euid;
        if (sh->euid == 0) {
            sh->uid = sh->euid = sh->suid = id;
            if (sh->euid != old)
                sh->dumpable = 0;
            return 0;
        }
        if (id == sh->uid || id == sh->suid) {
            sh->euid = id;
            if (sh->euid != old)
                sh->dumpable = 0;
            return 0;
        }
        return -LERR_PERM;
    }
    case SYS_setgid: {
        struct lshared *sh = lproc_cur->sh;
        uint32_t id = (uint32_t)a1;
        uint32_t old = sh->egid;
        if (sh->euid == 0) {
            sh->gid = sh->egid = sh->sgid = id;
            if (sh->egid != old)
                sh->dumpable = 0;
            return 0;
        }
        if (id == sh->gid || id == sh->sgid) {
            sh->egid = id;
            if (sh->egid != old)
                sh->dumpable = 0;
            return 0;
        }
        return -LERR_PERM;
    }
    case SYS_setreuid: {
        struct lshared *sh = lproc_cur->sh;
        uint32_t ruid = (uint32_t)a1, euid = (uint32_t)a2;
        if (sh->euid != 0) {
            if (ruid != (uint32_t)-1 && ruid != sh->uid && ruid != sh->euid)
                return -LERR_PERM;
            if (euid != (uint32_t)-1 && euid != sh->uid && euid != sh->euid &&
                euid != sh->suid)
                return -LERR_PERM;
        }
        uint32_t old_euid = sh->euid;
        if (ruid != (uint32_t)-1)
            sh->uid = ruid;
        if (euid != (uint32_t)-1)
            sh->euid = euid;
        if (ruid != (uint32_t)-1 ||
            (euid != (uint32_t)-1 && euid != old_euid))
            sh->suid = sh->euid;
        if (sh->euid != old_euid)
            sh->dumpable = 0;
        return 0;
    }
    case SYS_setregid: {
        struct lshared *sh = lproc_cur->sh;
        uint32_t rgid = (uint32_t)a1, egid = (uint32_t)a2;
        if (sh->euid != 0) {
            if (rgid != (uint32_t)-1 && rgid != sh->gid && rgid != sh->egid)
                return -LERR_PERM;
            if (egid != (uint32_t)-1 && egid != sh->gid && egid != sh->egid &&
                egid != sh->sgid)
                return -LERR_PERM;
        }
        uint32_t old_egid = sh->egid;
        if (rgid != (uint32_t)-1)
            sh->gid = rgid;
        if (egid != (uint32_t)-1)
            sh->egid = egid;
        if (rgid != (uint32_t)-1 ||
            (egid != (uint32_t)-1 && egid != old_egid))
            sh->sgid = sh->egid;
        if (sh->egid != old_egid)
            sh->dumpable = 0;
        return 0;
    }
    case SYS_setresuid: {
        struct lshared *sh = lproc_cur->sh;
        uint32_t r = (uint32_t)a1, e = (uint32_t)a2, s = (uint32_t)a3;
        if (sh->euid != 0) {
            if (r != (uint32_t)-1 && r != sh->uid && r != sh->euid && r != sh->suid)
                return -LERR_PERM;
            if (e != (uint32_t)-1 && e != sh->uid && e != sh->euid && e != sh->suid)
                return -LERR_PERM;
            if (s != (uint32_t)-1 && s != sh->uid && s != sh->euid && s != sh->suid)
                return -LERR_PERM;
        }
        uint32_t old_euid = sh->euid;
        if (r != (uint32_t)-1) sh->uid = r;
        if (e != (uint32_t)-1) sh->euid = e;
        if (s != (uint32_t)-1) sh->suid = s;
        if (sh->euid != old_euid)
            sh->dumpable = 0;
        return 0;
    }
    case SYS_setresgid: {
        struct lshared *sh = lproc_cur->sh;
        uint32_t r = (uint32_t)a1, e = (uint32_t)a2, s = (uint32_t)a3;
        if (sh->euid != 0) {
            if (r != (uint32_t)-1 && r != sh->gid && r != sh->egid && r != sh->sgid)
                return -LERR_PERM;
            if (e != (uint32_t)-1 && e != sh->gid && e != sh->egid && e != sh->sgid)
                return -LERR_PERM;
            if (s != (uint32_t)-1 && s != sh->gid && s != sh->egid && s != sh->sgid)
                return -LERR_PERM;
        }
        uint32_t old_egid = sh->egid;
        if (r != (uint32_t)-1) sh->gid = r;
        if (e != (uint32_t)-1) sh->egid = e;
        if (s != (uint32_t)-1) sh->sgid = s;
        if (sh->egid != old_egid)
            sh->dumpable = 0;
        return 0;
    }
    case SYS_setgroups: {
        struct lshared *sh = lproc_cur->sh;
        if (sh->euid != 0)
            return -LERR_PERM;
        int size = (int)a1;
        if (size < 0 || size > LINUX_NGROUPS)
            return -LERR_INVAL;
        if (size > 0) {
            uint32_t tmp[LINUX_NGROUPS];
            if (copy_from_user(tmp, (uint64_t)a2,
                               (size_t)size * sizeof(uint32_t)) < 0)
                return -LERR_FAULT;
            memcpy(sh->groups, tmp, (size_t)size * sizeof(uint32_t));
        }
        sh->ngroups = (uint8_t)size;
        return 0;
    }
    case SYS_setpgid: {
        int pid = (int)a1;
        int pgid = (int)a2;
        struct lshared *me = lproc_cur->sh;
        if (pid == 0)
            pid = me->pid;
        if (pgid == 0)
            pgid = pid;
        if (pgid < 0)
            return -LERR_INVAL;
        struct lshared *sh = proc_by_pid(pid);
        if (!sh)
            return -LERR_SRCH;
        if (sh != me && sh->parent != me->pid)
            return -LERR_SRCH;
        if (sh->sid != me->sid)
            return -LERR_PERM;
        if (pgid != sh->pid) {
            int found = 0;
            for (int i = 0; i < LINUX_NPROC; i++) {
                if (shareds[i].used && !shareds[i].exited &&
                    shareds[i].sid == me->sid && shareds[i].pgid == pgid) {
                    found = 1;
                    break;
                }
            }
            if (!found)
                return -LERR_PERM;
        }
        sh->pgid = pgid;
        return 0;
    }
    case SYS_setsid:
        lproc_cur->sh->sid = lproc_cur->sh->pgid = lproc_cur->sh->pid;
        return lproc_cur->sh->sid;
    case SYS_prctl: {
        if (a1 == 3)                    /* PR_GET_DUMPABLE */
            return lproc_cur->sh->dumpable;
        if (a1 == 4) {                  /* PR_SET_DUMPABLE */
            if (a2 != 0 && a2 != 1)
                return -LERR_INVAL;
            lproc_cur->sh->dumpable = (uint8_t)a2;
            return 0;
        }
        return 0;                       /* accept and ignore */
    }
    case SYS_getcwd: {
        /* Return the absolute cwd: a leading slash then the stored key. The
         * syscall's return value is the length including the NUL terminator. */
        size_t klen = strlen(cwd_key);
        size_t need = 1 + klen + 1;         /* '/' + key + NUL */
        if (a2 < need)
            return -LERR_RANGE;
        char kbuf[1 + RAMFS_NAME + 1];
        kbuf[0] = '/';
        memcpy(kbuf + 1, cwd_key, klen);
        kbuf[1 + klen] = 0;
        long e = copy_to_user((uint64_t)a1, kbuf, need);
        if (e < 0)
            return e;
        return (long)need;
    }
    case SYS_chdir: {
        /* Move the process's working directory. Resolve the target against the
         * current cwd, require that it is a directory, and store its key. The
         * root clears the key. */
        char pb[UPATH_MAX];
        long e;
        const char *up = user_path((uint64_t)a1, pb, &e);
        if (!up)
            return e;
        char key[RAMFS_NAME];
        resolve_path(up, key, sizeof key);
        if (key[0] == 0) {
            cwd_key[0] = 0;             /* the root */
            return 0;
        }
        long r = may_enter_dir(key, sizeof key);
        if (r < 0)
            return r;
        size_t i = 0;
        while (key[i] && i < sizeof cwd_key - 1) {
            cwd_key[i] = key[i];
            i++;
        }
        cwd_key[i] = 0;
        return 0;
    }
    case SYS_fchdir: {
        /* Move the working directory to a directory already open on a fd. Its
         * normalized key is kept on the open-file description (dpath), so this
         * just copies it in. coreutils walk trees this way (mkdir -p, rm -rf
         * via fts), so without it rm -rf cannot descend to empty a directory
         * and rmdir fails. */
        struct lfd *f = fd_get(a1);
        if (!f)
            return -LERR_BADF;
        if (f->kind != FD_DIR || !f->of)
            return -LERR_NOTDIR;
        int isdir;
        uint64_t size, ino;
        struct special sp;
        if (meta_key_at(f->of->dpath, 1, &isdir, &size, &ino, NULL, &sp) == 0 &&
            !may_access(sp.uid, sp.gid, sp.mode ? sp.mode & 07777 : 0755, 1,
                        ACC_X, 0))
            return -LERR_ACCES;
        size_t i = 0;
        while (f->of->dpath[i] && i < sizeof cwd_key - 1) {
            cwd_key[i] = f->of->dpath[i];
            i++;
        }
        cwd_key[i] = 0;
        return 0;
    }
    case SYS_link:
    case SYS_linkat:
        /* Hard links are still unsupported. Report EPERM ("the filesystem does
         * not support this"), which configure and install scripts test for:
         * they fall back to copying. */
        return -LERR_PERM;
    case SYS_symlink:
    case SYS_symlinkat: {
        /* symlink(target, linkpath): a1=target, a2=linkpath.
         * symlinkat(target, newdirfd, linkpath): a1=target, a2=newdirfd,
         * a3=linkpath. Only the writable overlay takes a new link. Node's
         * configure points out/tools/bin/python at the real interpreter. */
        char tb[UPATH_MAX], lb[UPATH_MAX], lab[RAMFS_NAME];
        long et, el;
        const char *target = user_path((uint64_t)a1, tb, &et);
        if (!target)
            return et;
        const char *lp = user_path(nr == SYS_symlink ? (uint64_t)a2 : (uint64_t)a3,
                                   lb, &el);
        if (!lp)
            return el;
        const char *linkpath = lp;
        if (nr == SYS_symlinkat) {
            linkpath = at_path(a2, lp, lab, sizeof lab, &el);
            if (el)
                return el;
        }
        return do_symlink(target, linkpath);
    }
    case SYS_readlink:
    case SYS_readlinkat: {
        /* readlink(path, buf, bufsiz): a1,a2,a3.
         * readlinkat(dirfd, path, buf, bufsiz): a1=dirfd, a2..a4. Links in
         * the overlay and in a bundle resolve; a host mount shows none, and
         * gcc's probe of /proc/self/exe still falls back to its default
         * prefix. */
        char pb[UPATH_MAX], pab[RAMFS_NAME];
        long e;
        const char *up = user_path(nr == SYS_readlink ? (uint64_t)a1 : (uint64_t)a2,
                                   pb, &e);
        if (!up)
            return e;
        const char *path = up;
        if (nr == SYS_readlinkat) {
            path = at_path(a1, up, pab, sizeof pab, &e);
            if (e)
                return e;
        }
        if (nr == SYS_readlink)
            return do_readlink(path, (char *)a2, a3);
        return do_readlink(path, (char *)a3, a4);
    }
    case SYS_unlink:
    case SYS_unlinkat: {
        /* unlink(path): path is a1. unlinkat(dirfd, path, flags): path is a2,
         * dirfd is treated as AT_FDCWD. AT_REMOVEDIR (0x200) routes to rmdir.
         * Only the writable overlay can be removed; the 9P bundle and host
         * mounts are read-only. ld, configure, and make all unlink temporaries,
         * which live in the overlay. */
        char pb[UPATH_MAX], uab[RAMFS_NAME];
        long e;
        const char *up = user_path(nr == SYS_unlink ? (uint64_t)a1 : (uint64_t)a2,
                                   pb, &e);
        if (!up)
            return e;
        const char *upath;
        if (nr == SYS_unlink)
            upath = up;
        else {
            upath = at_path(a1, up, uab, sizeof uab, &e);
            if (e)
                return e;
        }
        if (nr == SYS_unlinkat && (a3 & 0x200))
            return do_rmdir(upath);
        char ukey[RAMFS_NAME];
        resolve_path(upath, ukey, sizeof ukey);
        if (proc_is_key(ukey))
            return -LERR_ACCES;
        int pr = may_remove(ukey);
        if (pr < 0)
            return pr;
        int uri = ramfs_find(ukey);
        if (uri >= 0) {
            ramfs_remove(ukey);
            return 0;
        }
        int isdir;
        uint64_t size, ino;
        if (under_rw_mount(ukey)) {     /* land the removal on the host mount */
            if (meta_name(ukey, &isdir, &size, &ino) != 0)
                return -LERR_NOENT;
            return isdir ? -LERR_ISDIR : remove_9p(ukey);
        }
        if (meta_name(ukey, &isdir, &size, &ino) == 0)
            return isdir ? -LERR_ISDIR : -LERR_ROFS;
        return -LERR_NOENT;
    }
    case SYS_mkdir: {
        char pb[UPATH_MAX];
        long e;
        const char *up = user_path((uint64_t)a1, pb, &e);
        if (!up)
            return e;
        return do_mkdir(up, a2);
    }
    case SYS_mkdirat: {
        char pb[UPATH_MAX], ab[RAMFS_NAME];
        long e;
        const char *up = user_path((uint64_t)a2, pb, &e);
        if (!up)
            return e;
        const char *p = at_path(a1, up, ab, sizeof ab, &e);
        if (e)
            return e;
        return do_mkdir(p, a3);
    }
    case SYS_rmdir: {
        char pb[UPATH_MAX];
        long e;
        const char *up = user_path((uint64_t)a1, pb, &e);
        if (!up)
            return e;
        return do_rmdir(up);
    }
    case SYS_rename: {
        char ob[UPATH_MAX], nb[UPATH_MAX];
        long eo, en;
        const char *op = user_path((uint64_t)a1, ob, &eo);
        if (!op)
            return eo;
        const char *np = user_path((uint64_t)a2, nb, &en);
        if (!np)
            return en;
        return do_rename(op, np);
    }
    case SYS_renameat:
    case SYS_renameat2: {       /* (olddirfd, old, newdirfd, new); flags ignored */
        char ob[UPATH_MAX], nb[UPATH_MAX], oab[RAMFS_NAME], nab[RAMFS_NAME];
        long eo, en;
        const char *ou = user_path((uint64_t)a2, ob, &eo);
        if (!ou)
            return eo;
        const char *nu = user_path((uint64_t)a4, nb, &en);
        if (!nu)
            return en;
        const char *op = at_path(a1, ou, oab, sizeof oab, &eo);
        const char *np = at_path(a3, nu, nab, sizeof nab, &en);
        if (eo)
            return eo;
        if (en)
            return en;
        return do_rename(op, np);
    }
    case SYS_access: {
        char pb[UPATH_MAX];
        long e;
        const char *up = user_path((uint64_t)a1, pb, &e);
        if (!up)
            return e;
        return do_access(up, (int)(a2 & 7), 1);
    }
    case SYS_faccessat:
    case SYS_faccessat2: {
        char pb[UPATH_MAX], ab[RAMFS_NAME];
        long e;
        const char *up = user_path((uint64_t)a2, pb, &e);
        if (!up)
            return e;
        const char *p = at_path(a1, up, ab, sizeof ab, &e);
        if (e)
            return e;
        int use_real = (nr == SYS_faccessat2 && (a4 & 0x200)) ? 0 : 1; /* AT_EACCESS */
        return do_access(p, (int)(a3 & 7), use_real);
    }
    case SYS_fcntl: {
        /* Every command first validates the fd: a closed fd is EBADF. This
         * matters because a shell probes whether a descriptor is open with
         * F_GETFD before redirecting onto it; a blanket success made bash think
         * a closed fd (e.g. 6 in `exec 6>&1`) was open, then fail to save it.
         * F_DUPFD (0) and F_DUPFD_CLOEXEC (1030) duplicate to the lowest free fd
         * >= a3 (used to save and restore a redirected fd). Other commands
         * (F_GETFD/F_SETFD/F_GETFL/F_SETFL) are accepted with a benign value. */
        struct lfd *src = fd_get(a1);
        if (!src)
            return -LERR_BADF;
        if (a2 == 0 || a2 == 1030) {
            int lo = a3 < 0 ? 0 : (int)a3;
            for (int i = lo; i < LINUX_NFD; i++) {
                if (!fds[i].used) {
                    clone_fd(i, src);
                    if (a2 == 1030)     /* F_DUPFD_CLOEXEC sets close-on-exec */
                        fds[i].cloexec = 1;
                    return i;
                }
            }
            return -LERR_NOMEM;         /* EMFILE: no free descriptor */
        }
        if (a2 == 1)                    /* F_GETFD: the close-on-exec flag */
            return src->cloexec ? FD_CLOEXEC : 0;
        if (a2 == 2) {                  /* F_SETFD: set or clear close-on-exec */
            src->cloexec = (a3 & FD_CLOEXEC) ? 1 : 0;
            return 0;
        }
        if (a2 == 3)                    /* F_GETFL: the access mode and flags.
                                         * glibc fdopen reads this to check the
                                         * fd allows the stream's mode; a bare 0
                                         * (O_RDONLY) made fdopen(fd, "w") fail
                                         * EINVAL, so a write temp file could not
                                         * be opened (sort, among others). */
            return src->oflags | O_LARGEFILE;
        if (a2 == 4) {                  /* F_SETFL: update the changeable flags,
                                         * keeping the access mode. O_NONBLOCK
                                         * here is what a socket event loop sets
                                         * so accept/recv return EAGAIN. */
            src->oflags = (src->oflags & O_ACCMODE) |
                          (int)(a3 & (O_NONBLOCK | O_APPEND));
            return 0;
        }
        return 0;
    }
    case SYS_execve: {
        char pb[UPATH_MAX];
        long e;
        const char *up = user_path((uint64_t)a1, pb, &e);
        if (!up)
            return e;
        return do_execve(up, (uint64_t)a2, (uint64_t)a3);
    }
    case SYS_fork:
    case SYS_vfork:
        return do_fork();
    case SYS_clone:
        /* CLONE_VM|CLONE_VFORK is posix_spawn; CLONE_VM alone is a thread;
         * otherwise clone is the fork path (fork() is clone with SIGCHLD and no
         * CLONE_VM). */
        if (((uint64_t)a1 & CLONE_VM) && ((uint64_t)a1 & CLONE_VFORK))
            return do_spawn_vfork((uint64_t)a1, (uint64_t)a2);
        if ((uint64_t)a1 & CLONE_VM) {
            /* The TLS and child-tid pointer swap argument slots across
             * architectures (aarch64 is CLONE_BACKWARDS); normalize them. */
            uint64_t tls, ctid;
            clone_split_tls_ctid((uint64_t)a4, (uint64_t)a5, &tls, &ctid);
            return do_clone_thread((uint64_t)a1, (uint64_t)a2, (uint64_t)a3,
                                   ctid, tls);
        }
        return do_fork();
    case SYS_clone3:
        return do_clone3((uint64_t)a1, (uint64_t)a2);
    case SYS_wait4:
        return do_wait4(a1, (uint64_t)a2, (int)a3);
    case SYS_waitid:
        return do_waitid((int)a1, a2, (uint64_t)a3, (int)a4);
    case SYS_futex:
        return do_futex((uint64_t)a1, (int)a2, (int)a3);
    case SYS_sched_yield:
        lx_yield();                     /* drop the giant lock so a peer can run */
        return 0;
    case SYS_sched_getaffinity:
        return do_getaffinity((int)a1, (uint64_t)a2, (uint64_t)a3);
    case SYS_sched_setaffinity:
        return do_setaffinity((int)a1, (uint64_t)a2, (uint64_t)a3);
    case SYS_getcpu: {
        uint32_t v[2] = { (uint32_t)task_cpu(), 0 };    /* cpu, NUMA node */
        if ((a1 && copy_to_user((uint64_t)a1, &v[0], sizeof v[0]) < 0) ||
            (a2 && copy_to_user((uint64_t)a2, &v[1], sizeof v[1]) < 0))
            return -LERR_FAULT;
        return 0;
    }
    case SYS_setitimer:
        /* setitimer(which, new, old): arm/disarm ITIMER_REAL (SIGALRM). */
        return do_setitimer((int)a1, (uint64_t)a2, (uint64_t)a3);
    case SYS_getitimer:
        /* getitimer(which, cur): report the remaining ITIMER_REAL value. */
        return do_getitimer((int)a1, (uint64_t)a2);
    case SYS_nanosleep:
        /* nanosleep(req, rem): a relative sleep on the monotonic clock. */
        return do_nanosleep(1, 0, (uint64_t)a1);
    case SYS_clock_nanosleep:
        /* clock_nanosleep(clockid, flags, req, rem). */
        return do_nanosleep((int)a1, (int)a2, (uint64_t)a3);
    case SYS_getpid:
        return lproc_cur->sh->pid;
    case SYS_getppid:
        return lproc_cur->sh->parent;
    case SYS_gettid:
        return lproc_cur->tid;
    case SYS_kill:
        return do_kill((int)a1, (int)a2);
    case SYS_tkill:
        /* tkill(tid, sig): the two-argument form musl's raise and abort use. */
        return do_tgkill(-1, (int)a1, (int)a2);
    case SYS_tgkill:
        /* tgkill(tgid, tid, sig): the three-argument thread-directed form. */
        return do_tgkill((int)a1, (int)a2, (int)a3);
    case SYS_rt_sigaction:
        return do_rt_sigaction((int)a1, (uint64_t)a2, (uint64_t)a3);
    case SYS_rt_sigprocmask:
        return do_rt_sigprocmask((int)a1, (uint64_t)a2, (uint64_t)a3);
    case SYS_rt_sigreturn:
        /* Return from a handler: restore the frame maybe_deliver_signal built. */
        return do_rt_sigreturn();
    case SYS_rt_sigsuspend:
        return do_rt_sigsuspend((uint64_t)a1, (uint64_t)a2);
    case SYS_pause:
        return do_pause();
    case SYS_uname: {
        /* struct utsname: six NUL-terminated 65-byte fields. */
        if (!a1)
            return -LERR_INVAL;
        static const char *const f[6] = {
            "Linux", "jotun", "6.0.0-jotun", "#1 jotun", UNAME_MACHINE, "(none)",
        };
        char u[6 * 65];
        memset(u, 0, sizeof u);
        for (int i = 0; i < 6; i++) {
            char *d = u + i * 65;
            const char *s = f[i];
            int j = 0;
            while (s[j] && j < 64) { d[j] = s[j]; j++; }
            d[j] = 0;
        }
        long e = copy_to_user((uint64_t)a1, u, sizeof u);
        if (e < 0)
            return e;
        return 0;
    }
    case SYS_exit:
        do_exit(a1, 0);                 /* this thread only; does not return */
    case SYS_exit_group:
        do_exit(a1, 1);                 /* the whole process; does not return */
#ifdef SYS_riscv_hwprobe
    case SYS_riscv_hwprobe: {
        /* riscv_hwprobe(pairs, pair_count, cpu_count, cpus, flags): report a
         * baseline rv64gc machine. Each pair is { __s64 key; __u64 value; }; an
         * unrecognized key is answered with key = -1, as the ABI specifies. The
         * cpu set and flags are ignored: the guest is uniform. */
        uint64_t pairs = (uint64_t)a1, n = (uint64_t)a2;
        for (uint64_t i = 0; i < n; i++) {
            int64_t key;
            uint64_t val = 0;
            if (copy_from_user(&key, pairs + i * 16, sizeof key) < 0)
                return -LERR_FAULT;
            switch (key) {
            case 3: val = 1; break;                 /* BASE_BEHAVIOR_IMA */
            case 4: val = (1u << 0) | (1u << 1); break; /* IMA_EXT_0: FD | C */
            case 0: case 1: case 2: case 5: break;  /* vendor/arch/impl/perf: 0 */
            default: key = -1; break;               /* unknown key */
            }
            if (copy_to_user(pairs + i * 16, &key, sizeof key) < 0 ||
                copy_to_user(pairs + i * 16 + 8, &val, sizeof val) < 0)
                return -LERR_FAULT;
        }
        return 0;
    }
#endif
#ifdef SYS_riscv_flush_icache
    case SYS_riscv_flush_icache:
        /* riscv_flush_icache(start, end, flags): make writes to a code region
         * visible to instruction fetch. arch_sync_icache issues fence.i, which
         * is hart-local but sufficient for the single-vcpu guest; a1/a2 bound
         * the region, a3 is a hart-set flag this ignores. */
        arch_sync_icache((void *)(uintptr_t)a1,
                         a2 > a1 ? (size_t)(a2 - a1) : 0);
        return 0;
#endif
    default:
        con_puts("[bin] unhandled syscall ");
        put_dec(nr);
        con_putc('\n');
        return -LERR_NOSYS;
    }
}

/* The C half of the SYSCALL handler. One Linux syscall runs at a time: take the
 * giant lock, run the handler body, release it. Handlers that never return here
 * (execve on success, exit) release the lock themselves before they leave. */
long
linux_sys_dispatch(long nr, long a1, long a2, long a3, long a4, long a5)
{
    /* Register the giant-lock hooks for 9P data transfers here, at first
     * dispatch, not at phys init: the boot-time program loader above runs
     * before any dispatch and must not drop a lock it does not hold. The
     * stores are idempotent (same values every call). */
    p9_set_giant_hooks(giant_unlock, giant_take_spin);
    giant_lock();
    lproc_cur->cur_nr = nr;                  /* for the lx_yield spin watchdog */
    long r = linux_sys_dispatch_inner(nr, a1, a2, a3, a4, a5);
    lx_progress();          /* a completed syscall clears the spin watchdog */
    signal_killpoint();     /* a default-fatal signal terminates here */
    r = maybe_deliver_signal(r);    /* a caught signal runs its handler on return */
    giant_unlock();
    return r;
}

/****************************************************************
 * Stack and SYSCALL setup.
 ****************************************************************/

/* Build a System V initial stack at the top of the user window from explicit
 * argv and envp vectors (the stack pages must already be mapped and this
 * process's CR3 active) and return the rsp to enter with: argc, argv[], NULL,
 * envp[], NULL, auxv, with the strings and 16 random bytes placed above it. The
 * auxv (AT_PHDR/PHENT/PHNUM/BASE/ENTRY and the identity and AT_RANDOM/EXECFN
 * tags) is what a dynamic linker reads to find the program image it must
 * relocate; exe describes the loaded executable and interp the loaded dynamic
 * linker (AT_BASE), or has_interp is 0 for a static image. The argv/envp string
 * pointers must stay valid during the build (they come from boot data or an
 * execve snapshot, never live user memory that this overwrites). Returns 0 if
 * the stack cannot be written. */
static uint64_t
build_stack_vec(const char *const *argv, int argc,
                const char *const *envp, int envc,
                const struct elf_info *exe, const struct elf_info *interp,
                char **argp, char **envpp)
{
    /* argp holds argc placed-string pointers, envpp holds envc; the caller owns
     * both (sized for its own argc/envc), so this routine keeps no large array
     * on the kernel stack and LINUX_MAX_ARGS can grow without threatening it. */

    /* Leave one page of headroom above the initial data. Linux keeps mapped
     * stack VMA above the argv/env block, so glibc's vectorized string routines
     * and the odd one-byte peek past a terminator never fault. VM_USER_HI itself
     * is the one user address pf_handle refuses to back (the kernel band starts
     * there), so data flush against it makes those benign over-reads fatal. The
     * headroom page instead faults in zeroed on the first over-read, which also
     * stops any scan that runs past AT_RANDOM. */
    uint64_t sp = LINUX_USTACK_TOP - PAGE_SIZE;

    /* 16 bytes for AT_RANDOM at the top of the block, from the guest's
     * cryptographic generator, as Linux places it, above the argv and
     * env strings. */
    uint8_t rnd[16];
    random_bytes(rnd, sizeof rnd);
    sp -= sizeof rnd;
    uint64_t urnd = sp;
    int bad = copy_to_user(sp, rnd, sizeof rnd) < 0;

    for (int i = envc - 1; i >= 0; i--) {
        size_t len = strlen(envp[i]) + 1;
        sp -= len;
        bad |= copy_to_user(sp, envp[i], len) < 0;
        envpp[i] = (char *)(uintptr_t)sp;
    }
    for (int i = argc - 1; i >= 0; i--) {
        size_t len = strlen(argv[i]) + 1;
        sp -= len;
        bad |= copy_to_user(sp, argv[i], len) < 0;
        argp[i] = (char *)(uintptr_t)sp;
    }

    /* The control block below that, 16-byte aligned as the entry contract wants
     * rsp (pointing at argc) to be. Words: argc, argv[0..], NULL, envp[0..],
     * NULL, LINUX_NAUXV auxv pairs. */
    int nwords = 1 + argc + 1 + envc + 1 + 2 * LINUX_NAUXV;
    uint64_t ublk = (sp - (uint64_t)nwords * 8) & ~0xFULL;
    uint64_t *blk = kmalloc((size_t)nwords * 8);
    if (!blk)
        return 0;

    int w = 0;
    blk[w++] = (uint64_t)argc;
    for (int i = 0; i < argc; i++)
        blk[w++] = (uintptr_t)argp[i];
    blk[w++] = 0;                       /* argv terminator */
    for (int i = 0; i < envc; i++)
        blk[w++] = (uintptr_t)envpp[i];
    blk[w++] = 0;                       /* envp terminator */
    blk[w++] = AT_PHDR;   blk[w++] = exe->phdr;
    blk[w++] = AT_PHENT;  blk[w++] = exe->phentsize;
    blk[w++] = AT_PHNUM;  blk[w++] = exe->phnum;
    blk[w++] = AT_BASE;   blk[w++] = exe->has_interp ? interp->bias : 0;
    blk[w++] = AT_ENTRY;  blk[w++] = exe->entry;
    blk[w++] = AT_EXECFN; blk[w++] = (uintptr_t)argp[0];
    blk[w++] = AT_PAGESZ; blk[w++] = VM_PAGE;
    blk[w++] = AT_RANDOM; blk[w++] = urnd;
    uint32_t auid = lproc_cur ? lproc_cur->sh->uid : 0;
    uint32_t aeuid = lproc_cur ? lproc_cur->sh->euid : 0;
    uint32_t agid = lproc_cur ? lproc_cur->sh->gid : 0;
    uint32_t aegid = lproc_cur ? lproc_cur->sh->egid : 0;
    blk[w++] = AT_SECURE; blk[w++] = 0;
    blk[w++] = AT_UID;    blk[w++] = auid;
    blk[w++] = AT_EUID;   blk[w++] = aeuid;
    blk[w++] = AT_GID;    blk[w++] = agid;
    blk[w++] = AT_EGID;   blk[w++] = aegid;
    blk[w++] = AT_HWCAP;  blk[w++] = 0;
    blk[w++] = AT_NULL;   blk[w++] = 0;

    bad |= copy_to_user(ublk, blk, (uint64_t)w * 8) < 0;
    kfree(blk);
    return bad ? 0 : ublk;
}

/* Copy a NULL-terminated user vector of string pointers into out[] with the
 * strings packed into buf. Returns the count, -LERR_FAULT for a bad pointer, or
 * -LERR_2BIG if they do not fit. Snapshotting the strings lets execve overwrite
 * the old image (where argv may live) before building the new stack from them. */
static long
copy_uvec(uint64_t uvec, const char **out, char *buf, size_t buflen)
{
    size_t off = 0;

    if (!uvec)
        return 0;
    for (int n = 0; n < LINUX_MAX_ARGS - 1; n++) {
        uint64_t p;
        if (copy_from_user(&p, uvec + (uint64_t)n * sizeof p, sizeof p) < 0)
            return -LERR_FAULT;
        if (!p)
            return n;
        long len = off < buflen ? strncpy_from_user(buf + off, p, buflen - off)
                                : -LERR_NOMEM;
        if (len < 0)
            return len == -LERR_NOMEM ? -LERR_2BIG : len;
        out[n] = buf + off;
        off += (size_t)len + 1;
    }
    return -LERR_2BIG;
}

/* Scratch for one execve's argv and envp strings, split half and half (so a
 * single argv or envp string can be up to EXEC_STR_MAX/2). A kernel build runs
 * commands far larger than a compiler invocation: a directory's built-in.a
 * recipe is one `sh -c` string that printfs every member object path (hundreds
 * for a driver like nouveau), tens of kilobytes in a single argument. If a
 * string does not fit, execve fails with E2BIG. Size the half well above the largest such command. The block is
 * kmalloc'd per execve from the growable kernel heap, not reserved. */
#define EXEC_STR_MAX (512u * 1024u)

/* Load a program already open on fid into the active address space, and
 * its PT_INTERP dynamic linker if it has one. The executable loads at
 * LINUX_PROG_BASE (an ET_DYN PIE biased there, an ET_EXEC at its fixed vaddr);
 * the interpreter loads just above it, 2 MiB aligned. On return *entry is where
 * to begin: the interpreter's entry when present (it relocates, then jumps to
 * the executable via AT_ENTRY), else the executable's own. Returns 0, or -1 on
 * any load error. */
static int
load_program(uint32_t fid, struct elf_info *exe, struct elf_info *interp,
             uint64_t *entry, const unsigned char *exemem, uint64_t exelen)
{
    /* The executable comes from the writable overlay (an in-memory image) when
     * exemem is set, otherwise from the 9P fid already walked and opened. Its
     * interpreter, if any, is always a 9P path (the host's ld-linux). The
     * loader's reads drop the giant lock around each doorbell, so both fids
     * are reserved pool fids, never shared scratches a concurrent exec could
     * walk over. */
    int lr = exemem
        ? elf_load_mem(exemem, exelen, VM_USER_LO, VM_USER_HI, LINUX_PROG_BASE, exe)
        : elf_load_ex(fid, VM_USER_LO, VM_USER_HI, LINUX_PROG_BASE, exe);
    if (lr != 0)
        return -1;

    if (!exe->has_interp) {
        interp->has_interp = 0;
        *entry = exe->entry;
        return 0;
    }

    const char *irel = bundle_path(exe->interp);
    uint32_t ifid = fid_alloc();
    if (ifid == 0)
        return -1;
    if (ns_walk(irel, ifid) != 0) {
        fid_release(ifid);
        return -1;
    }
    if (p9_open(ifid) != 0) {
        p9_clunk(ifid);
        fid_release(ifid);
        return -1;
    }
    if (under_imm_mount(exe->interp))
        p9_fid_set_immutable(ifid);
    uint64_t ibase = (exe->load_end + 0x1FFFFF) & ~0x1FFFFFULL;  /* 2 MiB aligned */
    int r = elf_load_ex(ifid, VM_USER_LO, VM_USER_HI, ibase, interp);
    p9_clunk(ifid);
    fid_release(ifid);
    if (r != 0)
        return -1;

    *entry = interp->entry;
    return 0;
}

/* Whether the caller may execute key, following links in place. Checked for the
 * program and for each "#!" interpreter. */
static long
may_exec(char *key, size_t n)
{
    int sr = walk_key(key, n, 1, 0);
    if (sr < 0)
        return sr;
    int isdir;
    uint64_t sz, ino;
    struct special sp;
    long rc = meta_key_at(key, 1, &isdir, &sz, &ino, NULL, &sp);
    if (rc < 0)
        return rc;
    uint32_t m = sp.mode ? (sp.mode & 07777) : 0755;
    return !isdir && may_access(sp.uid, sp.gid, m, 0, ACC_X, 0)
               ? 0 : -LERR_ACCES;
}

/* execve: replace the running image with a bundle program. The new argv/envp
 * are snapshotted into kernel memory first (they may point into the image we
 * are about to overwrite), then the ELF is loaded over the program window, the
 * heap reset, and a fresh stack built. Control returns to the linux_elf_run
 * loop via linux_exit, which re-enters the new entry. fds and the ramfs persist
 * across the exec, as on Linux. The program may come from a bundle or host
 * mount (over 9P) or from the writable overlay (an in-memory image). */
static long
do_execve(const char *path, uint64_t uargv, uint64_t uenvp)
{
    char relbuf[RAMFS_NAME];
    resolve_path(path, relbuf, sizeof relbuf);
    const char *rel = relbuf;
    long esr = may_exec(relbuf, sizeof relbuf);
    if (esr < 0)
        return esr;

    /* Snapshot argv/envp into kernel memory first: they may point into the image
     * about to be overwritten, and a "#!" script rewrites argv below. The string
     * bytes and the argv/envp pointer arrays (na, ne, and the "#!" scratch na2)
     * all live in one per-call allocation, never static: execve yields the giant
     * lock to load the ELF over 9P, so a static array would be clobbered by a
     * concurrent execve in that window, dropping an argument (seen under a
     * parallel make as a shell invoked with its command lost). The last two
     * blocks (bsa, bse) are build_stack_vec's placed-pointer scratch, so that
     * routine keeps no LINUX_MAX_ARGS-sized array on the kernel stack. */
    char *sbuf = kmalloc(EXEC_STR_MAX + 5 * LINUX_MAX_ARGS * sizeof(char *));
    if (!sbuf)
        return -LERR_NOMEM;
    const char **na  = (const char **)(sbuf + EXEC_STR_MAX);
    const char **ne  = na + LINUX_MAX_ARGS;
    const char **na2 = ne + LINUX_MAX_ARGS;
    char **bsa = (char **)(na2 + LINUX_MAX_ARGS);
    char **bse = bsa + LINUX_MAX_ARGS;
    int argc = 0, envc = 0;
    long ur = copy_uvec(uargv, na, sbuf, EXEC_STR_MAX / 2);
    if (ur >= 0) {
        argc = (int)ur;
        ur = copy_uvec(uenvp, ne, sbuf + EXEC_STR_MAX / 2, EXEC_STR_MAX / 2);
        envc = (int)ur;
    }
    if (ur < 0) {
        kfree(sbuf);
        return ur;
    }
    if (argc == 0) {                    /* execve needs at least argv[0] */
        na[0] = rel;
        argc = 1;
    }

    /* Open the program to run, resolving "#!" interpreters. A program built in
     * the writable overlay (configure's ./conftest, a linked a.out) execs from
     * its in-memory image; a bundle or host-mount file execs over a 9P fid. A
     * script whose first two bytes are "#!" is not loadable as an ELF: the named
     * interpreter runs instead, with the script path (and any one "#!" argument)
     * spliced into argv ahead of the script's own arguments, exactly as Linux
     * does. shbuf holds the interpreter/argument/script strings so they survive
     * relbuf being rewritten across nested levels. */
    const unsigned char *exemem = NULL;
    uint64_t exelen = 0;
    char *shbuf = kmalloc(2048);
    if (!shbuf) {
        kfree(sbuf);
        return -LERR_NOMEM;
    }
    /* The executable's fid stays reserved across the "#!" loop and the load
     * (whose reads drop the giant lock); released on every exit below. */
    uint32_t execfid = fid_alloc();
    if (execfid == 0) {
        kfree(shbuf);
        kfree(sbuf);
        return -LERR_NOMEM;
    }
    size_t shoff = 0;
    int shdepth = 0;
    for (;;) {
        int ri = ramfs_find(rel);
        exemem = NULL;
        exelen = 0;
        if (ri >= 0 && !ramfs[ri].is_dir) {
            exemem = ramfs[ri].data;
            exelen = ramfs[ri].len;
        } else {
            if (ns_walk(rel, execfid) != 0) {
                fid_release(execfid);
                kfree(shbuf);
                kfree(sbuf);
                return -LERR_NOENT;
            }
            if (p9_open(execfid) != 0) {
                p9_clunk(execfid);
                fid_release(execfid);
                kfree(shbuf);
                kfree(sbuf);
                return -LERR_ACCES;
            }
            if (under_imm_mount(rel))
                p9_fid_set_immutable(execfid);
        }

        /* Peek the first bytes to spot a "#!" interpreter line. 9P reads are
         * offset-based, so the loader re-reads from 0 afterwards. */
        unsigned char hdr[160];
        int hn = 0;
        if (exemem) {
            hn = exelen < sizeof hdr ? (int)exelen : (int)sizeof hdr;
            if (hn > 0)
                memcpy(hdr, exemem, (size_t)hn);
        } else {
            long r = p9_read(execfid, 0, hdr, sizeof hdr);
            hn = r > 0 ? (int)r : 0;
        }
        if (hn < 2 || hdr[0] != '#' || hdr[1] != '!')
            break;                      /* an ELF (or the loader rejects it) */

        if (!exemem)
            p9_clunk(execfid);
        if (++shdepth > 4) {            /* bounded against a script cycle */
            fid_release(execfid);
            kfree(shbuf);
            kfree(sbuf);
            return -LERR_LOOP;
        }

        /* Parse "#!": skip blanks, take the interpreter path, then at most one
         * argument (the rest of the line, trimmed), stopping at a newline. */
        int i = 2;
        while (i < hn && (hdr[i] == ' ' || hdr[i] == '\t'))
            i++;
        int is = i;
        while (i < hn && hdr[i] != ' ' && hdr[i] != '\t' && hdr[i] != '\n')
            i++;
        int ie = i;
        while (i < hn && (hdr[i] == ' ' || hdr[i] == '\t'))
            i++;
        int as = i;
        while (i < hn && hdr[i] != '\n')
            i++;
        int ae = i;
        while (ae > as && (hdr[ae - 1] == ' ' || hdr[ae - 1] == '\t'))
            ae--;
        int ilen = ie - is, alen = ae - as, slen = (int)strlen(rel);
        if (ilen <= 0) {                /* "#!" with no interpreter */
            fid_release(execfid);
            kfree(shbuf);
            kfree(sbuf);
            return -LERR_NOEXEC;
        }
        if (shoff + (size_t)ilen + (size_t)alen + (size_t)slen + 4 > 2048) {
            fid_release(execfid);
            kfree(shbuf);
            kfree(sbuf);
            return -LERR_NOMEM;
        }

        char *interp = shbuf + shoff;
        memcpy(interp, hdr + is, (size_t)ilen);
        interp[ilen] = '\0';
        shoff += (size_t)ilen + 1;
        char *iarg = NULL;
        if (alen > 0) {
            iarg = shbuf + shoff;
            memcpy(iarg, hdr + as, (size_t)alen);
            iarg[alen] = '\0';
            shoff += (size_t)alen + 1;
        }
        /* The interpreter resolves this path against its own cwd, which need not
         * be the guest root, so pass an absolute guest path (rel is the resolved
         * key with no leading slash). "#!" exec via a relative path (make's bare
         * ./configure) otherwise fails to open in the interpreter. */
        char *script = shbuf + shoff;   /* copy before relbuf is rewritten */
        script[0] = '/';
        memcpy(script + 1, rel, (size_t)slen);
        script[slen + 1] = '\0';
        shoff += (size_t)slen + 2;

        /* Rewrite argv to: interp [iarg] script  then the script's own argv[1..].
         * The script's argv[0] is dropped; the script path takes its place. na2
         * is the per-call scratch carved from sbuf above (never static). */
        int k = 0;
        na2[k++] = interp;
        if (iarg)
            na2[k++] = iarg;
        na2[k++] = script;
        for (int j = 1; j < argc && k < LINUX_MAX_ARGS - 1; j++)
            na2[k++] = na[j];
        for (int j = 0; j < k; j++)
            na[j] = na2[j];
        argc = k;

        resolve_path(interp, relbuf, sizeof relbuf);
        rel = relbuf;
        long ir = may_exec(relbuf, sizeof relbuf);
        if (ir < 0) {
            fid_release(execfid);
            kfree(shbuf);
            kfree(sbuf);
            return ir;
        }
    }

    /* A fresh address space for the new image, replacing the old one. A
     * posix_spawn child runs in its parent's borrowed space, which execve must
     * not destroy and which the parent reclaims itself. */
    vmspace_t old = lproc_cur->sh->vmspace;
    int borrowed = lproc_cur->sh->vm_borrowed;
    vmspace_t as = linux_vmspace_setup();
    if (!as) {
        if (!exemem)
            p9_clunk(execfid);
        fid_release(execfid);
        kfree(shbuf);
        kfree(sbuf);
        return -LERR_NOMEM;
    }
    vmspace_switch(as);

    struct elf_info exe, interp;
    uint64_t entry;
    int lr = load_program(execfid, &exe, &interp, &entry, exemem, exelen);
    if (!exemem)
        p9_clunk(execfid);
    fid_release(execfid);
    if (lr != 0) {
        vmspace_switch(old);            /* keep the old image on failure */
        vmspace_destroy(as);
        kfree(shbuf);
        kfree(sbuf);
        return -LERR_NOENT;
    }

    lproc_cur->sh->vmspace = as;        /* the resume hook now restores this one */
    lproc_cur->sh->vm_borrowed = 0;
    lproc_cur->sh->dumpable = 1;

    /* The exec has committed, so now drop every close-on-exec descriptor. This
     * is what delivers EOF on a subprocess exec-error pipe (the child marks it
     * O_CLOEXEC and the parent waits for it to close as the signal that exec
     * succeeded); without it the parent blocks forever and Popen hangs. */
    for (int i = 0; i < LINUX_NFD; i++)
        if (fds[i].used && fds[i].cloexec)
            do_close(i);

    /* execve resets caught signals to the default action but keeps those set to
     * SIG_IGN; the blocked mask and pending signals are preserved. */
    for (int s = 0; s < NSIG; s++)
        if (lproc_cur->sh->sigact[s].handler != SIG_IGN)
            memset(&lproc_cur->sh->sigact[s], 0, sizeof lproc_cur->sh->sigact[s]);

    int ar = arena_init(&exe, image_top(&exe, &interp));    /* fresh heap and stack */
    sh_set_meta(lproc_cur->sh, rel, &exe, &interp, na, argc, ne, envc);
    uint64_t rsp = ar == 0 ? build_stack_vec(na, argc, ne, envc, &exe, &interp,
                                             bsa, bse) : 0;
    kfree(shbuf);
    kfree(sbuf);

    /* The child now has its own space, so the vfork parent can safely resume. */
    if (lproc_cur->sh->vforking) {
        lproc_cur->sh->vforking = 0;
        task_wake(lproc_cur->sh->vfork_waiter);
    }
    if (!borrowed)
        space_free(old);                /* release the replaced image's frames */
    if (!rsp) {                         /* too late to return an error */
        lproc_cur->sh->exit_sig = SIGKILL;
        do_exit(0, 1);
    }

    giant_unlock();                     /* linux_jump never returns to the dispatcher */
    linux_jump(entry, rsp);             /* enter the new image; does not return */
}

/* One-time frame-pool init: the free RAM between the kernel image and the vcpu
 * stacks backs every process's private pages and page tables. */
static int phys_ready;

/* Allocate the big per-run tables from the kernel heap, once. They are pointers
 * (not .bss arrays) so raising a count costs heap, not the kernel's room below
 * the user window. kmalloc'd memory is not zeroed, and the code relies on a
 * cleared table (used == 0, nref == 0), so each is memset. */
static void
linux_tables_init(void)
{
    ramfs   = kmalloc(sizeof *ramfs * RAMFS_MAX);
    ofiles  = kmalloc(sizeof *ofiles * LINUX_NOFILE);
    shareds = kmalloc(sizeof *shareds * LINUX_NPROC);
    procs   = kmalloc(sizeof *procs * LINUX_NPROC);
    usocks  = kmalloc(sizeof *usocks * USOCK_MAX);
    isocks  = kmalloc(sizeof *isocks * ISOCK_MAX);
    pipes   = kmalloc(sizeof *pipes * LINUX_NPIPE);
    if (!ramfs || !ofiles || !shareds || !procs || !usocks || !isocks || !pipes) {
        con_puts("[bin] kernel heap too small for the process tables\n");
        arch_halt();
    }
    memset(ramfs, 0, sizeof *ramfs * RAMFS_MAX);
    memset(ofiles, 0, sizeof *ofiles * LINUX_NOFILE);
    memset(shareds, 0, sizeof *shareds * LINUX_NPROC);
    memset(procs, 0, sizeof *procs * LINUX_NPROC);
    memset(usocks, 0, sizeof *usocks * USOCK_MAX);
    memset(isocks, 0, sizeof *isocks * ISOCK_MAX);
    memset(pipes, 0, sizeof *pipes * LINUX_NPIPE);
    linux_rwmount_init();
}

static void
linux_phys_init(void)
{
    if (!phys_ready) {
        phys_init(LINUX_PROG_BASE, VM_USER_HI);
        uint64_t ram = boot_ram_size();
        if (ram > VM_RAM_SIZE)
            phys_add_range(VM_HIGH_RAM_BASE,
                           VM_HIGH_RAM_BASE + (ram - VM_RAM_SIZE));
        kheap_init();           /* heap now grows past the bootstrap band */
        linux_tables_init();
        task_add_event_hook(sleep_wake_hook);   /* wake timed sleepers on a tick */
        con_tty_init();         /* console line discipline + input wake hook */
        phys_ready = 1;
    }
}

/* Build a fresh address space with an empty range table. Nothing is mapped yet;
 * the loader and arena_init add the ranges and pf_handle backs each page on first
 * touch. Mapping the whole 8 MiB stack here was once the scaling ceiling: a
 * process cost 2048 frames before it ran, and fork copied them all. Returns the
 * vmspace, or 0. */
static vmspace_t
linux_vmspace_setup(void)
{
    vmspace_t as = vmspace_new();
    struct vranges *t = as ? vr_new() : NULL;

    if (as && !t) {
        vmspace_destroy(as);
        return 0;
    }
    if (as)
        vmspace_set_ranges(as, t);
    return as;
}

static const char *
find_char(const char *s, char c)
{
    for (; *s; s++)
        if (*s == c)
            return s;
    return NULL;
}

static int
parse_u32_dec(const char *s, uint32_t *out)
{
    uint64_t v = 0;

    if (!s || !*s)
        return -1;
    for (; *s; s++) {
        if (*s < '0' || *s > '9')
            return -1;
        v = v * 10 + (uint64_t)(*s - '0');
        if (v > 0xffffffffULL)
            return -1;
    }
    *out = (uint32_t)v;
    return 0;
}

/* Read a small text file from the guest 9P root into buf (NUL-terminated). */
static long
read_root_text(const char *path, char *buf, size_t cap)
{
    if (cap == 0)
        return -1;
    uint32_t fid = fid_alloc();
    if (fid == 0 || ns_walk(path, fid) != 0) {
        fid_release(fid);
        return -1;
    }
    if (p9_open(fid) != 0) {
        p9_clunk(fid);
        fid_release(fid);
        return -1;
    }
    size_t got = 0;
    while (got + 1 < cap) {
        long n = p9_read(fid, got, buf + got, cap - 1 - got);
        if (n <= 0)
            break;
        got += (size_t)n;
    }
    p9_clunk(fid);
    fid_release(fid);
    buf[got] = '\0';
    return (long)got;
}

/* Look up a user (by name when name != NULL, else by uid) in /etc/passwd. */
static int
lookup_passwd(const char *name, uint32_t want_uid, uint32_t *uid_out,
              uint32_t *gid_out)
{
    /* Heap buffer, not static: the read drops the giant lock around its
     * doorbells, so a concurrent lookup on another vCPU must not clobber
     * the parse in flight. */
    char *buf = kmalloc(8192);
    if (!buf)
        return -1;
    long n = read_root_text("etc/passwd", buf, 8192);
    if (n <= 0) {
        kfree(buf);
        return -1;
    }

    int rc = -1;
    char *p = buf;
    while (*p) {
        char *eol = p;
        while (*eol && *eol != '\n')
            eol++;
        if (*eol == '\n')
            *eol++ = '\0';

        /* name:pass:uid:gid:... */
        char *c1 = (char *)find_char(p, ':');
        if (!c1) { p = eol; continue; }
        *c1 = '\0';
        char *c2 = (char *)find_char(c1 + 1, ':');
        if (!c2) { p = eol; continue; }
        char *c3 = (char *)find_char(c2 + 1, ':');
        if (!c3) { p = eol; continue; }
        *c3 = '\0';
        char *c4 = (char *)find_char(c3 + 1, ':');
        if (c4) *c4 = '\0';

        uint32_t u = 0, g = 0;
        if (parse_u32_dec(c2 + 1, &u) == 0 && parse_u32_dec(c3 + 1, &g) == 0) {
            if ((name && strcmp(p, name) == 0) || (!name && u == want_uid)) {
                *uid_out = u;
                *gid_out = g;
                rc = 0;
                break;
            }
        }
        p = eol;
    }
    kfree(buf);
    return rc;
}

/* Look up a group by name in /etc/group. */
static int
lookup_group(const char *name, uint32_t *gid_out)
{
    char *buf = kmalloc(8192);          /* per-call: see lookup_passwd */
    if (!buf)
        return -1;
    long n = read_root_text("etc/group", buf, 8192);
    if (n <= 0) {
        kfree(buf);
        return -1;
    }

    int rc = -1;
    char *p = buf;
    while (*p) {
        char *eol = p;
        while (*eol && *eol != '\n')
            eol++;
        if (*eol == '\n')
            *eol++ = '\0';

        /* name:pass:gid:... */
        char *c1 = (char *)find_char(p, ':');
        if (!c1) { p = eol; continue; }
        *c1 = '\0';
        char *c2 = (char *)find_char(c1 + 1, ':');
        if (!c2) { p = eol; continue; }
        char *c3 = (char *)find_char(c2 + 1, ':');
        if (c3) *c3 = '\0';

        uint32_t g = 0;
        if (strcmp(p, name) == 0 && parse_u32_dec(c2 + 1, &g) == 0) {
            *gid_out = g;
            rc = 0;
            break;
        }
        p = eol;
    }
    kfree(buf);
    return rc;
}

/* Set the first process's credentials from the boot block ("uid[:gid]" or
 * "user[:group]"). Returns 0 on success, -1 if a non-root user/group name
 * cannot be resolved (refusing to silently fall back to root). */
static int
init_user(void)
{
    uint32_t len = 0;
    const char *spec = boot_user(&len);
    char buf[128];

    if (!spec || len == 0)
        return 0;
    if (len >= sizeof buf)
        return -1;
    memcpy(buf, spec, len);
    buf[len] = '\0';

    char *colon = (char *)find_char(buf, ':');
    const char *us = buf;
    const char *gs = NULL;
    if (colon) {
        *colon = '\0';
        gs = colon + 1;
    }

    uint32_t uid = 0, gid = 0;
    if (parse_u32_dec(us, &uid) == 0) {
        if (!gs || !gs[0]) {
            uint32_t dummy = 0;
            if (lookup_passwd(NULL, uid, &dummy, &gid) != 0)
                gid = 0;
        }
    } else if (strcmp(us, "root") == 0) {
        uid = 0;
        gid = 0;
    } else if (lookup_passwd(us, 0, &uid, &gid) != 0) {
        con_puts("[bin] unknown user: ");
        con_puts(us);
        con_putc('\n');
        return -1;
    }

    if (gs && gs[0]) {
        if (parse_u32_dec(gs, &gid) != 0) {
            if (strcmp(gs, "root") == 0) {
                gid = 0;
            } else if (lookup_group(gs, &gid) != 0) {
                con_puts("[bin] unknown group: ");
                con_puts(gs);
                con_putc('\n');
                return -1;
            }
        }
    }

    struct lshared *sh = lproc_cur->sh;
    sh->uid = sh->euid = sh->suid = uid;
    sh->gid = sh->egid = sh->sgid = gid;
    return 0;
}

/* Set the first process's working directory from the boot block (an image's
 * WorkingDir or a manifest cwd), keeping the root when it does not name a
 * directory in the served tree. */
static void
init_cwd(void)
{
    uint32_t len = 0;
    const char *cwd = boot_cwd(&len);
    char buf[UPATH_MAX];
    char key[RAMFS_NAME];
    int isdir;
    uint64_t size, ino;
    size_t i;

    if (!cwd || len == 0)
        return;
    if (len >= sizeof buf)
        len = sizeof buf - 1;
    memcpy(buf, cwd, len);
    buf[len] = '\0';
    resolve_path(buf, key, sizeof key);
    if (key[0] == '\0')
        return;                     /* the root */
    if (meta_key(key, &isdir, &size, &ino, NULL) != 0 || !isdir) {
        con_puts("[bin] boot cwd is not a directory in the image; "
                 "staying at /\n");
        return;
    }
    i = 0;
    while (key[i] && i < sizeof cwd_key - 1) {
        cwd_key[i] = key[i];
        i++;
    }
    cwd_key[i] = 0;
}

/* The PATH the init program name is searched in: the boot environment's PATH
 * (an image's environment now reaches the guest), else a conventional
 * default. */
static const char *
init_path_value(void)
{
    for (int i = 0; i < boot_envc(); i++) {
        const char *e = boot_envp(i);
        if (e && strncmp(e, "PATH=", 5) == 0)
            return e + 5;
    }
    return "/bin:/sbin:/usr/bin:/usr/sbin";
}

/* Resolve the init program to a normalized key in out. A name with a slash
 * resolves against the cwd (or root); a bare name is searched in PATH, as
 * execvp would. Returns 0 when a non-directory exists at the result. */
static int
init_resolve_program(const char *file, char *out, size_t outsz)
{
    char key[RAMFS_NAME];
    int isdir;
    uint64_t size, ino;

    if (find_char(file, '/') != NULL) {
        resolve_path(file, key, sizeof key);
        if (meta_key(key, &isdir, &size, &ino, NULL) != 0 || isdir)
            return -1;
        if (strlen(key) + 1 > outsz)
            return -1;
        strlcpy(out, key, outsz);
        return 0;
    }

    const char *path = init_path_value();
    const char *p = path;
    for (;;) {
        const char *colon = find_char(p, ':');
        size_t dlen = colon ? (size_t)(colon - p) : strlen(p);
        char cand[UPATH_MAX];
        size_t w = 0;
        int bad = 0;

        if (dlen > 0) {
            if (dlen + 1 + strlen(file) >= sizeof cand)
                bad = 1;
            else {
                memcpy(cand, p, dlen);
                w = dlen;
                cand[w++] = '/';
            }
        }
        if (!bad) {
            if (w + strlen(file) >= sizeof cand)
                bad = 1;
            else {
                strlcpy(cand + w, file, sizeof cand - w);
            }
        }
        if (!bad) {
            resolve_path(cand, key, sizeof key);
            if (meta_key(key, &isdir, &size, &ino, NULL) == 0 && !isdir) {
                if (strlen(key) + 1 > outsz)
                    return -1;
                strlcpy(out, key, outsz);
                return 0;
            }
        }
        if (!colon)
            break;
        p = colon + 1;
    }
    return -1;
}

void
linux_elf_run(const char *file)
{
    if (boot_debug()) {
        con_puts("[bin] loading ");
        con_puts(file);
        con_putc('\n');
    }

    linux_phys_init();
    task_set_resume_hook(linux_on_resume);
    kernel_as = vmspace_new();
    task_set_idle_hook(to_kernel_as);

    /* The first process and its main thread. It runs on the current task
     * (init); forked children and threads become their own tasks. */
    struct lproc *p = proc_new();
    if (!p) {
        con_puts("[bin] no process slot\n");
        return;
    }
    p->sh->vmspace = linux_vmspace_setup();
    if (!p->sh->vmspace) {
        con_puts("[bin] no memory for the address space\n");
        return;
    }
    p->task_id = task_self();
    p->sh->main_task = p->task_id;
    task_set_proc(p);                   /* so the resume hook restores it later */
    lproc_cur = p;
    vmspace_switch(p->sh->vmspace);     /* user window now demand-maps on fault */
    if (boot_kprot_test() && kprot_selftest() != 0)
        arch_halt();                    /* a kprot guarantee is not in force */
    p->sh->pgid = p->sh->pid;
    p->sh->sid = p->sh->pid;
    con_fg_pgrp = p->sh->pgid;
    init_cwd();
    if (init_user() != 0)
        return;

    /* Resolve the program the way a shell would: PATH search for a bare
     * name, cwd-relative for a slash name. Container entrypoints need both
     * (`docker-entrypoint.sh` is bare, and is usually a script). */
    char progkey[RAMFS_NAME];
    if (init_resolve_program(file, progkey, sizeof progkey) != 0) {
        con_puts("[bin] not found in bundle\n");
        return;
    }

    /* The initial argv/envp as kernel vectors: argv[0] is the program name
     * as given, then the boot arguments after it; the environment is the
     * boot environment (now including image values). A "#!" script rewrites
     * argv to interp [iarg] script ... in the loop below. */
    enum { INIT_ARGS_MAX = 64, INIT_ENV_MAX = 128 };
    const char *kargv[INIT_ARGS_MAX];
    char *kargp[INIT_ARGS_MAX];
    const char *kenv[INIT_ENV_MAX];
    char *kenvp[INIT_ENV_MAX];
    int kargc = 0, kenvc = 0;
    kargv[kargc++] = file;
    for (int i = 2; i < boot_argc() && kargc < INIT_ARGS_MAX; i++)
        kargv[kargc++] = boot_argv(i);
    for (int i = 0; i < boot_envc() && kenvc < INIT_ENV_MAX; i++)
        kenv[kenvc++] = boot_envp(i);

    const char *curpath = progkey;
    char interpbuf[256], iargbuf[256], scriptbuf[RAMFS_NAME + 2];
    int shdepth = 0;
    struct elf_info exe, interp;
    uint64_t entry;
    int lr;

    for (;;) {
        if (ns_walk(curpath, LINUX_FID) != 0) {
            con_puts("[bin] not found in bundle\n");
            return;
        }
        if (p9_open(LINUX_FID) != 0) {
            p9_clunk(LINUX_FID);
            con_puts("[bin] open failed\n");
            return;
        }

        /* Peek for a "#!" interpreter line, as execve does; 9P reads are
         * offset-based, so the loader re-reads from 0 afterwards. */
        unsigned char hdr[160];
        long hn = p9_read(LINUX_FID, 0, hdr, sizeof hdr);
        if (hn < 2 || hdr[0] != '#' || hdr[1] != '!')
            break;                      /* an ELF, or the loader rejects it */

        p9_clunk(LINUX_FID);
        if (++shdepth > 4) {
            con_puts("[bin] too many nested interpreters\n");
            return;
        }
        int i = 2;
        while (i < hn && (hdr[i] == ' ' || hdr[i] == '\t'))
            i++;
        int is = i;
        while (i < hn && hdr[i] != ' ' && hdr[i] != '\t' && hdr[i] != '\n')
            i++;
        int ie = i;
        while (i < hn && (hdr[i] == ' ' || hdr[i] == '\t'))
            i++;
        int as = i;
        while (i < hn && hdr[i] != '\n')
            i++;
        int ae = i;
        while (ae > as && (hdr[ae - 1] == ' ' || hdr[ae - 1] == '\t'))
            ae--;
        int ilen = ie - is, alen = ae - as;
        if (ilen <= 0 || ilen >= (int)sizeof interpbuf ||
            alen >= (int)sizeof iargbuf ||
            strlen(curpath) + 2 > sizeof scriptbuf) {
            con_puts("[bin] bad \"#!\" line\n");
            return;
        }
        memcpy(interpbuf, hdr + is, (size_t)ilen);
        interpbuf[ilen] = '\0';
        if (alen > 0) {
            memcpy(iargbuf, hdr + as, (size_t)alen);
            iargbuf[alen] = '\0';
        }
        /* The interpreter opens the script by absolute guest path, whatever
         * the cwd the host selected. */
        scriptbuf[0] = '/';
        strlcpy(scriptbuf + 1, curpath, sizeof scriptbuf - 1);

        const char *oldargs[INIT_ARGS_MAX];
        int nold = kargc;
        for (int j = 0; j < nold; j++)
            oldargs[j] = kargv[j];
        kargc = 0;
        kargv[kargc++] = interpbuf;
        if (alen > 0)
            kargv[kargc++] = iargbuf;
        kargv[kargc++] = scriptbuf;
        for (int j = 1; j < nold && kargc < INIT_ARGS_MAX; j++)
            kargv[kargc++] = oldargs[j];
        curpath = interpbuf;
    }

    lr = load_program(LINUX_FID, &exe, &interp, &entry, NULL, 0);
    p9_clunk(LINUX_FID);
    if (lr != 0) {
        con_puts("[bin] load failed (bad ELF, or interpreter not in bundle?)\n");
        return;
    }
    if (boot_debug()) {
        con_puts("[bin] loaded, entry=");
        con_puthex(entry);
        if (exe.has_interp) {
            con_puts(" interp=");
            con_puts(exe.interp);
            con_puts(" base=");
            con_puthex(interp.bias);
        }
        con_putc('\n');
    }

    fds_init();
    if (arena_init(&exe, image_top(&exe, &interp)) != 0) {
        con_puts("[bin] no memory for the address space\n");
        return;
    }
    sh_set_meta(p->sh, curpath, &exe, &interp, kargv, kargc,
                kenvc ? kenv : NULL, kenvc);
    linux_trap_init();
    if (boot_debug())
        con_puts("[bin] syscall armed\n");
    uint64_t rsp = build_stack_vec(kargv, kargc, kenvc ? kenv : NULL, kenvc,
                                   &exe, &interp, kargp, kenvp);
    if (!rsp) {
        con_puts("[bin] cannot build the initial stack\n");
        return;
    }
    if (boot_debug()) {
        con_puts("[bin] stack built\n");
        con_puts("[bin] entering guest\n");
    }
    /* The resume hook sets TSS.rsp0 on a scheduler switch, but the main thread
     * enters user mode here on the init task without going through it, so arm its
     * per-thread kernel stack for a preemption tick now. */
    arch_set_kstack(p->kstack_top);
    linux_jump(entry, rsp);             /* enter the program; exit ends the task */
}

#else  /* unsupported architecture */

void
linux_elf_run(const char *file)
{
    (void)file;
    con_puts("[bin] the Linux binary-compat guest needs x86-64, arm64 or riscv64\n");
}

#endif
