# TODO

## Self-containment: no references to paths outside this project

Constraint: nothing in this project may refer to directories on the filesystem
outside the project root, and the build must not depend on any external
checkout. Upstream projects are named, never cited by a filesystem path.

- [x] Vendor the smolvfs dependency into the tree under `third_party/smolvfs/`
      and change the Makefile to build those in-tree sources. The external
      home-directory checkout dependency is removed. Vendored the CAS read path
      the host compiles (cas, cas-tree, cas-pack, cas-codec) plus the sources
      castool needs for the `bundle` target (cas-gc, cas-sign, cas-topic,
      castool, version.h), all built in-tree. The ref-signing crypto backend
      (monocypher) is still to be vendored when M8 lands.
- [x] Remove external home-directory path references from tracked files: the
      Makefile dependency variable, and the "Sources" citations in
      `doc/roadmap.md` and `doc/unikernel-design.md`. Upstream projects are now
      named without a filesystem path.
- [x] Rewrite the entire git history to remove these external path references
      from historical file contents (and one commit message), so none remain in
      any commit. Done with git filter-repo over a replacement map; every commit
      hash changed. A pre-rewrite backup was kept outside the repo. Verified: no
      external home-directory path token remains in any blob or message.

Self-containment is complete. Relates to M8: the pull client vendors the
remaining smolvfs sources (sign path, monocypher, and miniz for compressed
depots) in-tree the same way.

## M16: Linux binary compatibility

Scoped 2026-10-07 as a research milestone, then became the project's main line
of work and went far past this original plan. The milestone ladder below was
framed around static musl binaries climbing toward a Go runtime. The work
instead went the dynamic-glibc direction and kept going: the guest now runs
unmodified dynamic glibc binaries and builds and runs real projects (Node.js,
Redis, a Linux 6.12 kernel, an Alpine busybox userland). The "Dynamic Linux +
Node build" section below is the live record; the ladder here is kept for its
design rationale, with each rung annotated for where it actually landed. The
original question: can the libOS run unmodified static Linux binaries, so a
session guest is any `CGO_ENABLED=0` Go program or any statically linked musl
program rather than something compiled against our own `jlibc`? This turns the
libOS into a small binary-compatible kernel, the pattern Hermitux, OSv, and
Unikraft's syscall-shim already demonstrate. It is attractive here because the
guest already is a single-address-space kernel with the subsystems such a layer
sits on: an ELF loader, a scheduler with threads and a context-switch and
interrupt path, a 9P-backed VFS, a net stack, memory management, timers, and a
console. The missing piece is the Linux ABI veneer: let a foreign binary issue
real syscalls and service them from those subsystems.

Design decisions settled in discussion:

- Ring-0 collapse, not a user/kernel split. The binary runs in the same ring as
  the libOS, with `SYSCALL` trapped through `LSTAR` (x86-64) or `SVC` routed
  through the exception vector (arm64). The VM (KVM/HVF) is already the security
  boundary and the guest is one trust domain, so intra-guest memory protection
  is not needed for host safety. A ring-3 split stays possible later if we ever
  want to protect the libOS from a buggy app, at the cost of a user GDT/TSS,
  `SYSCALL`/`SYSRET` stacks, user page bits, and argument copy-in and copy-out.
- Static binaries only. A fully static binary needs no dynamic linker. The moment
  a program wants `dlopen` or NSS it needs `ld.so`, which is a far larger project
  and out of scope.
- Dual ABI. Keep the native `jlibc` program type and add a second "Linux static
  ELF" type, selected by the manifest or the ELF OS/ABI field. The two share one
  syscall-dispatch layer.
- The dispatch table forwards into existing subsystems: `read`/`write`/`openat`/
  `close`/`fstat`/`lseek` to the 9P VFS; `mmap`/`munmap`/`mprotect`/`madvise`/
  `brk` to `mem.c`; `socket`/`connect`/`bind`/`sendto`/`epoll_*` to the net stack
  and vswitch; `clone`/`futex`/`set_tid_address` to the scheduler and threads;
  `clock_gettime`/`nanosleep` to the timer; `arch_prctl(ARCH_SET_FS)` or
  `TPIDR_EL0` to TLS; `getrandom`, `exit_group`, `ioctl(TCGETS)`,
  `rt_sigaction`/`sigaltstack` as small or near-no-op stubs at first.

Non-goals: dynamic linking and `ld.so`; glibc static binaries (NSS, dlopen, TLS
quirks); CGO; `fork`+`exec` of external programs; full syscall coverage at
gVisor scale. The target is the common static core, not every Linux feature.

Milestones, smallest first, each with its own acceptance test:

- [x] M16.1 (bringup): a Linux static-ELF loader and the syscall entry path. Load
      `PT_LOAD` segments and build the initial stack with `argc`/`argv`/`envp`
      and the auxv (`AT_PAGESZ`, `AT_RANDOM`). Trap `SYSCALL` into a dispatch
      table. Implement the startup syscalls a thin libc needs. Done: a
      `musl-gcc -no-pie -static` hello reaches `exit_group(0)` and prints to the
      console. See `doc/linux-compat-bringup.md`, `guest/libos/linuxelf.c`,
      `guest/libos/arch/x86_64_linuxsys.S`, and `make linux-example`. The one host
      change needed was advertising the SYSCALL CPUID feature (`KVM_SET_CPUID2`
      in `host/vmm_kvm.c`), without which KVM refuses the `EFER.SCE` write. This
      is a bringup, x86-64 only; before M16.2, add a `#GP`/`#PF` diagnostic
      handler (a bad guest instruction currently triple-faults silently).
