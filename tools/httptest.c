/* httptest.c : unit tests for host/http.c (URL parsing, GET, chunked
 * transfer decoding, and byte-range requests against a loopback server). */
#define _POSIX_C_SOURCE 200809L
#include "http.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int fails;

static void
check(int ok, const char *what)
{
    if (!ok) {
        printf("FAIL %s\n", what);
        fails++;
    }
}

/* ---- URL parser tests ---- */

static void
test_url_parse(void)
{
    struct http_url u;

    check(http_url_parse("http://example.com", &u) == 0 &&
          strcmp(u.host, "example.com") == 0 &&
          strcmp(u.port, "80") == 0 &&
          strcmp(u.path, "") == 0, "bare host");

    check(http_url_parse("http://127.0.0.1:8080/depot/v1/", &u) == 0 &&
          strcmp(u.host, "127.0.0.1") == 0 &&
          strcmp(u.port, "8080") == 0 &&
          strcmp(u.path, "/depot/v1") == 0, "host:port and trailing slash");

    check(http_url_parse("http://localhost:9000///", &u) == 0 &&
          strcmp(u.host, "localhost") == 0 &&
          strcmp(u.port, "9000") == 0 &&
          strcmp(u.path, "") == 0, "multiple trailing slashes trimmed");

    check(http_url_parse("https://example.com/a", &u) == -1, "https rejected");
    check(http_url_parse("http://", &u) == -1, "empty host rejected");
    check(http_url_parse("http://:80/a", &u) == -1, "missing host rejected");
    check(http_url_parse("http://host:/a", &u) == -1, "empty port rejected");
    check(http_url_parse("ftp://host/a", &u) == -1, "ftp rejected");
    check(http_url_parse("not-a-url", &u) == -1, "plain string rejected");
}

/* ---- Loopback HTTP test server ---- */

struct srv {
    int lfd;
    int port;
    volatile int stop;
    pthread_t thr;
};

static const char *range_payload = "0123456789abcdef";

static void
handle_conn(int cfd)
{
    char req[4096];
    ssize_t n = recv(cfd, req, sizeof req - 1, 0);
    if (n <= 0)
        return;
    req[n] = '\0';

    char path[512] = "";
    sscanf(req, "GET %511s HTTP/", path);

    char rsp[4096];
    int rlen = 0;

    if (strcmp(path, "/base/plain") == 0) {
        const char *body = "hello world";
        rlen = snprintf(rsp, sizeof rsp,
                        "HTTP/1.1 200 OK\r\nContent-Length: %zu\r\n"
                        "Connection: close\r\n\r\n%s",
                        strlen(body), body);
    } else if (strcmp(path, "/base/chunked") == 0) {
        rlen = snprintf(rsp, sizeof rsp,
                        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n"
                        "Connection: close\r\n\r\n"
                        "5\r\nhello\r\n"
                        "1\r\n \r\n"
                        "6\r\nchunk!\r\n"
                        "0\r\n\r\n");
    } else if (strcmp(path, "/base/badchunk") == 0) {
        rlen = snprintf(rsp, sizeof rsp,
                        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n"
                        "Connection: close\r\n\r\n"
                        "ff\r\nshort");
    } else if (strcmp(path, "/base/garbage") == 0) {
        rlen = snprintf(rsp, sizeof rsp, "NOT HTTP AT ALL\r\n\r\n");
    } else if (strcmp(path, "/base/range") == 0) {
        size_t total = strlen(range_payload);
        const char *rh = strstr(req, "Range: bytes=");
        if (rh) {
            rh += 13;
            long a = 0, b = 0;
            if (rh[0] == '-') {
                long suf = strtol(rh + 1, NULL, 10);
                if (suf > (long)total)
                    suf = (long)total;
                a = (long)total - suf;
                b = (long)total - 1;
            } else {
                sscanf(rh, "%ld-%ld", &a, &b);
            }
            if (a >= 0 && b >= a && b < (long)total) {
                rlen = snprintf(rsp, sizeof rsp,
                                "HTTP/1.1 206 Partial Content\r\n"
                                "Content-Range: bytes %ld-%ld/%zu\r\n"
                                "Connection: close\r\n\r\n%.*s",
                                a, b, total, (int)(b - a + 1),
                                range_payload + a);
            }
        }
        if (rlen == 0) {
            rlen = snprintf(rsp, sizeof rsp,
                            "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n%s",
                            range_payload);
        }
    } else if (strcmp(path, "/base/range200") == 0) {
        rlen = snprintf(rsp, sizeof rsp,
                        "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n%s",
                        range_payload);
    } else {
        rlen = snprintf(rsp, sizeof rsp,
                        "HTTP/1.1 404 Not Found\r\nConnection: close\r\n\r\n"
                        "missing");
    }

    if (rlen > 0)
        (void)send(cfd, rsp, (size_t)rlen, 0);
}

