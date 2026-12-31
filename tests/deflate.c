/* Compare one stream with the host's zlib at every level. */
#include "../codecs.h"
#include "../deflate.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

static int failures;

static int pull(const uint8_t *input, size_t size, const uint8_t *plain,
                size_t length) {
  ZcGzipReader reader;
  if (zc_gzip_open(&reader, input, size) != ZC_OK) {
    return -1;
  }
  const uint8_t *data;
  size_t n, at = 0;
  int status;
  while ((status = zc_gzip_next(&reader, &data, &n)) > 0) {
    assert(n && n <= 16384 && n <= length - at && !memcmp(plain + at, data, n));
    at += n;
  }
  assert(status < 0 || at == length);
  zc_gzip_close(&reader);
  return status;
}

static void check_pull(uint8_t *plain, unsigned length, int level, int strategy) {
  z_stream z = {0};
  assert(deflateInit2(&z, level, Z_DEFLATED, 31, 8, strategy) == Z_OK);
  gz_header header = {
      .name = (Bytef *)"example", .comment = (Bytef *)"comment", .hcrc = 1};
  assert(deflateSetHeader(&z, &header) == Z_OK);
  unsigned capacity = (unsigned)deflateBound(&z, length) + 64;
  uint8_t *packed = malloc(capacity);
  z.next_out = packed;
  z.avail_out = capacity;
  z.next_in = plain;
  z.avail_in = length;
  assert(deflate(&z, Z_FINISH) == Z_STREAM_END);
  size_t size = z.total_out;
  assert(deflateEnd(&z) == Z_OK);
  packed[size] = 0xaa;
  assert(!pull(packed, size + 1, plain, length));
  assert(pull(packed, size - 1, plain, length) < 0);
  assert(pull(packed, size / 2, plain, length) < 0);
  packed[size - 8] ^= 1;
  assert(pull(packed, size, plain, length) < 0);
  packed[size - 8] ^= 1;
  packed[size - 1] ^= 1;
  assert(pull(packed, size, plain, length) < 0);
  packed[size - 1] ^= 1;
  packed[10] ^= 1;
  assert(pull(packed, size, plain, length) < 0);
  free(packed);
}

static void compare(const char *name, const uint8_t *bytes, size_t size) {
  uLong bound = compressBound(size) + 64;
  uint8_t *expected = malloc(bound);
  for (int level = -1; level <= 9; level++) {
    uLongf want = bound;
    size_t made = 0, got = 0;
    if (compress2(expected, &want, bytes, size, level) != Z_OK) {
      abort();
    }
    uint8_t *out = zc_compress(ZC_ZLIB, bytes, size, level, &made);
    if (!out || made != want || memcmp(out, expected, made)) {
      size_t at = 0;
      while (out && at < made && at < want && out[at] == expected[at]) {
        at++;
      }
      printf("%s, %zu bytes, level %d: %zu bytes, zlib %lu, first difference at %zu\n",
             name, size, level, made, (unsigned long)want, at);
      failures++;
    }
    uint8_t *back = out ? zc_decompress(ZC_ZLIB, out, made, size, &got) : NULL;
    if (!back || got != size || memcmp(back, bytes, size)) {
      printf("%s, level %d: does not decode\n", name, level);
      failures++;
    }
    free(back);
    free(out);
    /* Two blocks joined at a flush form one raw stream. */
    size_t half = size / 2, a = 0, b = 0;
    uint8_t *first = zc_deflate_block(bytes, half, level, 0, &a);
    uint8_t *rest = zc_deflate_block(bytes + half, size - half, level, 1, &b);
    uint8_t *both = malloc(a + b);
    memcpy(both, first, a);
    memcpy(both + a, rest, b);
    back = zc_decompress(ZC_DEFLATE, both, a + b, size, &got);
    if (!back || got != size || memcmp(back, bytes, size)) {
      printf("%s, level %d: joined blocks do not decode\n", name, level);
      failures++;
    }
    free(first);
    free(rest);
    free(both);
    free(back);
  }
  free(expected);
}

static uint32_t next(uint32_t *seed) {
  *seed ^= *seed << 13;
  *seed ^= *seed >> 17;
  *seed ^= *seed << 5;
  return *seed;
}

