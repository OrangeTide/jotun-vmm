/* linuxsecmatrix.c : caller x operation x expected errno, for guest users.
 *
 * Every case runs in a fresh child with the given credentials against a freshly
 * built tree, and its errno is compared with the table. The table is what a real
 * Linux kernel does, not what we think it does: the same binary must also pass
 * on Linux (as root, in a container), which is how a wrong expectation shows.
 * Needs root to start. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#define B "/tmp/secm"

static pid_t root_pid;                  /* the root process cases aim at */

static void
must(int ok, const char *what)
{
    if (!ok) {
        printf("FAIL setup: %s: %s\n", what, strerror(errno));
        exit(1);
    }
}

/****************************************************************
 * The tree
 ****************************************************************/

struct ent {
    const char *path;
    char type;                          /* d, f, l */
    mode_t mode;
    uid_t uid;
    gid_t gid;
    const char *target;
};

static const struct ent tree[] = {
    { B,                    'd', 0755,  0,    0,    0 },
    { B "/secret",          'f', 0600,  0,    0,    0 },
    { B "/pub",             'f', 0644,  0,    0,    0 },
    { B "/wpub",            'f', 0666,  0,    0,    0 },
    { B "/mine",            'f', 0644,  1000, 1000, 0 },
    { B "/grp",             'f', 0660,  0,    2000, 0 },
    { B "/grpdeny",         'f', 0604,  0,    1000, 0 },
    { B "/owndeny",         'f', 0077,  1000, 1000, 0 },
    { B "/noexec",          'f', 0644,  0,    0,    0 },
    { B "/locked",          'd', 0755,  0,    0,    0 },
    { B "/locked/inner",    'f', 0666,  0,    0,    0 },
    { B "/locked/sub",      'd', 0777,  0,    0,    0 },
    { B "/rdonly",          'd', 0755,  0,    0,    0 },
    { B "/rdonly/f",        'f', 0666,  0,    0,    0 },
    { B "/rdonly/d",        'd', 0777,  1000, 1000, 0 },
    { B "/open",            'd', 0777,  0,    0,    0 },
    { B "/open/rootf",      'f', 0600,  0,    0,    0 },
    { B "/sticky",          'd', 01777, 0,    0,    0 },
    { B "/sticky/rootf",    'f', 0666,  0,    0,    0 },
    { B "/sticky/rootd",    'd', 0777,  0,    0,    0 },
    { B "/sticky/mine",     'f', 0644,  1000, 1000, 0 },
    { B "/ln_inner",        'l', 0,     0,    0,    B "/locked/inner" },
    { B "/ln_pub",          'l', 0,     0,    0,    B "/pub" },
};
#define NTREE ((int)(sizeof tree / sizeof tree[0]))

static void
wipe(const char *dir)
{
    DIR *d = opendir(dir);
    if (!d)
        return;
    char names[64][256];
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)) && n < 64)
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, ".."))
            snprintf(names[n++], sizeof names[0], "%s", e->d_name);
    closedir(d);
    for (int i = 0; i < n; i++) {
        char p[600];
        struct stat st;
        snprintf(p, sizeof p, "%s/%s", dir, names[i]);
        if (lstat(p, &st) == 0 && S_ISDIR(st.st_mode))
            wipe(p);
        else
            unlink(p);
    }
    rmdir(dir);
}

static void
build(void)
{
    wipe(B);
    for (int i = 0; i < NTREE; i++) {
        const struct ent *e = &tree[i];
        if (e->type == 'd') {
            must(mkdir(e->path, 0700) == 0, e->path);
        } else if (e->type == 'l') {
            must(symlink(e->target, e->path) == 0, e->path);
            continue;
        } else {
            int fd = open(e->path, O_CREAT | O_EXCL | O_WRONLY, 0600);
            must(fd >= 0 && write(fd, "data\n", 5) == 5, e->path);
            close(fd);
        }
        must(chown(e->path, e->uid, e->gid) == 0, "chown");
        must(chmod(e->path, e->mode) == 0, "chmod");
    }
    must(chmod(B "/locked", 0700) == 0, "lock");
}

