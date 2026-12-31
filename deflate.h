#ifndef ZIRAN_ZIP_DEFLATE_H
#define ZIRAN_ZIP_DEFLATE_H

#include "archive.h"
#include <string.h>

#ifndef ZIRAN_ZIP_API
#define ZIRAN_ZIP_API
#endif

/* Copy a validated LZ match. Grow the available prefix after each copy so
 * even overlapping repetitions use only disjoint memcpy ranges. */
static inline void ziran_zip_match(unsigned char *out, size_t back, size_t length) {
  if (back == 1) {
    memset(out, out[-1], length);
    return;
  }
  const unsigned char *start = out - back;
  while (length > back) {
    memcpy(out, start, back);
    out += back;
    length -= back;
    back *= 2;
  }
  memcpy(out, start, length);
}

/* The next piece of a compressed stream with its length, or 0 at the end. */
typedef size_t (*ZiranZipInput)(void *state, const unsigned char **bytes);

/* Pass SIZE_MAX for streams without a declared output size and bound the sink.
 * Raw RFC 1951 stream. Returns 1 after exact input/output consumption, 0 for
 * malformed input, and -1 when the caller rejects a provisional chunk. */
ZIRAN_ZIP_API int ziran_zip_inflate(const unsigned char *input, size_t length,
                                    size_t expected, ZiranZipChunk chunk, void *state);
/* The same for a stream that arrives in pieces. */
ZIRAN_ZIP_API int ziran_zip_inflate_from(ZiranZipInput input, void *source,
                                         size_t expected, ZiranZipChunk chunk,
                                         void *state);
/* Decode one raw member in a caller-owned power-of-two history window.
 * BYTES and LENGTH supply initial data and receive the unconsumed suffix.
 * MORE supplies additional pieces. CHUNK must leave the window unchanged.
 * Returns 1 on success, 0 for invalid data, -1 for a rejected chunk or -2
 * when input runs out. Even incomplete streams deliver their decoded prefix. */
ZIRAN_ZIP_API int ziran_zip_inflate_window(const unsigned char **bytes, size_t *length,
                                           ZiranZipInput more, void *source,
                                           unsigned char *ring, size_t capacity,
                                           ZiranZipChunk chunk, void *state,
                                           const char **error);
/* Pull raw DEFLATE from a borrowed input span. Free the reader with free().
 * Next returns 1 for a chunk borrowed until the next call, 0 at the end or
 * -1 for invalid input. CONSUMED locates the trailer at end of stream. */
typedef struct ZiranZipReader ZiranZipReader;
ZIRAN_ZIP_API ZiranZipReader *ziran_zip_reader(const unsigned char *, size_t);
ZIRAN_ZIP_API int ziran_zip_next(ZiranZipReader *, const unsigned char **,
                                 size_t *length, size_t *consumed);
/* A gzip member ends at the final block, followed by its own trailer. */
ZIRAN_ZIP_API int ziran_zip_inflate_member(const unsigned char *input, size_t length,
                                           size_t expected, ZiranZipChunk chunk,
                                           void *state, size_t *consumed);
ZIRAN_ZIP_API uint32_t ziran_zip_crc32(uint32_t crc, const unsigned char *bytes,
                                       size_t length);

#endif
