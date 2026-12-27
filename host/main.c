#include <arpa/inet.h>
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include "vmm.h"
#include "elf.h"
#include "uart.h"
#include "jotun_abi.h"
#include "jotun_boot.h"
#include "jotun_9p.h"
#include "jotun_net.h"
#ifdef JOTUN_USB
#include "jotun_usb.h"
#endif
#include "p9srv.h"
#include "p9mem.h"
#include "p9smolvfs.h"
#include "p9overlay.h"
#include "p9graft.h"
#include "p9hostdir.h"
#include "manifest.h"
#include "bundlepull.h"
#include "runconf.h"
#include "net.h"
#include "version.h"
#ifdef JOTUN_USB
#include "usb.h"
#endif

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

/* This host runs native-arch guests (KVM and HVF both run the host CPU), so the
 * build arch is the guest arch, and this token selects the matching variant in
 * a multi-arch image. The tokens match uname -m. */
#if defined(__x86_64__)
#define JOTUN_ARCH "x86_64"
#elif defined(__aarch64__)
#define JOTUN_ARCH "aarch64"
#elif defined(__riscv)
#define JOTUN_ARCH "riscv64"
#else
#define JOTUN_ARCH "unknown"
#endif

/* The path a bootable kernel is lifted from inside an image's arch root. */
#define JOTUN_KERNEL_PATH "boot/kernel"

/* Guest physical RAM mapped at address 0. 8 MiB is ample for the native demo
 * guests, but a Linux binary-compat guest (M16) needs a real heap for the
 * foreign program's malloc arenas, and real build tools are large: a single
 * cc1plus or V8 translation unit can want 1 to 2 GiB. 2 GiB gives the per-process
 * user window (RAM less 16 MiB) that much room and leaves the top 16 MiB for the
 * vcpu stacks. The device MMIO band sits just above RAM at 3.5 GiB, in
 * [3.5 GiB, 3.5 GiB + 32 MiB), and the physmap is at 4 GiB, so a doorbell store
 * still faults out to the host instead of landing in RAM, and RAM plus the band
 * stay below the x86 in-kernel IOAPIC/local-APIC MMIO at 0xfec00000/0xfee00000.
 * This must match VM_RAM_SIZE in the guest's per-arch vmspace headers, which
 * derive the window and physmap from it. */
#define GUEST_RAM_SIZE      (7ull * 512 * 1024 * 1024)      /* 3.5 GiB low RAM */
#define GUEST_HIGH_RAM_BASE 0x100000000ull                  /* 4 GiB */
#define GUEST_RAM_MAX       (32ull * 1024 * 1024 * 1024)    /* 32 GiB ceiling */

/* Each vcpu gets its own 512 KiB stack, carved from the top of RAM downward, so
 * vcpus sharing one guest image do not clobber each other's stacks. */
#define STACK_SLOT     (512u * 1024)
#define MAX_VCPUS      8

/* The guest places its kernel heap just below the top of RAM (VM_KHEAP_HI in
 * the guest's arch/x86_64_vmspace.h is RAM top less 8 MiB). The vcpu stacks
 * carve down from RAM top, so all of them together must fit in that top 8 MiB
 * and never dip into the heap band. */
#define GUEST_STACK_FLOOR (GUEST_RAM_SIZE - 8u * 1024 * 1024)
_Static_assert(GUEST_RAM_SIZE - (uint64_t)MAX_VCPUS * STACK_SLOT >= GUEST_STACK_FLOOR,
               "vcpu stacks would overlap the guest kernel heap band");

/* The host runs up to this many guests in one process, each its own VM. */
#define MAX_GUESTS     8

/* Process-wide host state touched by every vcpu thread. The console and its
 * lock are shared across the process; per-guest state lives in struct guest. */
static uart_16550 uart;
static pthread_mutex_t dev_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned long max_exits;     /* 0 means no cap */
static struct vswitch *g_vswitch;   /* in-host name service, shared by guests */

struct guest;                       /* defined below; vcpu_ctx points back to it */

struct vcpu_ctx {
    int index;
    struct guest *owner;        /* the guest this vcpu belongs to */
    vmm_vm_t *vm;
    uint64_t entry;
    uint64_t sp;
    int rc;
    vmm_vcpu_t *vcpu;           /* published by the thread for the timer */
    volatile int live;          /* 1 while the vcpu is running */

    /* Idle/wake rendezvous: a guest cpu with no work stores to the idle
     * doorbell and this thread blocks here until another cpu's wake doorbell
     * store signals it. */
    pthread_mutex_t idle_m;
    pthread_cond_t idle_c;
    int woken;
};

/* Guest physical memory as the host sees it, identity-mapped for now (guest
 * physical address N is host byte N of this buffer). */
struct guest_mem {
    uint8_t *base;          /* low RAM [0, GUEST_RAM_SIZE) */
    uint64_t size;          /* total RAM (low + high) */
    uint8_t *high_base;     /* high RAM [4 GiB, 4 GiB + high_size), or NULL */
    uint64_t high_size;     /* bytes of high RAM */
};

/* One guest domain: its VM and RAM, its vcpu table, and the devices that share
 * its channels. There is one instance today (g); M10 grows this to several so
 * the host can run and composite multiple guests. These fields were file-scope
 * singletons; for now they are reached through the single g, and a later step
 * threads a struct guest * through the call graph so each guest is addressed by
 * pointer rather than by this global. */
struct guest {
    int gid;                    /* 0..nguests-1 */
    vmm_vm_t *vm;
    struct guest_mem gm;
    elf_image img;

    struct vcpu_ctx ctx[MAX_VCPUS];
    pthread_t threads[MAX_VCPUS];
    int nvcpus;

    struct netdev *netdev;      /* net provider sharing this guest's channel */
#ifdef JOTUN_USB
    struct usbdev *usbdev;      /* USB takeover provider for this guest */
#endif
    struct p9srv p9;            /* 9P server, guarded by dev_lock */
    struct net_policy policy;   /* net rules for this guest */
    struct manifest manifest;   /* this guest's domain config, if from -m */
};

static struct guest guests[MAX_GUESTS];
#ifdef JOTUN_USB
static struct usb_rule g_cli_usb[MANIFEST_MAXUSB];
static int g_ncli_usb;
#endif

/* The preemption-timer rate (JOTUN_HZ), 0 when disabled. Set once before guest
 * bring-up and read by setup_bootinfo, so the guest learns it at boot. */
static unsigned g_timer_hz;
static int nguests;

static void
vcpu_wake(struct vcpu_ctx *c)
{
    pthread_mutex_lock(&c->idle_m);
    c->woken = 1;
    pthread_cond_signal(&c->idle_c);
    pthread_mutex_unlock(&c->idle_m);
}

static void
vcpu_idle_wait(struct vcpu_ctx *c)
{
    pthread_mutex_lock(&c->idle_m);
    while (!c->woken)
        pthread_cond_wait(&c->idle_c, &c->idle_m);
    c->woken = 0;
    pthread_mutex_unlock(&c->idle_m);
}

/* Rouse every vcpu of one guest for a device event: inject the event interrupt
 * into its running vcpus (breaking their run so the guest ISR fires) and wake
 * any that are idle (so they leave the idle rendezvous and recheck). The net
 * poll thread calls this (with the owning guest as ctx) when a socket a guest
 * task waits on becomes ready.
 * Only this guest's vcpus are touched, so one guest's device traffic never
 * disturbs another. */
static void
rouse_vcpus(void *ctx)
{
    struct guest *gp = ctx;

    for (int i = 0; i < gp->nvcpus; i++) {
        if (__atomic_load_n(&gp->ctx[i].live, __ATOMIC_SEQ_CST))
            vmm_vcpu_interrupt(gp->ctx[i].vcpu, JOTUN_EVENT_VECTOR);
        vcpu_wake(&gp->ctx[i]);     /* also leave the idle rendezvous */
    }
}

