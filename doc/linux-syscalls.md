# Linux syscall support

Inventory of Linux syscalls implemented by the `bin` guest (`guest/libos/linuxelf.c`)
on x86-64 and arm64 (x86-64 syscall numbers shown).

Unhandled syscalls log `[bin] unhandled syscall N` and return `-ENOSYS`.

Statuses:
- **full**: backed by the VFS, memory arena, or process model.
- **partial**: handles common cases; ignores some flags or modes.
- **stub**: returns 0 or a fixed value so startup and common idioms succeed.

## Implemented (167 calls)

The count includes stubs, and calls that exist only on x86-64 (such as `open` and
`fork`).

### File and directory I/O

| nr | name | status | notes |
|----|------|--------|-------|
| 0 | read | full | console, pipe (blocking), ramfs, 9P, synthetic `/dev` and `/proc` |
| 1 | write | full | console, pipe (blocking), ramfs, writable 9P mounts, `/dev`; RO 9P bundle is EBADF |
| 2 | open | full | `/proc`, `/dev` (incl. `/dev/fd`), writable 9P mounts, ramfs overlay, and 9P bundle; O_CREAT/O_TRUNC/O_APPEND/O_EXCL/O_CLOEXEC/O_NONBLOCK/O_NOFOLLOW honored |
| 3 | close | full | releases pipe, socket, proc, and 9P references, refcounted |
| 436 | close_range | partial | closes the range; flags are ignored, so `CLOSE_RANGE_CLOEXEC` closes at once |
| 4 | stat | full | path via `/proc`, `/dev`, ramfs, or 9P |
| 5 | fstat | full | pipes as FIFO, sockets, console, `/dev`, `/proc`, ramfs, 9P; stable per-file inode |
| 6 | lstat | full | reports overlay, `/proc`, and 9P symlinks as `S_IFLNK` without following |
| 8 | lseek | full | file, `/proc`, and ramfs cursors |
| 16 | ioctl | partial | tty ioctls (`TCGETS`/`TCSETS*`, `TIOCGWINSZ`, `TIOCGPGRP`/`TIOCSPGRP`) on console/tty fds; `ENOTTY` elsewhere |
| 17 | pread64 | full | read at an explicit offset, cursor unchanged; ramfs, `/proc`, and 9P |
| 18 | pwrite64 | full | write at an explicit offset, cursor unchanged; ramfs and writable 9P mounts |
| 20 | writev | full | loops over do_write |
| 21 | access | partial | existence check; the requested mode is ignored |
| 22 | pipe | full | in-memory byte ring |
| 32 | dup | full | refcounted share of the backing object |
| 33 | dup2 | full | any target; old target closed before rebind |
| 40 | sendfile | full | copies bytes between fds with optional offset |
| 72 | fcntl | partial | `F_DUPFD`/`F_DUPFD_CLOEXEC`, `F_GETFD`/`F_SETFD`, `F_GETFL`/`F_SETFL` (`O_NONBLOCK`/`O_APPEND`); every other command, including locks, returns 0 without effect |
| 76 | truncate | full | resizes a ramfs or writable 9P file by path |
| 77 | ftruncate | full | resizes an open ramfs or writable 9P file |
| 79 | getcwd | full | returns the process's current directory |
| 80 | chdir | full | sets per-process working directory |
| 81 | fchdir | full | sets working directory from a directory fd |
| 82 | rename | full | within the writable overlay or writable 9P mount; RO source is EXDEV |
| 83 | mkdir | full | creates a directory in the writable overlay or writable 9P mount; mode and umask applied |
| 84 | rmdir | full | removes an empty directory in the overlay or writable 9P mount |
| 86 | link | stub | EPERM (no hard links); callers fall back to copying |
| 87 | unlink | full | removes a file in the overlay (open-unlink supported) or writable 9P mount |
| 88 | symlink | partial | creates an overlay symlink; followed on open/exec/stat at the leaf |
| 89 | readlink | full | returns overlay, `/proc`, `/dev/fd`, or 9P symlink target |
| 90 | chmod | partial | overlay files, bound sockets, and writable host mounts (low nine bits, by `Tsetattr`); `EROFS` on a read-only tree unless the mode already matches. Owner or root only |
| 91 | fchmod | partial | as chmod; accepted without effect on pipes, sockets, and devices |
| 95 | umask | full | per process, inherited by children; applied by open, mkdir, and bind |
| 137 | statfs | partial | tmpfs, 9P, or procfs type; sizes describe guest RAM, whatever the filesystem |
| 138 | fstatfs | partial | as statfs |
| 165 | mount | partial | accepts `/proc` procfs mount (no-op, already mounted); other targets EPERM |
| 166 | umount2 | stub | returns EBUSY for `/proc`, EINVAL elsewhere |
| 217 | getdents64 | full | merges 9P directory stream, synthetic `/dev` and `/proc`, and overlay children |
| 257 | openat | full | as open; dirfd honored via at_path |
| 258 | mkdirat | full | as mkdir; dirfd honored via at_path |
| 262 | newfstatat | full | `AT_EMPTY_PATH` and `AT_SYMLINK_NOFOLLOW` honored |
| 263 | unlinkat | full | as unlink; `AT_REMOVEDIR` routes to rmdir |
| 264 | renameat | full | as rename; dirfds honored |
| 265 | linkat | stub | as link (EPERM) |
| 266 | symlinkat | partial | as symlink |
| 267 | readlinkat | full | as readlink |
| 268 | fchmodat | partial | as chmod; dirfd honored |
| 269 | faccessat | partial | as access; dirfd is ignored, so a relative path is taken from the cwd |
| 275 | splice | full | copies bytes between pipe and file/pipe fds |
| 280 | utimensat | partial | updates mtime on overlay files; no-op elsewhere |
| 292 | dup3 | full | like dup2 with `O_CLOEXEC` |
| 293 | pipe2 | partial | `O_CLOEXEC` honored; `O_NONBLOCK` is ignored |
| 316 | renameat2 | partial | as renameat; flags ignored |
| 326 | copy_file_range | stub | quiet ENOSYS; cp and mv fall back to read/write |
| 332 | statx | partial | basic stats; dirfd is ignored for a relative path |
| 439 | faccessat2 | partial | as faccessat; flags are ignored |

