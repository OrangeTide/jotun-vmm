# Guest user isolation and entropy

Status: steps 1-5 (FP state, entropy, arm64 EL0, process checks, file permissions) implemented.

## Goal

A process running as one guest user must not be able to read, change or control
another user's processes and files, except where Unix permissions allow it.
Guest root can do anything inside the guest. The VM stays the boundary between
guest and host, and nothing here weakens it.

This replaces the "single trust domain" rule in `unikernel-design.md` section 3.
A separate guest is still the stronger choice for hostile workloads: users in one
guest share a kernel, and side channels and resource exhaustion are not addressed.

## Where it fails today

| Gap | Effect | Evidence |
|---|---|---|
| arm64 processes run at EL1 with every page accessible | any process can read and write kernel memory and all guest RAM | tested. **Fixed (section 1)** |
| A cooperative task switch does not save all FP registers | a blocking syscall can return with another user's register contents | tested on arm64; x86-64 has the same code shape. **Fixed (section 2)** |
| `getrandom`, `/dev/urandom` and `AT_RANDOM` use a cycle-seeded LCG | output is predictable | tested. **Fixed (section 3)** |
| `/proc/<pid>` has no checks | reads another user's environment, duplicates its pipes and sockets | tested. **Fixed (section 4)** |
| `kill` and `tgkill` have no checks | any user can signal any process | signal 0 tested. **Fixed (section 4)** |
| File modes are not enforced; owners are not stored | any user can read and write any file | from the code. **Fixed (section 5)** |

One layer is already sound. About 35 syscalls given a kernel address were probed.
None accepted it: all that use the pointer returned `EFAULT`, except `execve`,
which ignored a bad argv pointer.

x86-64 already runs processes at CPL 3 with the kernel mapped supervisor-only.

## 1. arm64 processes at EL0 (done)

**Page tables.** User pages get `AP[1]` (EL0 access) and `PXN`. Kernel, physmap,
heap and device mappings stay EL1-only and get `UXN`. What a process may do
with its own pages is a separate step (below).

**Vectors.** The four lower-EL AArch64 vectors, which hang today, take over the
syscall, IRQ, abort and SError entries. The current-EL/SP_EL0 vectors become fatal.
`abort_entry` tells user from kernel faults by `SPSR_EL1.M`, so its test for EL1t
becomes one for EL0t. Permission faults from EL0 become `SIGSEGV`.

**Saved state.** Processes start with EL0t in `SPSR_EL1`. `rt_sigreturn` accepts
only the NZCV flags from the user frame and sets every other bit itself. Today it
keeps the interrupt mask bits, so a program can turn off its own preemption.

**System registers.** Set these explicitly instead of relying on reset values:

- `SCTLR_EL1`: allow EL0 cache maintenance (`UCI`), `CTR_EL0` reads (`UCT`) and
  `DC ZVA` (`DZE`), which JITs and libc's `memset` use; deny interrupt masking
  (`UMA=0`). Clear `SPAN` so every exception into the kernel turns PAN on.
- `CNTKCTL_EL1`: allow EL0 reads of the virtual counter, not the timers.
- ID register reads from EL0 trap and deliver `SIGILL`. `AT_HWCAP` is 0, so libc
  should not attempt them.

These changes depend on each other and land together.

**Kernel access to user memory (done).** Every access goes through the few
instructions in `arch/*_uaccess.S`; a bad address there makes the copy fail and the
syscall return `EFAULT`. Privileged Access Never (SMAP on x86-64) makes any other
kernel access to a user page fatal. On arm64 this was checked with a kernel that wrote
to a user pointer directly: it stopped with a permission fault.

The guarantees are named portably in `kprot.h` (no user access, no user execution,
user protections enforced), and each backend reports which it provides;
`arch_cpu_harden` enables them. The fault policy itself is shared
(`vm_fault.c`): backends only decode their fault registers. Boot logs any
guarantee the cpu lacks, and the `kprot=require` cmdline token refuses to run
without all of them. The `kprot.test` token runs a boot self-test
(`kprobe.c`) that attempts each kernel-side violation — writing text at its
identity address and through the physmap, executing kernel data, loading from
a user page at EL1/ring 0 — and halts if any succeeds. Kernel mappings use the same vocabulary: in a process
address space, kernel text is read-only through the physmap as at its identity
address and kernel data, heap and stacks are non-executable (PXN, NX), split
at the linker's section bounds.