- [x] M16.2: broaden the VFS and process syscalls. Done and far exceeded: the
      guest now serves 100-plus syscalls over a VFS that spans the read-only 9P
      bundle, a directory-aware writable overlay, read-write host mounts, a
      synthetic `/dev` and `/proc`, pipes, epoll, and AF_UNIX sockets, with
      `clone`/`execve`/`statx` all in (see the sections below). The note below is
      the original musl-only bringup record. Done for musl: a
      file-descriptor table over the read-only 9P bundle with
      openat/open/close/read/lseek/stat family/fstat/getdents64, dup/dup2/dup3,
      in-memory pipe/pipe2, and the process/startup syscalls mprotect/
      clock_gettime/getrandom/prlimit64/getuid family/prctl; plus a
      CPU-exception diagnostic handler and a register-ABI fix in the SYSCALL
      trampoline. Committed musl tests cover it (example/linuxcat.c, linuxls.c,
      linuxpipe.c, linuxmem.c; see doc/linux-compat-bringup.md). The glibc static
      busybox (manual probe, not committed) now runs to exit_group and prints
      its full banner with zero unhandled syscalls. argv delivery is in (a
      glibc busybox applet runs: `bin busybox echo hello world` prints it), and
      a writable in-memory ramfs overlays the read-only bundle for files a
      program creates or writes (example/linuxargs.c, linuxwrite.c). Remaining
      for busybox applets proper: statx for `ls`, and clone/execve for shell
      pipelines (M16.4+). The committed acceptance is the musl tests.
- [~] M16.3: static-PIE self-relocation. The loader biases an `ET_DYN` image
      and the full dynamic path (with `ld.so`) runs, so a static-PIE binary
      (`ET_DYN`, no interpreter, self-relocating in its own `_start`) is
      unblocked: nothing in the loader stops it, and demand-paged `mmap` and the
      3.5 GiB window are in place. Not separately verified by a committed test,
      since the dynamic (`PT_INTERP`) path carried the weight instead. Low
      priority; add an Alpine static-PIE test if a need appears.
- [x] M16.4: threads. `clone` (address-space-sharing task), `futex`, and
      `set_tid_address` are in and map onto the scheduler; `fork`, `posix_spawn`,
      and 1:1 pthreads all run (example/linuxthread.c, linuxcowthr.c). The CLONE
      argument-order (`CLONE_BACKWARDS`) gotcha is handled per arch.
- [x] M16.5: the Go runtime. Verified 2026-12-25 on x86-64: a
      `CGO_ENABLED=0 go build` hello world runs in-guest and prints cleanly
      (exit 0), and a non-trivial program (8 goroutines, 16k heap allocations,
      channels, an explicit `runtime.GC()`) runs correctly too. It ran even with
      the preemption timer on (`JOTUN_HZ=100`), better than the original
      `GODEBUG=asyncpreemptoff=1` acceptance. The old blocker, Go's large lazily
      committed sparse `mmap` reservations, is gone now that real demand-paged
      `mmap` and a multi-GiB window exist; TLS, `AT_RANDOM`, and `futex` at scale
      came from the dynamic-binary work. The reproducible test is
      `example/gohello.go` via `make linux-go`, kept out of `linux-smoke` so the
      common path needs no `go` toolchain (it cross-builds for the guest arch and
      skips cleanly when `go` is absent). The Go runtime presents as
      `GOMAXPROCS=1` (the guest shows one CPU to the process). Verified on
      aarch64 too, 2026-12-26, under QEMU TCG (no native arm64 hardware at the
      time; see the hardware note in the ASID section): `make linux-nested-arm64` with
      `NESTED_GO=1` (`tools/qemu-nested-arm64.sh`) runs the full smoke suite and
      the Go test in a nested arm64 guest (qemu-system-aarch64 with EL2, Linux
      KVM, jotun-KVM inside), reporting SMOKE 61/0 and GO ok. Verified again on
      native arm64 KVM, 2026-12-30, on a Raspberry Pi 500 (Cortex-A76, KVM/VHE):
      `make linux-go` prints `go: ok` and exits clean, no QEMU in the loop. The
      runner needs a
      networked host with an arm64 binfmt handler, both of which this environment
      has once the binfmt is registered. Bringing it up surfaced two fixes: Go
      links arm64 binaries at a 0x10000 text base below the user-window floor, so
      the runner and `linux-go` pass `-ldflags='-T=0x410000 -R=0x1000'` to lift
      the image and keep a readable file layout (`-buildmode=pie` is a dynamic
      PIE needing ld-linux, not usable here); and the aarch64 smoke exposed a
      thread-tid-collision bug that crashed `linuxthread` under nested scheduling
      (first thread took tid 1 like its main thread, tripping musl's `__tl_lock`
      recursion check), now fixed by drawing tids from the pid counter.
- [~] M16.6: the network poller. Nonblocking sockets and `epoll` are done
      (example/linuxepoll.c), AF_UNIX stream sockets are done
      (example/linuxusock.c), and the Plan 9 net service (M14) does name
      service, listen/accept, inter-guest links, and inter-guest UDP. The
      specific acceptance, a TCP echo server reachable through the name service,
      is covered by the inter-guest path and example/linuxinet.c. A Go server
      specifically waits on M16.5.