### I/O multiplexing and event descriptors

| nr | name | status | notes |
|----|------|--------|-------|
| 7 | poll | full | blocking readiness over pipes, sockets, eventfd, console |
| 23 | select | full | fd_set wrapper over poll readiness |
| 270 | pselect6 | full | select with timeout and signal mask |
| 271 | ppoll | full | poll with timespec timeout |
| 213 | epoll_create | full | epoll instance over poll readiness |
| 291 | epoll_create1 | full | epoll instance with `EPOLL_CLOEXEC` |
| 233 | epoll_ctl | partial | ADD/MOD/DEL; `EPOLLONESHOT` honored, `EPOLLET` treated as level-triggered |
| 232 | epoll_wait | full | blocking wait with timeout |
| 281 | epoll_pwait | full | epoll_wait with signal mask |
| 284 | eventfd | full | counter fd with blocking/nonblocking read/write and poll |
| 290 | eventfd2 | full | eventfd with `EFD_CLOEXEC`/`EFD_NONBLOCK`/`EFD_SEMAPHORE` |

Path components `.` and `..` are normalized before a 9P walk (`split_path` in
ns.c), so `.../13/.` and `a/b/../c` resolve. This is what lets gcc's
`is_directory()` probe (which appends `/.`) recognize a library directory.

The writable overlay is directory-aware: entries carry an is_dir flag and a
normalized key, do_open resolves overlay and 9P directories (and their merge),
and getdents lists both sides. Each process has a working directory (a stored
key, "" at the root); `resolve_path` applies it to a relative path before the
overlay lookup or 9P walk, so a relative open, stat, exec, mkdir, or rename
resolves against the cwd. It is copied on fork and the posix_spawn child and
preserved across execve.

