/* jotun_boot.h : the host-to-guest boot parameter block.
 *
 * The host writes one of these into guest RAM at a fixed low address before the
 * vcpu starts; the guest library OS reads it at boot. Shared verbatim by host
 * and freestanding guest, so it uses only fixed-width integer types and a
 * fixed layout, no pointers. See jotun_abi.h for the rest of the low-memory
 * map; the boot block sits one page above the ring. */

#ifndef JOTUN_BOOT_H
#define JOTUN_BOOT_H

#include <stdint.h>

/* Fixed guest-physical address of the boot block, above the ring and below the
 * guest image. */
#define JOTUN_BOOT_BASE     0x6000u

/* Sentinel and version, so the guest can tell a block was placed and that the
 * two sides agree on the layout. */
#define JOTUN_BOOT_MAGIC    0x4a4f5442u     /* a fixed sentinel, "JOTB" */
#define JOTUN_BOOT_VERSION  10u

/* console_flags bits. INTERACTIVE marks a guest whose console is wired to a
 * live host terminal: stdin delivers keystrokes and the guest runs a tty line
 * discipline. Without it the console is output-only and a read returns EOF. */
#define JOTUN_CONSOLE_INTERACTIVE  0x1u

/* Byte budget for the packed string blob. The whole block is one page. */
#define JOTUN_BOOT_BLOB_MAX 2400u

/* Writable-mount guest prefixes. The host lists the guest-visible mountpoint of
 * each writable host mount here (for example "/out"); the guest routes a
 * create or write under one of these prefixes to the host over 9P instead of to
 * its in-RAM overlay. A handful is plenty: a build usually has one output tree. */
#define JOTUN_BOOT_RWMOUNT_MAX  8
#define JOTUN_BOOT_RWMOUNT_LEN  64

/* The parameter block. argc argument strings followed by envc environment
 * strings live in blob[], each NUL-terminated and concatenated in order; the
 * kernel command line follows them (cmdline_len bytes, no terminator counted),
 * then the initial working directory (cwd_len bytes, likewise unterminated).
 * blob_len is the total bytes used. The init program is argv[0]. Version 7
 * added cwd_len; version 6 blocks had no working directory. Version 10 added
 * the entropy seed. */
struct jotun_bootinfo {
    uint32_t magic;
    uint32_t version;
    uint64_t ram_size;              /* total guest RAM in bytes */
    uint32_t argc;                  /* argument strings in blob */
    uint32_t envc;                  /* environment strings after them */
    uint32_t blob_len;              /* bytes used in blob */
    uint32_t nrwmount;              /* writable-mount prefixes in rwmount[] */
    char     rwmount[JOTUN_BOOT_RWMOUNT_MAX][JOTUN_BOOT_RWMOUNT_LEN];
    /* Out-of-band immutability hints for the guest's 9P file cache, kept off
     * the 9P2000.L wire. imm_root is 1 when "/" is a content-addressed bundle;
     * immmount[] lists grafted bundle prefixes and mutmount[] lists grafted
     * host-directory prefixes (both ro and rw, since the host can change them). */
    uint32_t imm_root;
    uint32_t nimmmount;
    char     immmount[JOTUN_BOOT_RWMOUNT_MAX][JOTUN_BOOT_RWMOUNT_LEN];
    uint32_t nmutmount;
    char     mutmount[JOTUN_BOOT_RWMOUNT_MAX][JOTUN_BOOT_RWMOUNT_LEN];
    /* Preemption-timer parameters. timer_hz is the tick rate the host drives
     * (0 when no timer is running). timer_ticks is a monotonic counter the host
     * increments once per tick, in wall time, independent of the guest's
     * interrupt state; the guest reads it for a real clock. 8-byte aligned so a
     * guest load and the host store are each atomic. */
    uint32_t timer_hz;
    uint32_t _pad_timer;
    uint64_t timer_ticks;
    /* How an asynchronous interrupt (the preemption tick) reaches an arm64
     * guest, chosen by the host backend. JOTUN_IRQ_* in jotun_abi.h. x86 guests
     * ignore it (they use the local APIC). 0 (JOTUN_IRQ_LINE) is the safe
     * default a pre-v4 or line-model host leaves. */
    uint32_t irq_model;
    uint32_t _pad_irq;
    /* The host's real wall-clock time at boot, in Unix seconds, or 0 when the
     * host does not supply one. The guest bases its realtime clock on this plus
     * the elapsed tick count, so a file it creates is stamped near real time and
     * is newer than host-mounted sources (which carry their real host mtimes).
     * Without it the guest would use a fixed epoch and autotools' "newly created
     * file is older than distributed files" sanity check fails on host mounts. */
    uint64_t boot_unix_time;
    /* Console wiring for the init program. See JOTUN_CONSOLE_* above. 0 (the
     * default a pre-v5 host leaves) means an output-only console. */
    uint32_t console_flags;
    /* Length of the kernel command line in blob[], placed right after the argv
     * and envp strings. The guest exposes it as /proc/cmdline. 0 when none. */
    uint32_t cmdline_len;
    /* Length of the initial working directory in blob[], right after the
     * kernel command line. Empty means the guest root. */
    uint32_t cwd_len;
    /* Length of the initial user spec ("uid[:gid]" or "user[:group]") in
     * blob[], right after cwd. Empty means root (0:0). */
    uint32_t user_len;
    /* Guest entropy seed (version 10): 32 bytes from the host OS random
     * source, filled fresh on every boot. The guest copies it into its
     * random generator before any process exists and zeroes this field, so
     * no guest process can read it back. An all-zero field means the host
     * supplied no seed; the guest refuses to run without one. It is the only
     * entropy a guest ever gets: there is no snapshot or restore path that
     * would replay it. */
    uint8_t  seed[32];
    uint8_t  blob[JOTUN_BOOT_BLOB_MAX];
};

#endif /* JOTUN_BOOT_H */
