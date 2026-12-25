/* linuxprocsec.c : verify process isolation checks:
 *   - AT_UID / AT_EUID / AT_GID / AT_EGID across execve
 *   - PR_GET_DUMPABLE / PR_SET_DUMPABLE and cred-change clearing
 *   - /proc/<pid> access checks (environ, maps, fd, exe, cwd, root, interior links)
 *   - /proc/<pid> stat ownership
 *   - kill / tgkill permission checks + tgid cross-check
 *   - setpgid scope checks
 *   - getgroups / setgroups storage, inheritance, and root-only set */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures;

static void
check(int cond, const char *name)
{
    if (cond) {
        printf("[ok]   %s\n", name);
    } else {
        printf("[FAIL] %s (errno=%d)\n", name, errno);
        failures++;
    }
}

static int
check_auxv_mode(void)
{
    unsigned long uid = getauxval(AT_UID);
    unsigned long euid = getauxval(AT_EUID);
    unsigned long gid = getauxval(AT_GID);
    unsigned long egid = getauxval(AT_EGID);
    int dump = prctl(PR_GET_DUMPABLE);
    check(uid == 1000 && euid == 1000 && gid == 1000 && egid == 1000,
          "AT_UID/AT_EUID/AT_GID/AT_EGID match 1000 after execve");
    check(dump == 1, "dumpable reset to 1 on execve");
    return failures ? 1 : 0;
}

