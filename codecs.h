#ifndef ZIRAN_ZIP_CODECS_H
#define ZIRAN_ZIP_CODECS_H
#include <stddef.h>
#include <stdint.h>

#ifndef ZIRAN_ZIP_API
#define ZIRAN_ZIP_API
#endif

typedef enum { ZC_DEFLATE, ZC_ZLIB, ZC_GZIP, ZC_LZ4 } ZcFormat;

typedef enum { ZC_OK, ZC_INVALID, ZC_TRUNCATED, ZC_LIMIT, ZC_MEMORY } ZcStatus;

/* Pull one gzip member from a borrowed buffer. After a successful open, next
 * returns 1 with a nonempty chunk valid until next/close, 0 after verifying
 * the trailer, or -1 on error. Discard provisional output on error. Call close
 * even when stopping early. Following members are left unread. */
typedef struct {
  struct ZiranZipReader *raw;
  const uint8_t *data;
  size_t size;
  uint32_t crc, produced;
} ZcGzipReader;

ZIRAN_ZIP_API ZcStatus zc_gzip_open(ZcGzipReader *, const uint8_t *, size_t);
ZIRAN_ZIP_API int zc_gzip_next(ZcGzipReader *, const uint8_t **, size_t *);
ZIRAN_ZIP_API void zc_gzip_close(ZcGzipReader *);

/* Decode one complete gzip member. On success the caller owns the returned
 * bytes and advances by consumed. Trailer diagnostics remain available on
 * a checksum or size failure. No unverified payload is returned. */
typedef struct {
  size_t consumed;
  uint32_t mtime, crc, expected_crc, expected_size;
  int trailer;
} ZcGzipMember;

ZIRAN_ZIP_API uint8_t *zc_gunzip_member(const uint8_t *, size_t, size_t limit, size_t *,
                                        ZcGzipMember *, ZcStatus *);

/* A non-final raw block ends with an empty stored block for sync flush.
 * Concatenate blocks through a final block to form one DEFLATE stream. */
ZIRAN_ZIP_API uint8_t *zc_deflate_block(const uint8_t *, size_t, int level, int final,
                                        size_t *);

/* Check every member's trailer and apply one limit to the combined output. */
ZIRAN_ZIP_API uint8_t *zc_gunzip(const uint8_t *, size_t, size_t limit, size_t *,
                                 ZcStatus *);

/* Decode a zlib stream in pieces, for output too large to hold. Returns 1 after a
 * checked stream, 0 for malformed input and -1 when CHUNK rejects a piece. The check
 * comes last, so discard the pieces unless the result is 1. */
ZIRAN_ZIP_API int zc_inflate_zlib_to(const uint8_t *, size_t,
                                     int (*chunk)(void *state, const unsigned char *,
                                                  size_t),
                                     void *state, size_t *consumed);

/* Decode the zlib stream at the start of the input and check its Adler-32.
 * The caller owns the bytes, and CONSUMED tells where any later data starts. */
ZIRAN_ZIP_API uint8_t *zc_inflate_zlib(const uint8_t *, size_t, size_t limit, size_t *,
                                       size_t *consumed);

/* Return owned bytes or NULL. LZ4 blocks carry a little endian size prefix. */
ZIRAN_ZIP_API uint8_t *zc_compress(ZcFormat, const uint8_t *, size_t, int level,
                                   size_t *);
ZIRAN_ZIP_API uint8_t *zc_decompress(ZcFormat, const uint8_t *, size_t, size_t limit,
                                     size_t *);
#endif