int main(int count, char **args) {

  enum { MOST = 400000 };

  uint8_t *bytes = malloc(MOST);
  /* Check incremental CRCs across all alignments and every short tail. */
  for (unsigned i = 0; i < 4096; i++) {
    bytes[i] = (uint8_t)(i * 79 + i / 13);
  }
  for (unsigned offset = 0; offset < 8; offset++) {
    for (unsigned n = 0; n < 512; n++) {
      uint32_t seed = 0x9e3779b9u * n;
      const uint8_t *p = bytes + offset;
      uint32_t crc = ziran_zip_crc32(seed, p, n / 3);
      if (ziran_zip_crc32(crc, p + n / 3, n - n / 3) != crc32(seed, p, n)) {
        puts("incremental CRC differs from zlib");
        return 1;
      }
    }
  }
  const size_t sizes[] = {0,     1,     2,     3,      4,     5,     257,
                          258,   259,   262,   16382,  16383, 16384, 32505,
                          32506, 32507, 32768, 65273,  65274, 65275, 65535,
                          65536, 65537, 98304, 131070, MOST};
  const char *names[] = {"zeros",       "noise",  "letters",      "phrases",
                         "far repeats", "skewed", "short repeats"};
  for (int kind = 0; kind < 7; kind++) {
    uint32_t seed = 7919 + kind;
    for (size_t i = 0; i < MOST;) {
      uint32_t r = next(&seed);
      if (kind == 0) {
        bytes[i++] = 0;
      } else if (kind == 1) {
        bytes[i++] = r >> 7;
      } else if (kind == 2) {
        bytes[i++] = 'a' + (r >> 9) % 5;
      } else if (kind == 5) {
        /* Rare symbols make codes longer than 15 bits. */
        unsigned zeros = 0;
        while (zeros < 24 && !(r >> zeros & 1)) {
          zeros++;
        }
        bytes[i++] = zeros;
      } else if (kind == 6) {
        /* Three-byte matches around the distance where lazy matching drops them. */
        if (i > 4200 && !(r & 3)) {
          size_t back = 4090 + (r >> 8) % 12;
          for (int j = 0; j < 3 && i < MOST; j++, i++) {
            bytes[i] = bytes[i - back];
          }
        } else {
          bytes[i++] = r >> 5;
        }
      } else {
        size_t reach = kind == 3 ? 3000 : 32768,
               length = 3 + (r >> 8) % (r & 1 ? 12 : 300);
        if (i > reach && r & 6) {
          size_t back = kind == 3 ? 1 + next(&seed) % reach : 32000 + next(&seed) % 769;
          while (length-- && i < MOST) {
            bytes[i] = bytes[i - back];
            i++;
          }
        } else {
          bytes[i++] = r >> 5;
        }
      }
    }
    for (size_t i = 0; i < sizeof sizes / sizeof *sizes; i++) {
      compare(names[kind], bytes, sizes[i]);
    }
    /* Small inputs reach ties between stored, fixed and dynamic blocks. */
    for (size_t size = 6; size < 400; size += 3) {
      compare(names[kind], bytes + size * 9, size);
    }
  }
  /* Equal three-byte hashes with different prefixes. Change the last
   * matching byte at every distance within an eight-byte comparison. */
  for (unsigned i = 0; i < 2048; i++) {
    uint8_t *record = bytes + 48 * i;
    record[0] = (uint8_t)(i << 5);
    record[1] = (uint8_t)(i & 7);
    record[2] = (uint8_t)((i & 7) << 5);
    memset(record + 3, 'a', 45);
    record[3 + (i / 8) % 45] = 'b';
  }
  check_pull(bytes, 0, 6, Z_DEFAULT_STRATEGY);
  check_pull(bytes, MOST, 0, Z_DEFAULT_STRATEGY);
  check_pull(bytes, MOST, 6, Z_FIXED);
  check_pull(bytes, MOST, 9, Z_DEFAULT_STRATEGY);
  compare("hash collisions and short tails", bytes, 48 * 2048);
  for (int i = 1; i < count; i++) {
    FILE *file = fopen(args[i], "rb");
    if (!file) {
      return 1;
    }
    size_t size = fread(bytes, 1, MOST, file);
    fclose(file);
    compare(args[i], bytes, size);
  }
  /* A stream may be followed by other data. Damaged checksums are refused. */
  size_t packed = 0, length = 0, used = 0;
  uint8_t *stream = zc_compress(ZC_ZLIB, bytes, 5000, 6, &packed);
  uint8_t *joined = calloc(1, packed + 9), *out = NULL;
  memcpy(joined, stream, packed);
  memset(joined + packed, 77, 9);
  out = zc_inflate_zlib(joined, packed + 9, 5000, &length, &used);
  if (!out || length != 5000 || used != packed || memcmp(out, bytes, length) ||
      zc_inflate_zlib(joined, packed + 9, 4999, &length, &used) ||
      zc_inflate_zlib(joined, packed - 1, 5000, &length, &used) ||
      zc_decompress(ZC_ZLIB, joined, packed + 9, 5000, &length)) {
    puts("zlib stream with later data differs");
    failures++;
  }
  joined[packed - 1] ^= 1;
  if (zc_inflate_zlib(joined, packed + 9, 5000, &length, &used)) {
    puts("damaged zlib checksum accepted");
    failures++;
  }
  free(out);
  free(joined);
  free(stream);
  free(bytes);
  if (!failures) {
    puts("deflate: every level equals zlib");
  }
  return failures != 0;
}
