# Plan: build the Linux kernel from source inside the sandbox

This is a plan, not a record of work done. It describes how to bring a full
Linux kernel build up inside the guest, what already covers the job, the gaps
to expect, and the order to attack them.

## Goal

Build an unmodified Linux kernel from source inside the guest, using a distro
toolchain mounted from the host. The headline target is the hardest and most
useful case:

> An aarch64 guest on macOS (Hypervisor.framework) builds an aarch64 kernel
> natively.

Native means target arch equals guest arch, so there is one toolchain and no
cross-compile. That is the common case an operator wants (compile for the
machine you are on) and it keeps the first milestone focused on the build
itself rather than on cross-toolchain plumbing.

Secondary targets, for the usual three-arch matrix: x86-64 guest on Linux/KVM
building an x86-64 kernel, and an aarch64 guest on Linux/KVM (the Pi4) building
an aarch64 kernel.

## Why this is the right next use case

The kernel is the most demanding "real project" build the sandbox can attempt,
and it stresses parts of the toolchain path that Node, Redis, and the autotools
projects did not:

- Kbuild is recursive make plus a large amount of shell, run over tens of
  thousands of files.
- The build compiles its own host tools (fixdep, modpost, genksyms, sorttable,
  dtc, the kconfig frontends) with the host compiler, then executes those
  freshly built ELF binaries from the output tree partway through the build.
- It exercises the full binutils set (as, ld, ar, nm, objcopy, strip) and one
  very large final link (vmlinux).

Everything underneath it is already proven: see `doc/dynamic-binaries.md` for make,
bash, gcc compile-and-link, fork/exec/posix_spawn, exec from the writable
overlay and from a host mount, dynamic glibc and musl, autotools on a host
mount, and `doc/sandbox-build.md` for writable host mounts and running a distro
rootfs. Guest RAM and the per-process window are now 3.5 GiB on both arches,
well above any single kernel translation unit (kernel C peaks far below V8's
2.36 GiB cc1plus, which already built in-guest).

## What a kernel build needs

Toolchain and host tools, all supplied by the distro mount:

- gcc, binutils (as, ld, ar, nm, objcopy, strip), make
- bash, coreutils, sed, gawk, grep, find, xargs
- flex and bison (kconfig frontends, and the in-tree dtc)
- bc (a few generated headers), perl (some scripts)
- dev libraries that only some configs need: libelf (objtool, modpost BTF),
  openssl (module signing, certificate extraction). Both are avoidable by
  turning the matching config options off, see below.

Filesystem:

- The output tree is multiple GB. It must live on a writable host mount
  (`mount out host:<dir> rw`), exactly as the Node build did. The guest overlay
  is capped and in-RAM, so it is not a place for a kernel build tree.
- The kernel source can sit on a read-only mount, or inside the distro rootfs.

Scheduling and memory:

- `make -j` auto-detection reads `sched_getaffinity`, which the guest
  implements, but the guest presents few CPUs and the libOS caps processes
  (NPROC/TASK). Pass an explicit `-j` sized to that budget rather than letting
  make guess high.
- No preemption on macOS: run the build with `JOTUN_HZ` unset. The HVF
  preemption bug corrupts a process when an async interrupt lands during
  fork/exec/reap (see the memory note and `doc/sandbox-build.md`), and a kernel
  build is almost entirely fork/exec. A batch build with the timer off takes no
  async interrupts and avoids the bug, the same way the Node and autotools
  builds were run. On Linux/KVM the timer is safe.

## Config: start minimal, widen later

A full `defconfig` pulls in the most dependency-heavy parts of the build. For
the first milestone, start from `defconfig` and turn those off with
`scripts/config`, then `make olddefconfig`:

- `CONFIG_MODULES=n` for the very first pass: skips the whole modpost and
  modules path, so only `vmlinux` plus the arch image are built.