### Memory

| nr | name | status | notes |
|----|------|--------|-------|
| 9 | mmap | partial | anonymous, private file (copied in), and shared file mappings; prot is enforced; MAP_FIXED replaces the range and MAP_FIXED_NOREPLACE is honoured; other address hints are ignored |
| 10 | mprotect | full | enforced per page, for the process and for kernel copies; write or execute implies read; a range with a gap is ENOMEM and changes nothing (Linux changes the part before the gap) |
| 11 | munmap | full | works on any part of the user window |
| 12 | brk | full | grows the heap within the arena |
| 27 | mincore | stub | quiet ENOSYS; no page-residency to report |
| 25 | mremap | stub | quiet ENOSYS; glibc realloc then copies into a fresh mmap itself, which is all a real mremap would do here |
| 28 | madvise | partial | `MADV_DONTNEED` discards private pages; other advice returns 0 without effect |
| 221 | fadvise64 | stub | returns 0; advisory only (coreutils calls posix_fadvise on its input) |

### Process and thread lifecycle

| nr | name | status | notes |
|----|------|--------|-------|
| 56 | clone | full | CLONE_VM\|CLONE_VFORK is posix_spawn; CLONE_VM alone a thread; else the fork path |
| 435 | clone3 | full | parses clone_args and routes like clone (posix_spawn, thread, or fork) |
| 57 | fork | full | copy-on-write address space, shared fds |
| 58 | vfork | full | treated as fork |
| 59 | execve | full | replaces the image from a bundle/host file (9P) or a writable-overlay file (in-memory); releases a vfork parent and keeps a borrowed space |
| 60 | exit | full | ends the calling thread |
| 61 | wait4 | partial | child processes only; pid treated as 32-bit (so -1 matches any); rusage ignored |
| 231 | exit_group | full | ends the process |
| 39 | getpid | full | process pid |
| 110 | getppid | full | parent pid |
| 111 | getpgrp | full | returns process group id |
| 121 | getpgid | full | returns process group id for pid |
| 109 | setpgid | partial | updates the process group id; no session or permission checks |
| 112 | setsid | partial | new session and process group; a group leader is not refused |
| 124 | getsid | full | returns session id for pid |
| 115 | getgroups | full | per process, inherited by children |
| 116 | setgroups | full | root only; at most 32 groups |
| 105 | setuid | full | updates uid/euid/suid (root may switch freely; non-root restricted) |
| 106 | setgid | full | updates gid/egid/sgid |
| 113 | setreuid | full | updates ruid/euid |
| 114 | setregid | full | updates rgid/egid |
| 117 | setresuid | full | updates ruid/euid/suid |
| 119 | setresgid | full | updates rgid/egid/sgid |
| 186 | gettid | full | thread id |
| 218 | set_tid_address | full | records the clear-on-exit tid address |

### Synchronization

| nr | name | status | notes |
|----|------|--------|-------|
| 202 | futex | partial | WAIT and WAKE (and the BITSET forms, mask ignored), within one process; the timeout is ignored and there is no requeue |
| 24 | sched_yield | full | cooperative yield |
| 204 | sched_getaffinity | full | the CPUs a thread may run on |
| 203 | sched_setaffinity | full | enforced by the scheduler; inherited by children |
| 309 | getcpu | full | the current vCPU; node is always 0 |
| 35 | nanosleep | full | sleeps until the monotonic deadline (host timer ticks, or scaled arch counter when no timer runs) |
| 230 | clock_nanosleep | full | relative and `TIMER_ABSTIME` sleeps against realtime or monotonic clock |

### Signals and timers

Full signal disposition, masking, user handler delivery (with `rt_sigreturn`,
`SA_RESTART`, `SA_NODEFER`, `SA_RESETHAND`, `sigaltstack`), catchable faults
(`SIGSEGV`/`SIGILL`/`SIGFPE`), `SIGCHLD`, and `ITIMER_REAL` (`SIGALRM` when
`JOTUN_HZ` is set).

