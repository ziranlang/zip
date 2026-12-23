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
/* A gzip member ends at the final block, followed by its own trailer. */
ZIRAN_ZIP_API int ziran_zip_inflate_member(const unsigned char *input, size_t length,
                                           size_t expected, ZiranZipChunk chunk,
                                           void *state, size_t *consumed);
ZIRAN_ZIP_API uint32_t ziran_zip_crc32(uint32_t crc, const unsigned char *bytes,
                                       size_t length);

#endif
