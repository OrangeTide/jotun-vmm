/* random.h : the guest's cryptographic random byte generator.
 *
 * One ChaCha20 stream, seeded once at boot from the host-supplied seed in
 * the boot block (see boot_take_seed), serves getrandom, /dev/random and
 * /dev/urandom and the AT_RANDOM auxv bytes. There is no reseeding from
 * guest-visible sources (the cycle counter is not entropy) and no fallback:
 * a guest that booted without a seed does not run.
 *
 * The generator is integer-only, as the kernel build requires. Each request
 * replaces the key with the first 32 bytes of a ChaCha20 block under the old
 * key and returns the remaining bytes, so output revealed later does not
 * compromise earlier output. Callers serialise on the giant lock (every
 * syscall path holds it); the boot-time init runs before any task exists. */
#ifndef LIBOS_RANDOM_H
#define LIBOS_RANDOM_H

#include <stddef.h>
#include <stdint.h>

/* Seed the generator from a 32-byte seed (consumed by copy, not retained). */
void random_init(const uint8_t seed[32]);

/* Seed from the host boot block, zeroing the field there. Returns 0 on
 * success, -1 when the host supplied no seed. */
int random_init_from_boot(void);

/* Fill buf with n random bytes. A zero-length request changes no state. */
void random_bytes(void *buf, size_t n);

/* One ChaCha20 block (RFC 8439): key, 32-bit block counter and 96-bit nonce
 * to 64 bytes of output. Exposed for the host-side vector test. */
void chacha20_block(const uint8_t key[32], uint32_t counter,
                    const uint8_t nonce[12], uint8_t out[64]);

#endif /* LIBOS_RANDOM_H */
