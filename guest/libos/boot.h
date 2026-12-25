/* boot.h : access to the host-supplied boot parameters.
 *
 * The host places a jotun_bootinfo block in guest RAM before the vcpu starts.
 * These helpers read it; they are valid only after boot_init has validated the
 * block. */
#ifndef LIBOS_BOOT_H
#define LIBOS_BOOT_H

#include <stdint.h>

/* Validate and latch the boot block. Returns 0 on success, -1 if the block is
 * absent or its magic or version does not match. */
int boot_init(void);

/* Total guest RAM in bytes, or 0 if boot_init failed. */
uint64_t boot_ram_size(void);

/* Number of argument strings the host passed. */
int boot_argc(void);

/* The i-th argument string, or NULL if i is out of range. Points into the boot
 * block, which stays mapped for the life of the guest. */
const char *boot_argv(int i);

/* Number of writable-mount guest prefixes the host declared. */
int boot_nrwmount(void);

/* The i-th writable-mount prefix (for example "/out"), or NULL if out of range.
 * Points into the boot block, mapped for the life of the guest. */
const char *boot_rwmount(int i);

/* Out-of-band immutability hints for the 9P file cache. */
int boot_imm_root(void);
int boot_nimmmount(void);
const char *boot_immmount(int i);
int boot_nmutmount(void);
const char *boot_mutmount(int i);

/* The preemption-timer rate in ticks per second, or 0 when no timer is running
 * (then there is no host-driven clock and callers fall back to the cycle
 * counter). Constant for the life of the guest. */
uint32_t boot_timer_hz(void);

/* The current monotonic tick count. The host advances it in wall time, so a
 * fresh read reflects elapsed real time even across an interrupts-off stretch.
 * Zero when no timer is running. */
uint64_t boot_timer_ticks(void);

/* How the preemption tick is delivered to this (arm64) guest: JOTUN_IRQ_LINE or
 * JOTUN_IRQ_GICV3 (jotun_abi.h). Chosen by the host backend; the arm64 IRQ path
 * reads it to pick its acknowledge mechanism. */
uint32_t boot_irq_model(void);

/* The host's real wall-clock time at boot, in Unix seconds, or 0 when the host
 * supplied none. The realtime clock bases itself on this. */
uint64_t boot_unix_time(void);

/* Number of environment strings the host passed (after the arguments), and the
 * i-th one ("NAME=value"), or NULL if out of range. The host supplies these
 * only for an interactive guest; otherwise the count is 0. */
int boot_envc(void);
const char *boot_envp(int i);

/* Nonzero when the host wired this guest's console to a live terminal: stdin
 * delivers keystrokes and the init program should run a tty line discipline. */
int boot_console_interactive(void);

/* The kernel command line the host supplied (served as /proc/cmdline), or NULL
 * when none. It is not NUL-terminated; *len receives its length in bytes. */
const char *boot_cmdline(uint32_t *len);

/* The initial working directory the host supplied (an image's WorkingDir or a
 * manifest cwd), or NULL for the guest root. It is not NUL-terminated; *len
 * receives its length in bytes. */
const char *boot_cwd(uint32_t *len);

/* The initial user spec ("uid[:gid]" or "user[:group]") the host supplied, or
 * NULL for root. Not NUL-terminated; *len receives its length in bytes. */
const char *boot_user(uint32_t *len);

/* Nonzero when verbose guest diagnostics are enabled (cmdline contains
 * "debug" or "jotun.debug", or guest env contains "JOTUN_DEBUG=1"). */
int boot_debug(void);

/* Nonzero when the cmdline asks the boot to refuse any cpu lacking a kernel
 * isolation guarantee (kprot.h): the token kprot=require. */
int boot_kprot_require(void);

/* Nonzero when the cmdline asks for the kprot boot self-test (kprobe.c):
 * the token kprot.test. */
int boot_kprot_test(void);

/* Copy the host's 32-byte entropy seed into out and zero the field in the
 * boot block, so no guest process can read it afterwards. Returns 0 on
 * success, -1 when the block is absent or the seed is all zero (the host
 * supplied none). Call once, before any process exists. */
int boot_take_seed(uint8_t *out);

#endif /* LIBOS_BOOT_H */
