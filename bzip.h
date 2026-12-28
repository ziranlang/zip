#ifndef ZIRAN_ZIP_BZIP_H
#define ZIRAN_ZIP_BZIP_H
#include "codecs.h"

/* One bzip2 stream. On success the caller owns the output, even if empty.
 * A decoder stops at the first trailer and reports its byte position so its
 * caller can handle the next stream or trailing bytes. No partial output is
 * returned after a limit, checksum or format error. */
ZIRAN_ZIP_API uint8_t *zc_bunzip_member(const uint8_t *, size_t, size_t limit,
                                        size_t *size, size_t *consumed, ZcStatus *);
ZIRAN_ZIP_API uint8_t *zc_bzip(const uint8_t *, size_t, int level, size_t *size,
                               ZcStatus *);

/* Zero-initialize a reader. Each step consumes a header, one checked block or
 * the trailer. On ZC_TRUNCATED keep the unconsumed input for the next call. */
typedef struct {
  uint32_t combined;
  unsigned level, left, bits, finished;
} ZcBzRead;

ZIRAN_ZIP_API uint8_t *zc_bzip_read(ZcBzRead *, const uint8_t *, size_t, size_t,
                                    size_t *, size_t *, ZcStatus *);

/* Zero-initialize and set level (1..9). Block holds the unfinished first-stage
 * run encoding. Release it with free if abandoning a stream before finish. */
typedef struct {
  uint8_t *block;
  unsigned level, size, run, byte, started, left, bits, finished;
  uint32_t combined, checksum;
} ZcBzWrite;

ZIRAN_ZIP_API uint8_t *zc_bzip_write(ZcBzWrite *, const uint8_t *, size_t, int finish,
                                     size_t *, ZcStatus *);
#endif