- `CONFIG_MODULE_SIG=n`, `CONFIG_MODULE_SIG_ALL=n`: drops openssl and
  extract-cert.
- `CONFIG_DEBUG_INFO_BTF=n`: drops pahole/dwarves.
- `CONFIG_DEBUG_INFO=n` (or reduced): smaller, faster, less link memory.
- `CONFIG_GDB_SCRIPTS=n`.
- Build only the compressed image first (`make Image` on arm64, `make bzImage`
  on x86), not dtbs, so the in-tree dtc (flex/bison) is not on the first path.

This narrows the first attempt to: kconfig, the core host tools, the C
compiler and assembler over the tree, and the final link. Each later milestone
re-enables one dependency and closes its gap.

## Gaps to expect

Syscall coverage is close. Present and relevant: clone, vfork, execve, wait4,
futex, pipe2, dup3, statx, getdents64, renameat2, symlinkat, readlinkat,
fchmodat, utimensat, ppoll, sched_getaffinity, sysinfo, prlimit64, getrandom,
madvise, mprotect, mremap. The build is expected to need work in these areas:

- `flock` (util-linux, and the flock syscall) is not implemented. Some Kbuild
  steps and tools take an advisory lock. Probe for it; it may need a real
  `flock` syscall or an fcntl `F_SETLK` path. Watch for a tool blocking or
  failing on a `.lock` file.
- `select`/`pselect6` are not implemented (only `ppoll`/`poll`). Most of the
  toolchain uses poll, but a stray tool may use select. Probe and add if hit.
- `objtool` needs libelf headers. Avoided by config at first; when re-enabled,
  provide `libelf`/`elfutils` from the distro mount.
- The in-tree `dtc` (flex/bison) is avoided by building only the image at
  first; re-enable with dtbs.
- Wall clock will be long under the cooperative single-vCPU libOS with a capped
  `-j`. Expect a multi-hour build. The writable host mount keeps partial output
  across a run so progress is not lost if a run is stopped.

## Toolchain sourcing

Two routes, both already supported:

1. Distro rootfs (recommended). `rootfs host:<aarch64 rootfs>` serves the
   guest root from a distro tree so `/usr`, `/lib`, and the toolchain resolve
   at `/`, then add `mount src host:<kernel source> rw` (or ro) and
   `mount out host:<build dir> rw`. A Debian aarch64 rootfs is the lowest
   friction: glibc and bash are already proven, and `gcc binutils make flex
   bison bc perl libelf-dev` install cleanly. Alpine works too (musl is proven)
   but needs `apk add build-base bash flex bison bc perl elfutils-dev
   openssl-dev linux-headers` and an explicit bash, since its default shell is
   busybox ash.

2. Piecemeal mounts over a bundle root, grafting the distro `/usr` and `/lib`
   plus the source and output trees. This is how the first gcc and Node builds
   were done. It works but the rootfs route resolves distro-absolute symlinks
   more cleanly (see the chroot-symlink note in `doc/sandbox-build.md`).

## Staged milestones

Each step is independently provable and gates the next.

- S0 config. Mount the rootfs, source, and output. Run
  `make O=<out> ARCH=arm64 defconfig` and confirm a `.config` is written. This
  alone proves the kconfig host tools build with HOSTCC and run.
- S1 host tools. `make O=<out> ARCH=arm64 prepare` builds `scripts/` (fixdep
  and friends). Proves the host-tool round trip: compile an ELF to the output
  mount, then execute it from there mid-build.
- S2 image (headline). With the minimal config (MODULES=n, no BTF/sig/debug),
  `make O=<out> ARCH=arm64 -j<N> Image`. Compiles the tree, links vmlinux, and
  produces `arch/arm64/boot/Image`. Confirm with `file` on the host that the
  image is an aarch64 kernel. This is the headline success.
- S3 modules and dtbs. Re-enable `CONFIG_MODULES` (modpost, genksyms) and build
  `Image modules dtbs`, closing the libelf and dtc (flex/bison) gaps.