- [~] M16.7 (stretch): asynchronous preemption. Preemption itself is done and
      default-on both arches (in-kernel APIC / vGIC; see the preemption work),
      and caught-signal delivery through the syscall boundary and CPU faults is
      done (signal stages A-F). What is not done is the Go-specific `SIGURG` +
      `sigaltstack` async-preempt path, which is only needed once a Go runtime
      (M16.5) runs.

Open questions and risks (largely resolved): `mmap` now does demand-paged lazy
commit on fault; `futex` and `clone` carried real workloads (Node, the kernel
build); both syscall ABIs and TLS mechanisms are implemented and tested on all
three configs; `epoll` is in. The one still-open piece is the Go runtime (M16.5)
and its async-preempt stretch (M16.7); everything else on this ladder landed.

## Dynamic Linux + Node build: open gaps and bugs

The milestone drifted well past the static-only scope above: the guest now runs
unmodified dynamic glibc binaries, and the live goal (2026-11-08) was building a
complex project, a NodeJS v26.13.0 checkout at `REF/node`. That is DONE
(2026-11-11): the full Node.js builds end to end in-guest on the host toolchain,
`make` exits 0, and the 103 MB `out/Release/node` runs (reports v26.13.0 and
executes JavaScript). 3745 objects, from a V8 translation unit that needs
2.36 GiB through to node running itself to build its startup snapshot. Getting
from Stage C (127 objects) to a finished binary took: 9p deep-path Twalk chunking
(f8bdc46), `pwrite64` (681563f), raising RAM and the user window 2->3.5 GiB for
V8's `pipeline.cc` (2d55f82), `FUTEX_WAIT_BITSET` + `pkey` so V8's `mksnapshot`
runs in-guest (833b522), and `eventfd2` + `capget`/`clock_getres` so node's
`node_mksnapshot` runs in-guest (f2bad85). The manifest, build environment, the
gcc/python gotchas, and this whole push are written up in doc/dynamic-binaries.md
("Compiling Node (Stage C)" and "Pushing the Node build through V8"). The items
below are the gaps and bugs that surfaced getting there.

Fixed on the way to Stage B (for the record):

- [x] Overlay symlinks. `symlink`/`symlinkat` create an overlay entry (a
      ramfile flagged `is_link` whose data holds the target, stored verbatim),
      `readlink`/`readlinkat` return it, `lstat` reports `S_IFLNK`. Hard links
      stay `EPERM`. Unblocked Node's `make_bin_override` (`os.symlink`).
      Commit b82c21c.
- [x] `p9_node.handle` was 65 bytes, sized for the CAS backend's 64-hex hash,
      but the host-dir backend stores a path relative to the mount root there,
      so `hd_walk` refused any host-mount file whose relative path reached 64
      bytes. Deep trees (Node reaches 175) returned `ENOENT` on `stat`/`open`
      while `readdir` still listed them and sibling directories walked fine.
      Raised to `P9_HANDLE_MAX` (1024) and widened the matching buffers.
      Commit b618b91.

Open gaps and bugs, Stage C and general correctness:

- [x] Leaf-symlink following on `open`/`execve`/`stat`/`statx`. `follow_link_key`
      rewrites a resolved key when its final component is an overlay symlink
      (absolute target from the root, relative target from the link's parent,
      chained up to a depth limit). Wired into `do_open` (unless `O_NOFOLLOW`),
      `do_execve`, stat, and statx; `lstat`/statx-`NOFOLLOW` report `S_IFLNK`;
      readlink/symlink/unlink stay nofollow. Verified: `out/tools/bin/python`
      (the link configure points at the interpreter) now execs through to
      `Python 3.12.3`. Commit 84929ee.
- [x] Synthetic `/dev`. The guest now serves `/dev` entirely in-guest (no host
      round trip, so it works on a non-Linux host): `null`, `zero`, `full`
      (`ENOSPC` on write), `random`, `urandom`, `tty`, `console`, and
      `stdin`/`stdout`/`stderr`. A device opens to a character-device fd with
      read/write computed by kind, caught before the overlay so a redirect
      `>/dev/null` reaches the device instead of creating an overlay file.
      `stat` reports `S_IFCHR`; `/dev` lists its nodes and shows up in a root
      listing. `/dev/fd/N` and the `stdin`/`stdout`/`stderr` aliases now resolve
      to `/proc/self/fd`, so opening one reopens the process's real fd 0/1/2
      (a redirect, a pipe end, a file) rather than a dead synthetic node; `/dev`
      lists them as symlinks and `lstat` reports `S_IFLNK`. `stat`/`statx`/`fstat`
      report each node's real major/minor device number (1:3 for `null` and so
      on) instead of 0:0. Proof: example/linuxdev.c. Still missing: `ptmx`/`pts`
      (pseudoterminals) for an interactive job-control shell.
- [x] Overlay large-file cap raised to 128 MiB (was 4 MiB), with the table at
      8192 entries (was 1024). Build outputs land on a writable host mount, not
      the overlay, so the cap now bounds only scratch and generated sources. See
      the "Scaling to a full build" section below.
- [x] `utimensat` (280/88) implemented, and `unlink`/`rmdir` route a writable
      host-mount path to a 9P `Tremove` instead of returning `EROFS`. gyp's
      compile rule writes an object, `touch`es its `.d.raw` dependency file, then
      removes it; both steps needed these. The same remove fix clears the ICU
      cleanup `unlinkat` that `--with-intl` hit. Commit 2619203.
