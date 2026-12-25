/* linuxmemfd.c : exercise memfd_create, SCM_RIGHTS + MAP_SHARED sharing, and file-backed MAP_SHARED write-back. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static void
die(const char *msg)
{
    perror(msg);
    exit(1);
}

static int
xmemfd_create(const char *name, unsigned int flags)
{
    return (int)syscall(SYS_memfd_create, name, flags);
}

static void
test_memfd(void)
{
    int mfd = xmemfd_create("demo", 1 /* MFD_CLOEXEC */);
    if (mfd < 0)
        die("memfd_create");
    if (!(fcntl(mfd, F_GETFD) & FD_CLOEXEC)) {
        fprintf(stderr, "expected FD_CLOEXEC on memfd\n");
        exit(1);
    }
    if (ftruncate(mfd, 4096) < 0)
        die("ftruncate");
    if (pwrite(mfd, "INIT", 4, 0) != 4)
        die("pwrite");

    char *pmap = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
    if (pmap == MAP_FAILED)
        die("parent mmap memfd");
    if (memcmp(pmap, "INIT", 4) != 0) {
        fprintf(stderr, "parent mmap saw %.4s\n", pmap);
        exit(1);
    }

    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0)
        die("socketpair");

    pid_t pid = fork();
    if (pid < 0)
        die("fork");
    if (pid == 0) {
        close(sv[0]);
        close(mfd);
        munmap(pmap, 4096);

        char tag = 0;
        struct iovec iov = { &tag, 1 };
        union {
            char buf[CMSG_SPACE(sizeof(int))];
            struct cmsghdr align;
        } cbuf;
        memset(&cbuf, 0, sizeof cbuf);
        struct msghdr msg;
        memset(&msg, 0, sizeof msg);
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = cbuf.buf;
        msg.msg_controllen = sizeof cbuf.buf;
        if (recvmsg(sv[1], &msg, 0) != 1)
            _exit(2);
        struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
        if (!cm)
            _exit(3);
        int rfd = -1;
        memcpy(&rfd, CMSG_DATA(cm), sizeof rfd);
        char *cmap = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, rfd, 0);
        if (cmap == MAP_FAILED)
            _exit(4);
        if (memcmp(cmap, "INIT", 4) != 0)
            _exit(5);
        memcpy(cmap, "LIVE", 4);
        munmap(cmap, 4096);
        close(rfd);
        close(sv[1]);
        _exit(0);
    }

    close(sv[1]);
    char tag = 'M';
    struct iovec iov = { &tag, 1 };
    union {
        char buf[CMSG_SPACE(sizeof(int))];
        struct cmsghdr align;
    } cbuf;
    memset(&cbuf, 0, sizeof cbuf);
    struct msghdr msg;
    memset(&msg, 0, sizeof msg);
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cbuf.buf;
    msg.msg_controllen = sizeof cbuf.buf;
    struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
    cm->cmsg_level = SOL_SOCKET;
    cm->cmsg_type = SCM_RIGHTS;
    cm->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cm), &mfd, sizeof mfd);
    if (sendmsg(sv[0], &msg, 0) != 1)
        die("sendmsg memfd");
    close(sv[0]);

    int st = 0;
    if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st) || WEXITSTATUS(st) != 0) {
        fprintf(stderr, "memfd child failed 0x%x\n", st);
        exit(1);
    }
    if (memcmp(pmap, "LIVE", 4) != 0) {
        fprintf(stderr, "parent did not see child's live write: %.4s\n", pmap);
        exit(1);
    }
    if (msync(pmap, 4096, MS_SYNC) < 0)
        die("msync memfd");
    char check[8];
    if (pread(mfd, check, 4, 0) != 4 || memcmp(check, "LIVE", 4) != 0) {
        fprintf(stderr, "pread after msync saw %.4s\n", check);
        exit(1);
    }
    munmap(pmap, 4096);
    close(mfd);
}

static void
test_file_map_shared(void)
{
    const char *path = "/tmp/mapshared.dat";
    int fd = open(path, O_CREAT | O_RDWR | O_TRUNC, 0600);
    if (fd < 0)
        die("open");
    if (write(fd, "aaaa", 4) != 4)
        die("write");

    char *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED)
        die("mmap file");
    if (memcmp(p, "aaaa", 4) != 0) {
        fprintf(stderr, "initial mmap saw %.4s\n", p);
        exit(1);
    }
    memcpy(p, "ZZZZ", 4);
    if (msync(p, 4096, MS_SYNC) < 0)
        die("msync");
    char buf[8];
    if (pread(fd, buf, 4, 0) != 4 || memcmp(buf, "ZZZZ", 4) != 0) {
        fprintf(stderr, "pread after msync saw %.4s\n", buf);
        exit(1);
    }
    memcpy(p, "1234", 4);
    munmap(p, 4096);
    close(fd);

    fd = open(path, O_RDONLY);
    if (fd < 0)
        die("reopen");
    if (read(fd, buf, 4) != 4 || memcmp(buf, "1234", 4) != 0) {
        fprintf(stderr, "read after munmap saw %.4s\n", buf);
        exit(1);
    }
    close(fd);
    unlink(path);
}

int
main(void)
{
    test_memfd();
    test_file_map_shared();
    printf("linuxmemfd: ok\n");
    return 0;
}