- S4 matrix. Repeat S2 on x86-64/KVM (`ARCH=x86_64`, `bzImage`) and on the Pi4
  aarch64/KVM. The Mac run keeps `JOTUN_HZ` unset; the KVM runs may use the
  timer.

## Verification and caveats

- Success is the arch image existing on the host output mount with the right
  arch per `file`, and `make` exiting 0.
- Keep the build on a writable host mount so the artifact and partial progress
  persist across runs.
- macOS: `JOTUN_HZ` unset for the whole build (HVF preemption bug).
- Size the host output mount for several GB.
- `-j` must be explicit and matched to the libOS process budget, not left to
  make's auto-detection.

## Status

S0 (defconfig) is done on x86-64/KVM and aarch64/KVM. `make defconfig` for a
Linux 6.12 source tree runs end to end in the guest: fixdep, flex, bison, and
conf all build with the host toolchain and run, and conf writes a real `.config`
to the writable host mount (Linux/x86_64 and Linux/arm64 headers, the expected
symbol counts). The setup is the host root served read-only as the guest root
(`rootfs host:/`) plus the kernel tree on a writable mount, with a shell wrapper
that sets PATH and runs make. On aarch64 the host also needs `pahole` (the
`dwarves` package); without it `init/Kconfig`'s `PAHOLE_VERSION` line fails to
parse. This is the "complete distro toolchain" point above, not a guest bug.

Bringing S0 up fixed four guest/host gaps (commit, "fixes to run the kernel
build's config stage in-guest"): short reads on host-mount files, the initial
stack packed flush against the unmapped ceiling, `dup()` of a std fd refused,
and `rename()` on a writable host mount (a new 9P rename op). linux-smoke stays
36/36 on x86-64/KVM and aarch64/KVM.

macOS/HVF note: `rootfs host:/` cannot be used there, because the Mac's
binaries are Mach-O, not Linux ELF. The headline aarch64-on-macOS run uses a
Linux aarch64 distro rootfs (Debian bookworm, built with debootstrap: gcc,
binutils, make, flex, bison, bc, dwarves/pahole, libelf-dev, libssl-dev) served
with `rootfs host:<debroot>`, the kernel tree on a writable `mount ksrc
host:<tree> rw`, and a shell wrapper that sets PATH and runs make.

S0 headline (aarch64 guest on macOS/HVF, 16 KiB granule) is done:
`make ARCH=arm64 defconfig` ran end to end, exit 0, a real 300 KB / 11164-line
`.config`. Bringing it up root-caused and fixed a deterministic fault that was
not a build gap: the per-process kernel stack (`LINUX_KSTACK`) was 16 KiB and
the `execve` chain overflowed it into the adjacent process kstack, so a victim
resumed on a clobbered return address. Fixed by raising `LINUX_KSTACK` to
64 KiB (a separate bug from the nondeterministic HVF async-IRQ preempt
corruption). linux-smoke stays 36/36 on all three configs.

S1 host tools is done on the headline (Mac). `make ARCH=arm64 prepare` (after
`olddefconfig`) ran end to end, exit 0: `fixdep` and `modpost` compiled with
HOSTCC and ran from the output mount, `include/generated/autoconf.h` and
`asm-offsets.h` (132 lines) were generated, and the arm64 VDSO was compiled,
linked, and `objcopy`'d in-guest. This proves the host-tool round trip (compile
an ELF to the mount, execute it mid-build) plus real arm64 codegen and binutils
`ld`/`objcopy`. The early `status=1`/`status=127` child exits are Kbuild's own
`cc-option`/`try-run` probes, expected to fail. No `flock` or `select` gap was
hit at this stage. Next: S2 (`make Image`) with the minimal config.

