# Jotun

A hypervisor-hosted sandbox that runs unmodified native Linux binaries. A small
hypervisor abstraction over Linux KVM and macOS Hypervisor.framework hosts a
freestanding guest kernel (a libOS), which runs ordinary Linux programs in a
separate privilege level, from a `/bin/sh` to a full language runtime. The goal
is to build and cross-compile real projects inside the sandbox, using a host
toolchain mounted into the guest. See `doc/unikernel-design.md` for the design
and `doc/sandbox-build.md` for how to build and run it.

## Built and run in the sandbox

Real software, built from source by a host toolchain mounted into the guest,
then run in the guest:

- **Linux 6.12 kernel.** Built from its own source on all three host configs:
  an x86-64 `bzImage`, and an arm64 `Image` on both Raspberry Pi 4 KVM (4 KiB
  granule) and Apple Silicon Hypervisor.framework (16 KiB granule, the latter
  with 1308 modules and 1191 device trees). A from-clean arm64 build compiles
  several thousand objects under `make -j4` and produces a valid 82 MiB boot
  `Image`.
- **Node.js v26.13.0.** Compiles end to end, the full V8 pipeline included
  (3745 objects, `mksnapshot` and all), then runs and executes JavaScript.
- **Redis 7.4.1.** Builds from source, including jemalloc through its autotools
  `./configure`, then serves live clients (`PING`/`SET`/`GET`/`INCR`) over an
  in-guest AF_UNIX socket.

Underneath those: the unmodified host GCC toolchain runs inside the guest and
compiles and links C to valid executables, autotools `./configure` runs against
host-mounted sources, and a full distro userland (Alpine busybox with 304
applets, or a Debian arm64 rootfs) runs its `bash`, `make`, `sed`, and `gawk`
from host mounts.

## Status

Working today:

- Hypervisor over KVM (linux/x86-64, linux/arm64) and Hypervisor.framework
  (macos/arm64), guest architecture equal to the host.
- A guest libOS that runs unmodified, dynamically linked glibc and static musl
  Linux binaries with real privilege separation (ring 3 / EL0) and preemption.
  Around 167 syscalls: a VFS, per-process paging, `fork`/threads/`futex`,
  signals, pipes, `epoll`/`eventfd`, `splice`, and in-guest AF_UNIX sockets.
- Host filesystem mounts over 9P (read-only and writable), so a guest process
  reads the host toolchain and writes build output to the host. The guest root
  can also be served from a host directory, so a minimal distro rootfs (Alpine,
  Debian, or an exported container) runs its userland in the sandbox.
- Real builds in-guest from a host-mounted toolchain (see the gallery above):
  the Linux kernel, Node.js, and Redis all build from source, and Node and Redis
  run.
- Multiple guests per process, single-file packaging, multi-arch bundles, a
  Plan 9 style network between guests, and a signed bundle pull.

Not done, by design or deferred: AF_INET and datagram sockets, snapshot and
restore, and anything that would make the guest a general-purpose VM rather than
a build-and-run sandbox.

## Supported hosts

Native only, guest architecture equals host architecture:

- linux/x86-64 (KVM, x86 guest)
- linux/arm64 (KVM, arm64 guest)
- macos/arm64 (Hypervisor.framework, arm64 guest)

To build the sandbox and run unmodified Linux binaries inside it, including the
per-architecture toolchain setup, see `doc/sandbox-build.md`.

## Prerequisites

### linux/x86-64

- `make` and `gcc`
- access to `/dev/kvm` (see KVM permissions below)
- `musl-gcc` to build the Linux binaries that run inside the sandbox (Debian and
  Ubuntu package it as `musl-tools`). Only needed for the sandbox targets below.

### linux/arm64

- `make` and `gcc`
- access to `/dev/kvm`
- `aarch64-linux-musl-gcc` (a static musl arm64 toolchain) to build the sandbox
  binaries. Only needed for the sandbox targets below.

### macos/arm64

- the Xcode command line tools (`xcode-select --install`) for `clang` and `make`
- `lld` to link the arm64 guest as ELF, since Apple's `ld` emits Mach-O:
  `brew install lld`
- an `entitlements.plist` granting `com.apple.security.hypervisor`; the build
  ad-hoc code-signs `jotun` with it (Hypervisor.framework refuses to run an
  unsigned, unentitled binary)
- macOS has no musl cross-compiler, so the sandbox binaries must be built on a
  Linux arm64 host and copied over. By convention they live in an untracked
  `a64bins/` directory, passed as `EXAMPLE_BIN_DIR=a64bins`.

## Quick start

Install the prerequisites for your platform (above), then build the hypervisor
and the guest kernel:

```sh
make
./jotun --help    # usage, options, and environment variables
```

To run unmodified Linux binaries inside the sandbox, build a program bundle and
run the test suite:

```sh
make linux-smoke                          # linux/x86-64 and linux/arm64
make linux-smoke EXAMPLE_BIN_DIR=a64bins    # macos/arm64 (uses pre-built arm64 binaries)
```