**Page protections (done).** Each address space has a table of mapped ranges and their
protections (`vmrange.c`). A page fault is filled only if the table allows that access,
so unmapped memory faults, text and read-only data cannot be written, and the stack,
heap and data cannot be executed. `mprotect` and `munmap` change the table and the page
entries, `fork` copies both, and the kernel's own copies obey them. An arm64 signal
handler now returns through a small read-execute page instead of code on the stack.

## 2. FP state on task switch (done)

Done: `ctx_switch` saves the full vector state on both architectures, fork,
thread clone and the posix_spawn child start from a copy of the parent's state
(captured live at the syscall and installed in the child's initial frame before
it is queued), and exec enters its image with a zeroed FP state. This fixed the
two correctness bugs: Linux preserves vector registers across syscalls, and
arm64 fork lost them in the child. Tested by `example/linuxfp.c`.

## 3. Entropy (done)

Done as designed: boot block version 10 carries a 32-byte `getentropy` seed; the
host refuses the boot if it cannot get one, and the guest copies the seed before
any process exists, zeroes the field and halts if it is missing
(`guest/libos/random.c`). One ChaCha20 generator serves `getrandom`,
`/dev/random`, `/dev/urandom` and `AT_RANDOM`, rekeying on every request.
Tested by `tools/randtest.c` (host vectors) and `example/linuxrandom.c`. If VM
snapshots are ever added, restore must supply a new seed.

## 4. Processes (done)

`proc_may_access(target)` follows Linux's ptrace read check. It allows access when
the caller is the same process; or has effective uid 0; or its effective uid equals
the target's real, effective and saved uid, likewise for gid, and the target is
dumpable. A process stops being dumpable when its effective uid or gid changes and
becomes dumpable again at exec. This protects a daemon that read a secret as root
and then dropped privileges.

| Entry | Access |
|---|---|
| `environ`, `maps` | checked at open |
| `fd/` | checked when listing, following or opening an entry |
| `exe`, `cwd`, `root` | checked at readlink and when followed |
| `stat`, `status`, `statm`, `comm`, `cmdline` | public, as on Linux |

A refusal is `EACCES`. The check runs in `open_proc`, `proc_resolve_links`
(including interior links), `do_readlink` and `proc_getdents`.
`proc_resolve_links` returns nothing today and needs an error return. `stat`
reports the target's owner, or root if it is not dumpable.

Opening `/proc/<pid>/fd/<n>` for a file must also pass that file's own mode check
for the requested access, so a read-only descriptor cannot be reopened for writing.

Other process changes:

- `kill` and `tgkill` use Linux's uid rule and return `EPERM`; `SIGCONT` is also
  allowed within a session. `tgkill` checks that the thread belongs to the tgid.
- `setpgid` works only on the caller and its children, within the session.
- `setgroups` and `getgroups` store real supplementary groups, up to 32.
- `AT_UID`, `AT_EUID`, `AT_GID` and `AT_EGID` report real values instead of 0.
- Setuid and setgid bits on programs stay ignored, so no exec gains privilege.

## 5. Files (done)

Enforcement is in the guest kernel. The host sees one client and cannot tell guest
users apart. Its own mount policy still applies underneath.

**Where owners come from:**

| Files | Owner |
|---|---|
| RAM overlay | creator's effective uid and gid, stored in `struct ramfile` |
| Bundle | uid and gid from the tree entry |
| Host directory mounts | one owner for the whole mount: the guest's initial user (0:0 when unset or non-numeric) |