- [x] `epoll` implemented over the poll readiness model (commit 8d5a7c9).
      `epoll_create1`/`epoll_create`/`epoll_ctl`/`epoll_wait`/`epoll_pwait` serve
      a refcounted per-epoll interest list that `epoll_wait` scans with the same
      `poll_ready` + cooperative rescan-and-yield loop as `poll`. Level-triggered
      (EPOLLET accepted as level), EPOLLONESHOT honored, EPOLLHUP on a closed
      watched fd; `struct epoll_event` packed on x86-64, aligned on aarch64. The
      Node configure no longer logs an unhandled syscall 291. New linuxepoll test;
      linux-smoke 27/27 on x86 and arm64 KVM. Still useful for the M16.6 poller.
- [x] `/usr/bin/which` fails in the guest with "cannot execute: required file
      not found". Pinned down and not a resolver bug. `which` on Debian is a
      `#!/bin/sh` script; a shell prints that exact message when `execve` of a
      script returns `ENOENT` because the interpreter named on the `#!` line is
      absent. The guest does the right thing: `may_exec` on a missing
      interpreter returns `ENOENT`, which is what the shell renders. So `which`
      fails only on an image that carries no `/bin/sh`, which is consistent with
      the settled policy that the shell comes from the image, not the VMM. A new
      self-contained test, example/linuxshebang.c, checks all three `#!` paths:
      a present interpreter runs, a missing one is `ENOENT`, and a `#!` line with
      no interpreter is `ENOEXEC`.
- [x] Live-process / task ceiling under `make -j`. `LINUX_NPROC` is now 256
      (was 48) and `TASK_MAX` 320 (was 64), raised together so a parallel make
      no longer hits `fork: Cannot allocate memory` early. The procs/shareds
      tables are kmalloc'd from the growable heap (a slot's ~15 KiB lshared is
      the dominant cost); the `.bss` arrays that scale with these caps are small
      per entry, so the kernel image stays well under the 4 MiB VM_USER_LO floor.
      TASK_MAX stays above LINUX_NPROC (every Linux thread runs on a libOS task).
      linuxforkmax reaches its 200-live self-cap on all three configs (was ~62).
- [x] `mount bin host:/bin` was a manual run-config requirement: Node's gyp
      shells out to `/bin/sh` (python `subprocess` with `shell=True`), and the
      guest has no `/bin` unless the manifest mounts it. Resolved by decision,
      not code: the guest userland, including `/bin/sh`, comes from the image,
      not the VMM. jotun does not bundle or embed a default shell. A
      self-contained image carries its own shell (ash, dash, busybox sh, or
      bash), the way Alpine already boots in-guest with busybox sh. A host
      `/bin` mount is a narrow linux-on-linux-same-libc dev convenience, not a
      deployment model: it is meaningless on a macOS host and breaks when the
      host libc differs from the guest's.
### Scaling to a full build (the point of the sandbox)

Building and cross-compiling is the core purpose: a jotun sandbox is
OS-agnostic but runs native-arch Linux binaries (Linux/x86-64 on an x86-64
host, Linux/aarch64 on an aarch64 host), so the host's own toolchain compiles
inside it. A real target like V8 is the goal, not a thing to declare out of
scope. The guest is just undersized today; these are the expansions that make a
large build work. Roughly in dependency order:

- [x] Raise guest RAM into the multi-GiB range, and scale the frame pool and the
      user address-space window with it. Done: RAM and the window went 256 MiB ->
      2 GiB -> 3.5 GiB (commits 759f51b, 2d55f82). V8's heaviest `cc1plus`
      translation unit (`pipeline.cc`) needs a measured 2.36 GiB and now compiles;
      the full node binary (103 MB) links. 3.5 GiB is the largest contiguous RAM
      that keeps the device MMIO band below the x86 IOAPIC/APIC hole at
      0xfec00000 without splitting it; going past ~3.9 GiB needs that split (a
      later step). The per-process page tables now span four top-level slots on
      both arches; see the per-arch vmspace headers and doc/dynamic-binaries.md.
- [x] A WRITABLE host-backed mount. A build's output tree (`out/`, object files,
      archives, the linked binary) now lands on the host filesystem instead of
      guest RAM. This was the key architectural piece: it removes the in-RAM
      overlay as the ceiling for build artifacts (a V8 build writes gigabytes),
      keeps guest RAM for process memory, and persists the result on the host.
      `p9hostdir` takes a `writable` flag and serves write/create/truncate/
      remove (mkdir via create with `P9_DMDIR`), under the same realpath
      confinement it already enforced. A manifest marks a host mount writable
      with a trailing `rw` token (`mount out host:/path rw`); the host
      advertises each writable mount's guest prefix in the boot block, and the
      guest routes a create or write under that prefix to 9P instead of the
      in-RAM overlay (`under_rw_mount`/`is9w` in linuxelf.c). Commit 0362fbd.
      Verified end to end: a guest write to `/out/proof.txt` lands on the host
      directory with the right contents.
- [x] Scale the in-RAM overlay caps. `RAMFS_FILE_MAX` is now 128 MiB (was 4 MiB)
      and `RAMFS_MAX` 8192 entries (was 1024). The buffers are `kmalloc`'d on
      demand from the growable kernel heap, so the real ceiling is guest RAM, not
      these numbers; the table cap stays below 0x10000 so overlay inodes
      (0x10000+index) never collide with the pipe range (0x20000). The strategy
      is to lean on a writable host mount for anything big (build output trees,
      and `/tmp` via `mount tmp host:/tmp/<dir> rw`), keeping the overlay for
      scratch and generated sources. Validated 26/26 linux-smoke on all three.