S2 image (headline) is done on the Mac (aarch64 guest on macOS/HVF, 16 KiB
granule). `make ARCH=arm64 -j4 Image` ran to exit 0 and produced a real aarch64
Linux 6.12 kernel from source in-guest: `arch/arm64/boot/Image` (about 78 MiB,
with the valid `ARM\x64` boot magic) and `vmlinux` (about 89 MiB, an aarch64
ELF). The whole back end ran in-guest: `NM`, `KSYMS`, the kallsyms passes,
`LD vmlinux`, `System.map`, `SORTTAB`, and `OBJCOPY Image`. The minimal config
is `defconfig` with `MODULES=n`, no `DEBUG_INFO`/DWARF/BTF, `GDB_SCRIPTS` off,
and `DRM_MSM` off. `DRM_MSM` is disabled because it builds its register headers
with `$(PYTHON3)`, and the Debian rootfs has no Python; this is a toolchain
gap, handled by not building that one driver, not a guest bug.

Bringing S2 up root-caused one real guest bug. The final `vmlinux` link failed
with undefined nouveau symbols, because `execve` silently truncated `argv` at
`LINUX_MAX_ARGS` (256). A directory's `built-in.a` recipe runs a single `ar`
with every member object as its own argument, and nouveau has 724, so `ar`
bundled only the first ~252 and the rest were dropped from the archive. The
objects themselves compiled fine (compile command lines stay under the cap).
The fix raises `LINUX_MAX_ARGS` to 2048 and moves `build_stack_vec`'s two
`argv`/`envp` pointer arrays off the 64 KiB kernel stack (the caller now passes
that scratch in), so the larger cap cannot overflow the kstack. linux-smoke is
37/37 on x86-64/KVM and aarch64/KVM, and 36/37 on the Mac with the timer off
(only `linuxpreempt`, which structurally needs the timer). A diagnosis note:
the macOS `ar` and `file` cannot read GNU thin archives (`!<thin>`) and
misreport a valid archive as corrupt, so thin-archive membership is checked
with `strings <archive> | grep <member>.o`, not `ar t`.

S3 modules and dtbs is done on the Mac headline. With `CONFIG_MODULES`
re-enabled (and the same debug/BTF/DRM_MSM minimization as S2),
`make ARCH=arm64 -j4 Image modules dtbs` ran to exit 0 and produced, from
source in-guest: `arch/arm64/boot/Image` (about 44 MiB, smaller than the S2
image because the drivers now build as modules rather than into `vmlinux`),
`vmlinux` (about 53 MiB), 1308 `.ko` modules, and 1191 `.dtb` device trees. A
sample module (`mac80211.ko`) is a valid aarch64 relocatable ELF, and a sample
device tree is a valid flattened-device-tree blob. This exercises the module
back end (`modpost`, genksyms, `.ko` linking with libelf) and the in-tree
device-tree compiler (`dtc`, built from flex and bison). No new guest gap
surfaced; the S2 `argv` fix carried the stage through. Enabling `CONFIG_MODULES`
rewrites `autoconf.h`, so S3 is a near-full recompile; the stale S2 archives and
`vmlinux` are cleared first for a consistent base. A benign "Clock skew
detected" warning comes from the mount's synthetic file timestamps against the
wall clock and does not affect the result.

S4 is the three-arch matrix: the S2 image build (minimal config, modules off)
repeated on the two KVM hosts so a kernel is built from source in-guest on every
supported configuration. On x86-64/KVM (tenn) `make -j4 bzImage` produced a
valid `arch/x86/boot/bzImage` (about 12.5 MiB, `file` reports a 6.12.0
bzImage with the `55 aa` boot signature and `HdrS` magic) plus a 47 MiB
`vmlinux`. This surfaced one real guest gap: x86 `objtool` runs on `vmlinux.o`
and calls `ftruncate(2)` through libelf's `elf_update`, which the guest did not
implement. `ftruncate`/`truncate` are now implemented end to end (ramfs and the
writable 9P mount, the latter over a new `P9_TTRUNCATE` wire op). On
aarch64/KVM (pumpkin, 4 KiB granule) `make -j4 Image` produced a valid
`arch/arm64/boot/Image` (about 78 MiB, `ARM\x64` magic `0x644d5241` at offset
0x38) plus an 89 MiB `vmlinux`. With the Mac's S2+S3 this closes the matrix:
every host builds a real kernel from source in-guest.

