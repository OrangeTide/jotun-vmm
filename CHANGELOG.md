# Changelog

Notable changes to Jotun. The version is the single line in `version.mk`; each
release is tagged `v<version>`.

## Unreleased

### Fixed

- aarch64: the guest read `O_NOFOLLOW` as `0x20000`, which is in fact aarch64's
  `O_LARGEFILE`. musl sets `O_LARGEFILE` on every open, so the guest took every
  aarch64 open as `O_NOFOLLOW` and returned `ELOOP` whenever a final path
  component was a symlink. That broke opening `/proc/self/exe`,
  `/proc/<pid>/fd/N`, `/dev/std*`, and overlay symlinks. The open-flag values
  are now arch-specific: aarch64 keeps the legacy ARM layout (`O_DIRECTORY`
  `0x4000`, `O_NOFOLLOW` `0x8000`, `O_LARGEFILE` `0x20000`), while x86-64 and
  riscv64 use the asm-generic layout (`0x10000`/`0x20000`, `O_LARGEFILE`
  `0x8000`). Commit 8e8b39e had set these unconditionally to the asm-generic
  values to fix riscv64, which regressed aarch64. `make linux-smoke` now passes
  62/62 on native arm64 KVM.

### Changed

- `make linux-smoke` now honors a `SMOKE_USER` variable, so the smoke suite can
  run the guest init program as a non-root user (for example
  `SMOKE_USER=1000:1000`) instead of always as root. The manifest parser and
  `tools/battery.sh` already expected this; the `linux-smoke` rule had ignored
  the variable, so battery's uid-1000 pass silently still ran as root.

## 0.35.1

Docs only. Brought the design and roadmap docs in line with the
Linux-compatible process model.

### Changed

- `doc/unikernel-design.md`: rewrote the trust and isolation model (section 3)
  to describe the per-process address spaces, the user and kernel privilege
  split, and Unix-permission isolation that replaced the original MMU-less,
  single-trust-domain design, pointing to `doc/guest-security.md` for the
  enforced guarantees. Reframed the unikernel language in the title, goal, and
  related notes, and marked the completed staged roadmap.
- `doc/roadmap.md`: added the M16 entry for the Linux-compatible process model
  (per-process paging and the privilege split, the syscall and VFS layer,
  dynamic glibc from host mounts, signals, preemption, AF_UNIX, guest-user
  isolation, and the real workloads built in-guest).
- `doc/linux-compat-bringup.md`: noted that the original same-ring model was
  superseded by the privilege split.

## 0.35.0

A large capability expansion: the sandbox now isolates guest processes,
enforces memory protection, runs SMP guests, speaks networking and the standard
9P protocol, imports container images, and takes over host USB devices.

### Added

- Process isolation. Guest processes run as distinct, non-root users with real
  file ownership and permission checks (`may_access`/`may_exec`), so a dropped
  process cannot read or exec what it should not.
- Memory protection for user pages and the kernel, including SMEP on x86-64, so
  user and kernel memory are no longer freely interchangeable.
- SMP guests. A guest can run on multiple vcpus (`JOTUN_VCPUS`), with blocking
  waits, job control, and the scheduling fixes that real multi-threaded
  workloads need. x86-64 and arm64 both carry the SMP path.
- Networking. AF_INET TCP and UDP sockets, `sendmsg`/`recvmsg`, and file
  descriptor passing, alongside the existing inter-guest Plan 9 network.
- `joci`, an importer that turns a Docker or OCI image into a bundle the sandbox
  can boot. It is a separate, opt-in tool (`make joci`); it is the only binary
  that links libcurl and libzstd. See `doc/joci-design.md`.
- A USB device-takeover subsystem and an HID keyboard driver, gated behind
  `make JOTUN_USB=1` so the default build stays free of libusb.
- System V shared memory, anonymous shared memory, `memfd_create`, `msync`,
  shared file mappings, and copy-on-write `fork`.
- `timerfd`, `flock`, `waitid`, `socketpair`, CPU affinity, a procfs, stored
  file modes, and a larger implemented syscall surface overall.
- Guest entropy seeded from the host at boot with ChaCha20.
- Support for up to 32 GiB of guest RAM.
- `make linux-nested`, a nested-KVM runner for testing the x86-64 guest on a
  host that is not itself x86-64.

### Changed

- Revendored the content-addressed store to its 0.6.0 release.
- Renamed the single-file guest image format to `imageset` throughout, with a
  version-2 manifest that records special files (symlinks, devices, fifos, and
  sockets). See `doc/imageset-format.md`.
- The 9P transport now speaks the standard 9P2000.L protocol in place of the
  earlier custom dialect, and immutable bundle contents are cached.
- Full floating-point and vector state is preserved across task switches and
  `fork`.
- The `linux-smoke` suite now checks the init process exit status, and staged
  bundles are usable by a non-root guest process regardless of the host umask.

## 0.34.1

### Changed

- Docs only. Pruned the removed display subsystem from the roadmap and the
  design doc: roadmap M6/M7 and M15 are reduced to removal stubs, M10 is
  refocused on multi-guest multiplexing, and `doc/unikernel-design.md` Section 9
  is removed with its sections renumbered. Release-version prose references were
  made uniform (`v0.34.0`). No code change.

## 0.34.0

### Removed

- The native (non-Linux) guest program environment. Jotun now hosts only
  Linux-like guests. The original QNX-like native OS had been replaced piecemeal
  while building Linux support, and its remaining vestiges are gone:
  `guest/prog/` (the native `hello`/`malloctest` programs and the `jlibc` under
  `libc/`), `guest/jotun_ring.h` (the native program ABI), `host/drawws.h` (an
  orphaned draw front-end header), `doc/draw-vocabulary.md` (the `/dev/draw`
  display vocabulary), and `example/bundle/rc` (which ran the long-gone
  `jsh`/`hello`/`bind`). The demo bundle ships only the kernel now; guest
  programs are Linux binaries added through `EXTRA_BUNDLE_FILES`.

### Added

- `make linux-kernel-demo` prints where to download and unpack a kernel source
  tree (the kernel.org tarball, via `curl` and `tar`) when `KSRC` is unset, and
  the kernel-build runbook shows the same. The demo is runnable without hunting
  for the source.

## 0.33.0

### Added

- Versioning. `version.mk` is the single source of truth for the version,
  stamped into the binary through a generated `build/version.h` (not derived
  from git, so a tarball or tagless checkout still reports it).
- A comprehensive `jotun` usage. `--version`/`-V` prints `jotun <version>
  (<arch>)`; `--help`/`-h` prints the command line, the options, and every
  `JOTUN_*` environment variable.
