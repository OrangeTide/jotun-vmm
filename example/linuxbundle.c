/* linuxbundle.c : verify bundle file owners reach the guest.
 *
 * Expects a bundle graft-mounted at /owners (see doc/guest-security.md §5),
 * imported with `joci` from an OCI layout whose tar entries carry owners:
 *   data/          1000:1000 0755
 *   data/secret    1000:1000 0600
 *   data/pub       0:0       0644
 *   data/grp       0:2000    0640
 *   rootsecret     0:0       0600
 *   lockeddir/     0:0       0700
 *   lockeddir/inner 0:0      0644
 *
 * As root: stat reports the tree owners. As uid 1000 (supplementary group
 * 2000): the owner can read its 0600 file, the group can read the 0640 file,
 * root's 0600 file and a file inside root's 0700 directory are EACCES. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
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

static void
check_stat(const char *path, unsigned uid, unsigned gid, const char *name)
{
    struct stat st;
    errno = 0;
    int ok = stat(path, &st) == 0 && st.st_uid == uid && st.st_gid == gid;
    if (!ok)
        printf("       stat %s -> uid=%u gid=%u errno=%d\n", path,
               st.st_uid, st.st_gid, errno);
    check(ok, name);
}

static int
open_ok(const char *path)
{
    int fd = open(path, O_RDONLY);
    if (fd >= 0)
        close(fd);
    return fd >= 0;
}

int
main(void)
{
    if (geteuid() != 0 || access("/owners", F_OK) != 0) {
        printf("linuxbundle: skipped, needs root and the /owners mount\n");
        return 0;
    }
    check_stat("/owners/data", 1000, 1000, "bundle dir owned by 1000:1000");
    check_stat("/owners/data/secret", 1000, 1000, "secret owned by 1000:1000");
    check_stat("/owners/data/pub", 0, 0, "pub owned by 0:0");
    check_stat("/owners/data/grp", 0, 2000, "grp owned by 0:2000");
    check_stat("/owners/rootsecret", 0, 0, "rootsecret owned by 0:0");
    check(open_ok("/owners/rootsecret"), "root reads rootsecret");

    pid_t p = fork();
    if (p == 0) {
        gid_t g = 2000;
        check(setgroups(1, &g) == 0, "setgroups([2000]) before drop");
        check(setgid(1000) == 0 && setuid(1000) == 0, "drop to 1000:1000");

        check(open_ok("/owners/data/secret"),
              "uid 1000 reads own 0600 bundle file");
        errno = 0;
        check(!open_ok("/owners/rootsecret") && errno == EACCES,
              "uid 1000 cannot read root 0600 bundle file (EACCES)");
        check(open_ok("/owners/data/grp"),
              "uid 1000 reads 0640 bundle file via group 2000");
        check(open_ok("/owners/data/pub"), "uid 1000 reads 0644 bundle file");
        errno = 0;
        check(!open_ok("/owners/lockeddir/inner") && errno == EACCES,
              "uid 1000 blocked by root 0700 bundle dir (EACCES)");

        fflush(stdout);
        _exit(failures ? 1 : 0);
    }

    int st = 0;
    waitpid(p, &st, 0);
    check(WIFEXITED(st) && WEXITSTATUS(st) == 0, "uid 1000 bundle suite passed");

    if (failures) {
        printf("linuxbundle: %d FAILURES\n", failures);
        return 1;
    }
    printf("linuxbundle: ALL PASSED\n");
    return 0;
}
