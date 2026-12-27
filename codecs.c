#include "codecs.h"
#include "deflate.h"
#include <stdlib.h>
#include <string.h>

static unsigned read32(const uint8_t *p) {
  return p[0] | p[1] << 8 | p[2] << 16 | (unsigned)p[3] << 24;
}

static void write32(uint8_t *p, unsigned a) {
  for (unsigned i = 0; i < 4; i++) {
    p[i] = a >> (8 * i);
  }
}

static unsigned adler(const uint8_t *p, size_t size) {
  unsigned a = 1, b = 0;
  while (size) {
    size_t n = size < 5552 ? size : 5552;
    size -= n;
    /* A group contributes its sum to a and its weighted sum to b. */
    while (n >= 16) {
      unsigned sum = 0, weighted = 0;
      for (unsigned i = 0; i < 16; i++) {
        sum += p[i];
        weighted += (16 - i) * p[i];
      }
      b += 16 * a + weighted;
      a += sum;
      p += 16;
      n -= 16;
    }
    while (n--) {
      a += *p++;
      b += a;
    }
    a %= 65521;
    b %= 65521;
  }
  return a | (b << 16);
}

typedef struct {
  uint8_t *p;
  unsigned pending, count;
} Writer;

static void send_bits(Writer *w, unsigned x, unsigned n) {
  w->pending |= x << w->count;
  w->count += n;
  while (w->count >= 8) {
    *w->p++ = w->pending;
    w->pending >>= 8;
    w->count -= 8;
  }
}

static unsigned reverse(unsigned x, unsigned n) {
  x = ((x & 0x5555) << 1) | ((x & 0xaaaa) >> 1);
  x = ((x & 0x3333) << 2) | ((x & 0xcccc) >> 2);
  x = ((x & 0x0f0f) << 4) | ((x & 0xf0f0) >> 4);
  return (((x & 255) << 8) | (x >> 8)) >> (16 - n);
}

static void fixed_code(Writer *w, unsigned v) {
  unsigned n = v < 144 ? 8 : v < 256 ? 9 : v < 280 ? 7 : 8;
  unsigned x = v < 144 ? v + 48 : v < 256 ? v + 256 : v < 280 ? v - 256 : v - 88;
  send_bits(w, reverse(x, n), n);
}

static void match_code(Writer *w, unsigned len, unsigned distance) {
  static const unsigned base[] = {3,  4,  5,  6,   7,   8,   9,   10,  11, 13,
                                  15, 17, 19, 23,  27,  31,  35,  43,  51, 59,
                                  67, 83, 99, 115, 131, 163, 195, 227, 258};
  unsigned code = 0;
  while (code < 28 && len >= base[code + 1]) {
    code++;
  }
  fixed_code(w, 257 + code);
  if (code >= 8 && code < 28) {
    send_bits(w, len - base[code], code / 4 - 1);
  }
  unsigned d = distance - 1, extra = 0;
  while ((d >> extra) >= 4) {
    extra++;
  }
  send_bits(w, reverse((d >> extra) + extra * 2, 5), 5);
  if (extra) {
    send_bits(w, d & ((1u << extra) - 1), extra);
  }
}

static void extension(Writer *w, size_t len) {
  if (len < 15) {
    return;
  }
  len -= 15;
  memset(w->p, 255, len / 255);
  w->p += len / 255;
  *w->p++ = len % 255;
}

static void sequence(Writer *w, const uint8_t *p, size_t literals, unsigned distance,
                     size_t match) {
  *w->p++ = (literals < 15 ? literals : 15) * 16 + (match < 15 ? match : 15);
  extension(w, literals);
  memcpy(w->p, p, literals);
  w->p += literals;
  if (distance) {
    *w->p++ = distance;
    *w->p++ = distance >> 8;
    extension(w, match);
  }
}

/* A block with a short repeating prefix can be emitted as one match and
 * the five required trailing literals. Check the entire match before
 * bypassing the match table, and try at most one long comparison. */
static size_t run_distance(const uint8_t *p, size_t size) {
  if (size < 1024) {
    return 0;
  }
  uint32_t first = read32(p);
  for (size_t distance = 1; distance <= 64; distance++) {
    if (read32(p + distance) == first) {
      return memcmp(p + 4, p + distance + 4, size - distance - 9) ? 0 : distance;
    }
  }
  return 0;
}

