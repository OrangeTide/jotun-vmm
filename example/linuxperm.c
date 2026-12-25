/* linuxperm.c : verify file, directory, and socket permission enforcement. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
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
mkfile(const char *path, mode_t mode)
{
    int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, mode);
    if (fd >= 0) {
        (void)write(fd, "hello\n", 6);
        close(fd);
    }
    chmod(path, mode);
}

int
main(void)
{
    if (geteuid() != 0) {
        printf("linuxperm: skipped, needs root\n");
        return 0;
    }
    umask(0);
    mkdir("/tmp", 01777);
    chmod("/tmp", 01777);
    mkdir("/tmp/permtest", 0755);
    chmod("/tmp/permtest", 0755);

    mkfile("/tmp/permtest/secret", 0600);
    mkfile("/tmp/permtest/grpfile", 0640);
    chown("/tmp/permtest/grpfile", 0, 2000);
    mkfile("/tmp/permtest/pub", 0644);
    mkfile("/tmp/permtest/noexec", 0644);

    mkdir("/tmp/permtest/nox", 0755);
    mkfile("/tmp/permtest/nox/inside", 0644);
    chmod("/tmp/permtest/nox", 0644);

    mkdir("/tmp/permtest/sticky", 01777);
    chmod("/tmp/permtest/sticky", 01777);
    mkfile("/tmp/permtest/sticky/rootfile", 0644);

    /* Root can still read inside nox and fails exec on non-executable file. */
    int fd = open("/tmp/permtest/nox/inside", O_RDONLY);
    check(fd >= 0, "root bypasses dir X_OK");
    if (fd >= 0) close(fd);

    errno = 0;
    char *eargv[] = { "/tmp/permtest/noexec", NULL };
    char *eenvp[] = { NULL };
    check(execve("/tmp/permtest/noexec", eargv, eenvp) == -1 && errno == EACCES,
          "root execve on 0644 file returns EACCES");

    /* Bound Unix socket owned by root, mode 0600 */
    int sfd = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un sun = { 0 };
    sun.sun_family = AF_UNIX;
    strcpy(sun.sun_path, "/tmp/permtest/sock");
    check(sfd >= 0 && bind(sfd, (struct sockaddr *)&sun, sizeof sun) == 0 &&
          listen(sfd, 4) == 0 && chmod("/tmp/permtest/sock", 0600) == 0,
          "root binds 0600 unix socket");

    /* Child 1: uid 1000, gid 1000, supplementary group 2000 */
    pid_t p = fork();
    if (p == 0) {
        gid_t g = 2000;
        check(setgroups(1, &g) == 0, "setgroups([2000]) before drop");
        check(setgid(1000) == 0 && setuid(1000) == 0, "drop to 1000:1000");

        /* File mode checks */
        errno = 0;
        check(open("/tmp/permtest/secret", O_RDONLY) == -1 && errno == EACCES,
              "open 0600 root file -> EACCES");

        fd = open("/tmp/permtest/grpfile", O_RDONLY);
        check(fd >= 0, "open 0640 file via supp group 2000 -> ok");
        if (fd >= 0) close(fd);

        errno = 0;
        check(open("/tmp/permtest/grpfile", O_WRONLY) == -1 && errno == EACCES,
              "open 0640 file O_WRONLY -> EACCES");

        fd = open("/tmp/permtest/pub", O_RDONLY);
        check(fd >= 0, "open 0644 file O_RDONLY -> ok");
        if (fd >= 0) close(fd);

        errno = 0;
        check(open("/tmp/permtest/pub", O_WRONLY) == -1 && errno == EACCES,
              "open 0644 file O_WRONLY -> EACCES");

        errno = 0;
        check(truncate("/tmp/permtest/pub", 0) == -1 && errno == EACCES,
              "truncate 0644 root file -> EACCES");

        /* access(2) checks */
        errno = 0;
        check(access("/tmp/permtest/secret", R_OK) == -1 && errno == EACCES,
              "access(secret, R_OK) -> EACCES");
        check(access("/tmp/permtest/pub", R_OK) == 0,
              "access(pub, R_OK) -> ok");
        errno = 0;
        check(access("/tmp/permtest/pub", W_OK) == -1 && errno == EACCES,
              "access(pub, W_OK) -> EACCES");

        /* Directory search (X_OK) */
        errno = 0;
        check(open("/tmp/permtest/nox/inside", O_RDONLY) == -1 && errno == EACCES,
              "open inside 0644 dir -> EACCES");

        /* Parent write checks */
        errno = 0;
        check(open("/tmp/permtest/newfile", O_CREAT | O_WRONLY, 0644) == -1 &&
              errno == EACCES,
              "create in 0755 root dir -> EACCES");
        errno = 0;
        check(mkdir("/tmp/permtest/newdir", 0755) == -1 && errno == EACCES,
              "mkdir in 0755 root dir -> EACCES");

        /* Sticky directory checks */
        fd = open("/tmp/permtest/sticky/u1000file", O_CREAT | O_WRONLY, 0644);
        check(fd >= 0, "create in 01777 sticky dir -> ok");
        if (fd >= 0) close(fd);

        errno = 0;
        check(unlink("/tmp/permtest/sticky/rootfile") == -1 && errno == EPERM,
              "unlink root file in sticky dir -> EPERM");
        errno = 0;
        check(rename("/tmp/permtest/sticky/rootfile",
                     "/tmp/permtest/sticky/stolen") == -1 && errno == EPERM,
              "rename root file in sticky dir -> EPERM");

        /* chmod / chown checks */
        errno = 0;
        check(chmod("/tmp/permtest/pub", 0666) == -1 && errno == EPERM,
              "chmod root file -> EPERM");
        check(chmod("/tmp/permtest/sticky/u1000file", 0600) == 0,
              "chmod own file -> ok");
        check(chown("/tmp/permtest/sticky/u1000file", (uid_t)-1, 2000) == 0,
              "chown own file to supp group 2000 -> ok");
        errno = 0;
        check(chown("/tmp/permtest/sticky/u1000file", (uid_t)-1, 3000) == -1 &&
              errno == EPERM,
              "chown own file to non-member group -> EPERM");
        errno = 0;
        check(chown("/tmp/permtest/sticky/u1000file", 0, (gid_t)-1) == -1 &&
              errno == EPERM,
              "chown own file uid to root -> EPERM");

        check(unlink("/tmp/permtest/sticky/u1000file") == 0,
              "unlink own file in sticky dir -> ok");

        /* Unix socket connect permission */
        int cfd = socket(AF_UNIX, SOCK_STREAM, 0);
        errno = 0;
        check(cfd >= 0 &&
              connect(cfd, (struct sockaddr *)&sun, sizeof sun) == -1 &&
              errno == EACCES,
              "connect to 0600 root unix socket -> EACCES");
        if (cfd >= 0) close(cfd);

        /* Execve on 0644 file */
        errno = 0;
        check(execve("/tmp/permtest/noexec", eargv, eenvp) == -1 &&
              errno == EACCES,
              "uid 1000 execve on 0644 file -> EACCES");

        fflush(stdout);
        _exit(failures ? 1 : 0);
    }

    int st = 0;
    waitpid(p, &st, 0);
    check(WIFEXITED(st) && WEXITSTATUS(st) == 0, "uid 1000 permission suite passed");

    /* Now chmod socket to 0666 and verify uid 1000 can connect */
    chmod("/tmp/permtest/sock", 0666);
    p = fork();
    if (p == 0) {
        setgid(1000);
        setuid(1000);
        int cfd = socket(AF_UNIX, SOCK_STREAM, 0);
        int ok = (cfd >= 0 && connect(cfd, (struct sockaddr *)&sun, sizeof sun) == 0);
        if (cfd >= 0) close(cfd);
        _exit(ok ? 0 : 1);
    }
    waitpid(p, &st, 0);
    check(WIFEXITED(st) && WEXITSTATUS(st) == 0,
          "connect to 0666 unix socket -> ok");
    close(sfd);

    if (failures) {
        printf("linuxperm: %d FAILURES\n", failures);
        return 1;
    }
    printf("linuxperm: ALL PASSED\n");
    return 0;
}
