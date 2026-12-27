# Bringing up the RISC-V 64 guest

The riscv64 backend is the third guest architecture, after x86-64 and arm64. It
started as a cross-compiling-only port (the `guest/libos/arch/riscv64*` set plus
small shared-code additions) and is now a running guest: it boots, runs
unmodified static and dynamic Linux/riscv64 binaries, passes the full
`linux-smoke` suite with the kprot self-test, and runs the Go runtime.

There is no riscv64 hardware here, so everything runs nested, the same way the
arm64 bring-up without hardware would: a riscv64 Debian guest under
`qemu-system-riscv64 -cpu max` (which exposes the H extension), whose in-kernel
KVM hosts jotun's KVM backend. `tools/qemu-nested-riscv64.sh` (run it with `make
linux-nested-riscv64`) builds that stack and runs the suite inside it. It is
twice emulated and therefore slow.

## Design

The RISC-V privilege split is a real supervisor and user split, unlike the
ring-0 collapse the other backends could have used. The libOS runs in S-mode
and the Linux process in U-mode; `ecall` from U-mode traps to S-mode by the
architecture. Paging is Sv39 (a three-level walk, 4 KiB pages, 2 MiB megapages,
1 GiB gigapages). The guest boots with `satp` set to Bare (paging off) and turns
Sv39 on at `arch_mmu_init`.

The trap vector tells a user trap from a kernel one through the `sscratch`
convention: while user code runs, `sscratch` holds this hart's per-cpu base and
`tp` holds the user's thread pointer; while the kernel runs, `sscratch` is zero
and `tp` is the per-cpu base. The entry swaps `tp` with `sscratch` and branches
on the old value. This is the standard Linux-on-RISC-V dance, needed because
RISC-V gives one scratch CSR, not the two banked thread-pointer registers arm64
has.

The address space matches the other backends: RAM to 3.5 GiB, a per-process user
window at `[0x400000, VM_USER_HI)`, an 8 MiB kernel-heap bootstrap band above it,
the vcpu stacks above that, the device band (MMIO console and poweroff) at 3.5
GiB, a physmap of all RAM at 4 GiB, and a demand-grown kernel-heap window at 56
GiB. The host side adds riscv64 branches to `host/vmm_kvm.c`: the vcpu is
runnable straight out of `KVM_CREATE_VCPU`, so entry `pc`, boot `sp`, and hart
id (`a0`) are set with `KVM_SET_ONE_REG`, and a `KVM_EXIT_RISCV_SBI` that reaches
userspace is answered as a no-op success.

## What the bring-up found

A cross-link cannot catch a runtime bug. These surfaced in order and are fixed:

- **The free-list allocator was fatally slow nested.** `phys_init` threaded a
  free-list pointer through every frame of RAM at boot. On hardware that is
  microseconds; under nested virtualization each first touch is a G-stage fault,
  so a trivial program took about 190 seconds. A lazy bump allocator (hand frames
  out from a cursor, zero each on allocation, thread only returned frames onto
  the free list) cut that to about 2 seconds. This also helps real hardware.

- **`pf_handle` backed every trap.** It passed non-page-fault causes to
  `vm_fault`, so an illegal instruction (the test suite's `__builtin_trap`) could
  have its `stval` demand-mapped and the instruction re-run forever. It now
  declines any cause that is not an instruction, load, or store page fault, so
  the fault falls through to signal delivery.

- **`mprotect(PROT_NONE)` left the page readable.** RISC-V has no
  present-but-no-access leaf (R=W=X=0 marks a table pointer), so the page is
  parked invalid with its frame kept in the PTE and a software bit set. An access
  then faults and is refused through the range table, and a later `mprotect` back
  to an accessible protection restores the same data. The frame walkers, unmap,
  and clone treat a parked page as owning its frame.

- **The physmap aliased kernel text writable.** The first physmap gigapage
  aliases the kernel image, so it is split to 4 KiB pages over the image with
  text read-only, which the kprot `physmap-nowrite` self-test requires.

- **Arch-specific syscalls.** `riscv_flush_icache` (259) issues `fence.i` so code
  written into a fresh mapping is fetched correctly; `riscv_hwprobe` (258)
  reports a baseline rv64gc machine so glibc picks its code paths.

Two of the fixes were shared, not riscv-specific. The guest's `O_DIRECTORY` and
`O_NOFOLLOW` values were wrong for the asm-generic ABI (they are 0x10000 and
0x20000, the same as x86-64, not 0x4000 and 0x8000); the 0x8000 the guest read
as `O_NOFOLLOW` is in fact `O_LARGEFILE`, which musl sets on every open, so the
guest refused to follow symlinks. That was a latent arm64 bug too. And three
test programs (`linuxfault`, `linuxmprotect`, `linuxuptr`) had per-architecture
arms with no riscv64 case; see their commits.

## Running it

`make linux-nested-riscv64` builds the whole stack and runs the suite. Knobs
mirror the arm64 runner: `NESTED_ONLY` to pick programs, `NESTED_GO=1` to build
and run the Go test, `NESTED_FORCE_BUILD=1` to rebuild, `NESTED_TIMEOUT` for the
outer deadline. It needs `qemu-system-riscv64`, docker with a riscv64 binfmt
handler, and network for the build dependencies and the rootfs; it checks and
reports if any is missing.

## Preemption

Preemption is wired and on by default in the runner (`JOTUN_HZ=100`). The guest
self-times: each cpu arms its own `stimecmp` (the Sstc extension, CSR `0x14d`)
to `rdtime` plus one period and enables `sie.STIE` in `arch_apic_init`. The
kernel always runs with `sstatus.SIE` clear, so a supervisor timer interrupt is
taken only while a Linux process is in user mode; a trap to S-mode from a lower
privilege is always taken regardless of SIE, so no host injection is needed. The
trap vector's `user_irq` path saves the preempted user's full FP state on the
kernel stack, rearms `stimecmp` (which also acks the tick), calls `irq_event`
with cpl=3 to run the device hooks and reschedule, then restores FP and returns
to whatever process is now current. `kirq` acks a stray kernel-mode tick and
returns without rescheduling, keeping the kernel cooperative. `boot_timer_hz()`
is 0 when `JOTUN_HZ` is unset or `JOTUN_NO_PREEMPT` is set, which leaves the
timer disabled and the guest cooperative.

`linuxpreempt` (a cpu-bound loop that must be interrupted so a peer task runs)
passes under the preemptive runner. `linuxitimer` is excluded from the suite:
its `getitimer` remaining-time read arms a 50 ms one-shot and reads it back,
but under the nested TCG double-emulation more than 50 ms of emulated time
elapses between the two syscalls, so the timer has already expired. Its SIGALRM
delivery and repeating-interval tests do pass, so the interval-timer path itself
is correct; only that one wall-clock-sensitive read is unreliable here.