| nr | name | status | notes |
|----|------|--------|-------|
| 13 | rt_sigaction | full | per-process disposition; reset on execve |
| 14 | rt_sigprocmask | full | per-thread blocked mask; SIGKILL/SIGSTOP cannot be blocked |
| 15 | rt_sigreturn | full | restores user context from signal frame |
| 130 | rt_sigsuspend | full | temporarily replaces mask and waits for a signal |
| 34 | pause | full | waits until a signal is delivered |
| 131 | sigaltstack | full | alternate signal stack |
| 38 | setitimer | partial | `ITIMER_REAL` (`SIGALRM`); requires `JOTUN_HZ` |
| 36 | getitimer | partial | remaining `ITIMER_REAL` value |
| 62 | kill | partial | one process; pid 0, -1, and process groups return 0 without signalling anything |
| 200 | tkill | full | thread-directed signal |
| 234 | tgkill | partial | thread-directed signal; tgid is not checked |

### Sockets (`AF_UNIX` stream, `AF_INET` TCP & UDP)

| nr | name | status | notes |
|----|------|--------|-------|
| 41 | socket | partial | `AF_UNIX` `SOCK_STREAM`, `AF_INET` `SOCK_STREAM`/`SOCK_DGRAM` (incl. `SOCK_NONBLOCK`/`SOCK_CLOEXEC`); anything else is `ENOSYS` |
| 53 | socketpair | partial | `AF_UNIX` `SOCK_STREAM` with the same flags; other families are `EAFNOSUPPORT`, other types `ESOCKTNOSUPPORT` |
| 42 | connect | partial | `AF_UNIX` stream, `AF_INET` TCP (in-guest loopback or host `net_dial`) and UDP default peer |
| 43 | accept | partial | `AF_UNIX` and `AF_INET` stream |
| 288 | accept4 | partial | `AF_UNIX` and `AF_INET` stream with flags |
| 44 | sendto | partial | `AF_UNIX` stream, `AF_INET` TCP, and `AF_INET` UDP (in-guest loopback or host `net_sendto`) |
| 45 | recvfrom | partial | `AF_UNIX` stream, `AF_INET` TCP, and `AF_INET` UDP (with source address) |
| 46 | sendmsg | partial | scatter-gather `iovec`, `AF_INET` UDP `msg_name`, and `SCM_RIGHTS` fd passing over `AF_UNIX` |
| 47 | recvmsg | partial | scatter-gather `iovec`, `AF_INET` UDP `msg_name`, and `SCM_RIGHTS` (`MSG_CMSG_CLOEXEC`) over `AF_UNIX` |
| 48 | shutdown | partial | each half closes separately; the peer of a `SHUT_WR` can still write |
| 49 | bind | partial | `AF_UNIX` filesystem path, `AF_INET` IPv4/port (ephemeral port 0 supported) |
| 50 | listen | partial | `AF_UNIX` and `AF_INET` stream listener |
| 51 | getsockname | partial | `AF_UNIX` bound path, `AF_INET` local address/port |
| 52 | getpeername | partial | `AF_UNIX` peer path, `AF_INET` remote address/port |
| 54 | setsockopt | stub | accepts and ignores every option |
| 55 | getsockopt | stub | reports 0 for every option |

### Extended attributes

| nr | name | status | notes |
|----|------|--------|-------|
| 188 | setxattr | stub | quiet ENOTSUP; no extended attributes (cp and install then copy without them) |
| 189 | lsetxattr | stub | quiet ENOTSUP |
| 190 | fsetxattr | stub | quiet ENOTSUP |
| 191 | getxattr | stub | quiet ENOTSUP |
| 192 | lgetxattr | stub | quiet ENOTSUP |
| 193 | fgetxattr | stub | quiet ENOTSUP |

### Thread-local storage, identity, time, misc