On Linux this needs `/dev/kvm` access (see KVM permissions below); macOS needs no
`sudo`. That is the only step that differs between platforms.

To boot a real distro userland rather than the test binaries, import an OCI
image with `joci` and run its shell. This pulls Alpine from Docker Hub and drops
you at an interactive prompt:

```sh
make joci                                       # build the OCI importer
./joci pull -d depot alpine:3.21                # pull the image into ./depot
printf 'bundle %s/depot\nref root\nconsole interactive\n' "$PWD" > alpine.manifest
./jotun -m alpine.manifest libos.elf            # boot an interactive shell
```

`console interactive` wires the guest console to your terminal, so you land at a
live `/ #` prompt you can type at, and `exit` shuts the guest down. The kernel
comes from the host `libos.elf`, not the image. `joci` also imports a local OCI
image layout (`joci import -d depot <layout>`), not just a registry pull, and the
guest root can come straight from an extracted rootfs with `rootfs host:<path>`.
The `doc/sandbox-build.md` "Running a distro rootfs" and "An interactive shell"
sections cover both, and that doc is the full per-platform guide, including
running your own binaries.

To install `jotun`, `libos.elf`, and the man page under `~/.local` (override the
root with `PREFIX=`; `make uninstall` reverses it), or to clean the tree:

```sh
make install
make clean
```

### Environment variables

- `JOTUN_DEBUG` - if set, print one line per vcpu exit to stderr (PC, exit
  reason, and the port/address details). Off by default, with no cost on the
  normal path.
- `JOTUN_MAX_EXITS=N` - stop after N exits and report, as a guard against a
  guest that spins. Unset or `0` runs without a cap.

```sh
JOTUN_DEBUG=1 ./jotun
JOTUN_MAX_EXITS=1000 ./jotun
```

These are host-side switches and are not forwarded into the guest; `JOTUN_DEBUG`
controls VMM exit tracing only. For libOS boot, shutdown, and process-exit
diagnostics from inside the guest, pass `cmdline debug` (or `jotun.debug`) in the
manifest, or set the guest environment with `env JOTUN_DEBUG=1`.

### KVM permissions (Linux)

Running needs read/write on `/dev/kvm`. Add yourself to the `kvm` group once:

```sh
sudo usermod -aG kvm "$USER"    # then log out and back in
```

## Documentation

Start here:

- [`doc/unikernel-design.md`](doc/unikernel-design.md) - the design: the
  hypervisor abstraction, the guest libOS, and how a Linux program runs in it.
- [`doc/sandbox-build.md`](doc/sandbox-build.md) - per-platform build and run,
  writable host mounts, and running a distro rootfs.
- [`doc/roadmap.md`](doc/roadmap.md) - where the project is going.

Linux compatibility:

- [`doc/linux-syscalls.md`](doc/linux-syscalls.md) - the implemented syscall
  surface, with per-call status.
- [`doc/linux-compat-bringup.md`](doc/linux-compat-bringup.md) - the first Linux
  binary-compat bringup: the ring-0 syscall trap and what the examples exercise.
- [`doc/dynamic-binaries.md`](doc/dynamic-binaries.md) - running dynamic glibc
  and musl programs (ld.so, PIE), and building real projects (gcc, Node, Redis).
- [`doc/signals.md`](doc/signals.md) - signal delivery in the guest.
- [`doc/preemption.md`](doc/preemption.md) - preempting Linux user threads.
- [`doc/arm64-bringup.md`](doc/arm64-bringup.md) - bringing up the AArch64 guest.
- [`doc/riscv64-bringup.md`](doc/riscv64-bringup.md) - bringing up the RISC-V 64
  guest nested under QEMU: the S/U split, the bugs the run surfaced, how to run it.

Worked builds:

- [`doc/kernel-build.md`](doc/kernel-build.md) - building an unmodified Linux
  kernel from source inside the sandbox, with a step-by-step macOS runbook. The
  `make linux-kernel-demo KSRC=<tree>` target runs the demo on Linux and macOS.

Formats and tools:

- [`doc/imageset-format.md`](doc/imageset-format.md) - the single-file image format.
- [`doc/joci-design.md`](doc/joci-design.md) - `joci`, the importer that turns a
  Docker or OCI image into a bundle the sandbox can boot (opt-in: `make joci`).

## Layout

- `host/` - the hypervisor and host services. `vmm_kvm.c` and `vmm_hvf.c` are the
  two backends, `elf.c` loads a guest, `uart.c` is the console, `p9*.c` serve the
  9P filesystem backends, and `main.c` is the load-and-run loop. Builds to
  `jotun`.
- `guest/libos/` - the freestanding guest kernel: the Linux-compat layer
  (`linuxelf.c`), per-process paging, the scheduler, and the 9P client. Builds to
  `libos.elf`.
- `abi/` - headers shared by host and guest (the boot block, the 9P, and network
  channels).
- `example/` - the `linux*.c` example programs that run inside the sandbox.
- `doc/` - the design, build, and Linux-compat notes. See Documentation below.