The pumpkin build exposed a `cc1` corruption bug, since root-caused. The first
run hit a reproducible internal compiler error (`internal compiler error: in
ggc_set_mark, at ggc-page.cc:1551`) while compiling a trivial file
(`net/sched/sch_blackhole.o`), and the error repeated on the in-process serial
retry. The same file compiles cleanly on x86-64/KVM and on the Mac, so the input
and toolchain are fine; an ICE in the garbage collector's mark phase means `cc1`
found a bad pointer in its own GC heap, a stray write into its data memory. A
fresh jotun process then compiled that exact file and ran to `Image`. The two
runs differed only in that the failing one was a long-lived process that had
already built 7692 objects over many hours (its serial retry inherited the same
aged state), while the passing one started clean. No preemption was involved:
`JOTUN_HZ` was unset for both runs, so the host preemption timer never started
(`main.c`: the timer thread is created only when `hz > 0`), and the manifest
has no `name` line and ran non-interactively, so there was no device-rouse
source either. Both builds ran purely cooperatively. The signal is therefore
guest state that accumulates over heavy fork/exec/exit churn and eventually
corrupts a `cc1` heap, not an asynchronous interrupt.

Root cause (2026-12-25, by code audit): arm64 ASID exhaustion. The arm64 backend
tags each address space with an 8-bit ASID and reloads TTBR0 on a context switch
with no TLB flush, so the ASID alone keeps each space's not-global user entries
distinct. Only 255 ASIDs are usable (0 is the boot map), but `LINUX_NPROC` is
256, so a build that peaks at 256 live spaces exhausted the pool; `vmspace_new`
did not check, so the new space ran with ASID 0 and aliased the kernel map and
every other exhausted space in the TLB, letting one process read and corrupt
another's memory. This matches every symptom: arm64-only (x86 flushes on every
CR3 load), accumulates only at a concurrency peak above 255, needs no preemption
(cooperative switches still reload TTBR0), and clears on a fresh process. An
exhaustion guard now refuses ASID 0 and returns `ENOMEM` instead (commit
76290ca), turning the silent corruption into a clean, recoverable failure; a
related `clone_one` `phys_ref` leak was fixed alongside (ec3e2b3). A full fix
that supports 256 or more concurrent spaces (16-bit ASIDs or rolling ASID
generations) is scoped in TODO.md but blocked on hardware: pumpkin was taken out
of service, and it was the only 4 KiB-granule arm64 KVM box that could reproduce
or verify this. See TODO.md, "arm64 ASID space".

## Runbook: aarch64 kernel on macOS/HVF, step by step

This is the concrete recipe for the headline case, an aarch64 guest on macOS
building an aarch64 kernel. It produces `arch/arm64/boot/Image` from an
unmodified Linux 6.12 tree. The commands assume the repo is checked out at
`~/Vibe/vmm` and that paths like `~/kbuild` are writable. Adjust paths to taste.

Steps 3 through 5 are automated by the `linux-kernel-demo` Make target, which
copies `example/kbuild-demo.sh` into the source tree, writes the manifest, and
runs the guest with the timer off:

```
# Linux:
make linux-kernel-demo KSRC=~/ksrc/linux-6.12
# macOS:
make linux-kernel-demo KSRC=~/kbuild/linux-6.12 ROOTFS=~/debroot-arm64
```

Steps 1 and 2 (the distro rootfs and the source tree) still have to be prepared
by hand. The manual steps below show what the target does and are worth reading
once; after that the target is the short path.

