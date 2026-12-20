/* Minimal self-contained zlib codec (full inflate, stored-block deflate).
 *
 * The distribution protocol exchanges zlib streams.  Keeping the codec in
 * this tree avoids a Python or external zlib dependency on Windows helpers.
 * The encoder emits valid zlib stored blocks; the decoder accepts every
 * standard zlib stream (stored, fixed and dynamic Huffman).
 */
#ifndef ZMINI_H
#define ZMINI_H

#include <stddef.h>
#include <stdint.h>

/* Compress to a zlib stream. Returns 0 on success; caller frees *out. */
int wc3_zlib_compress(const uint8_t *src, size_t len, uint8_t **out,
                      size_t *outlen);

/* Decompress a zlib stream. If max_out != 0, refuse output larger than it.
 * Returns 0 on success; caller frees *out. */
int wc3_zlib_decompress(const uint8_t *src, size_t len, size_t max_out,
                        uint8_t **out, size_t *outlen);

#endif /* ZMINI_H */
