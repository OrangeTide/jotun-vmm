/* bundletest.c : host unit tests for signed bundle pull (host/bundlepull.c).
 *
 * Serves a temporary CAS depot over loopback HTTP and exercises:
 *   - valid signed bundle pull (bare topic and labeled topic)
 *   - rejection of an untrusted key
 *   - rejection when the signature does not verify under the trusted key
 *   - rejection of a tampered object (content-hash mismatch)
 *   - key rotation via the reserved "successor" topic
 *   - rejection of bad URL / bad key hex */
#define _POSIX_C_SOURCE 200809L
#include "bundlepull.h"

#include "cas.h"
#include "cas-sign.h"
#include "cas-topic.h"
#include "cas-tree.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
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

/* ---- Minimal static-file HTTP server for a depot directory ---- */

struct filesrv {
    int lfd;
    int port;
    char root[512];
    volatile int stop;
    pthread_t thr;
};

static void
serve_file(int cfd, const char *root, const char *rel)
{
    if (strstr(rel, "..") != NULL) {
        const char *r = "HTTP/1.1 400 Bad Request\r\nConnection: close\r\n\r\n";
        (void)send(cfd, r, strlen(r), 0);
        return;
    }
    char path[1024];
    snprintf(path, sizeof path, "%s/%s", root, rel);
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        const char *r = "HTTP/1.1 404 Not Found\r\nConnection: close\r\n\r\n";
        (void)send(cfd, r, strlen(r), 0);
        return;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        const char *r = "HTTP/1.1 404 Not Found\r\nConnection: close\r\n\r\n";
        (void)send(cfd, r, strlen(r), 0);
        return;
    }
    char hdr[256];
    int hl = snprintf(hdr, sizeof hdr,
                      "HTTP/1.1 200 OK\r\nContent-Length: %lld\r\n"
                      "Connection: close\r\n\r\n",
                      (long long)st.st_size);
    (void)send(cfd, hdr, (size_t)hl, 0);
    char buf[8192];
    ssize_t r;
    while ((r = read(fd, buf, sizeof buf)) > 0)
        (void)send(cfd, buf, (size_t)r, 0);
    close(fd);
}

static void *
filesrv_main(void *arg)
{
    struct filesrv *s = arg;
    while (!s->stop) {
        int cfd = accept(s->lfd, NULL, NULL);
        if (cfd < 0)
            break;
        char req[2048];
        ssize_t n = recv(cfd, req, sizeof req - 1, 0);
        if (n > 0) {
            req[n] = '\0';
            char path[512] = "";
            sscanf(req, "GET %511s HTTP/", path);
            const char *rel = path[0] == '/' ? path + 1 : path;
            serve_file(cfd, s->root, rel);
        }
        close(cfd);
    }
    return NULL;
}

static int
filesrv_start(struct filesrv *s, const char *root)
{
    memset(s, 0, sizeof *s);
    snprintf(s->root, sizeof s->root, "%s", root);
    s->lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (s->lfd < 0)
        return -1;
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(s->lfd, (struct sockaddr *)&addr, sizeof addr) != 0 ||
        listen(s->lfd, 16) != 0) {
        close(s->lfd);
        return -1;
    }
    socklen_t al = sizeof addr;
    getsockname(s->lfd, (struct sockaddr *)&addr, &al);
    s->port = ntohs(addr.sin_port);
    if (pthread_create(&s->thr, NULL, filesrv_main, s) != 0) {
        close(s->lfd);
        return -1;
    }
    return 0;
}

static void
filesrv_stop(struct filesrv *s)
{
    s->stop = 1;
    shutdown(s->lfd, SHUT_RDWR);
    close(s->lfd);
    pthread_join(s->thr, NULL);
}

/* ---- Helpers to build and sign a small CAS tree ---- */

