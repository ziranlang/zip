/* Exchange complete members with CPython. Verify the first member boundary,
 * every rejected output cap, and that failed calls clear both result sizes. */
#include "bzip.h"
#include "xz.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t *decode(int bz, const uint8_t *src, size_t len, size_t limit,
                       size_t *size, size_t *used, ZcStatus *err) {
  if (bz) {
    return zc_bunzip_member(src, len, limit, size, used, err);
  }
  return zc_lz_decode(src, len, ZC_AUTO, NULL, limit, size, used, err);
}

static void verify(int bz, const uint8_t *src, size_t len, const uint8_t *raw,
                   size_t bytes) {
  size_t size, used;
  ZcStatus err;
  uint8_t *p = decode(bz, src, len + 1, bytes, &size, &used, &err);
  assert(p && err == ZC_OK && size == bytes && used == len && !memcmp(p, raw, size));
  free(p);
  if (bytes) {
    p = decode(bz, src, len, bytes - 1, &size, &used, &err);
    assert(!p && err == ZC_LIMIT && !size && !used);
  }
  p = decode(bz, src, len - 1, bytes, &size, &used, &err);
  assert(!p && err == ZC_TRUNCATED && !size && !used);
}

int main(int argc, char **argv) {
  assert(argc == 4);
  int bz = !strcmp(argv[1], "bz2"), level = atoi(argv[2]);
  ZcLzFormat format = !strcmp(argv[1], "xz") ? ZC_XZ : ZC_ALONE;
  size_t bytes = strtoul(argv[3], NULL, 10);
  size_t cap = bytes * 2 + 4096;
  uint8_t *raw = malloc(bytes + 1), *src = malloc(cap + 1);
  assert(raw && src && fread(raw, 1, bytes, stdin) == bytes);
  size_t len = fread(src, 1, cap, stdin);
  assert(len && len < cap && feof(stdin));
  src[len] = 0xff;
  verify(bz, src, len, raw, bytes);
  if (bz || format == ZC_XZ) {
    src[bz ? 0 : len - 1] ^= 1;
    size_t size, used;
    ZcStatus err;
    uint8_t *bad = decode(bz, src, len, bytes, &size, &used, &err);
    assert(!bad && err == ZC_INVALID && !size && !used);
  }
  ZcLzOptions options = {.dictionary = 262144,
                         .lc = 3,
                         .pb = 2,
                         .mode = 2,
                         .finder = 20,
                         .nice = 64,
                         .depth = 32};
  size_t n;
  ZcStatus err;
  uint8_t *packed = bz ? zc_bzip(raw, bytes, level, &n, &err)
                       : zc_lz_encode(raw, bytes, format, &options, level, &n, &err);
  assert(packed && n && err == ZC_OK && fwrite(packed, 1, n, stdout) == n);
  free(packed);
  free(src);
  free(raw);
  return 0;
}
