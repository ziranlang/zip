#ifndef ZIRAN_ZIP_XZ_H
#define ZIRAN_ZIP_XZ_H
#include "codecs.h"

typedef enum { ZC_AUTO, ZC_XZ, ZC_ALONE, ZC_RAW1, ZC_RAW2 } ZcLzFormat;

typedef struct {
  uint32_t dictionary;
  unsigned lc, lp, pb, delta;
  /* Optional encoder controls. Zero selects the default for each field.
   * Match finders use the LZMA SDK identifiers HC3/4 and BT2/3/4. */
  unsigned mode, finder, nice, depth;
} ZcLzOptions;

/* Decode a single member. The caller owns a successful result. Result sizes
 * and consumption remain zero on error. Limits apply before output growth. */
ZIRAN_ZIP_API uint8_t *zc_lz_decode(const uint8_t *, size_t, ZcLzFormat,
                                    const ZcLzOptions *, size_t limit, size_t *size,
                                    size_t *used, ZcStatus *);
ZIRAN_ZIP_API uint8_t *zc_lz_encode(const uint8_t *, size_t, ZcLzFormat,
                                    const ZcLzOptions *, unsigned check, size_t *size,
                                    ZcStatus *);
#endif
