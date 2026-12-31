/* Independent libzstd oracle, linked only in this native test. */
#include <zstd.h>
#include <stdio.h>
#include <assert.h>
#include "../zstd.c"
static uint8_t raw[600000], frame[650000], plain[600000];

static size_t unpack(size_t n, size_t size) {
  ZsDecoder *d = calloc(1, sizeof(ZsDecoder));
  ZsIn in = {frame, 0, 0};
  ZsOut out = {plain, 0, 0};
  size_t r = 1;
  while (r && r != ZS_ERROR) {
    size_t i = in.pos, j = out.pos;
    in.size = zs_min(n, i + 97);
    out.size = zs_min(sizeof plain, j + 1531);
    r = zs_decode(d, &out, &in);
    if (r && i == in.pos && j == out.pos) {
      r = ZS_ERROR;
      break;
    }
  }
  if (!r) {
    assert(in.pos == n);
    assert(out.pos == size);
    assert(!memcmp(plain, raw, size));
  }
  free(d->window);
  free(d);
  return r;
}

static void check(unsigned size) {
  ZsEncoder *c = zs_encoder();
  ZsIn in = {raw, 0, 0};
  ZsOut out = {frame, 0, 0};
  c->pledge = size;
  size_t r = 1;
  while (in.pos < size || r) {
    int end = in.pos == size;
    in.size = zs_min(in.pos + 7919, size);
    out.size = zs_min(out.pos + 239, sizeof frame);
    r = zs_encode(c, &out, &in, end ? 2 : 0);
    assert(r != ZS_ERROR);
    if (!end) {
      r = 1;
    }
  }
  free(c);
  assert(ZSTD_getFrameContentSize(frame, out.pos) == size);
  assert(ZSTD_decompress(plain, sizeof plain, frame, out.pos) == size);
  assert(!memcmp(raw, plain, size));
  assert(!unpack(out.pos, size));
  ZSTD_CCtx *ref = ZSTD_createCCtx();
  for (int level = 1; level <= 15; level += 7) {
    ZSTD_CCtx_setParameter(ref, ZSTD_c_compressionLevel, level);
    ZSTD_CCtx_setParameter(ref, ZSTD_c_checksumFlag, 1);
    ZSTD_CCtx_setParameter(ref, ZSTD_c_contentSizeFlag, level != 8);
    size_t n = ZSTD_compress2(ref, frame, sizeof frame, raw, size);
    assert(!ZSTD_isError(n));
    assert(zs_size(frame, n) == ZSTD_getFrameContentSize(frame, n));
    if (unpack(n, size)) {
      fprintf(stderr, "failed size %u level %d compressed %zu\n", size, level, n);
      abort();
    }
    frame[n - 1] ^= 1;
    assert(unpack(n, size) == ZS_ERROR);
  }
  ZSTD_freeCCtx(ref);
}

static void persistent(void) {
  ZsEncoder *c = zs_encoder();
  c->history = malloc(ZS_BLOCK);
  assert(c->history);
  unsigned seed = 19;
  for (unsigned i = 0; i < sizeof raw; i++) {
    seed = seed * 1664525u + 1013904223u;
    raw[i] = seed >> 24;
  }
  /* Reuse a slice across flushes, wrap the history ring repeatedly, then
   * reuse the context with a fresh decoder to check frame independence. */
  for (int round = 0; round < 2; round++) {
    size_t written = 0, first = 0;
    for (unsigned i = 0; i < 12; i++) {
      unsigned at = i * 48000;
      if (i % 2) {
        memcpy(raw + at, raw + at - 48000, 48000);
      }
      ZsIn in = {raw + at, 48000, 0};
      ZsOut out = {frame, written, written};
      size_t pending;
      do {
        out.size += 301;
        assert(out.size <= sizeof frame);
        pending = zs_encode(c, &out, &in, i == 11 ? 2 : 1);
        assert(pending != ZS_ERROR);
      } while (pending);
      assert(in.pos == in.size);
      if (!i) {
        first = out.pos;
      } else if (i == 1) {
        assert(out.pos - written < first / 4);
      }
      written = out.pos;
    }
    assert(ZSTD_decompress(plain, sizeof plain, frame, written) == 576000);
    assert(!memcmp(raw, plain, 576000));
    assert(!unpack(written, 576000));
    ZsDecoder *d = calloc(1, sizeof(*d));
    d->window_limit = ZS_BLOCK - 1;
    ZsIn in = {frame, written, 0};
    ZsOut out = {plain, sizeof plain, 0};
    assert(zs_decode(d, &out, &in) == ZS_ERROR);
    assert(!d->window && !out.pos);
    free(d);
  }
  free(c->history);
  free(c);
}

int main(void) {
  persistent();
  unsigned sizes[] = {0, 1, 17, 255, 256, 65791, 65792, 131071, 131072, 131073, 599999};
  unsigned seed = 23;
  for (unsigned kind = 0; kind < 5; kind++) {
    for (unsigned i = 0; i < sizeof raw; i++) {
      seed = seed * 1664525u + 1013904223u;
      raw[i] = kind == 0     ? 42
               : kind == 1   ? i % 251
               : kind == 2   ? seed >> 24
               : kind == 3   ? seed >> 28
               : i % 23 < 18 ? i % 11
                             : seed >> 25;
    }
    for (unsigned j = 0; j < sizeof sizes / sizeof sizes[0]; j++) {
      check(sizes[j]);
    }
  }
  puts("55 bidirectional Zstandard cases passed at three reference levels");
  return 0;
}