### 0. Prerequisites

- An Apple-silicon Mac (Hypervisor.framework). Build the host and guest once:
  `cd ~/Vibe/vmm && make` produces `jotun` and `libos.elf`.
- About 15 GB of free disk: a few GB for the Debian rootfs and up to ~10 GB for
  the kernel output tree.
- A Linux aarch64 distro rootfs (step 1) and the kernel source (step 2). Neither
  can be produced on the Mac directly, so build them on a Linux host (or a Linux
  container) and copy the trees over.

### 1. Build the Debian aarch64 rootfs (on a Linux host)

macOS binaries are Mach-O, so the guest root cannot be the Mac's own `/`. Serve
a Linux aarch64 userland instead. On any Linux box with `debootstrap` and
`qemu-user-static` for arm64 emulation:

```
sudo debootstrap --arch=arm64 --include=build-essential,flex,bison,bc,perl,\
dwarves,libelf-dev,libssl-dev,kmod bookworm ~/debroot-arm64 \
    http://deb.debian.org/debian
```

`build-essential` pulls gcc, binutils, and make. `dwarves` supplies `pahole`,
which `init/Kconfig` probes even when BTF is off. `libelf-dev` and `libssl-dev`
are only needed once modules and signing are enabled (S3), but installing them
now avoids a second pass. Copy the tree to the Mac, for example to
`~/debroot-arm64`. Preserve ownership and symlinks (`rsync -aH` or a tarball).

### 2. Stage the kernel source (writable)

The output tree is several GB and must sit on a writable host mount. The
simplest layout keeps source and output together in one writable directory.
Download an unmodified source tree from kernel.org and unpack it there:

```
mkdir -p ~/kbuild && cd ~/kbuild
curl -LO https://cdn.kernel.org/pub/linux/kernel/v6.x/linux-6.12.tar.xz
tar xf linux-6.12.tar.xz        # yields ~/kbuild/linux-6.12
```

Pick a different version by changing the file name (and the `v6.x` directory
for other major series). The `linux-kernel-demo` target prints the same hint if
`KSRC` is unset.

A read-only source plus a separate `mount out host:<dir> rw` output tree also
works (`make O=<out>`), but a single writable tree is fewer moving parts for a
first run.

### 3. Write the build wrapper

The guest `init` runs one program. Use a shell wrapper inside the source tree so
the whole config-and-build sequence runs unattended and its exit code is
reported. Save this as `~/kbuild/linux-6.12/kbuild.sh`:

```sh
#!/bin/sh
export PATH=/usr/bin:/bin:/usr/sbin:/sbin
export HOME=/root
cd /ksrc || { echo "no /ksrc"; exit 1; }

echo "=== S0: make ARCH=arm64 defconfig ==="
make ARCH=arm64 defconfig || { echo "defconfig failed"; exit 1; }

echo "=== minimal config (no MODULES/debug/BTF/gdb/msm) ==="
sed -i \
    -e 's/^CONFIG_MODULES=y/# CONFIG_MODULES is not set/' \
    -e 's/^CONFIG_GDB_SCRIPTS=y/# CONFIG_GDB_SCRIPTS is not set/' \
    -e 's/^CONFIG_DRM_MSM=[ym]/# CONFIG_DRM_MSM is not set/' \
    .config
sed -i \
    -e '/^CONFIG_DEBUG_INFO_DWARF.*=y/d' \
    -e '/^CONFIG_DEBUG_INFO_BTF.*=y/d' \
    -e 's/^CONFIG_DEBUG_INFO=y/# CONFIG_DEBUG_INFO is not set/' \
    .config
echo 'CONFIG_DEBUG_INFO_NONE=y' >> .config
make ARCH=arm64 olddefconfig || { echo "olddefconfig failed"; exit 1; }

echo "=== S2: make ARCH=arm64 -j4 Image ==="
make ARCH=arm64 -j4 Image
rc=$?
if [ $rc -ne 0 ]; then
    echo "=== parallel stopped (rc=$rc); finishing serially ==="
    make ARCH=arm64 Image; rc=$?
fi

ls -l vmlinux arch/arm64/boot/Image 2>/dev/null
echo "=== BUILD END rc=$rc ==="
exit $rc
```