- [x] Raise the process and task caps for `make -j`. Done: `LINUX_NPROC` is 256
      and `TASK_MAX` 320 (see the live-process ceiling item above), and the
      `shareds`/`procs` tables are `kmalloc`'d, so the cap costs memory only as
      slots fill. The remaining idea, making the cap configurable per run rather
      than a fixed constant, is declined for now: `LINUX_NPROC` is also a
      compile-time bound on static arrays (`fwaiters[LINUX_NPROC * 2]` in
      linuxelf.c, `net_waiting[TASK_MAX]` in net.c) and on several hot scan
      loops, so making it dynamic is a cross-file refactor out of proportion to
      the benefit at 256/320. Raise the constant if a workload needs more.
- [ ] Cross-compilation note, not a blocker: producing aarch64 output on an
      x86-64 host is just running a cross-toolchain, which the sandbox already
      runs as ordinary native-arch binaries, so it needs no guest change. A
      native aarch64 guest on an aarch64 host covers the other direction. That
      path is now exercised locally (2026-12-30, Raspberry Pi 500, Cortex-A76,
      native KVM): `make linux-smoke` passes 62/62 and `make linux-go` runs
      clean, no QEMU in the loop. What scales a build is the memory and I/O work
      above, not the target arch.

## arm64 ASID space: exhaustion fix and 16-bit widening

The arm64 backend tags each process address space with an 8-bit ASID and
reloads TTBR0 on a context switch with no TLB flush, relying on the ASID to
keep each space's not-global user entries distinct. Only 255 ASIDs are usable
(0 is the kernel and boot map), but `LINUX_NPROC` is 256, so a heavy parallel
build that reaches 256 live address spaces exhausted the pool. `vmspace_new`
did not notice: `asid_alloc` returned 0 and the new space ran with ASID 0,
aliasing the kernel map and every other exhausted space in the TLB, and one
process read another's memory. This is the likely cause of the long-build cc1
heap corruption on the Pi 4.

Hardware note (2026-12-25, updated 2026-12-26 and 2026-12-30): a native arm64
KVM box is back, a Raspberry Pi 500 (Cortex-A76, KVM/VHE). It is not the machine
this bug needs: the A76 reports 16-bit ASIDs and runs a 16 KiB page granule, so
jotun takes the widened 16-bit path and the pool never exhausts at
`LINUX_NPROC`, exactly as under QEMU. It does give real-silicon coverage the
emulator could not (see the 16-bit item below). The machine that could reproduce
the corruption is still gone: pumpkin (the Cortex-A72 / 4 KiB-granule KVM box,
8-bit ASIDs, the only machine that could reproduce this bug) was taken out of
service, and the Apple/HVF Mac is unavailable too. Both the A76 box and QEMU
report `asid: 16-bit (65535 usable)`, which is the decisive reason neither can
reproduce the exhaustion bug: with 65535 usable ASIDs and `LINUX_NPROC` 256 the
pool is never exhausted, so `asid_alloc` never falls back to 0 and the aliasing
precondition cannot arise. (QEMU under `-cpu max` reports the same width; even
forced to 8 bits, TCG models the MMU in software and flushes conservatively, so
it would still be unlikely to exhibit the hardware TLB aliasing.) Treat both as
functional coverage (does the guest boot and run), not as validation of the
exhaustion fix. The A76 is a step up from QEMU all the same: it is real silicon
with a real TLB and real KVM, where QEMU was a software-modelled MMU. Two
consequences: the exhaustion guard below is the standing fix (it prevents the
corruption on any width); and the 16-bit widening path has now been built and
functionally validated first under QEMU (2026-12-26, commit 89e1e5a) and then on
native A76 KVM (2026-12-30), even though confirming it cures the 8-bit corruption
still needs an 8-bit, 4 KiB-granule arm64 KVM machine. Rolling generations, whose
whole point is the 8-bit-only part, stay deferred until such hardware returns.

- [x] Refuse a new address space when ASIDs are exhausted, rather than running
      with ASID 0. `vmspace_new` frees the half-built tables and returns 0,
      which `fork` and `execve` already report as `ENOMEM` (execve keeps the old
      image). This converts silent corruption into a clean, recoverable failure,
      and caps concurrency at 255 on an 8-bit CPU. Done in arm64_vmspace.c.
- [x] Boot probe for the ASID width. `arch_asid_bits()` reads
      `ID_AA64MMFR0_EL1.ASIDBits` and cpu 0 prints `asid: <n>-bit (<m> usable)`
      right after the `kprot:` line. x86-64 uses no ASIDs (every CR3 write
      flushes) and reports 0, so the line is suppressed there. The probe now
      reads back under QEMU `-cpu max` as `asid: 16-bit (65535 usable)`. A read
      on a real Cortex-A72 (expected 8-bit) still needs 4 KiB-granule hardware,
      which is gone (see the hardware note above).
