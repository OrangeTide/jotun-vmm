/* linuxmsg.c : exercise sendmsg/recvmsg scatter-gather and SCM_RIGHTS fd passing. */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

static void
die(const char *msg)
{
    perror(msg);
    exit(1);
}

int
main(void)
{
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0)
        die("socketpair");

    /* 1. Scatter-gather sendmsg/recvmsg */
    {
        char a[] = "hello ";
        char b[] = "world";
        struct iovec siov[2] = {
            { a, 6 },
            { b, 5 },
        };
        struct msghdr smsg;
        memset(&smsg, 0, sizeof smsg);
        smsg.msg_iov = siov;
        smsg.msg_iovlen = 2;
        ssize_t n = sendmsg(sv[0], &smsg, 0);
        if (n != 11) {
            fprintf(stderr, "sendmsg=%zd\n", n);
            return 1;
        }

        char rbuf[32];
        memset(rbuf, 0, sizeof rbuf);
        struct iovec riov = { rbuf, sizeof rbuf };
        struct msghdr rmsg;
        memset(&rmsg, 0, sizeof rmsg);
        rmsg.msg_iov = &riov;
        rmsg.msg_iovlen = 1;
        n = recvmsg(sv[1], &rmsg, 0);
        if (n != 11 || memcmp(rbuf, "hello world", 11) != 0) {
            fprintf(stderr, "recvmsg=%zd buf=%s\n", n, rbuf);
            return 1;
        }
    }

    /* 2. SCM_RIGHTS fd passing across fork */
    {
        int pfd[2];
        if (pipe(pfd) < 0)
            die("pipe");
        if (write(pfd[1], "passed!", 7) != 7)
            die("write pipe");
        close(pfd[1]);

        pid_t pid = fork();
        if (pid < 0)
            die("fork");
        if (pid == 0) {
            close(sv[0]);
            close(pfd[0]);

            char tag = 0;
            struct iovec riov = { &tag, 1 };
            union {
                char buf[CMSG_SPACE(sizeof(int))];
                struct cmsghdr align;
            } cbuf;
            memset(&cbuf, 0, sizeof cbuf);

            struct msghdr rmsg;
            memset(&rmsg, 0, sizeof rmsg);
            rmsg.msg_iov = &riov;
            rmsg.msg_iovlen = 1;
            rmsg.msg_control = cbuf.buf;
            rmsg.msg_controllen = sizeof cbuf.buf;

            ssize_t n = recvmsg(sv[1], &rmsg, MSG_CMSG_CLOEXEC);
            if (n != 1 || tag != 'X') {
                fprintf(stderr, "child recvmsg=%zd tag=%d\n", n, tag);
                _exit(2);
            }
            struct cmsghdr *cm = CMSG_FIRSTHDR(&rmsg);
            if (!cm || cm->cmsg_level != SOL_SOCKET || cm->cmsg_type != SCM_RIGHTS) {
                fprintf(stderr, "child missing SCM_RIGHTS\n");
                _exit(3);
            }
            int rfd = -1;
            memcpy(&rfd, CMSG_DATA(cm), sizeof rfd);
            if (rfd < 0)
                _exit(4);
            int fl = fcntl(rfd, F_GETFD);
            if (!(fl & FD_CLOEXEC)) {
                fprintf(stderr, "child expected FD_CLOEXEC, got %d\n", fl);
                _exit(5);
            }
            char buf[16];
            memset(buf, 0, sizeof buf);
            ssize_t rn = read(rfd, buf, sizeof buf);
            if (rn != 7 || memcmp(buf, "passed!", 7) != 0) {
                fprintf(stderr, "child read=%zd buf=%s\n", rn, buf);
                _exit(6);
            }
            close(rfd);
            close(sv[1]);
            _exit(0);
        }

        close(sv[1]);
        char tag = 'X';
        struct iovec siov = { &tag, 1 };
        union {
            char buf[CMSG_SPACE(sizeof(int))];
            struct cmsghdr align;
        } cbuf;
        memset(&cbuf, 0, sizeof cbuf);

        struct msghdr smsg;
        memset(&smsg, 0, sizeof smsg);
        smsg.msg_iov = &siov;
        smsg.msg_iovlen = 1;
        smsg.msg_control = cbuf.buf;
        smsg.msg_controllen = sizeof cbuf.buf;

        struct cmsghdr *cm = CMSG_FIRSTHDR(&smsg);
        cm->cmsg_level = SOL_SOCKET;
        cm->cmsg_type = SCM_RIGHTS;
        cm->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(cm), &pfd[0], sizeof(int));

        if (sendmsg(sv[0], &smsg, 0) != 1)
            die("parent sendmsg");
        close(pfd[0]);
        close(sv[0]);

        int st = 0;
        if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st) || WEXITSTATUS(st) != 0) {
            fprintf(stderr, "child failed status=0x%x\n", st);
            return 1;
        }
    }

    printf("linuxmsg: ok\n");
    return 0;
}