| nr | name | status | notes |
|----|------|--------|-------|
| 158 | arch_prctl | full | ARCH_SET_FS sets the per-thread FS base |
| 102 | getuid | full | returns real uid |
| 104 | getgid | full | returns real gid |
| 107 | geteuid | full | returns effective uid |
| 108 | getegid | full | returns effective gid |
| 125 | capget | stub | zeroed capability sets |
| 157 | prctl | stub | returns 0 |
| 229 | clock_getres | full | reports 1 ns resolution |
| 329 | pkey_mprotect | partial | as mprotect; only the default key exists |
| 330 | pkey_alloc | stub | quiet ENOSYS |
| 331 | pkey_free | stub | returns 0 |
| 425 | io_uring_setup | stub | quiet ENOSYS |
| 201 | time | partial | the guest epoch plus host-timer monotonic time (JOTUN_HZ); falls back to the cycle counter when no timer runs |
| 96 | gettimeofday | partial | the guest epoch plus host-timer time (JOTUN_HZ), split into seconds and microseconds; cycle-counter fallback without a timer |
| 98 | getrusage | stub | zeroed counters; no CPU-time accounting (gcc, as query it) |
| 99 | sysinfo | partial | total and free RAM; everything else is zero |
| 228 | clock_gettime | partial | realtime is the guest epoch plus monotonic time (host timer ticks when `JOTUN_HZ` is set, else arch counter scaled by `cntfrq_el0` on arm64 or 1 GHz on x86-64); shares the epoch with file timestamps |
| 63 | uname | full | fixed fields; the machine field is the guest architecture |
| 318 | getrandom | full | ChaCha20 seeded by the host at boot; GRND_NONBLOCK/GRND_RANDOM accepted (never blocks), other flags EINVAL |
| 302 | prlimit64 | partial | reports RLIMIT_NOFILE as the real fd cap (LINUX_NFD), RLIM_INFINITY for other resources; a new limit is ignored |
| 273 | set_robust_list | stub | returns 0 |
| 334 | rseq | stub | returns 0 |

### System V shared memory

| nr | name | status | notes |
|----|------|--------|-------|
| 29 | shmget | full | memory is allocated when the segment is created, so a size that does not fit is `ENOMEM` here; at most 128 segments; `SHM_HUGETLB` and `SHM_NORESERVE` ignored |
| 30 | shmat | full | `SHM_RDONLY`, `SHM_RND`, `SHM_REMAP`, `SHM_EXEC` |
| 31 | shmctl | full | `IPC_*`, `SHM_STAT`, `SHM_STAT_ANY`, `SHM_INFO`; `SHM_LOCK` only sets the mode bit, since nothing swaps |
| 67 | shmdt | full | a removed segment is freed at its last detach |

## Remaining gaps

- **System V IPC:** semaphores (`semget`) and message queues (`msgget`) are not implemented.

- **Networking:** `AF_INET6` and `AF_UNIX` `SOCK_DGRAM` are not implemented (`AF_UNIX` `SOCK_STREAM`, `AF_INET` TCP/UDP, and `sendmsg`/`recvmsg` with `SCM_RIGHTS` are).
- **File modes and links:** Modes and owners are enforced on `open`, `access`,
  `execve` and path search (see `guest-security.md`); a host mount has one owner
  (the initial guest user) and `chown` there returns `EPERM`. `link`/`linkat`
  return `EPERM`; `flock` is implemented, while byte-range `fcntl` locks are absent.
- **Memory:** `fork` shares private pages read-only (COW on write);
  file-backed `MAP_SHARED` (including `memfd_create`) shares live frames
  across processes; `madvise(MADV_DONTNEED)` discards private pages.
- **Job control & SMP:** `SIGTTOU`/`SIGTTIN` background stops are not enforced;
  SMP (`JOTUN_VCPUS > 1`) is enabled for the libOS on macOS/arm64 and on
  Linux/x86-64 (KVM).
- **Out of scope:** `io_uring`, `inotify`/`fanotify`, `keyctl`, `bpf`,
  `ptrace`, namespaces/cgroups, `seccomp`, `userfaultfd`, `perf_event_open`.