/****************************************************************
 * Operations: each returns 0 or an errno
 ****************************************************************/

#define R(expr) ((expr) < 0 ? errno : 0)

static int
opn(const char *p, int fl)
{
    int fd = open(p, fl, 0644);
    if (fd < 0)
        return errno;
    close(fd);
    return 0;
}
static int o_rd(const char *p)     { return opn(p, O_RDONLY); }
static int o_wr(const char *p)     { return opn(p, O_WRONLY); }
static int o_rw(const char *p)     { return opn(p, O_RDWR); }
static int o_rdtrunc(const char *p){ return opn(p, O_RDONLY | O_TRUNC); }
static int o_creat(const char *p)  { return opn(p, O_CREAT | O_WRONLY); }
static int o_excl(const char *p)   { return opn(p, O_CREAT | O_EXCL | O_WRONLY); }
static int o_dir(const char *p)    { return opn(p, O_RDONLY | O_DIRECTORY); }
static int a_r(const char *p)      { return R(access(p, R_OK)); }
static int a_w(const char *p)      { return R(access(p, W_OK)); }
static int a_x(const char *p)      { return R(access(p, X_OK)); }
static int a_f(const char *p)      { return R(access(p, F_OK)); }
static int s_stat(const char *p)   { struct stat s; return R(stat(p, &s)); }
static int s_lstat(const char *p)  { struct stat s; return R(lstat(p, &s)); }
static int s_chdir(const char *p)  { return R(chdir(p)); }
static int s_trunc(const char *p)  { return R(truncate(p, 0)); }
static int s_chmod(const char *p)  { return R(chmod(p, 0777)); }
static int s_chroot0(const char *p){ return R(chown(p, 0, -1)); }
static int s_chgrp2(const char *p) { return R(chown(p, -1, 2000)); }
static int s_chgrp3(const char *p) { return R(chown(p, -1, 3000)); }
static int s_mkdir(const char *p)  { return R(mkdir(p, 0755)); }
static int s_rmdir(const char *p)  { return R(rmdir(p)); }
static int s_unlink(const char *p) { return R(unlink(p)); }
static int s_symlink(const char *p){ return R(symlink("x", p)); }
static int s_utnow(const char *p)  { return R(utimensat(AT_FDCWD, p, NULL, 0)); }
static int s_mvout(const char *p)  { return R(rename(p, B "/open/moved")); }
static int s_mvin(const char *p)   { return R(rename(B "/open/rootf", p)); }
static int
s_readlink(const char *p)
{
    char b[256];
    return R(readlink(p, b, sizeof b));
}
static int
s_exec(const char *p)
{
    char *av[] = { (char *)p, NULL };
    execve(p, av, av + 1);
    return errno;
}

/* Through a descriptor opened read-only: the descriptor must not grant more. */
static int
via_ro(const char *p, int what)
{
    int fd = open(p, O_RDONLY);
    if (fd < 0)
        return 1000 + errno;
    if (what == 0) return R(ftruncate(fd, 0));
    if (what == 1) return R(fchmod(fd, 0777));
    if (what == 2) return R(fchown(fd, 1000, -1));
    if (what == 3) return R(write(fd, "x", 1));
    return R(futimens(fd, NULL));
}
static int f_trunc(const char *p) { return via_ro(p, 0); }
static int f_chmod(const char *p) { return via_ro(p, 1); }
static int f_chown(const char *p) { return via_ro(p, 2); }
static int f_write(const char *p) { return via_ro(p, 3); }
static int f_utime(const char *p) { return via_ro(p, 4); }
static int
f_wrread(const char *p)
{
    char c;
    int fd = open(p, O_WRONLY);
    return fd < 0 ? 1000 + errno : R(read(fd, &c, 1));
}
/* Re-open a read-only descriptor for writing through /proc. */
static int
f_reopen(const char *p)
{
    char b[64];
    int fd = open(p, O_RDONLY);
    if (fd < 0)
        return 1000 + errno;
    snprintf(b, sizeof b, "/proc/self/fd/%d", fd);
    return opn(b, O_WRONLY);
}