/* One hash probe per position at default speed. Longer matches skip the entire run. */
static uint8_t *compress_block(ZcFormat format, const uint8_t *p, size_t size,
                               int level, int final, size_t *length) {
  if (size > (SIZE_MAX - 64) / 2 || size > UINT32_MAX) {
    return NULL;
  }
  unsigned shift = level > 5 ? 16 : level > 0 && level < 4 ? 20 : 18;
  int lz4 = format == ZC_LZ4;
  size_t distance = lz4 && level != 0 ? run_distance(p, size) : 0;
  if (distance) {
    /* Header, two tokens, offset, two length terminators and five literals. */
    uint8_t *out = malloc(distance + size / 255 + 15);
    if (!out) {
      return NULL;
    }
    write32(out, size);
    Writer w = {.p = out + 4};
    sequence(&w, p, distance, distance, size - distance - 9);
    sequence(&w, p + size - 5, 5, 0, 0);
    *length = w.p - out;
    return out;
  }
  size_t slots = 1u << (32 - shift);
  /* Small fast-level blocks fit every position plus one in 16 bits. A zero
     sentinel avoids a second bitmap lookup on each probe. Keep lazy clearing
     for larger tables, where a long run may touch very few slots. */
  int compact = lz4 && slots == 4096 && size <= UINT16_MAX;
  uint16_t *positions = compact ? calloc(slots, sizeof *positions) : NULL;
  uint32_t *table = NULL;
  if (!compact) {
    table =
        lz4 ? malloc(slots * sizeof *table + slots / 8) : calloc(slots, sizeof *table);
  }
  /* A match saves at least one byte, covering the extra literal length
     terminator. Long lengths consume one extension byte per 255 bytes. */
  uint8_t *out = malloc(lz4 ? size + size / 255 + 20 : size * 2 + 64);
  if (!out || (!positions && !table)) {
    free(positions);
    free(out);
    free(table);
    return NULL;
  }
  Writer w = {.p = out};
  uint8_t *used = NULL;
  if (lz4) {
    if (table) {
      used = (uint8_t *)(table + slots);
      memset(used, 0, slots / 8);
    }
    write32(out, size);
    w.p += 4;
  } else {
    if (format == ZC_ZLIB) {
      *w.p++ = 0x78;
      *w.p++ = 0x01;
    }
    if (format == ZC_GZIP) {
      memcpy(out, "\x1f\x8b\x08\0\0\0\0\0\0\xff", 10);
      w.p += 10;
    }
    send_bits(&w, final ? 3 : 2, 3);
  }
  size_t start = 0, i = 0;
  while (size - i >= (lz4 ? 12u : 4u) && level != 0) {
    uint32_t word = read32(p + i);
    unsigned slot = (word * 2654435761u) >> shift;
    size_t prev = i;
    if (positions) {
      prev = positions[slot] - 1u;
      positions[slot] = i + 1;
    } else if (lz4) {
      unsigned mask = 1u << (slot & 7);
      if (used[slot >> 3] & mask) {
        prev = table[slot] - 1u;
      }
      used[slot >> 3] |= mask;
      table[slot] = i + 1;
    } else {
      prev = table[slot] - 1u;
      table[slot] = i + 1;
    }
    if (prev < i && i - prev <= (lz4 ? 65535u : 32768u) && read32(p + prev) == word) {
      size_t count = 4, max = lz4 ? size - i - 5 : size - i;
      if (!lz4 && max > 258) {
        max = 258;
      }
      while (max - count >= 4096 && !memcmp(p + prev + count, p + i + count, 4096)) {
        count += 4096;
      }
      while (max - count >= 256 && !memcmp(p + prev + count, p + i + count, 256)) {
        count += 256;
      }
      while (count + 8 <= max && !memcmp(p + prev + count, p + i + count, 8)) {
        count += 8;
      }
      while (count < max && p[prev + count] == p[i + count]) {
        count++;
      }
      if (lz4) {
        sequence(&w, p + start, i - start, i - prev, count - 4);
      } else {
        match_code(&w, count, i - prev);
      }
      i += count;
      start = i;
    } else {
      if (!lz4) {
        fixed_code(&w, p[i]);
      }
      i++;
    }
  }
  free(positions);
  free(table);
  if (lz4) {
    sequence(&w, p + start, size - start, 0, 0);
  } else {
    while (i < size) {
      fixed_code(&w, p[i++]);
    }
    fixed_code(&w, 256);
    if (!final) {
      send_bits(&w, 0, 3);
    }
    if (w.count) {
      *w.p++ = w.pending;
    }
    if (!final) {
      write32(w.p, 0xffff0000u);
      w.p += 4;
    }
    if (format == ZC_ZLIB) {
      unsigned sum = adler(p, size);
      for (unsigned j = 0; j < 4; j++) {
        *w.p++ = sum >> (24 - 8 * j);
      }
    }
    if (format == ZC_GZIP) {
      write32(w.p, ziran_zip_crc32(0, p, size));
      write32(w.p + 4, size);
      w.p += 8;
    }
  }
  *length = w.p - out;
  return out;
}