int
main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--check-auxv") == 0)
        return check_auxv_mode();

    pid_t ppid = getpid();

    /* 1. setgroups / getgroups as root */
    gid_t setg[3] = { 10, 20, 30 };
    check(setgroups(3, setg) == 0, "root setgroups([10,20,30])");
    gid_t gotg[8];
    int ng = getgroups(8, gotg);
    check(ng == 3 && gotg[0] == 10 && gotg[1] == 20 && gotg[2] == 30,
          "getgroups returns [10,20,30]");

    /* 2. Fork a child, drop to uid/gid 1000, and test isolation against root parent. */
    pid_t child = fork();
    if (child == 0) {
        /* Inherited groups */
        gid_t cg[8];
        int cng = getgroups(8, cg);
        check(cng == 3 && cg[0] == 10 && cg[1] == 20 && cg[2] == 30,
              "child inherits supplementary groups");

        check(prctl(PR_GET_DUMPABLE) == 1, "initial dumpable is 1");
        check(setgid(1000) == 0 && setuid(1000) == 0, "drop to uid/gid 1000");
        check(prctl(PR_GET_DUMPABLE) == 0, "setuid clears dumpable to 0");

        /* Non-root setgroups must fail with EPERM */
        errno = 0;
        check(setgroups(1, setg) == -1 && errno == EPERM,
              "non-root setgroups returns EPERM");

        /* /proc/self stat ownership: 0:0 when non-dumpable, 1000:1000 when dumpable */
        struct stat st;
        char pbuf[128];
        snprintf(pbuf, sizeof pbuf, "/proc/%d", getpid());
        check(stat(pbuf, &st) == 0 && st.st_uid == 0 && st.st_gid == 0,
              "/proc/<self> owned by 0:0 when non-dumpable");
        check(prctl(PR_SET_DUMPABLE, 1) == 0 && prctl(PR_GET_DUMPABLE) == 1,
              "PR_SET_DUMPABLE(1) succeeds");
        check(stat(pbuf, &st) == 0 && st.st_uid == 1000 && st.st_gid == 1000,
              "/proc/<self> owned by 1000:1000 when dumpable");

        /* Public /proc/<ppid> files remain readable */
        snprintf(pbuf, sizeof pbuf, "/proc/%d/stat", ppid);
        int fd = open(pbuf, O_RDONLY);
        check(fd >= 0, "open /proc/<root>/stat allowed");
        if (fd >= 0) close(fd);

        snprintf(pbuf, sizeof pbuf, "/proc/%d/cmdline", ppid);
        fd = open(pbuf, O_RDONLY);
        check(fd >= 0, "open /proc/<root>/cmdline allowed");
        if (fd >= 0) close(fd);

        /* Sensitive /proc/<ppid> files must return EACCES */
        snprintf(pbuf, sizeof pbuf, "/proc/%d/environ", ppid);
        errno = 0;
        check(open(pbuf, O_RDONLY) == -1 && errno == EACCES,
              "open /proc/<root>/environ denied (EACCES)");

        snprintf(pbuf, sizeof pbuf, "/proc/%d/maps", ppid);
        errno = 0;
        check(open(pbuf, O_RDONLY) == -1 && errno == EACCES,
              "open /proc/<root>/maps denied (EACCES)");

        snprintf(pbuf, sizeof pbuf, "/proc/%d/fd", ppid);
        errno = 0;
        check(opendir(pbuf) == NULL && errno == EACCES,
              "opendir /proc/<root>/fd denied (EACCES)");

        snprintf(pbuf, sizeof pbuf, "/proc/%d/fd/0", ppid);
        errno = 0;
        check(open(pbuf, O_RDONLY) == -1 && errno == EACCES,
              "open /proc/<root>/fd/0 denied (EACCES)");

        char lbuf[128];
        snprintf(pbuf, sizeof pbuf, "/proc/%d/exe", ppid);
        errno = 0;
        check(readlink(pbuf, lbuf, sizeof lbuf) == -1 && errno == EACCES,
              "readlink /proc/<root>/exe denied (EACCES)");

        snprintf(pbuf, sizeof pbuf, "/proc/%d/cwd", ppid);
        errno = 0;
        check(readlink(pbuf, lbuf, sizeof lbuf) == -1 && errno == EACCES,
              "readlink /proc/<root>/cwd denied (EACCES)");

        snprintf(pbuf, sizeof pbuf, "/proc/%d/root", ppid);
        errno = 0;
        check(readlink(pbuf, lbuf, sizeof lbuf) == -1 && errno == EACCES,
              "readlink /proc/<root>/root denied (EACCES)");

        snprintf(pbuf, sizeof pbuf, "/proc/%d/fd/0", ppid);
        errno = 0;
        check(readlink(pbuf, lbuf, sizeof lbuf) == -1 && errno == EACCES,
              "readlink /proc/<root>/fd/0 denied (EACCES)");

        /* Interior symlink traversal through /proc/<ppid>/root and /cwd */
        snprintf(pbuf, sizeof pbuf, "/proc/%d/root/etc/passwd", ppid);
        errno = 0;
        check(open(pbuf, O_RDONLY) == -1 && errno == EACCES,
              "open /proc/<root>/root/etc/passwd denied (EACCES)");

        snprintf(pbuf, sizeof pbuf, "/proc/%d/cwd", ppid);
        errno = 0;
        check(stat(pbuf, &st) == -1 && errno == EACCES,
              "stat /proc/<root>/cwd denied (EACCES)");

        /* Own /proc/self sensitive files remain accessible */
        fd = open("/proc/self/environ", O_RDONLY);
        check(fd >= 0, "open /proc/self/environ allowed");
        if (fd >= 0) close(fd);
        check(readlink("/proc/self/exe", lbuf, sizeof lbuf) > 0,
              "readlink /proc/self/exe allowed");

        /* kill / tgkill checks */
        errno = 0;
        check(kill(ppid, 0) == -1 && errno == EPERM,
              "kill(root_ppid, 0) returns EPERM");
        errno = 0;
        check(kill(ppid, SIGTERM) == -1 && errno == EPERM,
              "kill(root_ppid, SIGTERM) returns EPERM");
        errno = 0;
        check(syscall(SYS_tgkill, ppid, ppid, 0) == -1 && errno == EPERM,
              "tgkill(root_ppid, root_ppid, 0) returns EPERM");
        errno = 0;
        check(syscall(SYS_tgkill, ppid, getpid(), 0) == -1 && errno == ESRCH,
              "tgkill with mismatched tgid returns ESRCH");
        check(kill(getpid(), 0) == 0, "kill(self, 0) succeeds");

        /* setpgid checks */
        errno = 0;
        check(setpgid(ppid, ppid) == -1 && errno == ESRCH,
              "setpgid(parent) returns ESRCH");
        check(setpgid(0, 0) == 0, "setpgid(0, 0) succeeds");

        /* Clear dumpable again and execve to check AT_UID/EUID/GID/EGID + dumpable reset */
        check(prctl(PR_SET_DUMPABLE, 0) == 0, "set dumpable=0 before execve");
        if (failures)
            _exit(1);
        fflush(stdout);
        char *nargv[] = { argv[0], "--check-auxv", NULL };
        execv(argv[0], nargv);
        printf("[FAIL] execv failed (errno=%d)\n", errno);
        _exit(1);
    }

    int st = 0;
    waitpid(child, &st, 0);
    check(WIFEXITED(st) && WEXITSTATUS(st) == 0, "child security suite passed");

    if (failures) {
        printf("linuxprocsec: %d FAILURES\n", failures);
        return 1;
    }
    printf("linuxprocsec: ALL PASSED\n");
    return 0;
}
