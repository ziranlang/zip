#ifdef ZIRAN_NATIVE_TEST
#include "../../../src/compiler/frontends/c99/include/zstd.h"
#else
#include <zstd.h>
#endif
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static int decode(const unsigned char *data, size_t size, const unsigned char *expected,
                  size_t len) {
  ZSTD_DCtx *d = ZSTD_createDCtx();
  size_t at = 0, used = 0, pending = 1;
  unsigned char buf[19];
  int ok = 0;
  while (pending) {
    ZSTD_inBuffer in = {data, size - at > 7 ? at + 7 : size, at};
    ZSTD_outBuffer out = {buf, sizeof buf, 0};
    pending = ZSTD_decompressStream(d, &out, &in);
    if (ZSTD_isError(pending) || out.pos > len - used ||
        memcmp(expected + used, buf, out.pos) || (!out.pos && at == in.pos)) {
      goto done;
    }
    used += out.pos;
    at = in.pos;
  }
  ok = used == len && at == size;
done:
  ZSTD_freeDCtx(d);
  return ok;
}

int main(void) {
  unsigned char raw[4096], frame[4200];
  for (unsigned i = 0; i < sizeof raw; i++) {
    raw[i] = (unsigned char)(i % 37);
  }
  /* libzstd 1.5.7 CLI, streamed stdin, unknown size and XXH64 trailer. */
  unsigned char ref[] = {40, 181, 47,  253, 4,   88,  117, 1,  0,   84,  2,  0,
                         1,  2,   3,   4,   5,   6,   7,   8,  9,   10,  11, 12,
                         13, 14,  15,  16,  17,  18,  19,  20, 21,  22,  23, 24,
                         25, 26,  27,  28,  29,  30,  31,  32, 33,  34,  35, 36,
                         1,  0,   197, 62,  242, 213, 19,  89, 168, 190, 6};
  if (ZSTD_getFrameContentSize(ref, sizeof ref) != ZSTD_CONTENTSIZE_UNKNOWN ||
      !decode(ref, sizeof ref, raw, sizeof raw)) {
    return 8;
  }
  ref[sizeof ref - 1] ^= 1;
  if (decode(ref, sizeof ref, raw, sizeof raw)) {
    return 9;
  }
  ZSTD_CCtx *c = ZSTD_createCCtx();
  if (!c || ZSTD_isError(ZSTD_CCtx_setParameter(c, ZSTD_c_compressionLevel, 3)) ||
      ZSTD_isError(ZSTD_CCtx_setPledgedSrcSize(c, sizeof raw))) {
    return 1;
  }
  size_t used = 0, pending = 1;
  unsigned calls = 0;
  for (unsigned i = 0; i < sizeof raw; i += 128) {
    ZSTD_inBuffer in = {raw + i, 128, 0};
    while (in.pos < in.size) {
      ZSTD_outBuffer out = {frame, used + 3, used};
      if (ZSTD_isError(ZSTD_compressStream2(c, &out, &in, ZSTD_e_continue))) {
        return 2;
      }
      used = out.pos;
    }
  }
  while (pending) {
    ZSTD_inBuffer in = {NULL, 0, 0};
    ZSTD_outBuffer out = {frame, used + 3, used};
    pending = ZSTD_compressStream2(c, &out, &in, ZSTD_e_end);
    if (ZSTD_isError(pending) || ++calls > 1390) {
      return 3;
    }
    used = out.pos;
  }
  ZSTD_freeCCtx(c);
  if (calls < 2 || used >= sizeof raw ||
      ZSTD_getFrameContentSize(frame, used) != sizeof raw ||
      ZSTD_getFrameContentSize(frame, 4) != ZSTD_CONTENTSIZE_ERROR) {
    return 4;
  }
  if (!decode(frame, used, raw, sizeof raw)) {
    return 5;
  }
  if (decode(frame, used - 1, raw, sizeof raw)) {
    return 6;
  }
  frame[0] ^= 1;
  ZSTD_DCtx *d = ZSTD_createDCtx();
  ZSTD_inBuffer in = {frame, used, 0};
  ZSTD_outBuffer out = {raw, sizeof raw, 0};
  if (!ZSTD_isError(ZSTD_decompressStream(d, &out, &in))) {
    return 7;
  }
  ZSTD_freeDCtx(d);
  puts("zstd stream 4096 bytes, size, repeated end, truncation and corruption passed");
  return 0;
}