- [~] (Done and functionally validated under QEMU, 2026-12-26, then on native
      A76 KVM, 2026-12-30; curing the 8-bit corruption still needs an 8-bit,
      4 KiB-granule machine) Widen to 16-bit ASIDs where
      the CPU supports them (65535 usable), so the concurrency ceiling leaves
      `LINUX_NPROC` range. The handle already carried the ASID in the TTBR0 ASID
      position and `g_addr` already excludes bits [63:48], so `tbl()`, the handle
      build, the TLBI operands, and the switch path were already width-agnostic.
      Done in arm64_vmspace.c (commit 89e1e5a):
      - `geom_detect` reads `ID_AA64MMFR0_EL1.ASIDBits` (0b0010 means 16-bit) and
        sets `g_asid_bits` and `g_asid_max`.
      - `TCR_EL1.AS` (bit 36) is set in `g_tcr` for a 16-bit part, so the ASID
        field is [63:48]; it is written in `arch_mmu_init` as before.
      - `asid_used` is now a bitmap sized to `g_asid_max` (65536 bits is 8 KiB),
        `kmalloc`'d at boot by `asid_init` (called from `kheap_init` before the
        first `vmspace_new`) rather than a static `.bss` array.
      - `asid_alloc` scans one pass from a rotating next-ASID cursor, so a fork or
        execve stays O(1) instead of rescanning up to 65535 bits. The bitmap stays
        the source of truth.
      - The 8-bit masks are widened: `asid_free` takes `(as >> 48) & 0xFFFF`, and
        the "255 usable"/"bits [55:48]" comments are now width-aware.
      Fallback: an 8-bit-only CPU leaves `TCR.AS` clear and keeps the earlier
      behavior plus the exhaustion guard, so there is no regression. No host
      change: ASID, TCR, TTBR0, and TLBI are all managed by the guest at EL1.
      Verification has two tiers. Functional coverage is DONE, now on real
      silicon: on a Raspberry Pi 500 (Cortex-A76, native KVM/VHE, 16 KiB granule),
      2026-12-30, the boot probe reads back `asid: 16-bit (65535 usable)`, so the
      widened path is the one taken, and `make linux-smoke` passes 62/62 with
      `make linux-go` clean, no QEMU in the loop. The earlier QEMU `-cpu max` run
      (`make linux-nested-arm64`, SMOKE 61/0, GO ok, 2026-12-26) agrees. This is
      the first native-hardware exercise of the widened path, with a real TLB and
      real TTBR0/ASID tagging rather than QEMU's software-modelled MMU, and a
      `linuxchurn` fork/frame-reuse stress (8 workers, 120 rounds) ran clean.
      Still OPEN: confirming the fix cures the corruption wants an 8-bit,
      4 KiB-granule CPU, which the A76 is not. Once such hardware exists again it
      wants linux-smoke on both a Cortex-A72-class KVM target and an Apple/HVF
      target, then a workload with more than 255 concurrent processes that
      previously corrupted (or hit `ENOMEM` after the guard) running clean. If
      that CPU reports 8-bit, this fix is inert there and rolling ASID generations
      are the alternative, scoped next.
- [ ] Rolling ASID generations: recycle a small ASID pool across many address
      spaces using a generation counter, flushing the whole TLB when the pool
      wraps. This is the model Linux uses in `arch/arm64/mm/context.c`. Unlike
      16-bit widening it works on any arm64 part, including an 8-bit-only A72,
      and it removes the hard live-space ceiling the bitmap imposes today (255
      on an 8-bit CPU). The catch is that an ASID is no longer a stable property
      of a space, which forces a change to how the handle carries it.

      Today `vmspace_new` bakes the ASID into the handle once (`root |
      (asid << 48)`), it never changes, and `vmspace_switch` writes that handle
      straight to TTBR0 with no lock and no flush. Under rolling generations a
      space's ASID can be reclaimed and reassigned over its life, so it cannot
      be a fixed field of the handle. The scoped changes, all in
      arm64_vmspace.c unless noted:
      - Decouple the handle from the ASID. The value callers store and pass to
        `vmspace_switch` becomes the bare table root (ASID bits zero); the ASID
        layer owns assignment. `vmspace_switch` builds the live TTBR0 value as
        `root | (asid << 48)` from the current assignment, not from the handle.
      - Per-space context record `ctx = (generation << asid_bits) | asid`, keyed
        by root PA, in a fixed table sized to `TASK_MAX` and `kmalloc`'d at init
        (the same kernel-heap pattern that moved big tables off `.bss`).
        `vmspace_new` inserts an entry stamped stale; `vmspace_destroy` removes
        it.
      - A global 64-bit `asid_generation` and the existing usable-ASID bitmap,
        now reused each generation rather than being a lifetime allocator.
      - Rewrite the switch as Linux's `check_and_switch_context`, trimmed: on the
        fast path, if the space's `ctx` generation equals the live generation its
        ASID is still valid, so write TTBR0 and return with no lock and no flush.
        On the slow path (stale `ctx`) take the mm lock and assign a free ASID in
        the current generation; if the pool is full, roll over (bump the
        generation, clear the bitmap, `tlbi vmalle1is`, invalidate the branch
        predictor where required), then allocate and record the new `ctx`.
      - SMP reservation, the bulk of the work and the main correctness risk. The
        guest is SMP-capable (per-cpu state and a cross-cpu run queue in task.c),
        so switches run concurrently and a rollover on one cpu must not reclaim an
        ASID a space is running under on another. This needs Linux's per-cpu
        active-asid and reserved-asid machinery: each cpu publishes the ASID it is
        currently on, and a rollover carries those into the new generation as
        reserved so an in-flight space keeps its tag. Do not assume a single
        vCPU; a Linux guest can boot SMP (`task_ncpu`).
      - Keep the targeted `tlbi aside1is` in the free path for prompt reuse
        within a generation; the rollover flush covers correctness across
        generations.

      Tradeoffs against 16-bit widening: rolling generations works everywhere and
      drops the fixed ceiling, at the cost of a full TLB flush on each rollover (a
      periodic hit under heavy process churn) and the per-cpu reservation
      complexity. 16-bit widening is far simpler (mask and size edits, no handle
      change, no reservation) but only helps where the CPU reports 16-bit and
      keeps a fixed, if large, ceiling. The two compose: rolling generations over
      a 16-bit pool rolls over very rarely. Order of preference: do 16-bit first
      if the boot probe shows the CPU supports it; build rolling generations only
      if that CPU is 8-bit-only, or later to remove the ceiling on every part.
      Both are blocked on hardware (see the hardware note above): acceptance
      wants linux-smoke on a 4 KiB-granule KVM target and an Apple/HVF target, a
      workload with more than 255 concurrent processes (which previously
      corrupted or hit `ENOMEM`) running clean, and the fast-path switch staying
      lock-free (confirm the common case takes no mm lock).

