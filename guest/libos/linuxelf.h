/* linuxelf.h : the M16.1 Linux binary-compat spike entry point.
 *
 * linux_elf_run loads a static, non-PIE Linux x86-64 ELF from the bundle and
 * runs it under a SYSCALL trap, servicing the handful of syscalls a musl
 * "hello" needs. This is an experiment to learn what full Linux binary support
 * would take, not a supported feature. On non-x86-64 targets it is a stub. */
#ifndef LINUXELF_H
#define LINUXELF_H

#include <stdint.h>

/* Load and run the named bundle file as a Linux program. Prints progress and
 * the exit status to the console. Returns when the program exits. */
void linux_elf_run(const char *file);

/* Inject one input byte into the guest console TTY (used by kernel input
 * drivers such as the USB HID keyboard driver). */
void con_input_push(uint8_t c);

#endif /* LINUXELF_H */
