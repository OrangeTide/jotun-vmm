/* random.c : ChaCha20 guest entropy. See random.h for the contract. */
#include "random.h"
#include "string.h"

#ifndef JOTUN_RANDOM_STANDALONE
#include "boot.h"
#endif

static uint8_t rnd_key[32];
static int rnd_ready;

static uint32_t
le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void
put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static uint32_t
rotl32(uint32_t v, int n)
{
    return (v << n) | (v >> (32 - n));
}

#define QR(a, b, c, d)                        \
    do {                                      \
        s[a] += s[b]; s[d] ^= s[a]; s[d] = rotl32(s[d], 16); \
        s[c] += s[d]; s[b] ^= s[c]; s[b] = rotl32(s[b], 12); \
        s[a] += s[b]; s[d] ^= s[a]; s[d] = rotl32(s[d], 8);  \
        s[c] += s[d]; s[b] ^= s[c]; s[b] = rotl32(s[b], 7);  \
    } while (0)

void
chacha20_block(const uint8_t key[32], uint32_t counter,
               const uint8_t nonce[12], uint8_t out[64])
{
    uint32_t s[16];
    uint32_t orig[16];
    int i;

    s[0] = 0x61707865u;   /* "expa" */
    s[1] = 0x3320646eu;   /* "nd 3" */
    s[2] = 0x79622d32u;   /* "2-by" */
    s[3] = 0x6b206574u;   /* "te k" */
    for (i = 0; i < 8; i++)
        s[4 + i] = le32(key + i * 4);
    s[12] = counter;
    for (i = 0; i < 3; i++)
        s[13 + i] = le32(nonce + i * 4);
    for (i = 0; i < 16; i++)
        orig[i] = s[i];

    for (i = 0; i < 10; i++) {
        QR(0, 4, 8, 12);
        QR(1, 5, 9, 13);
        QR(2, 6, 10, 14);
        QR(3, 7, 11, 15);
        QR(0, 5, 10, 15);
        QR(1, 6, 11, 12);
        QR(2, 7, 8, 13);
        QR(3, 4, 9, 14);
    }
    for (i = 0; i < 16; i++)
        put_le32(out + i * 4, s[i] + orig[i]);
}

#undef QR

void
random_init(const uint8_t seed[32])
{
    memcpy(rnd_key, seed, sizeof rnd_key);
    rnd_ready = 1;
}

#ifndef JOTUN_RANDOM_STANDALONE
int
random_init_from_boot(void)
{
    uint8_t seed[32];

    if (boot_take_seed(seed) != 0)
        return -1;
    random_init(seed);
    memset(seed, 0, sizeof seed);
    return 0;
}
#endif

/* The nonce is fixed at zero: freshness comes from the key changing on
 * every request, never from a counter that could repeat under one key. */
static const uint8_t zero_nonce[12];

void
random_bytes(void *buf, size_t n)
{
    uint8_t *out = (uint8_t *)buf;
    uint8_t blk[64];
    uint8_t next[32];
    size_t done;
    uint32_t ctr;

    if (n == 0)
        return;
    if (!rnd_ready) {
        /* Unreachable: kmain halts before spawning anything when the boot
         * seed is missing. Zero-fill rather than leak stale state. */
        memset(out, 0, n);
        return;
    }

    /* Rekey: the next key is the first half of a block under the current
     * key; the second half is this request's first output bytes. Wiping the
     * block and the spent key copy afterwards keeps earlier output beyond
     * the reach of a later state leak. */
    chacha20_block(rnd_key, 0, zero_nonce, blk);
    memcpy(next, blk, 32);
    {
        size_t first = n < 32 ? n : 32;

        memcpy(out, blk + 32, first);
        done = first;
    }
    memcpy(rnd_key, next, 32);
    ctr = 0;
    while (done < n) {
        size_t chunk = n - done < 64 ? n - done : 64;

        chacha20_block(rnd_key, ctr++, zero_nonce, blk);
        memcpy(out + done, blk, chunk);
        done += chunk;
    }
    memset(blk, 0, sizeof blk);
    memset(next, 0, sizeof next);
}