/* Interactive console: the host terminal is put in raw mode so every keystroke
 * reaches the guest byte for byte, and an input thread feeds those bytes into
 * the UART receive ring, rousing the console-owning guest so a parked reader
 * wakes. The guest runs the tty line discipline (echo, line editing, raw mode);
 * the host only clears its own cooked input so nothing is swallowed on the way.
 * ISIG is left on, so Ctrl-C still stops the sandbox; signals are not yet
 * forwarded to the guest. */
static struct termios saved_tio;
static int raw_active;

static void
console_restore(void)
{
    if (raw_active) {
        tcsetattr(STDIN_FILENO, TCSANOW, &saved_tio);
        raw_active = 0;
    }
}

static void
console_sig_restore(int sig)
{
    console_restore();
    signal(sig, SIG_DFL);
    raise(sig);
}

/* Put stdin in raw mode, keeping ISIG so Ctrl-C reaches the host. Returns 0 on
 * success, -1 if stdin is not a terminal. */
static int
console_raw_enable(void)
{
    struct termios t;

    if (tcgetattr(STDIN_FILENO, &saved_tio) != 0)
        return -1;
    t = saved_tio;
    /* Clear cooked input so CR, flow control, and parity never swallow a byte;
     * the guest's line discipline maps CR and echoes. Keep OPOST on the output
     * side so the host still turns the guest's '\n' into CR+LF. */
    t.c_iflag &= ~(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
    t.c_lflag &= ~(ICANON | ECHO | IEXTEN);
    t.c_cflag |= CS8;
    t.c_cc[VMIN] = 1;
    t.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSANOW, &t) != 0)
        return -1;
    raw_active = 1;
    atexit(console_restore);
    signal(SIGINT, console_sig_restore);
    signal(SIGTERM, console_sig_restore);
    return 0;
}

/* Input thread: block on the terminal, push each burst of keystrokes into the
 * UART receive ring, and rouse the console guest so a task parked on a console
 * read wakes and drains them. Exits when the terminal reaches end of input. */
static void *
console_input_thread(void *arg)
{
    struct guest *gp = arg;
    unsigned char buf[256];

    for (;;) {
        ssize_t n = read(STDIN_FILENO, buf, sizeof buf);
        if (n <= 0)
            break;
        uart_rx_push(buf, (unsigned long)n);
        rouse_vcpus(gp);
    }
    return NULL;
}

/* Translate a guest-physical range to a host pointer, or NULL if it does not
 * fit entirely within guest RAM. Every guest-supplied address is checked here
 * before the host dereferences it. */
static void *
gpa_to_host(struct guest *gp, uint64_t gpa, uint64_t len)
{
    if (gpa > gp->gm.size || len > gp->gm.size - gpa)
        return NULL;
    return gp->gm.base + gpa;
}

/* Whether an environment list already carries NAME. */
static int
boot_env_has(char **envv, int nenv, const char *name)
{
    size_t nlen = strlen(name);
    for (int i = 0; i < nenv; i++) {
        const char *eq = strchr(envv[i], '=');
        if (eq && (size_t)(eq - envv[i]) == nlen &&
            memcmp(envv[i], name, nlen) == 0)
            return 1;
    }
    return 0;
}

/* Write the boot parameter block into guest RAM before the vcpu starts. The
 * guest argv is whatever follows the kernel image on the command line, with
 * argv[0] the init program; envv is the already-merged environment (image
 * values with manifest overrides applied) and cwd the initial working
 * directory ("" or NULL for the root). Returns 0, or -1 when the strings do
 * not fit the boot blob: a truncated argv or environment would run the wrong
 * program quietly, so overflow refuses the boot instead. */
static int
setup_bootinfo(struct guest *gp, int gargc, char **gargv, char **envv,
               int nenv, const char *cwd, const char *user, int imm_root)
{
    struct jotun_bootinfo *b = gpa_to_host(gp, JOTUN_BOOT_BASE, sizeof(*b));
    if (!b)
        return -1;

    memset(b, 0, sizeof(*b));
    b->magic = JOTUN_BOOT_MAGIC;
    b->version = JOTUN_BOOT_VERSION;

    /* The guest's only entropy: a fresh OS-random seed per boot. Without it
     * the guest has no safe source for getrandom or AT_RANDOM, so a failure
     * here refuses the boot rather than letting the guest fall back to a
     * predictable generator. */
    if (getentropy(b->seed, sizeof b->seed) != 0) {
        fprintf(stderr, "[boot] cannot get entropy from the host OS\n");
        return -1;
    }
    b->ram_size = gp->gm.size;
    b->timer_hz = g_timer_hz;       /* 0 when no preemption timer is running */
#if defined(__riscv)
    /* The riscv guest has no host-driven interrupt line: it self-times its
     * preemption off the Sstc supervisor timer, gated on this field, and bases
     * its clock on the time CSR rather than the host tick. So fold the
     * JOTUN_NO_PREEMPT opt-out into the field here (on x86-64 and arm64 the host
     * gates injection instead and the field stays the clock rate). */
    if (getenv("JOTUN_NO_PREEMPT"))
        b->timer_hz = 0;
#endif

    /* The host's real wall-clock time, so the guest's realtime clock starts near
     * now rather than a fixed epoch. A file the guest creates then post-dates
     * host-mounted sources, which autotools' sanity check requires. */
    time_t now = time(NULL);
    b->boot_unix_time = now > 0 ? (uint64_t)now : 0;

    /* Tell an arm64 guest how the preemption tick reaches it, which the backend
     * decides: an in-kernel GIC (v3 or v2) the guest drives on Linux/KVM, or the
     * bare line model on Hypervisor.framework (x86 guests ignore it). */
    b->irq_model = (uint32_t)vmm_vm_irq_model(gp->vm, gp->nvcpus);

    uint32_t off = 0;
    for (int i = 0; i < gargc; i++) {
        size_t len = strlen(gargv[i]) + 1;
        if (off + len > JOTUN_BOOT_BLOB_MAX) {
            fprintf(stderr, "[boot] arguments do not fit the boot block\n");
            return -1;
        }
        memcpy(&b->blob[off], gargv[i], len);
        off += (uint32_t)len;
    }
    b->argc = (uint32_t)gargc;

    /* The environment is the merged image/manifest list. An interactive
     * guest additionally gets a TERM matching the host terminal (raw byte
     * passthrough, so the guest must emit escapes for the real terminal
     * rather than assume TERM=linux), overriding any TERM in the list, and
     * default PATH/HOME/PS1 values for names the list does not carry, so its
     * shell has somewhere to start. */
    int interactive = gp->manifest.interactive && isatty(STDIN_FILENO);
    b->console_flags = interactive ? JOTUN_CONSOLE_INTERACTIVE : 0;
    uint32_t envc = 0;
    const char *extra[3];
    int nextra = 0;
    char termvar[64];
    if (interactive) {
        if (!boot_env_has(envv, nenv, "PATH"))
            extra[nextra++] = "PATH=/bin:/sbin:/usr/bin:/usr/sbin";
        if (!boot_env_has(envv, nenv, "HOME"))
            extra[nextra++] = "HOME=/root";
        if (!boot_env_has(envv, nenv, "PS1"))
            extra[nextra++] = "PS1=\\w \\$ ";
    }
    for (int i = 0; i < nenv; i++) {
        if (interactive) {
            const char *eq = strchr(envv[i], '=');
            if (eq && (size_t)(eq - envv[i]) == 4 &&
                memcmp(envv[i], "TERM", 4) == 0)
                continue;       /* replaced by the host terminal's TERM */
        }
        size_t len = strlen(envv[i]) + 1;
        if (off + len > JOTUN_BOOT_BLOB_MAX) {
            fprintf(stderr, "[boot] environment does not fit the boot block\n");
            return -1;
        }
        memcpy(&b->blob[off], envv[i], len);
        off += (uint32_t)len;
        envc++;
    }
    for (int i = 0; i < nextra; i++) {
        size_t len = strlen(extra[i]) + 1;
        if (off + len > JOTUN_BOOT_BLOB_MAX) {
            fprintf(stderr, "[boot] environment does not fit the boot block\n");
            return -1;
        }
        memcpy(&b->blob[off], extra[i], len);
        off += (uint32_t)len;
        envc++;
    }
    if (interactive) {
        const char *term = getenv("TERM");
        size_t len;
        snprintf(termvar, sizeof termvar, "TERM=%s",
                 term && term[0] ? term : "xterm-256color");
        len = strlen(termvar) + 1;
        if (off + len > JOTUN_BOOT_BLOB_MAX) {
            fprintf(stderr, "[boot] environment does not fit the boot block\n");
            return -1;
        }
        memcpy(&b->blob[off], termvar, len);
        off += (uint32_t)len;
        envc++;
    }
    b->envc = envc;

    /* The kernel command line follows the argv and envp strings in the blob.
     * The guest serves it as /proc/cmdline. It is stored without a terminator;
     * cmdline_len bounds it. */
    uint32_t cmdlen = 0;
    const char *cmdline = gp->manifest.cmdline;
    if (cmdline && cmdline[0]) {
        size_t len = strlen(cmdline);
        if (off + len > JOTUN_BOOT_BLOB_MAX) {
            fprintf(stderr, "[boot] command line does not fit the boot block\n");
            return -1;
        }
        memcpy(&b->blob[off], cmdline, len);
        off += (uint32_t)len;
        cmdlen = (uint32_t)len;
    }
    b->cmdline_len = cmdlen;

    /* The initial working directory follows the command line. */
    uint32_t cwdlen = 0;
    if (cwd && cwd[0]) {
        size_t len = strlen(cwd);
        if (off + len > JOTUN_BOOT_BLOB_MAX) {
            fprintf(stderr, "[boot] working directory does not fit the "
                    "boot block\n");
            return -1;
        }
        memcpy(&b->blob[off], cwd, len);
        off += (uint32_t)len;
        cwdlen = (uint32_t)len;
    }
    b->cwd_len = cwdlen;

    /* The initial user spec follows the working directory. */
    uint32_t userlen = 0;
    if (user && user[0]) {
        size_t len = strlen(user);
        if (off + len > JOTUN_BOOT_BLOB_MAX) {
            fprintf(stderr, "[boot] user spec does not fit the boot block\n");
            return -1;
        }
        memcpy(&b->blob[off], user, len);
        off += (uint32_t)len;
        userlen = (uint32_t)len;
    }
    b->user_len = userlen;
    b->blob_len = off;

    /* List writable host mounts and out-of-band immutability hints for the
     * guest's 9P file cache (kept off the 9P2000.L wire). */
    uint32_t nrw = 0, nimm = 0, nmut = 0;
    for (int mi = 0; mi < gp->manifest.nmount; mi++) {
        struct manifest_mount *mo = &gp->manifest.mount[mi];
        if (mo->is_host && mo->writable && nrw < JOTUN_BOOT_RWMOUNT_MAX) {
            snprintf(b->rwmount[nrw++], JOTUN_BOOT_RWMOUNT_LEN, "/%.62s", mo->name);
        }
        if (mo->is_host && nmut < JOTUN_BOOT_RWMOUNT_MAX) {
            snprintf(b->mutmount[nmut++], JOTUN_BOOT_RWMOUNT_LEN, "/%.62s", mo->name);
        } else if (!mo->is_host && nimm < JOTUN_BOOT_RWMOUNT_MAX) {
            snprintf(b->immmount[nimm++], JOTUN_BOOT_RWMOUNT_LEN, "/%.62s", mo->name);
        }
    }
    b->nrwmount = nrw;
    b->imm_root = imm_root ? 1u : 0u;
    b->nimmmount = nimm;
    b->nmutmount = nmut;
    return 0;
}