## riscv64 guest backend (prospective port)

Scoped 2026-12-25; the guest backend cross-compiles and fully links 2026-12-26
(the host side and a runner are the remaining arcs). jotun runs x86-64 and arm64
guests; a third
architecture, riscv64, would let it run unmodified Linux/riscv64 binaries. There
is no riscv64 hardware here, so this runs under QEMU (and under QEMU's KVM-at-EL-
equivalent for the guest hypervisor), the same emulation-only story as aarch64
now has. The work is comparable in size to the arm64 port. The shared guest code
is already arch-clean (the arch-specific logic lives in `guest/libos/arch/*`,
with only a handful of `__aarch64__`/`__x86_64__` conditionals in `linuxelf.c`,
`task.c`, and the headers), so most of the port is a new
`guest/libos/arch/riscv64*` set plus small shared-code additions.

Central design decision, settled before coding: the privilege model. x86-64 and
arm64 use jotun's ring-0 collapse (user code runs at the kernel's privilege:
ring 0 on x86, EL1t vs EL1h on arm64, distinguished by the stack-pointer select).
riscv has no EL1t/EL1h analog, and `ecall` from U-mode traps to S-mode by the
architecture, so the natural riscv64 shape is a real S-mode-kernel / U-mode-user
split rather than a collapse. That is a divergence from the other two backends
and the first thing to pin down, since it shapes the trap entry, `sstatus.SPP`
handling, and user-memory access. (A collapse that runs user code in S-mode is
possible but fights the `ecall` model.) This is the model the backend below
implements: the libOS runs in S-mode, the Linux process in U-mode, and every
`ecall` or fault vectors through `stvec`.

Decisions taken during the first cut, where the plan left a choice:
- Per-cpu / TLS registers. RISC-V has only `tp` plus `sscratch`, where arm64 has
  two banked thread-pointer registers. `tp` holds the kernel per-cpu base (the
  standard RISC-V kernel convention) and `sscratch` is the trap swap slot: it
  carries the per-cpu base while U-mode runs and 0 while the kernel runs, so the
  vector tells a user trap from a kernel one and recovers a scratch register. The
  user TLS rides in the trapframe and is reloaded into `tp` on the way back to
  user, so `arch_load_tls` is a no-op. `percpu->scratch` (offset 16, already in
  struct percpu) is the one-word entry scratch.
- ASIDs. Not used in the first cut: `vmspace_switch` does a full `sfence.vma`,
  the way x86 reloads CR3, and `arch_asid_bits` reports 0. Per-`satp.ASID`
  tagging (and the same exhaustion question as arm64) is a later optimization.
- Float ABI. The kernel builds integer-only as `rv64imac`/`lp64`
  (no `-mgeneral-regs-only` on RISC-V); the one FP unit (`fmtfloat`) builds
  `rv64gc` but keeps the `lp64` ABI, since the linker refuses to mix float ABIs.

Components, mirroring the arm64 backend (all cross-compile and link; none is
exercised at runtime yet):

- [x] `guest/libos/arch/riscv64_boot.S`: the host sets `sp` and `a0` = hart id,
      so the stub just calls `kmain`. Paging is turned on later in `arch_mmu_init`
      (riscv64_vmspace.c), not here.
- [x] `guest/libos/arch/riscv64.c`: the arch seam (MMIO console/halt on the
      device band, `fence.i` icache sync, `stvec` install, FPU via `sstatus.FS`,
      SUM-clear harden, `sstatus.SIE` irq save/restore, per-cpu in `tp`,
      `cpu_relax` pause hint, the fault reporter, and the preemption timer:
      `arch_apic_init` arms the Sstc `stimecmp` CSR and enables `sie.STIE`, and
      `riscv_timer_ack` rearms it each tick). `arch_asid_bits` returns 0 (see
      above).
- [x] `guest/libos/arch/riscv64_ctx.S`: context switch saving `ra`, `s0-s11` and
      the full `f0-f31`/`fcsr` state, plus the `arch_fpstate_*` helpers.
- [x] `guest/libos/arch/riscv64_linuxsys.S`: the `stvec` trap vector, the ecall
      syscall path (dispatch, advance `sepc` past the 4-byte ecall), the user and
      kernel fault paths (demand-map / uaccess-fixup / report), and
      `linux_jump`/`linux_resume`. The rt_sigreturn frame is in the ABI header.
- [x] `guest/libos/arch/riscv64_vmspace.c` / `.h`: Sv39 (3-level, 4 KiB pages,
      39-bit VA), per-address-space, `sfence.vma` on switch and teardown, demand
      paging and COW, matching the vmspace contract. `VM_PAGE` is 4 KiB. One
      refinement is deferred: the physmap's first gigapage maps kernel text
      read-write through its alias, so the kprot physmap-nowrite self-test will
      not pass until that gigapage is split (needed before runtime bring-up).