static int
s_connect(const char *p)
{
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    snprintf(a.sun_path, sizeof a.sun_path, "%s", p);
    return R(connect(s, (struct sockaddr *)&a, sizeof a));
}
static int
s_bind(const char *p)
{
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    snprintf(a.sun_path, sizeof a.sun_path, "%s", p);
    return R(bind(s, (struct sockaddr *)&a, sizeof a));
}

/* /proc/<root_pid>/<name> */
static const char *
rp(const char *name)
{
    static char b[128];
    snprintf(b, sizeof b, "/proc/%d/%s", (int)root_pid, name);
    return b;
}
static int p_open(const char *n)     { return o_rd(rp(n)); }
static int p_readlink(const char *n) { return s_readlink(rp(n)); }
static int p_stat(const char *n)     { return s_stat(rp(n)); }

static int k_0(const char *x)     { (void)x; return R(kill(root_pid, 0)); }
static int k_term(const char *x)  { (void)x; return R(kill(root_pid, SIGTERM)); }
static int k_cont(const char *x)  { (void)x; return R(kill(root_pid, SIGCONT)); }
static int k_self(const char *x)  { (void)x; return R(kill(getpid(), 0)); }
static int c_pgid(const char *x)  { (void)x; return R(setpgid(root_pid, 0)); }
static int c_uid0(const char *x)  { (void)x; return R(setuid(0)); }
static int c_gid0(const char *x)  { (void)x; return R(setgid(0)); }
static int c_euid1(const char *x) { (void)x; return R(setresuid(-1, 1001, -1)); }
static int c_same(const char *x)  { (void)x; return R(setresuid(1000, 1000, 1000)); }
static int
c_groups(const char *x)
{
    gid_t g = 0;
    (void)x;
    return R(setgroups(1, &g));
}

/****************************************************************
 * The table
 ****************************************************************/

enum { ROOT, USER, MEMBER };            /* 0:0, 1000:1000, 1000:1000 + 2000 */
static const char *const who_name[] = { "root", "user", "member" };

struct tcase {
    int who;
    const char *op;
    int (*fn)(const char *);
    const char *arg;
    int want;
};
#define C(who, fn, arg, want) { who, #fn, fn, arg, want }

