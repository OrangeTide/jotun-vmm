/* riscv64_linuxabi.h : the RISC-V (RV64) backend for the Linux-compat guest.
 *
 * The RISC-V counterpart of arm64_linuxabi.h. RISC-V uses the same generic
 * (asm-generic) syscall ABI as AArch64, so the call numbers, the generic struct
 * stat, and the CLONE_BACKWARDS argument order are identical to the arm64
 * backend; only the machine state (the trapframe, the thread pointer, the
 * signal frame, and how user code is entered) differs.
 *
 * This path is cross-compiled and structurally complete, but the riscv64 guest
 * is not exercised at runtime yet: the host KVM-riscv backend and the nested
 * QEMU runner are the next arcs (see TODO "riscv64 guest backend").
 */
#ifndef RISCV64_LINUXABI_H
#define RISCV64_LINUXABI_H

#include <stdint.h>
#include "string.h"

/* RISC-V (asm-generic) syscall numbers the dispatcher handles. Identical to the
 * arm64 set: both select the generic unistd.h. */
#define SYS_getcwd          17
#define SYS_chdir           49
#define SYS_fchdir          50
#define SYS_dup             23
#define SYS_dup3            24
#define SYS_fcntl           25
#define SYS_mkdirat         34
#define SYS_unlinkat        35
#define SYS_symlinkat       36
#define SYS_linkat          37
#define SYS_renameat        38
#define SYS_renameat2       276
#define SYS_copy_file_range 285
#define SYS_fchmod          52
#define SYS_fchmodat        53
#define SYS_fchownat        54
#define SYS_fchown          55
#define SYS_ioctl           29
#define SYS_statfs          43
#define SYS_mount           40
#define SYS_umount2         39
#define SYS_fstatfs         44
#define SYS_sigaltstack     132
#define SYS_setregid        143
#define SYS_setgid          144
#define SYS_setreuid        145
#define SYS_setuid          146
#define SYS_setresuid       147
#define SYS_setresgid       149
#define SYS_setpgid         154
#define SYS_getpgid         155
#define SYS_getsid          156
#define SYS_setsid          157
#define SYS_getgroups       158
#define SYS_setgroups       159
#define SYS_mincore         232
#define SYS_faccessat       48
#define SYS_openat          56
#define SYS_close           57
#define SYS_pipe2           59
#define SYS_getdents64      61
#define SYS_lseek           62
#define SYS_truncate        45
#define SYS_ftruncate       46
#define SYS_read            63
#define SYS_pread64         67
#define SYS_pwrite64        68
#define SYS_pkey_mprotect   288
#define SYS_pkey_alloc      289
#define SYS_pkey_free       290
#define SYS_eventfd2        19
#define SYS_capget          90
#define SYS_clock_getres    114
#define SYS_io_uring_setup  425
#define SYS_write           64
#define SYS_writev          66
#define SYS_readlinkat      78
#define SYS_newfstatat      79
#define SYS_fstat           80
#define SYS_utimensat       88
#define SYS_exit            93
#define SYS_exit_group      94
#define SYS_set_tid_address 96
#define SYS_futex           98
#define SYS_set_robust_list 99
#define SYS_nanosleep       101
#define SYS_getitimer       102
#define SYS_setitimer       103
#define SYS_clock_nanosleep 115
#define SYS_sched_setaffinity 122
#define SYS_sched_getaffinity 123
#define SYS_getcpu          168
#define SYS_clock_gettime   113
#define SYS_sched_yield     124
#define SYS_kill            129
#define SYS_tkill           130
#define SYS_tgkill          131
#define SYS_rt_sigaction    134
#define SYS_rt_sigprocmask  135
#define SYS_rt_sigsuspend   133
#define SYS_rt_sigreturn    139
#define SYS_uname           160
#define SYS_getrusage       165
#define SYS_umask           166
#define SYS_prctl           167
#define SYS_gettimeofday    169
#define SYS_getpid          172
#define SYS_getppid         173
#define SYS_getuid          174
#define SYS_geteuid         175
#define SYS_getgid          176
#define SYS_getegid         177
#define SYS_gettid          178
#define SYS_sysinfo         179
#define SYS_socket          198
#define SYS_socketpair      199
#define SYS_bind            200
#define SYS_listen          201
#define SYS_accept          202
#define SYS_connect         203
#define SYS_getsockname     204
#define SYS_getpeername     205
#define SYS_sendto          206
#define SYS_recvfrom        207
#define SYS_setsockopt      208
#define SYS_getsockopt      209
#define SYS_shutdown        210
#define SYS_sendmsg         211
#define SYS_recvmsg         212
#define SYS_accept4         242
#define SYS_setxattr        5
#define SYS_lsetxattr       6
#define SYS_fsetxattr       7
#define SYS_getxattr        8
#define SYS_lgetxattr       9
#define SYS_fgetxattr       10
#define SYS_brk             214
#define SYS_munmap          215
#define SYS_mremap          216
#define SYS_clone           220
#define SYS_fadvise64       223
#define SYS_execve          221
#define SYS_mmap            222
#define SYS_mprotect        226
#define SYS_msync           227
/* RISC-V arch-specific. riscv_hwprobe lets userspace query the machine's ISA
 * extensions (glibc uses it to pick code paths); riscv_flush_icache makes writes
 * to an instruction region visible to the fetch path, since user code cannot
 * issue fence.i. */