ZIRAN_ZIP_API uint8_t *zc_compress(ZcFormat format, const uint8_t *p, size_t size,
                                   int level, size_t *length) {
  return compress_block(format, p, size, level, 1, length);
}

ZIRAN_ZIP_API uint8_t *zc_deflate_block(const uint8_t *p, size_t size, int level,
                                        int final, size_t *length) {
  return compress_block(ZC_DEFLATE, p, size, level, final, length);
}

static int extend(const uint8_t **p, const uint8_t *end, size_t *length) {
  if (*length != 15) {
    return 1;
  }
  /* Extension bytes of a long literal or match are all 255 up to the
   * terminator. Inspect complete words without assuming alignment. */
  while (end - *p >= 8) {
    uint64_t word;
    memcpy(&word, *p, sizeof word);
    if (word != UINT64_MAX) {
      break;
    }
    if (*length > SIZE_MAX - 8 * 255) {
      return 0;
    }
    *length += 8 * 255;
    *p += 8;
  }
  unsigned x;
  do {
    if (*p == end || *length > SIZE_MAX - 255) {
      return 0;
    }
    x = *(*p)++;
    *length += x;
  } while (x == 255);
  return 1;
}

static int un_lz4(uint8_t *out, size_t cap, const uint8_t *p, const uint8_t *end) {
  size_t pos = 0;
  while (p < end) {
    unsigned token = *p++;
    size_t len = token >> 4, match = token & 15;
    if (!extend(&p, end, &len) || len > (size_t)(end - p) || len > cap - pos) {
      return 0;
    }
    memcpy(out + pos, p, len);
    p += len;
    pos += len;
    if (p == end) {
      return pos == cap;
    }
    if (end - p < 2) {
      return 0;
    }
    unsigned d = p[0] | p[1] << 8;
    p += 2;
    if (!d || d > pos || !extend(&p, end, &match) || cap - pos < 4 ||
        match > cap - pos - 4) {
      return 0;
    }
    match += 4;
    ziran_zip_match(out + pos, d, match);
    pos += match;
  }
  return 0;
}

typedef struct {
  uint8_t *data;
  size_t size, cap, limit;
  ZcStatus error;
} Output;

static int append(void *context, const uint8_t *bytes, size_t size) {
  Output *o = context;
  if (size > o->limit - o->size) {
    o->error = ZC_LIMIT;
    return 0;
  }
  if (size > o->cap - o->size) {
    size_t cap = o->size + size;
    if (cap <= o->limit / 2) {
      cap *= 2;
    }
    uint8_t *p = realloc(o->data, cap);
    if (!p) {
      o->error = ZC_MEMORY;
      return 0;
    }
    o->data = p;
    o->cap = cap;
  }
  memcpy(o->data + o->size, bytes, size);
  o->size += size;
  return 1;
}

