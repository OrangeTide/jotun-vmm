/* riscv64.c : arch console, halt, and the S-mode seam for the RV64 guest.
 *
 * The guest runs in S-mode (VS-mode under KVM) with no port I/O, so the console
 * is a memory-mapped UART in the device band just above RAM, the same band the
 * other backends use. Halt is a store to the poweroff register, an MMIO exit the
 * host stops the run on.
 *
 * Per-cpu base: the kernel keeps its struct percpu pointer in tp (the standard
 * RISC-V kernel convention), read back by arch_get_percpu. sscratch is the
 * trap-entry swap slot: it holds the kernel per-cpu base while user code runs
 * and 0 while the kernel runs, so the trap vector (riscv64_linuxsys.S) can tell
 * a user trap from a kernel one and recover a scratch register. The user thread
 * pointer (TLS) rides in the trapframe and is restored into tp on the way back
 * to user, so arch_load_tls is a no-op here.
 *
 * ASIDs are not used in this first cut (arch_asid_bits returns 0, as on x86);
 * vmspace_switch flushes with sfence.vma. Per-ASID tagging is a later step.
 *
 * This backend is cross-compiled and structurally complete, but the riscv64
 * guest is not exercised at runtime yet: the host KVM-riscv backend and the
 * nested QEMU runner are the next arcs (see TODO "riscv64 guest backend"). */
#include "arch.h"
#include "print.h"
#include "boot.h"
#include "vmspace.h"

#include <stdint.h>

/* The device MMIO band just above guest RAM; must match the host's
 * MMIO_UART_BASE / MMIO_POWEROFF and the other backends' device band. The UART
 * is a PL011-style register block. */
#define UART_BASE   0xE0000000ull
#define UART_DR     (UART_BASE + 0x00)      /* data register */
#define UART_FR     (UART_BASE + 0x18)      /* flag register */
#define FR_RXFE     (1u << 4)               /* receive FIFO empty */
#define FR_TXFF     (1u << 5)               /* transmit FIFO full */
#define POWEROFF    0xE0010000ull

void
con_raw_putc(char c)
{
    volatile unsigned int *fr = (volatile unsigned int *)UART_FR;
    volatile unsigned int *dr = (volatile unsigned int *)UART_DR;

    while (*fr & FR_TXFF)
        ;
    *dr = (unsigned int)(unsigned char)c;
}

int
con_raw_getc(void)
{
    volatile unsigned int *fr = (volatile unsigned int *)UART_FR;
    volatile unsigned int *dr = (volatile unsigned int *)UART_DR;

    if (*fr & FR_RXFE)
        return -1;
    return (int)(*dr & 0xff);
}

void
arch_halt(void)
{
    *(volatile unsigned int *)POWEROFF = 1;
    for (;;)
        __asm__ volatile ("wfi");
}

/* ctx_switch (riscv64_ctx.S) pushes a 624-byte frame: ra then s0-s11 in the
 * first thirteen words, then the FP state (ARCH_FPSTATE_SIZE bytes at byte
 * offset 104). The restore loads them and rets to ra, so put entry in the ra
 * slot (word 0), zero the rest, and copy the caller's FP state (if any) into the
 * FP area. The frame is a multiple of 16 bytes, so sp stays aligned. Must stay
 * in step with riscv64_ctx.S. */
void *
stack_init_fp(void *stack, size_t size, void (*entry)(void),
              const void *fpstate)
{
    uintptr_t top = ((uintptr_t)stack + size) & ~(uintptr_t)15;
    uint64_t *sp = (uint64_t *)top - 78;    /* 624 bytes */

    for (int i = 0; i < 78; i++)
        sp[i] = 0;
    sp[0] = (uint64_t)(uintptr_t)entry;     /* ra: ret lands here */
    if (fpstate) {
        uint64_t *fp = (uint64_t *)((uint8_t *)sp + 104);
        const uint64_t *src = (const uint64_t *)fpstate;

        for (int i = 0; i < ARCH_FPSTATE_SIZE / 8; i++)
            fp[i] = src[i];
    }
    return sp;
}

void *
stack_init(void *stack, size_t size, void (*entry)(void))
{
    return stack_init_fp(stack, size, entry, NULL);
}

/* The trap vector (riscv64_linuxsys.S), installed in stvec. Direct mode (low two
 * bits 0): every trap enters at this one address, which demultiplexes on scause. */