#define SYS_riscv_hwprobe      258
#define SYS_riscv_flush_icache 259
#define SYS_shmget          194
#define SYS_shmctl          195
#define SYS_shmat           196
#define SYS_shmdt           197
#define SYS_madvise         233
#define SYS_memfd_create    279
#define SYS_wait4           260
#define SYS_prlimit64       261
#define SYS_getrandom       278
#define SYS_statx           291
#define SYS_rseq            293
#define SYS_clone3          435
#define SYS_close_range     436
#define SYS_faccessat2      439

/* Not present on RISC-V (as on arm64): distinct negative sentinels so the
 * shared case labels never match a real (non-negative) call number. */
#define SYS_open       (-1)
#define SYS_stat       (-2)
#define SYS_lstat      (-3)
#define SYS_pipe       (-4)
#define SYS_dup2       (-5)
#define SYS_fork       (-6)
#define SYS_vfork      (-7)
#define SYS_arch_prctl (-8)
#define SYS_time       (-9)
#define SYS_access     (-10)
#define SYS_getpgrp    (-11)
#define SYS_readlink   (-12)
#define SYS_unlink     (-13)
#define SYS_chmod      (-14)
#define SYS_mkdir      (-15)
#define SYS_rmdir      (-16)
#define SYS_rename     (-17)
#define SYS_link       (-18)
#define SYS_symlink    (-19)
#define SYS_poll       (-20)       /* RISC-V has ppoll (73), not poll */
#define SYS_pause      (-21)       /* RISC-V has ppoll, not pause */
#define SYS_epoll_create (-22)     /* RISC-V has epoll_create1 (20), not this */
#define SYS_epoll_wait (-23)       /* RISC-V has epoll_pwait (22), not this */
#define SYS_eventfd    (-24)       /* RISC-V has eventfd2 (19), not legacy eventfd */
#define SYS_select     (-25)       /* RISC-V has pselect6 (72), not legacy select */
#define SYS_pselect6        72
#define SYS_ppoll           73
#define SYS_splice          76
#define SYS_sendfile        71
#define SYS_epoll_create1   20
#define SYS_epoll_ctl       21
#define SYS_epoll_pwait     22
#define SYS_readv           65
#define SYS_fsync           82
#define SYS_fdatasync       83
#define SYS_flock           32
#define SYS_timerfd_create  85
#define SYS_timerfd_settime 86
#define SYS_timerfd_gettime 87
#define SYS_waitid          95
#define SYS_times           153
#define SYS_getrlimit       (-26)  /* RISC-V has prlimit64 (261), not this */
#define SYS_setrlimit       (-27)  /* RISC-V has prlimit64 (261), not this */

/* arch_prctl is x86-only; defined so the shared case body compiles. */
#define ARCH_SET_FS 0x1002

/* The user register set the ecall trap saves and restores, laid out to mirror
 * RISC-V's user_regs_struct so the signal sigcontext maps straight across:
 * regs[0] is the user PC (sepc), regs[1..31] are x1..x31 in numeric order
 * (x1=ra, x2=sp, x4=tp, x10..x17=a0..a7). The syscall number rides in a7
 * (x17 = regs[17]); the return value and first argument share a0 (x10 =
 * regs[10]). status is a snapshot of sstatus. The offsets are mirrored in
 * arch/riscv64_linuxsys.S. */
struct trapframe {
    uint64_t regs[32];  /* [0]=pc, [1..31]=x1..x31 */
    uint64_t status;    /* 256: sstatus */
};
_Static_assert(sizeof(struct trapframe) == 264, "trapframe size feeds TF_KSTACK");