`DRM_MSM` is disabled because it generates register headers with `$(PYTHON3)`
and the Debian rootfs has no Python. `-j4` is matched to the libOS process
budget; do not let make auto-detect, which guesses high. The serial fallback
finishes any target a parallel race dropped.

### 4. Write the manifest

Save this as `~/Vibe/vmm/kbuild.manifest`:

```
rootfs host:/Users/<you>/debroot-arm64
mount ksrc host:/Users/<you>/kbuild/linux-6.12 rw
init bin /bin/sh /ksrc/kbuild.sh
```

`rootfs host:<path>` serves that directory as the guest root read-only, so the
toolchain resolves at `/usr` and `/bin`. `mount ksrc ... rw` grafts the writable
source-and-output tree at `/ksrc` in the guest. `init` runs `/bin/sh` on the
wrapper. The `bin` token is the mount the init program is resolved against; with
a `rootfs` root it resolves `/bin/sh` from the distro tree.

### 5. Run it

From the repo root, with the preemption timer off (`JOTUN_HZ` unset):

```
cd ~/Vibe/vmm
./jotun -m kbuild.manifest libos.elf
```

Leave `JOTUN_HZ` unset for the whole build. The HVF preemption bug corrupts a
process when an async interrupt lands during fork/exec/reap, and a kernel build
is almost entirely fork/exec. With the timer off the build takes no async
interrupts. Expect a long wall clock under the single-vCPU cooperative
scheduler; a full image build runs for a long stretch. The writable mount keeps
partial output, so a stopped run resumes where it left off on the next launch.

### 6. Verify on the host

When the run prints `=== BUILD END rc=0 ===`, check the artifact from the Mac:

```
file ~/kbuild/linux-6.12/arch/arm64/boot/Image
file ~/kbuild/linux-6.12/vmlinux
```

`Image` should report an aarch64 Linux boot executable (the `ARM\x64` magic at
offset 0x38), and `vmlinux` an aarch64 ELF. That is the S2 headline success.

### Extending to modules and dtbs (S3)

Re-enable `CONFIG_MODULES` and build `Image modules dtbs` instead of `Image`.
Drop the `CONFIG_MODULES` disable from the wrapper's first `sed` and change the
build line to `make ARCH=arm64 -j4 Image modules dtbs`. This needs `libelf-dev`
(modpost BTF and `.ko` linking) and the in-tree `dtc` (flex and bison), both
already in the step 1 package list. Enabling modules rewrites `autoconf.h`, so
it is a near-full recompile; clear the stale `vmlinux` and archives first for a
consistent base.

### Gotchas

- macOS `ar` and `file` cannot read GNU thin archives (`!<thin>`) and misreport
  a valid archive as corrupt. Check thin-archive membership with
  `strings <archive> | grep <member>.o`, not `ar t`.
- A benign "Clock skew detected" warning comes from the mount's synthetic file
  timestamps against the wall clock. It does not affect the result.
- If a long-lived build process starts producing `cc1` internal compiler errors
  after many thousands of objects, stop and relaunch. A fresh process clears the
  state (see the S4 pumpkin note in Status); the artifact and partial progress
  survive on the writable mount.

## Open risks

- `flock` and `select` gaps may each need a small syscall addition.
- The final vmlinux link is the largest single memory consumer; 3.5 GiB should
  cover a non-LTO, reduced-debug build, but an LTO or full-debug config could
  exceed it and is out of scope for the first attempt.
- Wall clock under the cooperative scheduler is the main practical limit, not
  correctness.
