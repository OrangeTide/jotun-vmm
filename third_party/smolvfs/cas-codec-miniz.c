/* cas-codec-miniz.c : bundled DEFLATE codec for CAS via miniz */
/* PUBLIC DOMAIN (CC0-1.0) */

/*
 * Optional. Compiled only when built with -DCAS_WITH_MINIZ, this
 * provides a zlib-wrapped DEFLATE codec that cas-codec.c places in
 * the codec table for the CAS_CODEC_DEFLATE ('Z') tag.  The zlib
 * wrapper makes the stream interoperable with a standard zlib, so
 * an application that would rather bring its own zlib can leave
 * this file out and supply compatible functions via CAS_CODEC_USER.
 *
 * Compression favours ratio over speed (objects are written once
 * and read many times), so the encoder runs at the maximum level.
 */

#include "cas-codec.h"
#include "cas.h"

#include "third_party/miniz.h"

#include <stddef.h>

int
cas_deflate_decode(const void *in, size_t inlen, void *out, size_t outlen)
{
    /* tinfl_decompress_mem_to_mem reports only the output count, so it
     * silently ignores trailing input bytes past the end of the stream.
     * Decode through the streaming entry point instead, which also reports
     * how much input was consumed, and require the whole payload to be
     * consumed: a padded payload would otherwise slip past the caller's
     * inflation-ratio cap while a tiny effective stream expands to the full
     * declared plaintext (H-045). */
    tinfl_decompressor *decomp = tinfl_decompressor_alloc();

    if (!decomp)
        return CAS_ERR;

    size_t in_bytes = inlen;
    size_t out_bytes = outlen;
    tinfl_status st = tinfl_decompress(decomp,
            (const mz_uint8 *)in, &in_bytes,
            (mz_uint8 *)out, (mz_uint8 *)out, &out_bytes,
            TINFL_FLAG_PARSE_ZLIB_HEADER |
            TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);

    tinfl_decompressor_free(decomp);

    if (st != TINFL_STATUS_DONE || out_bytes != outlen || in_bytes != inlen)
        return CAS_ERR;
    return CAS_OK;
}

int
cas_deflate_encode(const void *in, size_t inlen, void *out, size_t *outlen)
{
    mz_uint flags = tdefl_create_comp_flags_from_zip_params(
            MZ_UBER_COMPRESSION, MZ_DEFAULT_WINDOW_BITS,
            MZ_DEFAULT_STRATEGY);
    size_t n = tdefl_compress_mem_to_mem(out, *outlen, in, inlen, flags);

    if (n == 0)
        return CAS_ERR;
    *outlen = n;
    return CAS_OK;
}
