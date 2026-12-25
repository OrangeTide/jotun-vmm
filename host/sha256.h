/* sha256.h : SHA-256 for the OCI importer. Digests in container registries
 * are SHA-256; the CAS itself uses BLAKE2b. */
#ifndef SHA256_H
#define SHA256_H

#include <stddef.h>
#include <stdint.h>

struct sha256_ctx {
    uint32_t state[8];
    uint64_t total;
    unsigned char block[64];
    size_t block_len;
};

void sha256_init(struct sha256_ctx *ctx);
void sha256_update(struct sha256_ctx *ctx, const void *data, size_t len);
void sha256_final(struct sha256_ctx *ctx, unsigned char out[32]);

/* Hex digest of a complete buffer, 64 chars plus NUL. */
void sha256_hex(const void *data, size_t len, char out[65]);

#endif /* SHA256_H */
