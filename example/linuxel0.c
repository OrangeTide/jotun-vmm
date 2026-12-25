/* linuxel0.c : verify EL0 privilege isolation on arm64 (and CPL3 on x86-64).
 *
 * Checks that user space cannot read or write kernel-only mappings (9P ring,
 * boot block, kernel image, kernel heap, physmap), cannot execute EL1 system
 * register reads, cannot escalate via sigreturn pstate tampering, and can still
 * read the user virtual counter (cntvct_el0). */
#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>

static int failures;

static void
check_killed(const char *name, void (*fn)(void))
{
    pid_t p = fork();
    if (p < 0) {
        printf("[FAIL] %s: fork failed\n", name);
        failures++;
        return;
    }
    if (p == 0) {
        fn();
        _exit(0);
    }
    int st = 0;
    if (waitpid(p, &st, 0) < 0) {
        printf("[FAIL] %s: waitpid failed\n", name);
        failures++;
        return;
    }
    if (WIFSIGNALED(st)) {
        printf("[ok]   %s (signal %d)\n", name, WTERMSIG(st));
    } else {
        printf("[FAIL] %s: survived (exit %d)\n", name, WEXITSTATUS(st));
        failures++;
    }
}

static uintptr_t probe_addr;
static int probe_write;

static void
do_probe(void)
{
    volatile uint32_t *p = (volatile uint32_t *)probe_addr;
    if (probe_write)
        *p = 0xdeadbeefU;
    else
        (void)*p;
}

static void
check_addr(const char *name, uintptr_t addr)
{
    char buf[96];
    probe_addr = addr;
    probe_write = 0;
    snprintf(buf, sizeof(buf), "read %s (0x%lx)", name, (unsigned long)addr);
    check_killed(buf, do_probe);
    probe_write = 1;
    snprintf(buf, sizeof(buf), "write %s (0x%lx)", name, (unsigned long)addr);
    check_killed(buf, do_probe);
}

#if defined(__aarch64__)
static void
do_mrs_sctlr(void)
{
    uint64_t v;
    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(v));
    (void)v;
}

static volatile int got_sigusr1;

static void
sigusr1_tamper(int sig, siginfo_t *si, void *uctx)
{
    (void)sig;
    (void)si;
    ucontext_t *uc = (ucontext_t *)uctx;
    /* Attempt to forge EL1h (0x5) and mask DAIF in saved pstate. */
    uc->uc_mcontext.pstate = 0x3c5ULL;
    got_sigusr1 = 1;
}

static void
do_sigreturn_escalate(void)
{
    struct sigaction sa = { 0 };
    sa.sa_sigaction = sigusr1_tamper;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGUSR1, &sa, NULL);
    raise(SIGUSR1);
    if (!got_sigusr1)
        _exit(2);
    /* If sigreturn dropped us into EL1, this kernel read would succeed. */
    volatile uint32_t *p = (volatile uint32_t *)0x200000UL;
    (void)*p;
}
#endif

int
main(void)
{
#if defined(__aarch64__)
    check_addr("9p ring", 0x4000UL);
    check_addr("boot block", 0x6000UL);
    check_addr("kernel image", 0x200000UL);
    check_addr("kernel heap band", 0xdf000000UL);
    check_addr("physmap", 0x100006000UL);
    check_addr("kheap va", 0x200000000UL);

    check_killed("mrs sctlr_el1", do_mrs_sctlr);
    check_killed("sigreturn pstate escalation", do_sigreturn_escalate);

    uint64_t t1 = 0, t2 = 0;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(t1));
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(t2));
    if (t2 >= t1) {
        printf("[ok]   cntvct_el0 readable at EL0\n");
    } else {
        printf("[FAIL] cntvct_el0 went backwards\n");
        failures++;
    }
#else
    check_addr("9p ring", 0x4000UL);
    check_addr("boot block", 0x6000UL);
    check_addr("kernel image", 0x100000UL);
    check_addr("kernel heap band", 0xdf000000UL);
    check_addr("physmap", 0x100006000UL);
    check_addr("kheap va", 0x200000000UL);
#endif

    if (failures) {
        printf("linuxel0: %d FAILURES\n", failures);
        return 1;
    }
    printf("linuxel0: ALL PASSED\n");
    return 0;
}