/* Register-name indices into regs[], for the accessors below. */
enum {
    TFR_PC = 0, TFR_RA = 1, TFR_SP = 2, TFR_GP = 3, TFR_TP = 4,
    TFR_A0 = 10, TFR_A1 = 11, TFR_A2 = 12, TFR_A3 = 13, TFR_A4 = 14,
    TFR_A5 = 15, TFR_A6 = 16, TFR_A7 = 17,
};

/* After fork or a thread clone the child resumes as if the syscall returned 0
 * (a0 = 0). */
static inline void
tf_set_ret0(struct trapframe *tf)
{
    tf->regs[TFR_A0] = 0;
}

/* A thread's entry stack pointer (x2). */
static inline void
tf_set_sp(struct trapframe *tf, uint64_t sp)
{
    tf->regs[TFR_SP] = sp;
}

/* The interrupted user stack pointer (where a signal frame is placed). */
static inline uint64_t
tf_user_sp(const struct trapframe *tf)
{
    return tf->regs[TFR_SP];
}

/* The interrupted user instruction pointer (for fault diagnostics): sepc. */
static inline uint64_t
tf_pc(const struct trapframe *tf)
{
    return tf->regs[TFR_PC];
}

/* The syscall/return value register (a0), preserved when a fault is caught. */
static inline uint64_t
tf_retval(const struct trapframe *tf)
{
    return tf->regs[TFR_A0];
}

/* A new thread's thread pointer rides in the trapframe (tp, x4); the ecall
 * restore loads it on the way back to user. */
static inline void
tf_set_tls(struct trapframe *tf, uint64_t tls)
{
    tf->regs[TFR_TP] = tls;
}

/* The 6th syscall argument (mmap's offset). RISC-V passes syscall args in
 * a0..a5; the dispatcher takes a0..a4 as a1..a5, so the sixth is a5 (x15). */
static inline uint64_t
tf_arg6(struct trapframe *tf)
{
    return tf->regs[TFR_A5];
}

/* clone() passes the new TLS and the child-tid pointer in different argument
 * slots on different architectures. RISC-V is a CLONE_BACKWARDS architecture
 * (like arm64): clone(flags, stack, ptid, tls, ctid), so the fourth argument is
 * the TLS and the fifth is the child-tid pointer. */
static inline void
clone_split_tls_ctid(uint64_t a4, uint64_t a5, uint64_t *tls, uint64_t *ctid)
{
    *tls = a4;
    *ctid = a5;
}

/* No-op on RISC-V: tp holds the kernel per-cpu base while kernel code runs, and
 * the user thread pointer is restored into tp from the trapframe on the way back
 * to user (riscv64_linuxsys.S). Writing tp here would clobber the per-cpu base,
 * and it is unnecessary since the trap return reloads it. */
static inline void
arch_load_tls(uint64_t v)
{
    (void)v;
}

/* A free-running counter for coarse time and random seeds. Not a real clock. */
static inline uint64_t
arch_cycles(void)
{
    uint64_t v;
    __asm__ volatile ("rdtime %0" : "=r"(v));
    return v;
}

static inline uint64_t
arch_cycles_hz(void)
{
    /* QEMU virt and the SBI timebase run the time CSR at 10 MHz. There is no
     * CSR that reports it, so this is the platform constant; a wrong value only
     * skews the coarse seed clock. */
    return 10000000ULL;
}

/* linux_jump enters a freshly loaded image; linux_resume continues a process
 * from its trapframe (arch/riscv64_linuxsys.S). The trap vector (stvec) is
 * installed by arch_traps_init at boot, so the ecall trap needs no per-run
 * arming. */
extern void linux_jump(uint64_t entry, uint64_t user_sp) __attribute__((noreturn));

static inline void
linux_trap_init(void)
{
}

/****************************************************************
 * Signal-handler delivery (the RISC-V rt_sigframe ABI).
 *
 * Follows the riscv kernel: the frame is siginfo then ucontext, and the machine
 * state (uc_mcontext) is last in the ucontext. sc_regs mirrors user_regs_struct
 * (pc then x1..x31), so it is a straight copy of the trapframe's regs[]. The
 * return address (ra) is the handler's sa_restorer, or else the trampoline
 * below, which the core keeps in a read-execute page of its own. The FP state
 * is not saved (a zeroed sc_fpregs tells the kernel restore there is none).
 *
 * This path is cross-compiled and structurally complete, but the riscv64 guest
 * is not exercised at runtime yet.
 ****************************************************************/

