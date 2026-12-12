#ifndef ZIRAN_ZIP_CODECS_H
#define ZIRAN_ZIP_CODECS_H
#include <stddef.h>
#include <stdint.h>

typedef enum { ZC_DEFLATE, ZC_ZLIB, ZC_GZIP, ZC_LZ4 } ZcFormat;

/* Return owned bytes or NULL. LZ4 blocks carry a little endian size prefix. */
uint8_t *zc_compress(ZcFormat, const uint8_t *, size_t, int level, size_t *);
uint8_t *zc_decompress(ZcFormat, const uint8_t *, size_t, size_t limit, size_t *);
#endif
