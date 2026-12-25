/* boot.c : read the host-supplied boot parameter block.
 *
 * The block lives at a fixed guest-physical address (JOTUN_BOOT_BASE). The
 * argument strings are NUL-terminated and concatenated in blob[]; boot_init
 * indexes them once so boot_argv is a simple lookup. */
#include "boot.h"
#include "string.h"

#include <stddef.h>

#include "jotun_boot.h"
#include "jotun_abi.h"

#define MAX_ARGV    64

#define MAX_ENVV    128

static const struct jotun_bootinfo *info;
static const char *argv[MAX_ARGV];
static int argc;
static const char *envv[MAX_ENVV];
static int envc;
static const char *cmdline;     /* kernel command line in the blob, or NULL */
static uint32_t cmdline_len;
static const char *cwd;         /* initial working directory in the blob, or NULL */
static uint32_t cwd_len;
static const char *user;        /* initial user spec in the blob, or NULL */
static uint32_t user_len;

int
boot_init(void)
{
    const struct jotun_bootinfo *b = (const struct jotun_bootinfo *)(uintptr_t)JOTUN_BOOT_BASE;

    if (info)
        return 0;               /* already parsed; safe to call more than once */
    if (b->magic != JOTUN_BOOT_MAGIC || b->version != JOTUN_BOOT_VERSION)
        return -1;

    info = b;
    argc = 0;

    /* Walk the blob, recording the start of each of the first argc strings.
     * blob_len bounds the walk so a malformed block cannot run off the page. */
    uint32_t n = b->argc;
    if (n > MAX_ARGV)
        n = MAX_ARGV;

    uint32_t off = 0;
    for (uint32_t i = 0; i < n && off < b->blob_len; i++) {
        argv[i] = (const char *)&b->blob[off];
        argc++;
        while (off < b->blob_len && b->blob[off] != '\0')
            off++;
        off++;      /* step past the terminator */
    }

    /* The environment strings follow the argument strings in the same blob. */
    uint32_t ne = b->envc;
    if (ne > MAX_ENVV)
        ne = MAX_ENVV;
    for (uint32_t i = 0; i < ne && off < b->blob_len; i++) {
        envv[i] = (const char *)&b->blob[off];
        envc++;
        while (off < b->blob_len && b->blob[off] != '\0')
            off++;
        off++;
    }

    /* The kernel command line follows the argv and envp strings, stored without
     * a terminator; cmdline_len bounds it, clamped to what remains in the blob. */
    if (b->cmdline_len && off < b->blob_len) {
        uint32_t avail = b->blob_len - off;
        cmdline_len = b->cmdline_len < avail ? b->cmdline_len : avail;
        cmdline = (const char *)&b->blob[off];
    }
    off += cmdline_len;

    /* The initial working directory follows the command line, likewise
     * length-bounded without a terminator. */
    if (b->cwd_len && off < b->blob_len) {
        uint32_t avail = b->blob_len - off;
        cwd_len = b->cwd_len < avail ? b->cwd_len : avail;
        cwd = (const char *)&b->blob[off];
    }
    off += cwd_len;

    /* The initial user spec follows the working directory, likewise
     * length-bounded without a terminator. */
    if (b->user_len && off < b->blob_len) {
        uint32_t avail = b->blob_len - off;
        user_len = b->user_len < avail ? b->user_len : avail;
        user = (const char *)&b->blob[off];
    }
    return 0;
}

uint64_t
boot_ram_size(void)
{
    return info ? info->ram_size : 0;
}

int
boot_argc(void)
{
    return argc;
}

const char *
boot_argv(int i)
{
    if (i < 0 || i >= argc)
        return NULL;
    return argv[i];
}

int
boot_nrwmount(void)
{
    if (!info)
        return 0;
    uint32_t n = info->nrwmount;
    return n > JOTUN_BOOT_RWMOUNT_MAX ? JOTUN_BOOT_RWMOUNT_MAX : (int)n;
}