/* 9P doorbell handler: process the T-message in the shared channel and write
 * the reply back into it. Called with dev_lock held. */
static void
p9_service(struct guest *gp)
{
    struct jotun_p9 *c = gpa_to_host(gp, JOTUN_P9_BASE, sizeof(*c));
    if (!c)
        return;
    c->rsp_len = p9srv_handle(&gp->p9, c->req, c->req_len, c->rsp,
                              JOTUN_P9_MSIZE);
}

/* Net doorbell handler: process the request in the net channel and write the
 * result back. Called without dev_lock, since the provider has its own lock
 * and a dial may resolve a name, which should not block the console. */
static void
net_service(struct guest *gp)
{
    struct jotun_net *c = gpa_to_host(gp, JOTUN_NET_BASE, sizeof(*c));
    if (!c || !gp->netdev)
        return;
    net_handle(gp->netdev, c);
}

#ifdef JOTUN_USB
static void
usb_service(struct guest *gp)
{
    struct jotun_usb *c = gpa_to_host(gp, JOTUN_USB_BASE, sizeof(*c));
    if (!c)
        return;
    usb_handle(gp->usbdev, c);
}
#endif

/* Turn one manifest rule (strings) into a numeric net_rule. Returns 0, or -1
 * if the CIDR or ports do not parse (the rule is then skipped). */
static int
build_net_rule(const struct manifest_net *mn, struct net_rule *r)
{
    char cidr[64];
    snprintf(cidr, sizeof cidr, "%s", mn->cidr);

    r->addr = 0;
    r->mask = 0;
    r->name[0] = '\0';
    if (strcmp(cidr, "*") == 0) {
        r->kind = NET_RULE_ANY;     /* any target: external or by name */
    } else {
        char *slash = strchr(cidr, '/');
        int prefix = 32;
        if (slash) {
            *slash = '\0';
            prefix = (int)strtol(slash + 1, NULL, 10);
            if (prefix < 0 || prefix > 32)
                return -1;
        }
        struct in_addr in;
        if (inet_pton(AF_INET, cidr, &in) == 1) {
            r->kind = NET_RULE_CIDR;
            r->addr = ntohl(in.s_addr);
            r->mask = prefix == 0 ? 0u : (0xffffffffu << (32 - prefix));
        } else if (!slash) {
            /* Not an address: take it as a co-running guest's name. */
            r->kind = NET_RULE_NAME;
            snprintf(r->name, sizeof r->name, "%s", cidr);
        } else {
            return -1;              /* "name/prefix" is meaningless */
        }
    }

    if (strcmp(mn->ports, "*") == 0) {
        r->port_lo = 0;
        r->port_hi = 65535;
    } else {
        char *dash = strchr(mn->ports, '-');
        long lo = strtol(mn->ports, NULL, 10);
        long hi = dash ? strtol(dash + 1, NULL, 10) : lo;
        if (lo < 0 || hi > 65535 || lo > hi)
            return -1;
        r->port_lo = (uint16_t)lo;
        r->port_hi = (uint16_t)hi;
    }

    if (strcmp(mn->proto, "tcp") == 0)
        r->proto = NET_PROTO_TCP;
    else if (strcmp(mn->proto, "udp") == 0)
        r->proto = NET_PROTO_UDP;
    else
        r->proto = 0;           /* any */
    return 0;
}

/* One vcpu: create it on this thread (required by Hypervisor.framework), point
 * it at the entry and its own stack, then service exits until it stops. */
