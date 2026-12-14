#ifndef ZIRAN_ZIP_CODECS_H
#define ZIRAN_ZIP_CODECS_H
#include <stddef.h>
#include <stdint.h>

#ifndef ZIRAN_ZIP_API
#define ZIRAN_ZIP_API
#endif

typedef enum { ZC_DEFLATE, ZC_ZLIB, ZC_GZIP, ZC_LZ4 } ZcFormat;

typedef enum { ZC_OK, ZC_INVALID, ZC_TRUNCATED, ZC_LIMIT, ZC_MEMORY } ZcStatus;

/* Check every member's trailer and apply one limit to the combined output. */
ZIRAN_ZIP_API uint8_t *zc_gunzip(const uint8_t *, size_t, size_t limit, size_t *,
                                 ZcStatus *);

/* Return owned bytes or NULL. LZ4 blocks carry a little endian size prefix. */
ZIRAN_ZIP_API uint8_t *zc_compress(ZcFormat, const uint8_t *, size_t, int level,
                                   size_t *);
ZIRAN_ZIP_API uint8_t *zc_decompress(ZcFormat, const uint8_t *, size_t, size_t limit,
                                     size_t *);
#endif