9P2000.L already carries uid and gid in `Rgetattr`, and the bundle server sends
the tree entry's values (`host/p9smolvfs.c`). `joci` records the tar entry's owners
in the tree when flattening (a directory replaced by a later layer, and a hard
link, take the new/target entry's owner); that changes the hash of re-imported
images that have non-root owners. Existing bundles keep working with every file
owned by root. `jbundle` still zeroes owners so host-built bundles hash
reproducibly on any machine. `joci` still drops setuid/setgid/sticky mode bits
at import.

A host mount has a single owner because guest owners cannot be stored on the host
without privilege. `chown` there returns `EPERM`. Users who need private files
should keep them off host mounts.

**Checks.** One function, `may_access(file, want)`, applies the owner, group and
other bits, with the usual root override. It is called for:

- search permission on every directory in a path, including symlink targets;
- open, exec, access and truncate;
- write and search on the parent for create, unlink, rename, link and mkdir;
- the sticky bit on delete and rename, with `/tmp` defaulting to 1777;
- connect to a Unix socket path, which needs write permission;
- chmod (owner or root) and chown (root, or the owner changing to its own group).

Access is decided at open; later reads and writes on the descriptor are not checked
again. Copying a bundle file into the overlay keeps its owner and mode.

A descriptor grants only the direction it was opened for: reads, writes,
`ftruncate`, `mmap` and `splice` all check its access mode.

**Cost.** Path search needs the mode of every parent directory. Unchecked, that
doubled a compile on a host mount for a non-root user (165 to 352 ms). `dir_meta`
remembers directory owners and modes for up to a second, which brings it within
measurement noise of root. A change made in the guest takes effect at once; a
`chmod` on the host side of a mount can take that second. Root skips the checks.

**Memory.** Two 32-bit fields on 8192 `ramfile` slots is 64 KiB, and the kernel's
bootstrap heap is nearly full. Move the process and file tables to the demand-grown
heap window first.

## 6. Compatibility

Guests that run only as root should see no change apart from correct random numbers.
Images that start as a non-root user can newly get `EACCES`, mostly where an old
bundle has root-owned files the image meant to be writable. Re-importing the image
fixes that. Enforcement is on by default, with no switch to disable it.

## 7. Tests

- **Isolation:** a uid 1000 program reads and writes the kernel image, boot block,
  heap and physmap; every access must give `SIGSEGV`. Runs on both architectures.
- **Pointers (done):** `example/linuxuptr.c` passes bad addresses to every kind of
  pointer argument and expects `EFAULT` with the process surviving. A bad exit tid
  word is ignored; a bad signal stack or frame gives `SIGSEGV`. The same binary passes
  on Linux.
- **Page protections (done):** `example/linuxmprotect.c` reads, writes and executes
  memory of each protection and checks the fault reported, and that the kernel, `fork`
  and other threads see the same rules. It also passes on Linux.
- **Registers:** all vector registers survive a blocking syscall and a fork, and
  none carries another task's value. A forged signal frame cannot mask interrupts.
- **Entropy:** RFC 8439 vectors on the host; different bytes after fork, exec and
  between boots.
- **Processes and files (done):** `example/linuxsecmatrix.c` is a table of caller,
  operation, target and expected error. The same binary passes on Linux 6.8, so the
  expectations are not our own guess. Its first run failed 18 of 130 cases in the
  guest; the worst was that a read-only descriptor could be written.
- **Regression (done):** `make linux-battery` runs the guest suite as root and as uid
  1000, the three tests above on Linux (docker), and the compile timing. It has run on
  arm64 only.

**x86-64 KVM verification:** `make linux-nested` (see `tools/qemu-nested.sh`)
runs the x86-64 suite without a Linux x86-64 host: it builds an x86-64 Debian
guest in Docker, boots it under QEMU with nested SVM, and runs jotun's KVM
backend inside it. The full suite takes 15-25 minutes (twice emulated), and
the two timing tests (`linuxitimer`, `linuxpreempt`) are unreliable there
because emulated time dilates wall-clock; they need a real KVM host. A nested
run passes the rest, including `linuxel0`'s x86-64 probes of the 9P ring, boot
block, kernel heap and physmap, and `kprot.test`. Still open: confirming
`.github/workflows/ci.yml` executes its KVM step rather than skipping it with
a warning (that needs a push), and the host-built x86-64 boot identity map,
which is read-write until the guest's first CR3 switch.

## 8. Order of work

Each step is useful alone and can be committed separately.

1. FP state on task switch. Done.
2. Entropy. Done.
3. arm64 at EL0. Done.
4. Process checks: `/proc`, signals, groups, auxv. Done.
5. Tables to the heap window; file owners in the overlay, 9P server and `joci`. Done.
6. File mode enforcement. Done.
7. Update `unikernel-design.md`, the README and the syscall table. Done: those
   docs now describe the implemented isolation instead of the old single trust
   domain.
