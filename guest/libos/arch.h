/* arch.h : the arch interface the library OS core depends on.
 *
 * Each supported host provides these in its arch/<arch>.c. The core and the
 * portable helpers call only through this seam, so bringing up a new arch is a
 * matter of supplying a console byte sink and a way to stop the machine. */
#ifndef LIBOS_ARCH_H
#define LIBOS_ARCH_H

#include <stddef.h>
#include "kprot.h"

#include <stdint.h>

/* Write one byte to the console device, blocking until it accepts the byte.
 * This is the raw arch sink; the portable con_putc (print.h) funnels through
 * it and also feeds any sink registered with con_set_sink. */
void con_raw_putc(char c);

/* Read one byte from the console device without blocking: returns the byte
 * (0-255) when the UART has one, or -1 when none is waiting. The host fills the
 * UART receive path from the terminal only for an interactive guest; otherwise
 * this always returns -1. */
int con_raw_getc(void);

/* Stop the vcpu for good. Does not return. On x86-64 this is HLT; on arm64 it
 * is a store to the poweroff register. */
void arch_halt(void);

/* Lay out a fresh stack so the first switch into it "returns" to entry with a
 * clean callee-saved set. Returns the stack pointer to hand to ctx_switch.
 * entry must not return; a task's entry is a trampoline that exits instead. */
void *stack_init(void *stack, size_t size, void (*entry)(void));

/* Size of the arch FP save area arch_fpstate_save fills: the full vector
 * state (arm64 q0-q31 plus FPSR/FPCR; x86-64 XSAVE/FXSAVE). Buffers handed to
 * arch_fpstate_save or stack_init_fp are this size. */
#if defined(__aarch64__)
#define ARCH_FPSTATE_SIZE 528
#elif defined(__riscv)
/* RV64 F/D: 32 double registers (8 bytes each) plus fcsr, with headroom. */
#define ARCH_FPSTATE_SIZE 512
#else
#define ARCH_FPSTATE_SIZE 1024
#endif

/* Like stack_init, but the first switch into the task also restores the FP
 * state in fpstate (ARCH_FPSTATE_SIZE bytes, as arch_fpstate_save wrote it);
 * NULL enters with a zeroed FP state. Fork and thread clone pass the parent's
 * live state so the child resumes with its parent's vector registers. */
void *stack_init_fp(void *stack, size_t size, void (*entry)(void),
                    const void *fpstate);

/* Save the current FP/vector state to dst (ARCH_FPSTATE_SIZE bytes, 64-byte
 * aligned on x86-64), and restore it from src. */
void arch_fpstate_save(void *dst);
void arch_fpstate_restore(const void *src);

/* Write a valid all-zero FP state to dst without disturbing the caller's
 * live FP state, and zero the live FP state in place. */
void arch_fpstate_zero(void *dst);
void arch_fpstate_zero_current(void);

/* Save the current callee-saved context and the full FP state to *oldsp
 * (unless oldsp is NULL, as on the first switch away from a context never to
 * be resumed), load newsp, and return into the context stored there.
 * Preserves the interrupt-enable state per context, so a resumed context
 * keeps its own masking. Saving the whole vector state makes the switch
 * transparent to a Linux process parked mid-syscall, whose caller-saved
 * vector registers are live user state the ABI would otherwise let the
 * switch (and the next task) clobber. */
void ctx_switch(void **oldsp, void *newsp);

/* Bring up the MMU early, before the heap or any atomic runs. On AArch64 the
 * guest boots with the MMU off, where all memory is Device and the exclusive
 * instructions that back the atomics fault; this installs a boot-time identity
 * map (the low RAM Normal, the device band Device) and enables translation, so
 * the per-cpu heap locks work from the start. On x86 paging is already on and
 * this is a no-op. Must run first on every cpu, before cpu_init touches a lock. */
void arch_mmu_init(void);

/* Make freshly written code at [addr, addr+len) executable: clean the data
 * writes to the point of unification and invalidate the instruction cache over
 * the range. Needed on arches whose instruction cache is not coherent with data
 * stores (arm64), so a loaded or copied program is fetched correctly. The ELF
 * loader calls this after writing each segment. On x86 the caches are coherent
 * and this is a no-op. */
void arch_sync_icache(void *addr, size_t len);

/* Install the trap tables (GDT and IDT on x86) and the event interrupt gate.
 * Must run before any task starts, since a task runs with interrupts enabled
 * and a tick could arrive. id is the calling cpu, used to pick its own TSS and
 * interrupt-stack (IST) stacks. On arm64 this is a stub for now. */
void arch_traps_init(unsigned long id);

/* Enable the floating-point and SIMD unit on this cpu, so code built with the
 * FPU on (the guest rasterizer) can run. The rest of the library OS is built
 * integer-only and never touches these registers; FP state crosses a context
 * boundary only at a task switch (which saves all of it, see ctx_switch) or
 * around a preemptive interrupt (which saves it around the handler). Must
 * run once per cpu at boot, before any task starts. */
void arch_fpu_init(void);
/* Enable this cpu's kernel/user isolation features (PAN and PXN, SMAP and
 * SMEP, NX) and return the guarantees now in force (kprot.h). Per-cpu; a
 * feature the cpu lacks is simply absent from the result. */
uint32_t arch_cpu_harden(void);

/* The number of ASID bits this cpu implements, for the diagnostic boot print
 * and (later) a 16-bit ASID allocator. On arm64 this reads
 * ID_AA64MMFR0_EL1.ASIDBits: 8 or 16. On x86-64, which uses no ASIDs (every
 * CR3 write flushes), it returns 0, meaning not applicable. */
unsigned arch_asid_bits(void);

/* Enable this cpu's interrupt controller so it can receive the event vector
 * (the preemption tick and device events) from the host's in-kernel APIC. On
 * x86 this turns on the local APIC in x2APIC mode; the ISR sends EOI. Must run
 * once per cpu at boot. On arm64 this is a stub for now. */
void arch_apic_init(void);

/* Set this cpu's ring-0 stack for an interrupt taken from ring 3 (TSS.rsp0), so
 * a Linux user thread that is preempted lands on its own kernel stack. Called by
 * the Linux resume hook with the thread's kstack top. x86 only; stub elsewhere. */
void arch_set_kstack(uint64_t top);

/* Enable and disable asynchronous interrupts on this cpu. */
void arch_irq_enable(void);
void arch_irq_disable(void);

/* Save-and-disable interrupts, returning the prior state, and restore it.
 * Used to guard scheduler-critical regions against preemption. */
unsigned long arch_irq_save(void);
void arch_irq_restore(unsigned long flags);

/* Per-cpu base pointer: set it once per vcpu at boot, then read it to find
 * this cpu's private data. Backed by the GS base on x86 and TPIDR_EL1 on
 * arm64. */
void arch_set_percpu(void *p);
void *arch_get_percpu(void);

/* Spin-wait hint for a contended lock (pause / yield). */
void arch_cpu_relax(void);

#endif /* LIBOS_ARCH_H */