const char *
boot_rwmount(int i)
{
    if (!info || i < 0 || i >= boot_nrwmount())
        return NULL;
    return info->rwmount[i];
}

int
boot_imm_root(void)
{
    return info && info->imm_root ? 1 : 0;
}

int
boot_nimmmount(void)
{
    if (!info)
        return 0;
    uint32_t n = info->nimmmount;
    return n > JOTUN_BOOT_RWMOUNT_MAX ? JOTUN_BOOT_RWMOUNT_MAX : (int)n;
}

const char *
boot_immmount(int i)
{
    if (!info || i < 0 || i >= boot_nimmmount())
        return NULL;
    return info->immmount[i];
}

int
boot_nmutmount(void)
{
    if (!info)
        return 0;
    uint32_t n = info->nmutmount;
    return n > JOTUN_BOOT_RWMOUNT_MAX ? JOTUN_BOOT_RWMOUNT_MAX : (int)n;
}

const char *
boot_mutmount(int i)
{
    if (!info || i < 0 || i >= boot_nmutmount())
        return NULL;
    return info->mutmount[i];
}

uint32_t
boot_timer_hz(void)
{
    return info ? info->timer_hz : 0;
}

uint32_t
boot_irq_model(void)
{
    return info ? info->irq_model : JOTUN_IRQ_LINE;
}

uint64_t
boot_timer_ticks(void)
{
    if (!info)
        return 0;
    /* The host updates this field concurrently; read it volatile so the compiler
     * does not hoist or cache a stale value. An aligned 8-byte load is atomic. */
    return *(const volatile uint64_t *)&info->timer_ticks;
}

uint64_t
boot_unix_time(void)
{
    return info ? info->boot_unix_time : 0;
}

int
boot_envc(void)
{
    return envc;
}

const char *
boot_envp(int i)
{
    if (i < 0 || i >= envc)
        return NULL;
    return envv[i];
}

int
boot_console_interactive(void)
{
    return info && (info->console_flags & JOTUN_CONSOLE_INTERACTIVE) ? 1 : 0;
}

const char *
boot_cmdline(uint32_t *len)
{
    if (len)
        *len = cmdline_len;
    return cmdline;
}

const char *
boot_cwd(uint32_t *len)
{
    if (len)
        *len = cwd_len;
    return cwd;
}

const char *
boot_user(uint32_t *len)
{
    if (len)
        *len = user_len;
    return user;
}

int
boot_take_seed(uint8_t *out)
{
    if (!info)
        return -1;
    struct jotun_bootinfo *b = (struct jotun_bootinfo *)info;
    uint32_t any = 0;

    for (int i = 0; i < 32; i++)
        any |= b->seed[i];
    if (!any)
        return -1;              /* the host supplied no seed */
    memcpy(out, b->seed, 32);
    memset(b->seed, 0, sizeof b->seed);
    return 0;
}

static int
has_token(const char *s, uint32_t len, const char *tok)
{
    size_t tl = strlen(tok);
    uint32_t i = 0;

    while (i < len) {
        while (i < len && (s[i] == ' ' || s[i] == '\t'))
            i++;
        uint32_t start = i;
        while (i < len && s[i] != ' ' && s[i] != '\t')
            i++;
        if (i - start == tl && memcmp(s + start, tok, tl) == 0)
            return 1;
    }
    return 0;
}

int
boot_kprot_require(void)
{
    return cmdline && cmdline_len &&
           has_token(cmdline, cmdline_len, "kprot=require");
}

int
boot_kprot_test(void)
{
    return cmdline && cmdline_len &&
           has_token(cmdline, cmdline_len, "kprot.test");
}

int
boot_debug(void)
{
    if (cmdline && cmdline_len &&
        (has_token(cmdline, cmdline_len, "debug") ||
         has_token(cmdline, cmdline_len, "jotun.debug")))
        return 1;
    for (int i = 0; i < envc; i++)
        if (envv[i] && strcmp(envv[i], "JOTUN_DEBUG=1") == 0)
            return 1;
    return 0;
}