- [x] `guest/libos/arch/riscv64_uaccess.S`: user copy-in/out that brackets each
      access with `sstatus.SUM`, with the shared `uaccess_fixup`/`kprobe_fixup`
      pads (pf_fixup is shared, vm_fault.c).
- [x] `guest/libos/arch/riscv64_linuxabi.h`: the asm-generic syscall numbers
      (identical to arm64's), the generic `struct stat` and O_* values (shared
      with arm64), the RISC-V trapframe (`[pc, x1..x31, status]`, mirroring
      `user_regs_struct` so the signal frame maps straight across), CLONE_BACKWARDS
      arg order, and the rt_sigframe. `scause` -> signal mapping is in
      riscv64_linuxsys.S.

Shared-code and build touch points:

- [x] `__riscv` branches added where `linuxelf.c`, `kprobe.c`, `arch.h`,
      `linux_arch.h`, and `vmspace.h` fork on arch: `struct stat` layout and O_*
      (shared with the arm64 generic path), UNAME_MACHINE, cpuinfo, the FP-state
      size, the kprobe `ret` encoding, and the two front-door includes. `task.c`
      needed no change (its `__x86_64__` branch is x86-only and riscv takes the
      generic path).
- [x] Makefile: `riscv64` added to the cross-build set with `CROSSCC_riscv64`
      (`clang --target=riscv64-unknown-none-elf`, lld), `-mcmodel=medany`, and the
      per-arch no-FP / FP flag split described above. `make build/img/riscv64/kernel`
      links a static RISC-V ELF.
- [x] Host `vmm_kvm.c`: riscv64 KVM branches alongside x86/arm64. The vcpu is
      runnable straight out of `KVM_CREATE_VCPU` (resets in VS-mode, `satp` =
      Bare), so vcpu-init is a no-op; entry `pc`, boot `sp`, and hart id (`a0`)
      are set through `KVM_SET_ONE_REG` with `KVM_REG_RISCV_CORE`; a
      `KVM_EXIT_RISCV_SBI` that reaches userspace is a no-op success. The guest
      uses MMIO for console and poweroff and needs no SBI of its own.
- [x] A `linux-nested-riscv64` runner (`tools/qemu-nested-riscv64.sh`, the analog
      of the arm64 one) under qemu-system-riscv64 `-cpu max` (H extension),
      hosting a Linux-KVM that runs jotun-KVM nested.

Acceptance (each under nested QEMU, since there is no hardware): DONE. A riscv64
static hello reaches `exit_group(0)`; the full linux-smoke suite passes 60/60
with the kprot self-test (`identity-nowrite`, `physmap-nowrite`, `data-noexec`,
`user-noaccess`). Bring-up surfaced and fixed the runtime bugs a cross-link
cannot: the free-list allocator was made lazy (pre-threading every frame cost a
G-stage fault per frame under nested virtualization); `pf_handle` now declines
non-page-fault traps (an illegal instruction was re-run in a loop); PROT_NONE
pages park their frame in an invalid PTE (RISC-V has no present-no-access leaf);
the physmap's kernel-image gigapage is split for read-only text; and syscall 259
(`riscv_flush_icache`) is served. Plus two shared bugs the port exposed: the
O_DIRECTORY/O_NOFOLLOW flag values were wrong for the asm-generic ABI (arm64 as
well as riscv64), and three test programs needed riscv64 arms (a machine-code
stub, the no-trap integer divide, and the rt_sigreturn number). The dynamic-glibc
path runs (served `riscv_hwprobe`, 258, baseline rv64gc) and the Go runtime
passes. Preemption is wired too: the guest self-times off the Sstc supervisor
timer (`stimecmp`/`sie.STIE`), taken only in user mode because the kernel keeps
`sstatus.SIE` clear; `user_irq` saves the user FP state, acks and rearms the
timer, and reschedules. The runner enables it by default (`JOTUN_HZ=100`) and
`linuxpreempt` passes. `linuxitimer` is excluded from the suite: its `getitimer`
remaining-time read of a 50 ms one-shot is unreliable under the nested TCG
time-dilation (its SIGALRM delivery and repeating-interval tests do pass).

## Investigations (unscheduled, feasibility unknown)

Research items captured so they are not lost. Each needs a feasibility pass
before it becomes real work.

- Single-buffer / front-buffer rendering with dirty-line tracking in the shader.
  The pixel path double-buffers and the frame-efficiency work sends only damaged
  sub-rectangles (see the frame-efficiency note in `doc/roadmap.md`). The question
  is whether the rasterizer could render straight to the front buffer and track
  dirty scanlines itself, so only changed lines are re-encoded and sent, cutting
  the per-frame cost further. May not be feasible given tearing and the way the
  rasterizer overwrites whole regions; find out before committing to it.

- Guest-side font loading for rendered text. Today the web terminal renders text
  as browser-drawn SVG, so the guest loads no fonts. If the guest ever draws
  glyphs itself (the pixel path), it needs a font format to load. The obvious
  fits are bitmap fonts, which need no rasterizer: `.pcf` (X11) and `.psf` /
  `.psfu` (PC Screen Font, the `.psfu` variant carrying a Unicode table). An
  alternative is extracting embedded bitmap strikes in the style of OpenType
  `sbix`. Investigate which is simplest to parse and license-clean to ship.