static void *
srv_main(void *arg)
{
    struct srv *s = arg;
    while (!s->stop) {
        int cfd = accept(s->lfd, NULL, NULL);
        if (cfd < 0)
            break;
        handle_conn(cfd);
        close(cfd);
    }
    return NULL;
}

static int
srv_start(struct srv *s)
{
    memset(s, 0, sizeof *s);
    s->lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (s->lfd < 0)
        return -1;
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (bind(s->lfd, (struct sockaddr *)&addr, sizeof addr) != 0 ||
        listen(s->lfd, 16) != 0) {
        close(s->lfd);
        return -1;
    }
    socklen_t al = sizeof addr;
    if (getsockname(s->lfd, (struct sockaddr *)&addr, &al) != 0) {
        close(s->lfd);
        return -1;
    }
    s->port = ntohs(addr.sin_port);
    if (pthread_create(&s->thr, NULL, srv_main, s) != 0) {
        close(s->lfd);
        return -1;
    }
    return 0;
}

static void
srv_stop(struct srv *s)
{
    s->stop = 1;
    shutdown(s->lfd, SHUT_RDWR);
    close(s->lfd);
    pthread_join(s->thr, NULL);
}

int
main(void)
{
    test_url_parse();

    struct srv s;
    if (srv_start(&s) != 0) {
        fprintf(stderr, "httptest: failed to start loopback server\n");
        return 1;
    }

    char url[128];
    snprintf(url, sizeof url, "http://127.0.0.1:%d/base/", s.port);
    struct http_url origin;
    check(http_url_parse(url, &origin) == 0, "parse loopback origin");

    struct http_buf buf = { 0 };

    /* Plain 200 GET. */
    check(http_get(&origin, "plain", &buf) == 200 &&
          buf.len == 11 && memcmp(buf.data, "hello world", 11) == 0,
          "200 plain GET");

    /* 404 GET. */
    check(http_get(&origin, "nope", &buf) == 404, "404 GET");

    /* Chunked transfer decoding. */
    check(http_get(&origin, "chunked", &buf) == 200 &&
          buf.len == 12 && memcmp(buf.data, "hello chunk!", 12) == 0,
          "200 chunked GET");

    /* Truncated chunked body fails. */
    check(http_get(&origin, "badchunk", &buf) == -1, "truncated chunk fails");

    /* Malformed status line fails. */
    check(http_get(&origin, "garbage", &buf) == -1, "garbage response fails");

    /* Explicit byte range [4, 4+6). */
    long total = 0;
    check(http_get_range(&origin, "range", 4, 6, &buf, &total) == 206 &&
          buf.len == 6 && memcmp(buf.data, "456789", 6) == 0 && total == 16,
          "206 explicit byte range");

    /* Suffix byte range (last 4 bytes). */
    total = 0;
    check(http_get_range(&origin, "range", -1, 4, &buf, &total) == 206 &&
          buf.len == 4 && memcmp(buf.data, "cdef", 4) == 0 && total == 16,
          "206 suffix byte range");

    /* Server ignoring Range and replying 200 leaves total == -1. */
    total = 99;
    check(http_get_range(&origin, "range200", 0, 4, &buf, &total) == 200 &&
          buf.len == 16 && total == -1,
          "200 fallback on range request");

    http_buf_free(&buf);
    srv_stop(&s);

    /* Closed port fails cleanly. */
    check(http_get(&origin, "plain", &buf) == -1, "connection refused fails");
    http_buf_free(&buf);

    if (fails) {
        printf("httptest: %d failure(s)\n", fails);
        return 1;
    }
    printf("httptest: ok\n");
    return 0;
}