struct linux_sigcontext {
    uint64_t sc_regs[32];       /* pc, x1..x31 (mirrors the trapframe regs[]) */
    uint8_t  sc_fpregs[528];    /* __riscv_d_ext_state padded; zeroed = no FP */
};

struct linux_siginfo {
    int32_t si_signo, si_errno, si_code;
    int32_t __pad0;
    int32_t si_pid, si_uid;
    uint8_t __pad[128 - 24];
};
_Static_assert(sizeof(struct linux_siginfo) == 128, "siginfo ABI");

struct linux_ucontext {
    uint64_t uc_flags;
    uint64_t uc_link;
    struct { uint64_t ss_sp; uint32_t ss_flags; uint32_t __pad; uint64_t ss_size; } uc_stack;
    uint8_t  uc_sigmask[128];       /* sigset_t; low 8 bytes used, rest __unused */
    struct linux_sigcontext uc_mcontext;    /* must be last */
};

struct linux_rt_sigframe {
    struct linux_siginfo info;
    struct linux_ucontext uc;
};

/* li a7, 139 (__NR_rt_sigreturn) ; ecall
 *   addi a7, zero, 139  = 0x08b00893
 *   ecall               = 0x00000073 */
#define ARCH_SIGTRAMP { 0x08b00893u, 0x00000073u }

static inline uint64_t
arch_sigframe_size(void)
{
    return sizeof(struct linux_rt_sigframe);
}

static inline uint64_t
arch_sigframe_place(uint64_t sp, int onstack)
{
    (void)onstack;                  /* no red zone on RISC-V */
    sp -= sizeof(struct linux_rt_sigframe);
    sp &= ~(uint64_t)15;            /* sp must be 16-aligned */
    return sp;
}

static inline uint64_t
arch_sigframe_ucaddr(const struct trapframe *tf)
{
    return tf->regs[TFR_SP] + __builtin_offsetof(struct linux_rt_sigframe, uc);
}

static inline void
arch_sigframe_build(struct linux_rt_sigframe *f, uint64_t frame,
                    struct trapframe *tf, int sig,
                    uint64_t handler, uint64_t flags, uint64_t restorer,
                    uint64_t result, int restart, uint64_t oldmask,
                    uint64_t altsp, uint64_t altsize,
                    int si_code, int si_pid, int si_uid, uint64_t si_addr)
{
    (void)flags;
    memset(f, 0, sizeof *f);

    f->info.si_signo = sig;
    f->info.si_code  = si_code;
    if (si_code != 0)               /* a fault: _sigfault.si_addr at offset 16 */
        *(uint64_t *)&f->info.si_pid = si_addr;
    else {                          /* a sent signal: _kill.si_pid / si_uid */
        f->info.si_pid = si_pid;
        f->info.si_uid = si_uid;
    }

    f->uc.uc_stack.ss_sp   = altsp;
    f->uc.uc_stack.ss_size = altsize;

    struct linux_sigcontext *sc = &f->uc.uc_mcontext;
    for (int i = 0; i < 32; i++)
        sc->sc_regs[i] = tf->regs[i];
    sc->sc_regs[TFR_A0] = restart ? tf->regs[TFR_A0] : result;  /* restart: a0 = orig arg0 */
    sc->sc_regs[TFR_PC] = restart ? (tf->regs[TFR_PC] - 4) : tf->regs[TFR_PC]; /* back to the ecall */
    *(uint64_t *)f->uc.uc_sigmask = oldmask;

    tf->regs[TFR_PC] = handler;
    tf->regs[TFR_SP] = frame;
    tf->regs[TFR_A0] = (uint64_t)sig;
    tf->regs[TFR_A1] = frame + __builtin_offsetof(struct linux_rt_sigframe, info);
    tf->regs[TFR_A2] = frame + __builtin_offsetof(struct linux_rt_sigframe, uc);
    tf->regs[TFR_RA] = restorer;
}

static inline uint64_t
arch_sigframe_restore(struct trapframe *tf, const struct linux_ucontext *uc,
                      uint64_t *out_mask)
{
    const struct linux_sigcontext *sc = &uc->uc_mcontext;
    for (int i = 0; i < 32; i++)
        tf->regs[i] = sc->sc_regs[i];
    *out_mask = *(const uint64_t *)uc->uc_sigmask;
    return sc->sc_regs[TFR_A0];
}

#endif /* RISCV64_LINUXABI_H */