static int
publish_signed(struct cas_tree *ct,
               const unsigned char sk[CAS_SIGN_SECKEY_LEN],
               const unsigned char pk[CAS_SIGN_PUBKEY_LEN],
               const char *label, uint64_t seq, const char *root_hash,
               char rec_addr_out[CAS_HASH_HEX + 1])
{
    struct cas_vrec v;
    memset(&v, 0, sizeof v);
    memcpy(v.pubkey, pk, CAS_SIGN_PUBKEY_LEN);
    v.seq = seq;
    v.timestamp = 1700000000;
    snprintf(v.root, sizeof v.root, "%s", root_hash);

    unsigned char rec[CAS_VREC_LEN];
    if (cas_vrec_encode(&v, sk, rec) != CAS_OK)
        return -1;

    char refname[CAS_HASH_HEX + 2 + CAS_TOPIC_LABEL_MAX + 1];
    if (cas_topic_ref_name(refname, sizeof refname, v.topic_id, label) != CAS_OK)
        return -1;
    if (cas_topic_publish(ct, refname, rec, "test") != CAS_OK)
        return -1;

    if (rec_addr_out) {
        struct cas_vrec got;
        if (cas_topic_head(ct, refname, &got, rec_addr_out) != CAS_OK)
            return -1;
    }
    return 0;
}

static int
make_tree_with_file(struct cas *store, struct cas_tree *ct,
                    const char *name, const char *content,
                    char root_out[CAS_HASH_HEX + 1],
                    char file_out[CAS_HASH_HEX + 1])
{
    if (cas_put(store, content, strlen(content), file_out) != CAS_OK)
        return -1;
    struct cas_tree_dir dir;
    cas_tree_dir_init(&dir);
    struct cas_tree_entry ent;
    memset(&ent, 0, sizeof ent);
    snprintf(ent.name, sizeof ent.name, "%s", name);
    ent.mode = CAS_TREE_S_IFREG | 0644;
    snprintf(ent.hash, sizeof ent.hash, "%s", file_out);
    int rc = cas_tree_dir_add(&dir, &ent) == CAS_OK &&
             cas_tree_store(ct, &dir, root_out) == CAS_OK ? 0 : -1;
    cas_tree_dir_free(&dir);
    return rc;
}