static const struct tcase cases[] = {
    /* open */
    C(USER, o_rd, B "/secret", EACCES),    C(ROOT, o_rd, B "/secret", 0),
    C(USER, o_rd, B "/pub", 0),            C(USER, o_wr, B "/pub", EACCES),
    C(USER, o_rw, B "/pub", EACCES),       C(USER, o_rw, B "/wpub", 0),
    C(USER, o_rdtrunc, B "/pub", EACCES),  C(USER, o_creat, B "/pub", EACCES),
    C(USER, o_creat, B "/wpub", 0),        C(USER, o_excl, B "/pub", EEXIST),
    C(USER, o_rw, B "/mine", 0),           C(USER, o_rw, B "/grp", EACCES),
    C(MEMBER, o_rw, B "/grp", 0),
    C(USER, o_rd, B "/grpdeny", EACCES),   /* group class wins over other */
    C(USER, o_rd, B "/owndeny", EACCES),   /* owner class wins over other */
    C(ROOT, o_rw, B "/owndeny", 0),
    C(USER, o_rd, B "/none", ENOENT),
    /* search, including through a symlink */
    C(USER, o_rd, B "/locked/inner", EACCES), C(ROOT, o_rd, B "/locked/inner", 0),
    C(USER, o_rd, B "/ln_inner", EACCES),  C(USER, o_rd, B "/ln_pub", 0),
    C(USER, o_wr, B "/ln_pub", EACCES),    C(USER, o_rd, B "/locked/none", EACCES),
    C(USER, s_stat, B "/locked/inner", EACCES), C(USER, s_lstat, B "/locked/inner", EACCES),
    C(USER, s_stat, B "/ln_inner", EACCES), C(USER, s_lstat, B "/ln_inner", 0),
    C(USER, s_stat, B "/secret", 0),
    C(USER, s_readlink, B "/ln_inner", 0),
    C(USER, o_dir, B "/locked", EACCES),   C(USER, s_chdir, B "/locked", EACCES),
    C(USER, s_chdir, B "/locked/sub", EACCES), C(USER, s_chdir, B "/open", 0),
    C(ROOT, s_chdir, B "/locked", 0),
    /* access */
    C(USER, a_f, B "/secret", 0),          C(USER, a_r, B "/secret", EACCES),
    C(USER, a_w, B "/pub", EACCES),        C(USER, a_x, B "/pub", EACCES),
    C(ROOT, a_w, B "/pub", 0),             C(ROOT, a_x, B "/pub", EACCES),
    C(USER, a_f, B "/locked/inner", EACCES), C(USER, a_x, B "/open", 0),
    /* exec */
    C(USER, s_exec, B "/noexec", EACCES),  C(ROOT, s_exec, B "/noexec", EACCES),
    C(USER, s_exec, B "/locked/inner", EACCES),
    /* size, mode, owner, time */
    C(USER, s_trunc, B "/pub", EACCES),    C(USER, s_trunc, B "/wpub", 0),
    C(USER, s_trunc, B "/locked/inner", EACCES),
    C(USER, s_chmod, B "/pub", EPERM),     C(USER, s_chmod, B "/wpub", EPERM),
    C(USER, s_chmod, B "/mine", 0),        C(USER, s_chmod, B "/open", EPERM),
    C(USER, s_chmod, B "/locked/inner", EACCES),
    C(USER, s_chroot0, B "/mine", EPERM),  C(USER, s_chroot0, B "/pub", EPERM),
    C(USER, s_chgrp2, B "/mine", EPERM),   C(MEMBER, s_chgrp2, B "/mine", 0),
    C(MEMBER, s_chgrp3, B "/mine", EPERM), C(MEMBER, s_chgrp2, B "/grp", EPERM),
    C(ROOT, s_chgrp3, B "/mine", 0),
    C(USER, s_utnow, B "/pub", EACCES),    C(USER, s_utnow, B "/wpub", 0),
    C(USER, s_utnow, B "/mine", 0),        C(USER, s_utnow, B "/locked/inner", EACCES),
    /* a read-only descriptor grants nothing more */
    C(USER, f_trunc, B "/pub", EINVAL),    C(USER, f_trunc, B "/mine", EINVAL),
    C(USER, f_chmod, B "/pub", EPERM),     C(USER, f_chmod, B "/mine", 0),
    C(USER, f_chmod, B "/open", EPERM),
    C(USER, f_chown, B "/pub", EPERM),     C(USER, f_write, B "/pub", EBADF),
    C(USER, f_write, B "/mine", EBADF),    C(USER, f_utime, B "/pub", EACCES),
    C(USER, f_wrread, B "/wpub", EBADF),   C(USER, f_reopen, B "/pub", EACCES),
    C(USER, f_reopen, B "/wpub", 0),
    /* names: need write and search on the parent */
    C(USER, o_creat, B "/rdonly/new", EACCES),   C(USER, o_creat, B "/open/new", 0),
    C(USER, o_creat, B "/locked/sub/new", EACCES),
    C(USER, s_mkdir, B "/rdonly/new", EACCES),   C(USER, s_mkdir, B "/open/new", 0),
    C(USER, s_symlink, B "/rdonly/new", EACCES), C(USER, s_symlink, B "/open/new", 0),
    C(USER, s_unlink, B "/rdonly/f", EACCES),    C(USER, s_unlink, B "/open/rootf", 0),
    C(USER, s_unlink, B "/locked/inner", EACCES),
    C(USER, s_rmdir, B "/rdonly/d", EACCES),
    C(USER, s_mvout, B "/rdonly/f", EACCES),     C(USER, s_mvin, B "/rdonly/new", EACCES),
    C(USER, s_mvin, B "/open/new", 0),
    /* sticky */
    C(USER, s_unlink, B "/sticky/rootf", EPERM), C(USER, s_rmdir, B "/sticky/rootd", EPERM),
    C(USER, s_mvout, B "/sticky/rootf", EPERM),  C(USER, s_mvin, B "/sticky/rootf", EPERM),
    C(USER, s_unlink, B "/sticky/mine", 0),      C(ROOT, s_unlink, B "/sticky/mine", 0),
    /* sockets */
    C(USER, s_connect, B "/sock", EACCES), C(ROOT, s_connect, B "/sock", 0),
    C(USER, s_connect, B "/sockpub", 0),
    C(USER, s_bind, B "/rdonly/s", EACCES), C(USER, s_bind, B "/open/s", 0),
    C(USER, s_unlink, B "/sock", EACCES),  C(USER, s_chmod, B "/sock", EPERM),
    /* another user's /proc entries */
    C(USER, p_open, "environ", EACCES),    C(ROOT, p_open, "environ", 0),
    C(USER, p_open, "maps", EACCES),       C(USER, p_open, "fd", EACCES),
    C(USER, p_open, "fd/0", EACCES),       C(USER, p_open, "exe", EACCES),
    C(USER, p_open, "root/etc/passwd", EACCES), C(USER, p_open, "cwd", EACCES),
    C(USER, p_readlink, "exe", EACCES),    C(USER, p_readlink, "cwd", EACCES),
    C(USER, p_readlink, "root", EACCES),   C(USER, p_readlink, "fd/0", EACCES),
    C(USER, p_stat, "cwd", EACCES),        C(USER, p_open, "stat", 0),
    C(USER, p_open, "status", 0),          C(USER, p_open, "cmdline", 0),
    /* signals and credentials */
    C(USER, k_0, "", EPERM),               C(USER, k_term, "", EPERM),
    C(USER, k_cont, "", 0),                C(USER, k_self, "", 0),
    C(ROOT, k_0, "", 0),                   C(USER, c_pgid, "", ESRCH),
    C(USER, c_uid0, "", EPERM),            C(USER, c_gid0, "", EPERM),
    C(USER, c_euid1, "", EPERM),           C(USER, c_same, "", 0),
    C(USER, c_groups, "", EPERM),
};
#define NCASES ((int)(sizeof cases / sizeof cases[0]))