static ZcStatus gzip_members(Output *out, const uint8_t *p, const uint8_t *end,
                             ZcGzipMember *member) {
  do {
    if ((end - p >= 2 && (p[0] != 31 || p[1] != 139)) ||
        (end - p >= 4 && (p[2] != 8 || (p[3] & 224)))) {
      return ZC_INVALID;
    }
    if (end - p < 10) {
      return ZC_TRUNCATED;
    }
    unsigned flags = p[3];
    const uint8_t *header = p;
    p += 10;
    if (flags & 4) {
      if (end - p < 2) {
        return ZC_TRUNCATED;
      }
      unsigned len = p[0] | p[1] << 8;
      p += 2;
      if ((size_t)(end - p) < len) {
        return ZC_TRUNCATED;
      }
      p += len;
    }
    for (unsigned bit = 8; bit <= 16; bit *= 2) {
      if (flags & bit) {
        const uint8_t *term = memchr(p, 0, end - p);
        if (!term) {
          return ZC_TRUNCATED;
        }
        p = term + 1;
      }
    }
    if (flags & 2) {
      if (end - p < 2) {
        return ZC_TRUNCATED;
      }
      if ((ziran_zip_crc32(0, header, p - header) & 65535) !=
          (unsigned)(p[0] | p[1] << 8)) {
        return ZC_INVALID;
      }
      p += 2;
    }
    size_t start = out->size, consumed = 0;
    int ok = ziran_zip_inflate_member(p, end - p, SIZE_MAX, append, out, &consumed);
    if (ok != 1) {
      return out->error ? out->error : ZC_INVALID;
    }
    p += consumed;
    if (end - p < 8) {
      return ZC_TRUNCATED;
    }
    size_t count = out->size - start;
    uint32_t crc = ziran_zip_crc32(0, out->data + start, count);
    if (member) {
      member->mtime = read32(header + 4);
      member->consumed = (size_t)(p + 8 - header);
      member->trailer = 1;
      member->expected_size = read32(p + 4);
      member->expected_crc = read32(p);
      member->crc = crc;
    }
    if (read32(p + 4) != (uint32_t)count || read32(p) != crc) {
      return ZC_INVALID;
    }
    if (member) {
      return ZC_OK;
    }
    p += 8;
  } while (p < end && *p != 0);
  return ZC_OK;
}

ZIRAN_ZIP_API uint8_t *zc_gunzip_member(const uint8_t *p, size_t size, size_t limit,
                                        size_t *length, ZcGzipMember *member,
                                        ZcStatus *status) {
  if (member) {
    memset(member, 0, sizeof *member);
  }
  Output out = {.data = malloc(1), .limit = limit};
  *status = out.data ? gzip_members(&out, p, p + size, member) : ZC_MEMORY;
  if (*status != ZC_OK) {
    free(out.data);
    return NULL;
  }
  *length = out.size;
  return out.data;
}

ZIRAN_ZIP_API uint8_t *zc_gunzip(const uint8_t *p, size_t size, size_t limit,
                                 size_t *length, ZcStatus *status) {
  return zc_gunzip_member(p, size, limit, length, NULL, status);
}

ZIRAN_ZIP_API uint8_t *zc_decompress(ZcFormat format, const uint8_t *p, size_t size,
                                     size_t limit, size_t *length) {
  if (format == ZC_LZ4) {
    if (size < 5 || read32(p) > limit) {
      return NULL;
    }
    size_t count = read32(p);
    uint8_t *out = malloc(count ? count : 1);
    if (out && un_lz4(out, count, p + 4, p + size)) {
      *length = count;
      return out;
    }
    free(out);
    return NULL;
  }
  const uint8_t *end = p + size;
  if (format == ZC_ZLIB) {
    if (size < 6 || (p[0] & 15) != 8 || p[0] > 120 || (p[1] & 32) ||
        (p[0] * 256 + p[1]) % 31) {
      return NULL;
    }
    p += 2;
    end -= 4;
  }
  if (format == ZC_GZIP) {
    ZcStatus status;
    return zc_gunzip(p, size, limit, length, &status);
  }
  Output o = {.data = malloc(1), .limit = limit};
  if (!o.data) {
    return NULL;
  }
  int ok = ziran_zip_inflate(p, end - p, SIZE_MAX, append, &o) == 1;
  if (ok && format == ZC_ZLIB) {
    ok = adler(o.data, o.size) ==
         ((unsigned)end[0] << 24 | end[1] << 16 | end[2] << 8 | end[3]);
  }
  if (!ok) {
    free(o.data);
    return NULL;
  }
  *length = o.size;
  return o.data;
}