static void *
run_vcpu(void *arg)
{
    struct vcpu_ctx *c = arg;
    struct guest *gp = c->owner;

    vmm_vcpu_t *vcpu = vmm_vcpu_create(c->vm);
    if (!vcpu) {
        pthread_mutex_lock(&dev_lock);
        fprintf(stderr, "[vcpu %d] failed to create\n", c->index);
        pthread_mutex_unlock(&dev_lock);
        c->rc = 1;
        return NULL;
    }
    vmm_vcpu_set_reg(vcpu, VMM_REG_PC, c->entry);
    vmm_vcpu_set_reg(vcpu, VMM_REG_SP, c->sp);
    vmm_vcpu_set_reg(vcpu, VMM_REG_ARG, (uint64_t)c->index);    /* vcpu id */

    /* Set up interrupt delivery before the first run (creates the in-kernel
     * GICv3 on Linux/arm64; a no-op elsewhere). On the vcpu's own thread, which
     * is where KVM requires the vcpu and its vGIC to be set up. */
    vmm_vcpu_irq_setup(vcpu, gp->nvcpus);

    /* Publish the vcpu so the timer can interrupt it, and mark it running. */
    c->vcpu = vcpu;
    __atomic_store_n(&c->live, 1, __ATOMIC_SEQ_CST);

    vmm_exit_info_t e;
    unsigned long exits = 0;
    for (;;) {
        if (max_exits && ++exits > max_exits) {
            pthread_mutex_lock(&dev_lock);
            fprintf(stderr, "[vcpu %d] giving up after %lu exits\n",
                    c->index, max_exits);
            pthread_mutex_unlock(&dev_lock);
            c->rc = 1;
            break;
        }

        vmm_vcpu_run(vcpu, &e);

        if (e.reason == VMM_EXIT_REASON_IO) {
            pthread_mutex_lock(&dev_lock);
            if (!uart_io(&uart, &e) && !e.io.write)
                memset(e.io.data, 0, (size_t)e.io.size * e.io.count);
            pthread_mutex_unlock(&dev_lock);
        } else if (e.reason == VMM_EXIT_REASON_INTR) {
            /* The run was broken to inject an interrupt, or an interrupt
             * window opened. Nothing to service; run again. */
            continue;
        } else if (e.reason == VMM_EXIT_REASON_HLT) {
            pthread_mutex_lock(&dev_lock);
            printf("\n[vcpu %d halted]\n", c->index);
            fflush(stdout);
            pthread_mutex_unlock(&dev_lock);
            break;
        } else if (e.reason == VMM_EXIT_REASON_MMIO
                   && e.mmio.write && e.mmio.address == JOTUN_IDLE_DOORBELL) {
            /* The guest cpu has no work: park this thread until woken. Done
             * without dev_lock so an idle cpu never blocks the others. */
            vcpu_idle_wait(c);
            continue;
        } else if (e.reason == VMM_EXIT_REASON_MMIO
                   && e.mmio.write && e.mmio.address == JOTUN_WAKE_DOORBELL) {
            uint32_t target = 0;
            memcpy(&target, e.mmio.data, e.mmio.size < 4 ? e.mmio.size : 4);
            if (target == JOTUN_WAKE_ALL) {
                for (int j = 0; j < gp->nvcpus; j++)
                    vcpu_wake(&gp->ctx[j]);
            } else if ((int)target < gp->nvcpus) {
                vcpu_wake(&gp->ctx[target]);
            }
            continue;
        } else if (e.reason == VMM_EXIT_REASON_MMIO
                   && e.mmio.write && e.mmio.address == JOTUN_NET_DOORBELL) {
            net_service(gp);
            continue;
#ifdef JOTUN_USB
        } else if (e.reason == VMM_EXIT_REASON_MMIO
                   && e.mmio.write && e.mmio.address == JOTUN_USB_DOORBELL) {
            usb_service(gp);
            continue;
#endif
        } else if (e.reason == VMM_EXIT_REASON_MMIO
                   && e.mmio.write && e.mmio.address == JOTUN_EVENT_EOI) {
            /* The arm64 guest acknowledges a preemption IRQ here so the backend
             * lowers the line it holds asserted. */
            vmm_vcpu_interrupt_clear(vcpu);
            continue;
        } else if (e.reason == VMM_EXIT_REASON_MMIO) {
            int stop = 0;
            pthread_mutex_lock(&dev_lock);
            if (uart_mmio(&e)) {
                /* serviced by the console */
            } else if (e.mmio.write && e.mmio.address == JOTUN_P9_DOORBELL) {
                p9_service(gp);
            } else if (e.mmio.write && e.mmio.address == MMIO_POWEROFF) {
                printf("\n[vcpu %d powered off]\n", c->index);
                fflush(stdout);
                stop = 1;
            } else {
                fprintf(stderr, "[vcpu %d] unhandled MMIO at 0x%" PRIx64 "\n",
                        c->index, e.mmio.address);
                c->rc = 1;
                stop = 1;
            }
            pthread_mutex_unlock(&dev_lock);
            if (stop)
                break;
        } else {
            pthread_mutex_lock(&dev_lock);
            fprintf(stderr, "[vcpu %d] error or unknown exit\n", c->index);
            pthread_mutex_unlock(&dev_lock);
            c->rc = 1;
            break;
        }
    }

    __atomic_store_n(&c->live, 0, __ATOMIC_SEQ_CST);
    vmm_vcpu_destroy(vcpu);
    return NULL;
}

/* Timer thread: tick at the configured rate and preempt each running vcpu by
 * queuing the event interrupt and signalling the thread out of its run. */
struct timer_ctx {
    struct guest *guests;
    int nguests;
    unsigned hz;
    int preempt;                /* also inject the event interrupt to reschedule */
    volatile int stop;
};

static void *
run_timer(void *arg)
{
    struct timer_ctx *t = arg;
    struct timespec period = {
        .tv_sec = 0,
        .tv_nsec = 1000000000L / (long)t->hz,
    };

    while (!__atomic_load_n(&t->stop, __ATOMIC_SEQ_CST)) {
        nanosleep(&period, NULL);
        for (int gi = 0; gi < t->nguests; gi++) {
            struct guest *gp = &t->guests[gi];
            /* Advance the guest's monotonic tick once per tick, in wall time,
             * so its clock runs even while the vcpu is in an interrupts-off
             * stretch and the event injection is deferred. */
            struct jotun_bootinfo *b =
                gpa_to_host(gp, JOTUN_BOOT_BASE, sizeof *b);
            if (b)
                __atomic_fetch_add(&b->timer_ticks, 1, __ATOMIC_RELAXED);
            for (int i = 0; i < gp->nvcpus; i++) {
                if (!__atomic_load_n(&gp->ctx[i].live, __ATOMIC_SEQ_CST))
                    continue;
                /* Rouse an idle vcpu every tick so a guest whose only work is a
                 * timed sleep still wakes to check its deadline (it re-parks at
                 * once if nothing is due). A running vcpu just notes the wake. */
                vcpu_wake(&gp->ctx[i]);
                /* Preemption is on by default (JOTUN_NO_PREEMPT disables it):
                 * deliver the event vector through the in-kernel APIC to preempt
                 * a running Linux user loop. The kernel runs with interrupts off,
                 * so the vector stays pending until the next return to ring 3 and
                 * never interrupts a kernel critical section. The clock and the
                 * sleep wake above need only the tick. */
                if (t->preempt)
                    vmm_vcpu_interrupt(gp->ctx[i].vcpu, JOTUN_EVENT_VECTOR);
            }
        }
    }
    return NULL;
}

/* Create one guest's VM and RAM: create the VM and map a fresh RAM buffer at
 * guest-physical address 0 (in two slots, which exercises the multi-slot path),
 * with any RAM beyond 3.5 GiB above the device band at 4 GiB.
 * Fills gp->vm and gp->gm. The kernel image is loaded separately, once the
 * bundle it may come from is open. Returns 0, or -1 on failure with anything
 * partially allocated already released. Each guest gets its own VM and buffer,
 * so several can run side by side. */