static int
listener(const char *path, mode_t mode)
{
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    snprintf(a.sun_path, sizeof a.sun_path, "%s", path);
    must(s >= 0 && bind(s, (struct sockaddr *)&a, sizeof a) == 0 &&
         listen(s, 4) == 0 && chmod(path, mode) == 0, path);
    return s;
}

static int
run(const struct tcase *t)
{
    int p[2], got = -1;
    must(pipe(p) == 0, "pipe");
    fflush(stdout);
    pid_t c = fork();
    must(c >= 0, "fork");
    if (c == 0) {
        gid_t g = 2000;
        int r = 0;
        umask(0);
        r |= setgroups(t->who == MEMBER ? 1 : 0, &g);
        if (t->who != ROOT)
            r |= setgid(1000) | setuid(1000);
        r = r ? 2000 : t->fn(t->arg);
        _exit(write(p[1], &r, sizeof r) == (ssize_t)sizeof r ? 0 : 1);
    }
    close(p[1]);
    if (read(p[0], &got, sizeof got) != (ssize_t)sizeof got)
        got = -1;                       /* died, or an exec went through */
    close(p[0]);
    waitpid(c, NULL, 0);
    return got;
}

int
main(void)
{
    int bad = 0;

    if (geteuid() != 0) {
        printf("secmatrix: skipped, needs root\n");
        return 0;
    }
    umask(0);
    mkdir("/tmp", 01777);
    root_pid = getpid();
    for (int i = 0; i < NCASES; i++) {
        const struct tcase *t = &cases[i];
        build();
        int s1 = listener(B "/sock", 0600), s2 = listener(B "/sockpub", 0666);
        int got = run(t);
        close(s1);
        close(s2);
        if (got != t->want) {
            printf("FAIL %-6s %-10s %-28s want %d got %d\n", who_name[t->who],
                   t->op, t->arg, t->want, got);
            bad++;
        }
    }
    wipe(B);
    printf("secmatrix: %d of %d cases as expected\n", NCASES - bad, NCASES);
    return bad ? 1 : 0;
}