extern char riscv_trap_vector[];

/* Implemented in linuxelf.c: print the faulting process's identity and arena. */
void linux_fault_ident(void);

static int
is_user_va(uint64_t va)
{
    return va >= VM_USER_LO && va < VM_USER_HI;
}

/* Print an unrecoverable S-mode fault and halt. Entered from the trap vector on
 * a fault that is not a demand-mappable page. A healthy guest never gets here; it
 * leaves a readable trail instead of vanishing. regs points at the saved
 * x1..x31 (regs[0] unused), scause/stval/sepc are the trap CSRs. */
void
riscv_fault_report(const uint64_t *regs, uint64_t scause, uint64_t stval,
                   uint64_t sepc, uint64_t sstatus)
{
    con_puts("\n*** S-mode fault ***\n  scause=");
    con_puthex(scause);
    con_puts(" stval=");
    con_puthex(stval);
    con_puts("\n  sepc=");
    con_puthex(sepc);
    con_puts(" sstatus=");
    con_puthex(sstatus);
    con_puts(" from=");
    con_puts((sstatus & (1ull << 8)) ? "S(kernel)" : "U(user)");  /* SPP */
    con_puts("\n  x1..x31:");
    for (int i = 1; i <= 31; i++) {
        con_puts(i % 4 == 1 ? "\n   " : " ");
        con_puthex(regs[i]);
    }
    if (!is_user_va(sepc)) {
        con_puts("\n  code@sepc=");
        con_puthex(*(const volatile uint32_t *)(uintptr_t)sepc);
    }
    linux_fault_ident();
    con_puts("\nhalted\n");
    arch_halt();
    for (;;)
        ;
}

/* Make freshly written code executable (see arch.h). RISC-V's instruction fetch
 * is not guaranteed to see recent data stores until a fence.i, so emit one. It
 * is a hart-local fence; on an SMP guest a loaded page is synced on the hart that
 * wrote it, and a cross-hart run is preceded by the scheduler's barriers. */
void
arch_sync_icache(void *addr, size_t len)
{
    (void)addr;
    (void)len;
    __asm__ volatile ("fence.i" ::: "memory");
}

/* Install the trap vector in stvec, direct mode. Every hart loads it. */
void
arch_traps_init(unsigned long id)
{
    (void)id;
    __asm__ volatile ("csrw stvec, %0" : : "r"((uintptr_t)riscv_trap_vector & ~3ul));
}

/* Enable the FPU: set sstatus.FS to Initial (0b01) so F/D instructions do not
 * trap. The kernel is built integer-only and never touches FP registers; FP
 * state crosses a task switch only through ctx_switch, which saves all of it. */
void
arch_fpu_init(void)
{
    uint64_t v;
    __asm__ volatile ("csrr %0, sstatus" : "=r"(v));
    v &= ~(3ull << 13);             /* clear FS */
    v |= (1ull << 13);              /* FS = Initial */
    __asm__ volatile ("csrw sstatus, %0" : : "r"(v));
}

static uint32_t kprot_caps;           /* what arch_cpu_harden enabled here */

uint32_t
arch_kprot(void)
{
    return kprot_caps;
}

/* Report the guarantees this cpu carries. On RISC-V S-mode cannot fetch
 * instructions from U pages at all (so KPROT_USER_NOEXEC holds unconditionally),
 * and with sstatus.SUM left clear it cannot load or store U pages either, which
 * is KPROT_USER_NOACCESS; the uaccess routines set SUM only around a user copy,
 * the way the arm64 backend toggles PAN. Kernel text is mapped read-execute and
 * every kernel data mapping is no-execute in the page tables (vmspace.c), giving
 * the two kernel guarantees. */
void
riscv_clear_sum(void)
{
    uint64_t v;
    __asm__ volatile ("csrr %0, sstatus" : "=r"(v));
    v &= ~(1ull << 18);             /* SUM = 0 */
    __asm__ volatile ("csrw sstatus, %0" : : "r"(v));
}

uint32_t
arch_cpu_harden(void)
{
    riscv_clear_sum();
    kprot_caps = KPROT_USER_NOACCESS | KPROT_USER_NOEXEC | KPROT_USER_PROT |
                 KPROT_KERNEL_NOEXEC | KPROT_KERNEL_NOWRITE;
    return kprot_caps;
}