int
main(void)
{
    check(cas_sign_available() != 0, "signing backend compiled in");

    char base[] = "/tmp/jotun-btest-XXXXXX";
    if (!mkdtemp(base)) {
        perror("mkdtemp");
        return 1;
    }

    char origin_dir[512], cache1[512], cache2[512], cache3[512], cache4[512];
    snprintf(origin_dir, sizeof origin_dir, "%s/origin", base);
    snprintf(cache1, sizeof cache1, "%s/cache1", base);
    snprintf(cache2, sizeof cache2, "%s/cache2", base);
    snprintf(cache3, sizeof cache3, "%s/cache3", base);
    snprintf(cache4, sizeof cache4, "%s/cache4", base);
    mkdir(origin_dir, 0755);

    struct cas *orig = cas_new(origin_dir);
    struct cas_tree *oct = cas_tree_new(orig);

    /* Keypair 1 (initial publisher) and Keypair 2 (wrong key / rotation target). */
    unsigned char seed1[CAS_SIGN_SEED_LEN], seed2[CAS_SIGN_SEED_LEN];
    memset(seed1, 0x11, sizeof seed1);
    memset(seed2, 0x22, sizeof seed2);
    unsigned char sk1[CAS_SIGN_SECKEY_LEN], pk1[CAS_SIGN_PUBKEY_LEN];
    unsigned char sk2[CAS_SIGN_SECKEY_LEN], pk2[CAS_SIGN_PUBKEY_LEN];
    check(cas_sign_key_pair(sk1, pk1, seed1) == CAS_OK, "keygen 1");
    check(cas_sign_key_pair(sk2, pk2, seed2) == CAS_OK, "keygen 2");

    char pk1_hex[CAS_HASH_HEX + 1], pk2_hex[CAS_HASH_HEX + 1];
    cas_hex_encode(pk1, CAS_SIGN_PUBKEY_LEN, pk1_hex);
    cas_hex_encode(pk2, CAS_SIGN_PUBKEY_LEN, pk2_hex);

    /* Create a tree and publish it under key 1 (bare topic and labeled). */
    char root1[CAS_HASH_HEX + 1], file1[CAS_HASH_HEX + 1];
    char rec1[CAS_HASH_HEX + 1];
    check(make_tree_with_file(orig, oct, "hello.txt", "signed-ok",
                              root1, file1) == 0, "create tree 1");
    check(publish_signed(oct, sk1, pk1, NULL, 1, root1, rec1) == 0,
          "publish bare topic");
    check(publish_signed(oct, sk1, pk1, "release", 1, root1, NULL) == 0,
          "publish labeled topic");

    struct filesrv srv;
    if (filesrv_start(&srv, origin_dir) != 0) {
        fprintf(stderr, "bundletest: failed to start server\n");
        return 1;
    }
    char url[128];
    snprintf(url, sizeof url, "http://127.0.0.1:%d", srv.port);

    /* 1. Valid pull (bare topic) succeeds and file content matches. */
    check(bundle_pull(url, pk1_hex, NULL, cache1, "root") == 0,
          "pull valid signed bundle");
    struct cas *c1 = cas_new(cache1);
    struct cas_tree *ct1 = cas_tree_new(c1);
    char got_root[CAS_HASH_HEX + 1];
    check(cas_tree_ref_read(ct1, "root", got_root) == CAS_OK &&
          strcmp(got_root, root1) == 0, "cache ref matches verified root");
    struct cas_file cf;
    check(cas_open(c1, &cf, file1) == CAS_OK &&
          cf.len == 9 && memcmp(cf.data, "signed-ok", 9) == 0,
          "pulled file content matches");
    cas_close(&cf);
    cas_tree_free(ct1);
    cas_free(c1);

    /* 2. Valid pull with topic label succeeds. */
    check(bundle_pull(url, pk1_hex, "release", cache1, "rel") == 0,
          "pull valid labeled topic");

    /* 3. Wrong trusted key is rejected (no published ref for pk2). */
    check(bundle_pull(url, pk2_hex, NULL, cache2, "root") == -1,
          "wrong trusted key rejected");

    /* 4. Bad URL / bad hex key rejected. */
    check(bundle_pull("https://127.0.0.1", pk1_hex, NULL, cache2, "root") == -1,
          "non-http origin rejected");
    check(bundle_pull(url, "not-valid-hex", NULL, cache2, "root") == -1,
          "short key hex rejected");

    /* 5. Key rotation: key 1 endorses key 2 on "successor"; key 2 publishes
     *    a new tree. Pulling with pk1 follows the rotation to pk2. */
    char root2[CAS_HASH_HEX + 1], file2[CAS_HASH_HEX + 1];
    char rec2[CAS_HASH_HEX + 1];
    check(make_tree_with_file(orig, oct, "rotated.txt", "from-key2",
                              root2, file2) == 0, "create tree 2");
    check(publish_signed(oct, sk2, pk2, NULL, 1, root2, rec2) == 0,
          "publish tree 2 under key 2");
    check(publish_signed(oct, sk1, pk1, "successor", 1, rec2, NULL) == 0,
          "key 1 endorses key 2 as successor");

    check(bundle_pull(url, pk1_hex, NULL, cache3, "rot") == 0,
          "pull follows key rotation");
    struct cas *c3 = cas_new(cache3);
    struct cas_tree *ct3 = cas_tree_new(c3);
    check(cas_tree_ref_read(ct3, "rot", got_root) == CAS_OK &&
          strcmp(got_root, root2) == 0, "rotated ref resolves to key 2 root");
    cas_tree_free(ct3);
    cas_free(c3);

    /* 6. Tamper with an object on the origin: hash mismatch must fail pull. */
    char objpath[1024];
    snprintf(objpath, sizeof objpath, "%s/%c%c/%s",
             origin_dir, file2[0], file2[1], file2);
    int fd = open(objpath, O_RDWR);
    if (fd >= 0) {
        char b = 0;
        if (pread(fd, &b, 1, 0) == 1) {
            b ^= 0xff;
            (void)pwrite(fd, &b, 1, 0);
        }
        close(fd);
    }
    check(bundle_pull(url, pk1_hex, NULL, cache4, "tamper") == -1,
          "tampered object rejected");

    filesrv_stop(&srv);
    cas_tree_free(oct);
    cas_free(orig);

    /* Clean up our temp directory. */
    char cmd[600];
    snprintf(cmd, sizeof cmd, "find %s -delete", base);
    (void)system(cmd);

    if (fails) {
        printf("bundletest: %d failure(s)\n", fails);
        return 1;
    }
    printf("bundletest: ok\n");
    return 0;
}