static int
guest_vm_create(struct guest *gp)
{
    gp->vm = vmm_vm_create();
    if (!gp->vm) {
        fprintf(stderr, "Failed to create VM\n");
        return -1;
    }

    /* Low RAM is fixed; anything asked for beyond it goes above 4 GiB, rounded
     * up to 32 MiB (the arm64 16 KiB-granule block size). */
    uint64_t total_ram = gp->manifest.memory_bytes;
    const char *env_mem = getenv("JOTUN_MEM");
    if (env_mem && *env_mem && manifest_parse_size(env_mem, &total_ram) != 0)
        total_ram = UINT64_MAX;
    if (total_ram > GUEST_RAM_MAX) {
        fprintf(stderr, "Guest memory must be a size up to %llu GiB, such as 8G\n",
                GUEST_RAM_MAX >> 30);
        vmm_vm_destroy(gp->vm);
        gp->vm = NULL;
        return -1;
    }
    uint64_t high_size = total_ram > GUEST_RAM_SIZE ? total_ram - GUEST_RAM_SIZE : 0;
    high_size = (high_size + 0x1ffffffull) & ~0x1ffffffull;

    void *ram = mmap(NULL, GUEST_RAM_SIZE, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (ram == MAP_FAILED) {
        fprintf(stderr, "Failed to allocate guest memory\n");
        vmm_vm_destroy(gp->vm);
        gp->vm = NULL;
        return -1;
    }
    size_t half = GUEST_RAM_SIZE / 2;
    vmm_vm_map_memory(gp->vm, ram, 0, half);
    vmm_vm_map_memory(gp->vm, (char *)ram + half, half, GUEST_RAM_SIZE - half);

    void *high_ram = NULL;
    if (high_size) {
        high_ram = mmap(NULL, high_size, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (high_ram == MAP_FAILED) {
            fprintf(stderr, "Failed to allocate high guest memory (%" PRIu64 " MiB)\n",
                    high_size >> 20);
            munmap(ram, GUEST_RAM_SIZE);
            vmm_vm_destroy(gp->vm);
            gp->vm = NULL;
            return -1;
        }
        /* Map high RAM above the 3.5-4 GiB MMIO hole in 2 GiB chunks. */
        uint64_t off = 0;
        while (off < high_size) {
            size_t chunk = (high_size - off) > (2ull << 30)
                         ? (size_t)(2ull << 30) : (size_t)(high_size - off);
            vmm_vm_map_memory(gp->vm, (char *)high_ram + off,
                              GUEST_HIGH_RAM_BASE + off, chunk);
            off += chunk;
        }
    }

    gp->gm.base = ram;
    gp->gm.size = GUEST_RAM_SIZE + high_size;
    gp->gm.high_base = high_ram;
    gp->gm.high_size = high_size;
    return 0;
}

/* Load the guest kernel into RAM. The image comes from `cli_kernel` when the
 * command line named one (a dev override), else from the bundle at
 * JOTUN_KERNEL_PATH when it is a smolvfs backend that holds one, else from the
 * historical test_guest.elf default so a bare run still boots. svctx is the
 * smolvfs context from p9smolvfs_open, or NULL for the in-memory backend.
 * Fills gp->img. Returns 0, or -1 on failure. */
/* Resolve the directory holding the running executable, so an installed jotun
 * can find its libos.elf next to it (a build tree) or in ../libexec/jotun (an
 * install tree) with no kernel path on the command line. Fills dir (holding at
 * least PATH_MAX bytes) and returns 0, or -1 if the path cannot be resolved. */
static int
self_dir(char *dir, size_t dirsz)
{
    char path[PATH_MAX];
#if defined(__APPLE__)
    uint32_t n = sizeof path;
    if (_NSGetExecutablePath(path, &n) != 0)
        return -1;
#else
    ssize_t n = readlink("/proc/self/exe", path, sizeof path - 1);
    if (n < 0)
        return -1;
    path[n] = '\0';
#endif
    /* Collapse symlinks and ".." so ../libexec is computed from the real
     * location; fall back to the raw path if realpath fails. */
    char real[PATH_MAX];
    const char *resolved = realpath(path, real) ? real : path;
    char *slash = strrchr(resolved, '/');
    if (!slash || slash == resolved)
        return -1;
    size_t len = (size_t)(slash - resolved);
    if (len + 1 > dirsz)
        return -1;
    memcpy(dir, resolved, len);
    dir[len] = '\0';
    return 0;
}

/* Load an ELF kernel from path if it is readable. Returns 0 on success, or -1
 * if the file is absent or does not load. */
static int
try_kernel_file(struct guest *gp, const char *path)
{
    if (access(path, R_OK) != 0)
        return -1;
    return elf_load_file(path, gp->gm.base, GUEST_RAM_SIZE, &gp->img);
}

static int
guest_load_kernel(struct guest *gp, int gid, const char *cli_kernel,
                  void *svctx)
{
    if (cli_kernel)
        return elf_load_file(cli_kernel, gp->gm.base, GUEST_RAM_SIZE, &gp->img);

    /* An explicit override wins over every search below. */
    const char *env_kernel = getenv("JOTUN_KERNEL");
    if (env_kernel)
        return elf_load_file(env_kernel, gp->gm.base, GUEST_RAM_SIZE, &gp->img);

    if (svctx) {
        void *img = NULL;
        size_t len = 0;
        if (p9smolvfs_readfile(svctx, JOTUN_KERNEL_PATH, &img, &len) == 0) {
            int rc = elf_load_mem(JOTUN_KERNEL_PATH, img, (long)len,
                                  gp->gm.base, GUEST_RAM_SIZE, &gp->img);
            free(img);
            if (rc == 0)
                fprintf(stderr, "[boot] guest %d: kernel lifted from image"
                        " (%s)\n", gid, JOTUN_KERNEL_PATH);
            return rc;
        }
    }

    /* No kernel named and none in a bundle: find libos.elf automatically, so an
     * installed jotun boots with just a manifest. Try next to the binary (build
     * tree), then ../libexec/jotun relative to it (install tree), then the
     * current directory. */
    char dir[PATH_MAX];
    char cand[PATH_MAX];
    if (self_dir(dir, sizeof dir) == 0) {
        int r = snprintf(cand, sizeof cand, "%s/libos.elf", dir);
        if (r > 0 && r < (int)sizeof cand && try_kernel_file(gp, cand) == 0) {
            fprintf(stderr, "[boot] guest %d: kernel %s\n", gid, cand);
            return 0;
        }
        r = snprintf(cand, sizeof cand, "%s/../libexec/jotun/libos.elf", dir);
        if (r > 0 && r < (int)sizeof cand && try_kernel_file(gp, cand) == 0) {
            fprintf(stderr, "[boot] guest %d: kernel %s\n", gid, cand);
            return 0;
        }
    }
    if (try_kernel_file(gp, "libos.elf") == 0) {
        fprintf(stderr, "[boot] guest %d: kernel libos.elf\n", gid);
        return 0;
    }

    return elf_load_file("test_guest.elf", gp->gm.base, GUEST_RAM_SIZE,
                         &gp->img);
}

/* Release a guest's VM and RAM. Safe to call after a partial or failed init. */
static void
guest_vm_free(struct guest *gp)
{
    if (gp->vm) {
        vmm_vm_destroy(gp->vm);
        gp->vm = NULL;
    }
    if (gp->gm.high_base) {
        munmap(gp->gm.high_base, gp->gm.high_size);
        gp->gm.high_base = NULL;
        gp->gm.high_size = 0;
    }
    if (gp->gm.base) {
        munmap(gp->gm.base, GUEST_RAM_SIZE);
        gp->gm.base = NULL;
    }
}

/* Bring one guest fully up and start its vcpus: resolve its domain config (from
 * a -m manifest, or from the environment and the trailing CLI args when none is
 * given), create its VM and RAM, write its boot block, install its net policy
 * and provider, pull a signed
 * bundle if an origin is named, open its 9P server, and spawn its vcpu threads.
 * Returns 0, or -1 on failure (a pull that cannot be verified refuses the
 * boot). The env/argv fallback applies only to a lone guest with no manifest. */
static int
guest_bringup(struct guest *gp, int gid, const char *kernel,
              const char *manifest_path, int nvcpus, int targc, char **targv)
{
    gp->gid = gid;

    /* A manifest, when given, is the full description of the guest domain: the
     * bundle and ref to serve, the subtree it is confined to, and the init
     * arguments. Load it before guest_vm_create so `memory` is known. */
    int have_manifest = 0;
    if (manifest_path) {
        if (manifest_load(manifest_path, &gp->manifest) == 0)
            have_manifest = 1;
        else
            fprintf(stderr, "[manifest] failed to load %s\n", manifest_path);
    }

    if (guest_vm_create(gp) != 0)
        return -1;

    const char *bundle, *ref, *subtree;
    int gargc;
    char *gargv[MANIFEST_MAXARG];
    if (have_manifest) {
        bundle = gp->manifest.bundle;
        ref = gp->manifest.ref;
        subtree = gp->manifest.subtree;
        gargc = gp->manifest.argc;
        for (int i = 0; i < gp->manifest.argc; i++)
            gargv[i] = gp->manifest.argv[i];
    } else {
        bundle = getenv("JOTUN_BUNDLE");
        ref = getenv("JOTUN_REF");
        if (!ref)
            ref = "root";
        subtree = "";
        gargc = targc > MANIFEST_MAXARG ? MANIFEST_MAXARG : targc;
        for (int i = 0; i < gargc; i++)
            gargv[i] = targv[i];
    }

    /* If a signed origin is named, pull the bundle into a local cache depot and
     * serve that, exactly as a local depot. The kernel and the filesystem then
     * both come from the verified object set. A pull failure refuses the boot:
     * the bundle's authenticity could not be established. */
    const char *origin = have_manifest ? gp->manifest.origin : getenv("JOTUN_ORIGIN");
    const char *trust_key = have_manifest ? gp->manifest.key : getenv("JOTUN_KEY");
    const char *label = have_manifest ? gp->manifest.label : getenv("JOTUN_LABEL");
    if (label && !label[0])
        label = NULL;
    if (origin && origin[0]) {
        const char *cache = getenv("JOTUN_CACHE");
        if (!cache || !cache[0])
            cache = "bundle-cache";
        if (!trust_key || !trust_key[0]) {
            fprintf(stderr, "[pull] guest %d: origin set but no trusted key"
                    " (set JOTUN_KEY or manifest 'key')\n", gid);
            return -1;
        }
        fprintf(stderr, "[pull] guest %d: fetching %s into %s\n", gid, origin, cache);
        if (bundle_pull(origin, trust_key, label, cache, ref) != 0) {
            fprintf(stderr, "[pull] guest %d: refusing to boot:"
                    " bundle not pulled/verified\n", gid);
            return -1;
        }
        bundle = cache;                 /* serve the verified cache depot */
    }

    /* Open the bundle, selecting this host's arch from a multi-arch image, or
     * fall back to the in-memory tree. svctx is the smolvfs context: it lifts
     * the kernel below, and the /net overlay wraps it to serve files. */
    const struct p9_backend *be = NULL;
    void *p9ctx = NULL;
    void *svctx = NULL;
    const char *rootfs = have_manifest ? gp->manifest.rootfs : NULL;
    if (rootfs && rootfs[0]) {
        /* Serve the guest root from a host directory (read-only): a distro
         * rootfs then sits at "/", so its absolute symlinks (every busybox
         * applet is one) resolve within it. The kernel comes from the
         * command-line image, not a bundle. */
        be = p9hostdir_open(rootfs, 0, &p9ctx);
        if (be)
            fprintf(stderr, "[9p] guest %d: serving root from host dir %s\n",
                    gid, rootfs);
        else
            fprintf(stderr, "[9p] guest %d: could not open rootfs %s\n",
                    gid, rootfs);
    }
    if (be && rootfs && rootfs[0]) {
        /* Root served from a host dir: no bundle context, so the kernel is not
         * lifted from here (svctx stays NULL and comes from the command line). */
    } else if (!be && bundle && bundle[0]) {
        be = p9smolvfs_open(bundle, ref, subtree, JOTUN_ARCH, &p9ctx);
    }
    if (be && !(rootfs && rootfs[0])) {
        svctx = p9ctx;
        fprintf(stderr, "[9p] guest %d: serving bundle %s (ref %s, subtree %s)\n",
                gid, bundle, ref, subtree[0] ? subtree : "/");
    } else if (!be) {
        if (bundle && bundle[0])
            fprintf(stderr, "[9p] guest %d: could not open bundle %s,"
                    " using in-memory tree\n", gid, bundle);
        be = p9mem_backend();
        p9ctx = NULL;
    }

    /* The image's run configuration, when it carries one: its entrypoint
     * arguments, environment and working directory. A manifest init or CLI
     * arguments still win over the image's command; manifest env lines
     * override image values by name; a manifest cwd wins over the image's. */
    struct runconf rcfg;
    int have_rcfg = 0;
    memset(&rcfg, 0, sizeof rcfg);
    if (svctx && p9smolvfs_has_runconf(svctx)) {
        char *text = NULL;
        if (p9smolvfs_runconf(svctx, &text) != 0 || !text ||
            runconf_parse(text, strlen(text), &rcfg) != 0) {
            fprintf(stderr, "[boot] guest %d: image run configuration is "
                    "unreadable or malformed\n", gid);
            free(text);
            return -1;
        }
        free(text);
        have_rcfg = 1;
    }
    if (have_manifest) {
        for (int i = 0; i < gp->manifest.nenv; i++)
            if (runconf_set_env(&rcfg, gp->manifest.env[i]) != 0)
                fprintf(stderr, "[boot] guest %d: ignoring manifest env "
                        "%s\n", gid, gp->manifest.env[i]);
    }
    const char *ecwd = "";
    if (have_manifest && gp->manifest.cwd[0])
        ecwd = gp->manifest.cwd;
    else if (have_rcfg && rcfg.cwd)
        ecwd = rcfg.cwd;
    const char *euser = "";
    if (have_manifest && gp->manifest.user[0])
        euser = gp->manifest.user;
    else if (have_rcfg && rcfg.user)
        euser = rcfg.user;

    int eargc = gargc;
    char **eargv = gargv;
    char **rcargv = NULL;
    if (gargc == 0 && have_rcfg && rcfg.narg > 0) {
        rcargv = malloc((size_t)(rcfg.narg + 1) * sizeof *rcargv);
        if (!rcargv) {
            runconf_free(&rcfg);
            return -1;
        }
        rcargv[0] = (char *)"bin";   /* the guest init selector, as on the CLI */
        for (int i = 0; i < rcfg.narg; i++)
            rcargv[i + 1] = rcfg.arg[i];
        eargc = rcfg.narg + 1;
        eargv = rcargv;
    }

    /* Load the kernel into RAM now that any bundle is open: a command-line image
     * overrides, else it is lifted from the bundle, else the historical default.
     * An image with a run configuration is a container image, so its
     * boot/kernel is never lifted: the image author must not choose the guest
     * kernel. */
    void *kernctx = svctx;
    if (svctx && p9smolvfs_has_runconf(svctx)) {
        fprintf(stderr, "[boot] guest %d: container image; kernel comes "
                "from the host, not the image\n", gid);
        kernctx = NULL;
    }
    if (guest_load_kernel(gp, gid, kernel, kernctx) != 0) {
        fprintf(stderr, "guest %d: failed to load kernel\n", gid);
        free(rcargv);
        runconf_free(&rcfg);
        return -1;
    }

    /* Set the vcpu count before building the boot block: setup_bootinfo asks the
     * backend for the interrupt model, and on Linux/arm64 that answer depends on
     * the count (the in-kernel vGIC is wired for a single-vcpu guest). */
    gp->nvcpus = nvcpus;
    if (setup_bootinfo(gp, eargc, eargv, rcfg.env, rcfg.nenv, ecwd,
                       euser, svctx != NULL) != 0) {
        fprintf(stderr, "guest %d: failed to build boot block\n", gid);
        free(rcargv);
        runconf_free(&rcfg);
        return -1;
    }
    free(rcargv);
    runconf_free(&rcfg);

    /* Build the net policy from the manifest rules. With no rules the provider
     * allows every target; with rules it denies by default. */
    gp->policy.n = 0;
    if (have_manifest) {
        for (int i = 0; i < gp->manifest.nnet && gp->policy.n < NET_MAXRULES; i++)
            if (build_net_rule(&gp->manifest.net[i],
                               &gp->policy.rules[gp->policy.n]) == 0)
                gp->policy.n++;
    }

    /* The net provider shares this guest's net channel and rouses its vcpus
     * when a socket becomes ready. Created before the 9P server so the /net
     * overlay can read its live connections. */
    const char *netname = have_manifest ? gp->manifest.name : getenv("JOTUN_NAME");
    struct jotun_net *netchan = gpa_to_host(gp, JOTUN_NET_BASE, sizeof(*netchan));
    gp->netdev = netchan
        ? net_init(netchan, rouse_vcpus, gp, &gp->policy, g_vswitch, netname)
        : NULL;

#ifdef JOTUN_USB
    /* USB takeover provider: combine manifest "usb <vid>:<pid>" rules with
     * CLI "--usb <vid>:<pid>" rules (attached to guest 0). */
    struct usb_rule urules[MANIFEST_MAXUSB * 2];
    int nurules = 0;
    if (have_manifest) {
        for (int i = 0; i < gp->manifest.nusb && nurules < MANIFEST_MAXUSB * 2; i++) {
            urules[nurules].vid = gp->manifest.usb[i].vid;
            urules[nurules].pid = gp->manifest.usb[i].pid;
            nurules++;
        }
    }
    if (gid == 0) {
        for (int i = 0; i < g_ncli_usb && nurules < MANIFEST_MAXUSB * 2; i++)
            urules[nurules++] = g_cli_usb[i];
    }
    struct jotun_usb *usbchan = gpa_to_host(gp, JOTUN_USB_BASE, sizeof(*usbchan));
    gp->usbdev = (usbchan && nurules > 0)
        ? usb_init(usbchan, rouse_vcpus, gp, urules, nurules)
        : NULL;
#endif

    /* Graft mounts make shared read-only trees appear at top-level names in
     * this guest's root, alongside its own tree. Each graft wraps the backend
     * built so far, so several chain, each adding one name. They wrap the base
     * backend before the /net overlay wraps the result. */
    if (have_manifest && gp->manifest.nmount > 0) {
        struct p9graft *g = p9graft_new(be, p9ctx);
        if (!g) {
            fprintf(stderr, "[9p] guest %d: no memory for graft mounts\n", gid);
        } else {
            uint32_t host_uid = 0, host_gid = 0;
            if (euser && euser[0] >= '0' && euser[0] <= '9') {
                char *ep = NULL;
                unsigned long u = strtoul(euser, &ep, 10);
                if (ep && (*ep == '\0' || *ep == ':')) {
                    host_uid = (uint32_t)u;
                    host_gid = host_uid;
                    if (*ep == ':' && ep[1] >= '0' && ep[1] <= '9') {
                        char *ep2 = NULL;
                        unsigned long g = strtoul(ep + 1, &ep2, 10);
                        if (ep2 && *ep2 == '\0')
                            host_gid = (uint32_t)g;
                    }
                }
            }
            for (int mi = 0; mi < gp->manifest.nmount; mi++) {
                struct manifest_mount *mo = &gp->manifest.mount[mi];
                void *gctx = NULL;
                const struct p9_backend *gbe = mo->is_host
                    ? p9hostdir_open(mo->bundle, mo->writable, &gctx)
                    : p9smolvfs_open(mo->bundle, mo->ref, mo->subtree,
                                     JOTUN_ARCH, &gctx);
                if (!gbe) {
                    fprintf(stderr,
                            "[9p] guest %d: could not open mount %s%s\n",
                            gid, mo->is_host ? "host:" : "", mo->bundle);
                    continue;
                }
                if (mo->is_host)
                    p9hostdir_set_owner(gctx, host_uid, host_gid);
                if (p9graft_add(g, gbe, gctx, mo->name) != 0) {
                    fprintf(stderr, "[9p] guest %d: too many mounts, dropped %s\n",
                            gid, mo->name);
                    if (mo->is_host)
                        p9hostdir_close(gctx);
                    else
                        p9smolvfs_close(gctx);
                    continue;
                }
                if (mo->is_host)
                    fprintf(stderr, "[9p] guest %d: grafted host:%s at /%s (%s)\n",
                            gid, mo->bundle, mo->name,
                            mo->writable ? "rw" : "ro");
                else
                    fprintf(stderr, "[9p] guest %d: grafted %s (ref %s) at /%s\n",
                            gid, mo->bundle, mo->ref, mo->name);
            }
            be = p9graft_backend();
            p9ctx = g;
        }
    }

    struct p9overlay *ov = p9overlay_new(be, p9ctx, &gp->policy, gp->netdev);
    if (ov)
        p9srv_init(&gp->p9, p9overlay_backend(), ov);
    else
        p9srv_init(&gp->p9, be, p9ctx);     /* fallback: no /net overlay */

    for (int i = 0; i < nvcpus; i++) {
        gp->ctx[i].index = i;
        gp->ctx[i].owner = gp;
        gp->ctx[i].vm = gp->vm;
        gp->ctx[i].entry = gp->img.entry;
        gp->ctx[i].sp = GUEST_RAM_SIZE - (uint64_t)i * STACK_SLOT - 16;
        gp->ctx[i].rc = 0;
        gp->ctx[i].vcpu = NULL;
        gp->ctx[i].live = 0;
        pthread_mutex_init(&gp->ctx[i].idle_m, NULL);
        pthread_cond_init(&gp->ctx[i].idle_c, NULL);
        gp->ctx[i].woken = 0;
        if (pthread_create(&gp->threads[i], NULL, run_vcpu, &gp->ctx[i]) != 0) {
            fprintf(stderr, "guest %d: failed to start vcpu %d thread\n", gid, i);
            gp->ctx[i].rc = 1;
            gp->threads[i] = 0;
        }
    }
    return 0;
}

/* Print the version banner, one line, to the given stream. */
static void
print_version(FILE *out)
{
    fprintf(out, "jotun %s (%s)\n", JOTUN_VERSION, JOTUN_ARCH);
}

/* Print full usage. Goes to stdout for an explicit --help (exit 0) and to
 * stderr for a usage error (exit 2). */
static void
usage(FILE *out, const char *prog)
{
    print_version(out);
    fprintf(out,
"\n"
"A hypervisor-hosted sandbox that runs a freestanding guest kernel (libOS),\n"
"which runs unmodified native Linux binaries. See README.md and doc/.\n"
"\n"
"Usage:\n"
"  %s [-m <manifest>]... [<kernel>] [init-arg...]\n"
"  %s --version | --help\n"
"\n"
"Arguments:\n"
"  -m <manifest>   Add one guest from a manifest file. Repeatable, up to %d\n"
"                  guests run side by side, each with its own root and args.\n"
"  <kernel>        The guest kernel (libOS) image to run. Optional: with none,\n"
"                  jotun lifts '%s' from the bundle, or finds libos.elf\n"
"                  beside the binary or in ../libexec/jotun.\n"
"  init-arg...     For a lone guest with no -m manifest, the init program and\n"
"                  its arguments (argv[0] is the init program in the bundle).\n"
"\n"
"Options:\n"
"  -h, --help      Show this help and exit.\n"
"  -V, --version   Show the version and exit.\n"
"\n"
"A -m manifest configures a guest declaratively (root, mounts, init, network,\n"
"command line, pull origin). Without any -m, one guest is configured from the\n"
"environment variables below, which a manifest overrides per guest.\n"
"\n"
"Environment:\n"
"  JOTUN_MANIFEST  Manifest path for the lone guest (same as a single -m).\n"
"  JOTUN_BUNDLE    Bundle depot the guest root is served from.\n"
"  JOTUN_REF       Ref name to resolve in the bundle (default 'root').\n"
"  JOTUN_KERNEL    Guest kernel image path, overriding auto-detection.\n"
"  JOTUN_VCPUS     Number of vCPUs, 1 to %d (default 1).\n"
"  JOTUN_HZ        Preemption-timer rate in ticks/sec. Unset or 0 runs fully\n"
"                  cooperatively with no timer.\n"
"  JOTUN_NO_PREEMPT  Set to disable preemption even when a timer runs.\n"
"  JOTUN_MAX_EXITS   Cap the vCPU exit count (0, the default, is unlimited).\n"
"  JOTUN_NAME      Network name the guest registers for inter-guest links.\n"
"  JOTUN_ORIGIN    Signed-pull origin URL to fetch the bundle from.\n"
"  JOTUN_KEY       Trusted publisher key that a pulled ref must verify against.\n"
"  JOTUN_CACHE     Local cache directory for a pull.\n"
"  JOTUN_LABEL     Ref label to resolve for a pull.\n"
"  JOTUN_DEBUG     Set for verbose vCPU exit tracing.\n",
            prog, prog, MAX_GUESTS, JOTUN_KERNEL_PATH, MAX_VCPUS);
}

int
main(int argc, char **argv)
{
    const char *prog = (argc > 0 && argv[0]) ? argv[0] : "jotun";

    /* Each -m names one guest's manifest; the first bare argument is the kernel
     * image shared by all guests, and any trailing arguments are the init args
     * for the lone no-manifest guest. With no -m, one guest runs from the
     * environment (and JOTUN_MANIFEST), exactly as before. */
    const char *kernel = NULL;
    const char *manifests[MAX_GUESTS];
    int nmanifests = 0;
    int targc = 0;
    char *targv[MANIFEST_MAXARG];

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage(stdout, prog);
            return 0;
        } else if (strcmp(argv[i], "-V") == 0 ||
                   strcmp(argv[i], "--version") == 0) {
            print_version(stdout);
            return 0;
        } else if (strcmp(argv[i], "-m") == 0 && i + 1 < argc) {
            if (nmanifests >= MAX_GUESTS) {
                fprintf(stderr, "too many -m manifests (max %d)\n", MAX_GUESTS);
                return 1;
            }
            manifests[nmanifests++] = argv[++i];
        } else if (strcmp(argv[i], "-m") == 0) {
            fprintf(stderr, "%s: -m needs a manifest path\n", prog);
            usage(stderr, prog);
            return 2;
#ifdef JOTUN_USB
        } else if (strcmp(argv[i], "--usb") == 0 && i + 1 < argc) {
            uint16_t vid = 0, pid = 0;
            if (usb_parse_vidpid(argv[++i], &vid, &pid) != 0) {
                fprintf(stderr, "invalid --usb value '%s' (expected vid:pid in hex)\n",
                        argv[i]);
                return 1;
            }
            if (g_ncli_usb < MANIFEST_MAXUSB) {
                g_cli_usb[g_ncli_usb].vid = vid;
                g_cli_usb[g_ncli_usb].pid = pid;
                g_ncli_usb++;
            }
#endif
        } else if (!kernel) {
            kernel = argv[i];
        } else if (targc < MANIFEST_MAXARG) {
            targv[targc++] = argv[i];
        }
    }
    /* With no bare kernel argument, guest_load_kernel lifts one from the bundle
     * or falls back to the historical default, so leave kernel NULL here. */

    int nvcpus = 1;
    const char *vcpus_env = getenv("JOTUN_VCPUS");
    if (vcpus_env) {
        nvcpus = (int)strtol(vcpus_env, NULL, 0);
        if (nvcpus < 1)
            nvcpus = 1;
        if (nvcpus > MAX_VCPUS)
            nvcpus = MAX_VCPUS;
    }

#if !((defined(__APPLE__) && defined(__aarch64__)) || (defined(__linux__) && defined(__x86_64__)))
    /* libOS SMP is currently implemented on arm64/macOS (HVF) and x86-64/Linux (KVM). */
    if (nvcpus > 1) {
        const char *base = kernel ? strrchr(kernel, '/') : NULL;
        base = base ? base + 1 : kernel;
        if (!kernel || strncmp(base, "libos", 5) == 0) {
            fprintf(stderr,
                "[jotun] JOTUN_VCPUS=%d: the libOS guest supports one vCPU "
                "on this platform; unset JOTUN_VCPUS or set JOTUN_VCPUS=1\n",
                nvcpus);
            return 1;
        }
    }
#endif

    const char *cap_env = getenv("JOTUN_MAX_EXITS");
    max_exits = cap_env ? strtoul(cap_env, NULL, 0) : 0;

    /* A preemption timer is opt-in: JOTUN_HZ ticks per second, across all. */
    unsigned hz = 0;
    const char *hz_env = getenv("JOTUN_HZ");
    if (hz_env)
        hz = (unsigned)strtoul(hz_env, NULL, 0);
    g_timer_hz = hz;                /* so setup_bootinfo can tell the guest */

    uart_init(&uart);

    /* One in-host switch backs the whole process, so guests can reach each
     * other by name. */
    g_vswitch = vswitch_new();

    nguests = nmanifests > 0 ? nmanifests : 1;

    /* Populate the name service with every guest's name before any guest runs.
     * Bring-up starts each guest's vcpus before the next guest's net_init, so
     * without this a guest that dials a later peer would not yet see that peer
     * as a co-running guest and would resolve the name externally instead of
     * taking the in-host rendezvous that retries until the peer listens. */
    for (int gi = 0; gi < nmanifests; gi++) {
        struct manifest m;
        if (manifest_load(manifests[gi], &m) == 0 && m.name[0])
            vsw_register_name(g_vswitch, m.name);
    }

    for (int gi = 0; gi < nguests; gi++) {
        const char *mpath = nmanifests > 0 ? manifests[gi]
                                           : getenv("JOTUN_MANIFEST");
        if (guest_bringup(&guests[gi], gi, kernel, mpath, nvcpus,
                          targc, targv) != 0) {
            fprintf(stderr, "guest %d: bring-up failed\n", gi);
            return 1;
        }
    }

    /* If a guest asked for an interactive console and stdin is a terminal, put
     * the terminal in raw mode and start the input thread bound to the first
     * such guest. One terminal backs one console, so later interactive guests
     * share the host log but not the keyboard. */
    pthread_t input_thread = 0;
    struct guest *console_guest = NULL;
    for (int gi = 0; gi < nguests; gi++) {
        if (guests[gi].manifest.interactive && isatty(STDIN_FILENO)) {
            console_guest = &guests[gi];
            break;
        }
    }
    if (console_guest && console_raw_enable() == 0)
        pthread_create(&input_thread, NULL, console_input_thread, console_guest);

    pthread_t timer_thread = 0;
    /* Preempt running Linux user loops by default; the mechanism (in-kernel
     * APIC event vector, per-thread TSS.rsp0, ring-3-only yield) is proven.
     * JOTUN_NO_PREEMPT turns it off for debugging a cooperative-only run. */
    int preempt = getenv("JOTUN_NO_PREEMPT") == NULL;
    struct timer_ctx tctx = { guests, nguests, hz, preempt, 0 };
    if (hz > 0)
        pthread_create(&timer_thread, NULL, run_timer, &tctx);

    int rc = 0;
    for (int gi = 0; gi < nguests; gi++) {
        struct guest *gp = &guests[gi];
        for (int i = 0; i < gp->nvcpus; i++) {
            if (gp->threads[i])
                pthread_join(gp->threads[i], NULL);
            rc |= gp->ctx[i].rc;
        }
    }

    if (timer_thread) {
        __atomic_store_n(&tctx.stop, 1, __ATOMIC_SEQ_CST);
        pthread_join(timer_thread, NULL);
    }

    /* The guests have exited. The input thread is blocked on the terminal, so
     * cancel it rather than wait for a keystroke, and return the terminal to
     * its cooked settings. */
    if (input_thread) {
        pthread_cancel(input_thread);
        pthread_join(input_thread, NULL);
    }
    console_restore();

    for (int gi = 0; gi < nguests; gi++) {
#ifdef JOTUN_USB
        usb_close(guests[gi].usbdev);
#endif
        net_shutdown(guests[gi].netdev);
        guest_vm_free(&guests[gi]);
    }
    return rc;
}
