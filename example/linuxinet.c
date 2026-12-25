/* linuxinet.c : exercise AF_INET TCP and UDP loopback sockets. */
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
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

static void
test_tcp(void)
{
    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (lfd < 0)
        die("tcp socket");

    struct sockaddr_in sin;
    memset(&sin, 0, sizeof sin);
    sin.sin_family = AF_INET;
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sin.sin_port = 0;
    if (bind(lfd, (struct sockaddr *)&sin, sizeof sin) < 0)
        die("tcp bind");

    socklen_t slen = sizeof sin;
    if (getsockname(lfd, (struct sockaddr *)&sin, &slen) < 0 || sin.sin_port == 0)
        die("tcp getsockname");
    if (listen(lfd, 4) < 0)
        die("tcp listen");

    pid_t pid = fork();
    if (pid < 0)
        die("fork");
    if (pid == 0) {
        close(lfd);
        int cfd = socket(AF_INET, SOCK_STREAM, 0);
        if (cfd < 0)
            _exit(2);
        if (connect(cfd, (struct sockaddr *)&sin, sizeof sin) < 0)
            _exit(3);
        struct sockaddr_in peer;
        socklen_t plen = sizeof peer;
        if (getpeername(cfd, (struct sockaddr *)&peer, &plen) < 0 ||
            peer.sin_port != sin.sin_port)
            _exit(4);
        if (write(cfd, "ping", 4) != 4)
            _exit(5);
        char buf[16];
        ssize_t n = read(cfd, buf, sizeof buf);
        if (n != 4 || memcmp(buf, "pong", 4) != 0)
            _exit(6);
        shutdown(cfd, SHUT_WR);
        close(cfd);
        _exit(0);
    }

    struct pollfd pfd = { lfd, POLLIN, 0 };
    if (poll(&pfd, 1, 5000) != 1 || !(pfd.revents & POLLIN))
        die("tcp poll");

    struct sockaddr_in caddr;
    socklen_t clen = sizeof caddr;
    int afd = accept(lfd, (struct sockaddr *)&caddr, &clen);
    if (afd < 0 || caddr.sin_family != AF_INET || caddr.sin_port == 0)
        die("tcp accept");

    char buf[16];
    ssize_t n = read(afd, buf, sizeof buf);
    if (n != 4 || memcmp(buf, "ping", 4) != 0) {
        fprintf(stderr, "tcp server read=%zd\n", n);
        exit(1);
    }
    if (write(afd, "pong", 4) != 4)
        die("tcp server write");
    n = read(afd, buf, sizeof buf);
    if (n != 0) {
        fprintf(stderr, "tcp server expected EOF, got %zd\n", n);
        exit(1);
    }
    close(afd);
    close(lfd);

    int st = 0;
    if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st) || WEXITSTATUS(st) != 0) {
        fprintf(stderr, "tcp child failed status=0x%x\n", st);
        exit(1);
    }
}

static void
test_udp(void)
{
    int sfd = socket(AF_INET, SOCK_DGRAM, 0);
    if (sfd < 0)
        die("udp server socket");
    struct sockaddr_in saddr;
    memset(&saddr, 0, sizeof saddr);
    saddr.sin_family = AF_INET;
    saddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    saddr.sin_port = 0;
    if (bind(sfd, (struct sockaddr *)&saddr, sizeof saddr) < 0)
        die("udp bind");
    socklen_t slen = sizeof saddr;
    if (getsockname(sfd, (struct sockaddr *)&saddr, &slen) < 0 || saddr.sin_port == 0)
        die("udp getsockname");

    int cfd = socket(AF_INET, SOCK_DGRAM, 0);
    if (cfd < 0)
        die("udp client socket");

    if (sendto(cfd, "udp-hello", 9, 0, (struct sockaddr *)&saddr, sizeof saddr) != 9)
        die("udp sendto");

    struct pollfd pfd = { sfd, POLLIN, 0 };
    if (poll(&pfd, 1, 1000) != 1 || !(pfd.revents & POLLIN))
        die("udp poll");

    char buf[32];
    struct sockaddr_in from;
    socklen_t flen = sizeof from;
    ssize_t n = recvfrom(sfd, buf, sizeof buf, 0, (struct sockaddr *)&from, &flen);
    if (n != 9 || memcmp(buf, "udp-hello", 9) != 0 || from.sin_port == 0) {
        fprintf(stderr, "udp recvfrom=%zd port=%u\n", n, ntohs(from.sin_port));
        exit(1);
    }

    if (sendto(sfd, "udp-reply", 9, 0, (struct sockaddr *)&from, flen) != 9)
        die("udp reply sendto");

    memset(buf, 0, sizeof buf);
    struct sockaddr_in rfrom;
    memset(&rfrom, 0, sizeof rfrom);
    struct iovec riov = { buf, sizeof buf };
    struct msghdr rmsg;
    memset(&rmsg, 0, sizeof rmsg);
    rmsg.msg_name = &rfrom;
    rmsg.msg_namelen = sizeof rfrom;
    rmsg.msg_iov = &riov;
    rmsg.msg_iovlen = 1;
    n = recvmsg(cfd, &rmsg, 0);
    if (n != 9 || memcmp(buf, "udp-reply", 9) != 0 || rfrom.sin_port != saddr.sin_port) {
        fprintf(stderr, "udp recvmsg=%zd port=%u\n", n, ntohs(rfrom.sin_port));
        exit(1);
    }

    close(cfd);
    close(sfd);
}

int
main(void)
{
    test_tcp();
    test_udp();
    printf("linuxinet: ok\n");
    return 0;
}