/* ASIDs are not used in the first cut (vmspace_switch does a full sfence.vma),
 * so report 0 the way x86 does: the boot diagnostic then suppresses the line.
 * A later ASID allocator would probe satp.ASID width here. */
unsigned
arch_asid_bits(void)
{
    return 0;
}

/* The preemption timer. The kernel always runs with sstatus.SIE clear, so a
 * supervisor timer interrupt (STI) is taken only while a Linux process is in
 * user mode: a trap to S-mode from a lower privilege is always taken regardless
 * of SIE, while in S-mode SIE gates it off. Each cpu arms its own stimecmp (the
 * Sstc extension, CSR 0x14d) and enables sie.STIE; the trap vector rearms it
 * each tick through riscv_timer_ack. boot_timer_hz() is 0 when preemption is off
 * (JOTUN_HZ unset, or JOTUN_NO_PREEMPT), leaving the timer disabled and the
 * guest cooperative. The time CSR runs at the same rate arch_cycles_hz reports. */
#define RISCV_TIMEBASE_HZ 10000000ULL   /* time CSR ticks per second (QEMU virt) */
#define SIE_STIE          (1ull << 5)   /* sie: supervisor timer interrupt enable */

static uint64_t g_timer_period;         /* time-CSR ticks between preemptions */

static inline uint64_t
riscv_rdtime(void)
{
    uint64_t t;
    __asm__ volatile ("rdtime %0" : "=r"(t));
    return t;
}

/* Acknowledge the current tick and arm the next one. Writing stimecmp to a time
 * past the current time deasserts the pending STI, so this both rearms and acks.
 * Called from the trap vector on every timer interrupt. */
void
riscv_timer_ack(void)
{
    if (!g_timer_period)
        return;
    __asm__ volatile ("csrw 0x14d, %0" : : "r"(riscv_rdtime() + g_timer_period));
}

void
arch_apic_init(void)
{
    uint32_t hz = boot_timer_hz();
    if (!hz)
        return;                         /* preemption off: stay cooperative */
    g_timer_period = RISCV_TIMEBASE_HZ / hz;
    if (!g_timer_period)
        g_timer_period = 1;
    __asm__ volatile ("csrw 0x14d, %0" : : "r"(riscv_rdtime() + g_timer_period));
    __asm__ volatile ("csrs sie, %0" : : "r"(SIE_STIE) : "memory");
}

void
arch_set_kstack(uint64_t top)
{
    (void)top;                      /* x86 TSS.rsp0 only */
}

/* sstatus.SIE is the S-mode interrupt enable. */
void
arch_irq_enable(void)
{
    __asm__ volatile ("csrs sstatus, %0" : : "r"(1ull << 1) : "memory");
}

void
arch_irq_disable(void)
{
    __asm__ volatile ("csrc sstatus, %0" : : "r"(1ull << 1) : "memory");
}

unsigned long
arch_irq_save(void)
{
    unsigned long f;
    /* csrrc returns the old sstatus and clears SIE atomically. */
    __asm__ volatile ("csrrc %0, sstatus, %1" : "=r"(f) : "r"(1ull << 1) : "memory");
    return f & (1ull << 1);
}

void
arch_irq_restore(unsigned long flags)
{
    if (flags & (1ull << 1))
        __asm__ volatile ("csrs sstatus, %0" : : "r"(1ull << 1) : "memory");
    else
        __asm__ volatile ("csrc sstatus, %0" : : "r"(1ull << 1) : "memory");
}

/* Per-cpu base in tp; sscratch is the trap swap slot, 0 while the kernel runs
 * (see the file header), so a kernel fault before the first user entry is still
 * decoded as a kernel trap. */
void
arch_set_percpu(void *p)
{
    __asm__ volatile ("mv tp, %0; csrw sscratch, zero" : : "r"(p) : "memory");
}

void *
arch_get_percpu(void)
{
    void *p;
    __asm__ volatile ("mv %0, tp" : "=r"(p));
    return p;
}

void
arch_cpu_relax(void)
{
    /* The Zihintpause `pause` hint, spelled as its word so no -march is needed;
     * it decodes as a fence on parts without the extension, which is harmless. */
    __asm__ volatile (".insn i 0x0F, 0, x0, x0, 0x010" ::: "memory");
}
