/* randtest: host-side check of the guest ChaCha20 generator (guest/libos/
 * random.c compiled standalone). The block vector is the well-known
 * ChaCha20 zero-nonce vector for key 00..1f (as produced by OpenSSL); the
 * request vectors pin this generator's rekey-per-request algorithm: the
 * next key is a block's first half, the output its second half, and later
 * blocks count up under the new key. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "random.h"

static const unsigned char blk0_vec[] =
    "\x39\xfd\x2b\x7d\xd9\xc5\x19\x6a\x8d\xbd\x03\x77\xb8\xdc\x4a\x49"
    "\x8a\x35\xd8\x6f\xbc\xde\x6a\xcc\xb2\xcc\x7d\x4c\xd8\xea\x24\x92"
    "\x2b\x23\xcc\xe7\xa2\x60\x23\xab\x3f\x0e\xef\x69\x3a\xc8\x7f\x64"
    "\x25\x82\x35\xea\xb1\xf7\xa3\x2d\xc2\x27\x62\xa0\x48\x5b\x41\x0c";
static const unsigned char req1_vec[] =
    "\x2b\x23\xcc\xe7\xa2\x60\x23\xab\x3f\x0e\xef\x69\x3a\xc8\x7f\x64"
    "\x25\x82\x35\xea\xb1\xf7\xa3\x2d\xc2\x27\x62\xa0\x48\x5b\x41\x0c"
    "\x0a\xb7\x56\xb1\xbf\xfa\xb8\x01\x63\x2a\x21\xc4\x2e\x60\x92\xaf"
    "\xf7\x28\x76\xf4\xa1\xa4\xb2\xba\x06\x48\x7f\xea\x92\x67\xe3\x8d"
    "\x2d\x41\xa5\x9c\x90\xe4\x1a\x8e\x7a\x4d\xcc\xaa\x1c\x46\x06\x99"
    "\x83\xb1\xa3\x33\xce\x25\x71\x9e\xc3\x43\x77\x68\xab\x57\xfa\x42"
    "\xba\x3d\x01\x21";
static const unsigned char req2_vec[] =
    "\x2d\x41\xa5\x9c\x90\xe4\x1a\x8e\x7a\x4d\xcc\xaa\x1c\x46\x06\x99"
    "\x83\xb1\xa3\x33\xce\x25\x71\x9e\xc3\x43\x77\x68\xab\x57\xfa\x42";

static int fails;

static void
check(int ok, const char *what)
{
    printf("%s %s\n", ok ? "[ok]  " : "[FAIL]", what);
    if (!ok)
        fails++;
}

int
main(void)
{
    uint8_t key[32], nonce[12] = {0}, blk[64], buf[128];
    for (int i = 0; i < 32; i++)
        key[i] = (uint8_t)i;

    /* The ChaCha20 block itself. */
    chacha20_block(key, 0, nonce, blk);
    check(memcmp(blk, blk0_vec, 64) == 0, "chacha20 block vector");

    /* Determinism and the rekey sequence from a known seed. */
    random_init(key);
    memset(buf, 0, sizeof buf);
    random_bytes(buf, 100);
    check(memcmp(buf, req1_vec, 100) == 0, "first request (100 bytes, rekeyed)");
    memset(buf, 0, sizeof buf);
    random_bytes(buf, 32);
    check(memcmp(buf, req2_vec, 32) == 0, "second request follows rekey");

    /* A zero-length request consumes no state. */
    random_init(key);
    random_bytes(buf, 0);
    memset(buf, 0, sizeof buf);
    random_bytes(buf, 32);
    check(memcmp(buf, req1_vec, 32) == 0,
          "zero-length request is a no-op");

    printf("randtest: %s\n", fails ? "FAILED" : "ok");
    return fails ? 1 : 0;
}
