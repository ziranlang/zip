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

/* DEFLATE encoder adapted from zlib 1.3 by Jean-loup Gailly and Mark Adler, altered to
 * read one flat buffer. Every level makes zlib's matching and block decisions, so
 * the output equals zlib's byte for byte. See ZLIB-LICENSE. */
enum {
  ZC_WINDOW = 32768,
  ZC_LOOKAHEAD = 262,
  ZC_DISTANCE = ZC_WINDOW - ZC_LOOKAHEAD,
  ZC_SYMBOLS = 16383,
  ZC_CODES = 286,
  ZC_HEAP = 2 * ZC_CODES + 1
};

typedef struct {
  uint16_t frequency[ZC_HEAP], code[ZC_HEAP], length[ZC_HEAP];
  int highest;
} ZcTree;

typedef struct {
  Writer w;
  const uint8_t *p;
  size_t size, at, block, base, filled;
  uint32_t head[ZC_WINDOW], previous[ZC_WINDOW];
  uint16_t distances[ZC_SYMBOLS];
  uint8_t lengths[ZC_SYMBOLS];
  unsigned count;
  ZcTree literals, offsets, code_lengths;
  uint32_t dynamic_bits, fixed_bits;
  unsigned good, nice, chain;
  size_t start;
} ZcDeflate;

static unsigned zc_length_code(unsigned length, unsigned *base, unsigned *extra) {
  /* RFC 1951 section 3.2.5 groups four length codes at each extra-bit
   * width. Length 258 has its own code rather than using the end of 284. */
  unsigned offset = length - 3;
  if (offset < 8 || length == 258) {
    *base = length;
    *extra = 0;
    return length == 258 ? 285 : 257 + offset;
  }
  unsigned bits = offset < 16    ? 1
                  : offset < 32  ? 2
                  : offset < 64  ? 3
                  : offset < 128 ? 4
                                 : 5;
  *extra = bits;
  *base = 3 + ((offset >> bits) << bits);
  return 257 + (offset >> bits) + 4 * bits;
}

/* Distance codes have two entries per extra-bit width. */
static unsigned zc_distance_code(unsigned distance, unsigned *extra) {
  unsigned bits = 0;
  if (distance >= 512) {
    distance >>= 8;
    bits += 8;
  }
  if (distance >= 32) {
    distance >>= 4;
    bits += 4;
  }
  if (distance >= 8) {
    distance >>= 2;
    bits += 2;
  }
  if (distance >= 4) {
    distance >>= 1;
    bits++;
  }
  *extra = bits;
  return distance + 2 * bits;
}

static unsigned zc_fixed_length(unsigned symbol) {
  return symbol < 144 ? 8 : symbol < 256 ? 9 : symbol < 280 ? 7 : 8;
}

static unsigned zc_fixed_code(unsigned v) {
  unsigned x = v < 144 ? v + 48 : v < 256 ? v + 256 : v < 280 ? v - 256 : v - 88;
  return reverse(x, zc_fixed_length(v));
}

static void zc_start_block(ZcDeflate *z) {
  memset(z->literals.frequency, 0, sizeof z->literals.frequency);
  memset(z->offsets.frequency, 0, sizeof z->offsets.frequency);
  memset(z->code_lengths.frequency, 0, sizeof z->code_lengths.frequency);
  z->literals.frequency[256] = 1;
  z->dynamic_bits = z->fixed_bits = 0;
  z->count = 0;
}

static int zc_smaller(const ZcTree *t, const uint8_t *depth, int a, int b) {
  return t->frequency[a] < t->frequency[b] ||
         (t->frequency[a] == t->frequency[b] && depth[a] <= depth[b]);
}

static void zc_sift(const ZcTree *t, const uint8_t *depth, int *heap, int count,
                    int k) {
  int v = heap[k];
  for (int j = k * 2; j <= count; j *= 2) {
    if (j < count && zc_smaller(t, depth, heap[j + 1], heap[j])) {
      j++;
    }
    if (zc_smaller(t, depth, v, heap[j])) {
      break;
    }
    heap[k] = heap[j];
    k = j;
  }
  heap[k] = v;
}

/* Kinds are literals and lengths, distances, then code lengths. */
static unsigned zc_extra_bits(int kind, int symbol) {
  if (kind == 0) {
    return symbol < 265 || symbol == 285 ? 0 : (symbol - 257) / 4 - 1;
  }
  if (kind == 1) {
    return symbol < 4 ? 0 : symbol / 2 - 1;
  }
  return symbol < 16 ? 0 : symbol == 16 ? 2 : symbol == 17 ? 3 : 7;
}

static void zc_build_tree(ZcDeflate *z, ZcTree *t, int kind) {
  int elements = kind == 0 ? 286 : kind == 1 ? 30 : 19;
  unsigned limit = kind == 2 ? 7 : 15;
  int heap[ZC_HEAP], parent[ZC_HEAP], count = 0, top = ZC_HEAP;
  uint8_t depth[ZC_HEAP];
  t->highest = -1;
  for (int n = 0; n < elements; n++) {
    t->length[n] = 0;
    if (t->frequency[n]) {
      heap[++count] = t->highest = n;
      depth[n] = 0;
    }
  }
  /* The format needs at least two codes. */
  while (count < 2) {
    int n = heap[++count] = t->highest < 2 ? ++t->highest : 0;
    t->frequency[n] = 1;
    depth[n] = 0;
    z->dynamic_bits--;
    if (kind < 2) {
      z->fixed_bits -= kind ? 5 : zc_fixed_length(n);
    }
  }
  for (int n = count / 2; n >= 1; n--) {
    zc_sift(t, depth, heap, count, n);
  }
  int node = elements;
  do {
    int n = heap[1];
    heap[1] = heap[count--];
    zc_sift(t, depth, heap, count, 1);
    int m = heap[1];
    heap[--top] = n;
    heap[--top] = m;
    t->frequency[node] = t->frequency[n] + t->frequency[m];
    depth[node] = (depth[n] >= depth[m] ? depth[n] : depth[m]) + 1;
    parent[n] = parent[m] = node;
    heap[1] = node++;
    zc_sift(t, depth, heap, count, 1);
  } while (count >= 2);
  heap[--top] = heap[1];

  uint16_t counts[16] = {0};
  int overflow = 0, h;
  t->length[heap[top]] = 0;
  for (h = top + 1; h < ZC_HEAP; h++) {
    int n = heap[h];
    unsigned bits = t->length[parent[n]] + 1u;
    if (bits > limit) {
      bits = limit;
      overflow++;
    }
    t->length[n] = bits;
    if (n >= elements) {
      continue;
    }
    counts[bits]++;
    unsigned extra = zc_extra_bits(kind, n);
    z->dynamic_bits += (uint32_t)t->frequency[n] * (bits + extra);
    if (kind < 2) {
      z->fixed_bits +=
          (uint32_t)t->frequency[n] * ((kind ? 5 : zc_fixed_length(n)) + extra);
    }
  }
  if (overflow) {
    do {
      unsigned bits = limit - 1;
      while (!counts[bits]) {
        bits--;
      }
      counts[bits]--;
      counts[bits + 1] += 2;
      counts[limit]--;
      overflow -= 2;
    } while (overflow > 0);
    for (unsigned bits = limit; bits; bits--) {
      for (int n = counts[bits]; n;) {
        int m = heap[--h];
        if (m >= elements) {
          continue;
        }
        if (t->length[m] != bits) {
          z->dynamic_bits += (bits - t->length[m]) * (uint32_t)t->frequency[m];
          t->length[m] = bits;
        }
        n--;
      }
    }
  }
  unsigned next[16], code = 0;
  next[0] = 0;
  for (unsigned bits = 1; bits <= 15; bits++) {
    code = (code + counts[bits - 1]) << 1;
    next[bits] = code;
  }
  for (int n = 0; n <= t->highest; n++) {
    if (t->length[n]) {
      t->code[n] = reverse(next[t->length[n]]++, t->length[n]);
    }
  }
}

/* Count the run-length codes of a tree's lengths, or write them. */
static void zc_tree_lengths(ZcDeflate *z, const ZcTree *t, int write) {
  ZcTree *codes = &z->code_lengths;
  int previous = -1, next = t->length[0], count = 0;
  int most = next ? 7 : 138, least = next ? 4 : 3;
  for (int n = 0; n <= t->highest; n++) {
    int length = next;
    next = n == t->highest ? -1 : t->length[n + 1];
    if (++count < most && length == next) {
      continue;
    }
    if (count < least) {
      if (write) {
        while (count--) {
          send_bits(&z->w, codes->code[length], codes->length[length]);
        }
      } else {
        codes->frequency[length] += count;
      }
    } else {
      if (length && length != previous) {
        if (write) {
          send_bits(&z->w, codes->code[length], codes->length[length]);
        } else {
          codes->frequency[length]++;
        }
        count--;
      }
      int symbol = length ? 16 : count <= 10 ? 17 : 18;
      if (write) {
        send_bits(&z->w, codes->code[symbol], codes->length[symbol]);
        send_bits(&z->w, count - (symbol == 18 ? 11 : 3), zc_extra_bits(2, symbol));
      } else {
        codes->frequency[symbol]++;
      }
    }
    count = 0;
    previous = length;
    most = !next ? 138 : length == next ? 6 : 7;
    least = !next || length == next ? 3 : 4;
  }
}

static void zc_align(Writer *w) {
  if (w->count) {
    *w->p++ = w->pending;
    w->pending = w->count = 0;
  }
}

static void zc_stored(Writer *w, const uint8_t *p, size_t size, int last) {
  send_bits(w, last, 3);
  zc_align(w);
  write32(w->p, (unsigned)size | (~(unsigned)size & 0xffff) << 16);
  memcpy(w->p + 4, p, size);
  w->p += size + 4;
}

static void zc_symbol(ZcDeflate *z, const ZcTree *t, unsigned symbol) {
  if (t) {
    send_bits(&z->w, t->code[symbol], t->length[symbol]);
  } else {
    send_bits(&z->w, zc_fixed_code(symbol), zc_fixed_length(symbol));
  }
}

static void zc_flush_block(ZcDeflate *z, int last) {
  static const uint8_t order[] = {16, 17, 18, 0, 8,  7, 9,  6, 10, 5,
                                  11, 4,  12, 3, 13, 2, 14, 1, 15};
  size_t stored = z->at - z->block;
  z->literals.highest = z->offsets.highest = 0;
  zc_build_tree(z, &z->literals, 0);
  zc_build_tree(z, &z->offsets, 1);
  zc_tree_lengths(z, &z->literals, 0);
  zc_tree_lengths(z, &z->offsets, 0);
  zc_build_tree(z, &z->code_lengths, 2);
  int codes = 18;
  while (codes > 3 && !z->code_lengths.length[order[codes]]) {
    codes--;
  }
  z->dynamic_bits += 3 * (codes + 1) + 14;
  size_t dynamic = (z->dynamic_bits + 10) >> 3, fixed = (z->fixed_bits + 10) >> 3;
  int use_fixed = fixed <= dynamic;
  if (z->block >= z->base && stored + 4 <= (use_fixed ? fixed : dynamic)) {
    zc_stored(&z->w, z->p + z->block, stored, last);
  } else {
    ZcTree *literals = use_fixed ? NULL : &z->literals;
    send_bits(&z->w, (use_fixed ? 2 : 4) + last, 3);
    if (!use_fixed) {
      send_bits(&z->w, z->literals.highest - 256, 5);
      send_bits(&z->w, z->offsets.highest, 5);
      send_bits(&z->w, codes - 3, 4);
      for (int i = 0; i <= codes; i++) {
        send_bits(&z->w, z->code_lengths.length[order[i]], 3);
      }
      zc_tree_lengths(z, &z->literals, 1);
      zc_tree_lengths(z, &z->offsets, 1);
    }
    for (unsigned i = 0; i < z->count; i++) {
      unsigned distance = z->distances[i], base, extra;
      if (!distance) {
        zc_symbol(z, literals, z->lengths[i]);
        continue;
      }
      unsigned length = z->lengths[i] + 3u;
      zc_symbol(z, literals, zc_length_code(length, &base, &extra));
      send_bits(&z->w, length - base, extra);
      unsigned code = zc_distance_code(--distance, &extra);
      if (literals) {
        zc_symbol(z, &z->offsets, code);
      } else {
        send_bits(&z->w, reverse(code, 5), 5);
      }
      send_bits(&z->w, distance & ((1u << extra) - 1), extra);
    }
    zc_symbol(z, literals, 256);
  }
  zc_start_block(z);
  if (last) {
    zc_align(&z->w);
  }
  z->block = z->at;
}

/* Record a literal byte, or a match when DISTANCE is set. Report a full block. */
static int zc_record(ZcDeflate *z, unsigned value, unsigned distance) {
  unsigned base, extra;
  z->distances[z->count] = distance;
  z->lengths[z->count++] = value;
  if (distance) {
    z->literals.frequency[zc_length_code(value + 3, &base, &extra)]++;
    z->offsets.frequency[zc_distance_code(distance - 1, &extra)]++;
  } else {
    z->literals.frequency[value]++;
  }
  return z->count == ZC_SYMBOLS;
}

/* Matches may not reach the first byte of zlib's sliding window. Track where that
 * window would start and end. */
static void zc_fill(ZcDeflate *z) {
  while (z->filled - z->at < ZC_LOOKAHEAD) {
    if (z->at - z->base >= ZC_WINDOW + ZC_DISTANCE) {
      z->base += ZC_WINDOW;
    }
    size_t room = z->base + 2 * ZC_WINDOW - z->filled;
    if (z->filled == z->size) {
      break;
    }
    z->filled += room < z->size - z->filled ? room : z->size - z->filled;
  }
}

/* Add the three bytes at AT and return the previous position with their hash. */
static size_t zc_insert(ZcDeflate *z, size_t at) {
  const uint8_t *p = z->p + at;
  unsigned hash = (p[0] << 10 ^ p[1] << 5 ^ p[2]) & (ZC_WINDOW - 1);
  size_t found = z->previous[at & (ZC_WINDOW - 1)] = z->head[hash];
  z->head[hash] = at;
  return found;
}

static int zc_reachable(const ZcDeflate *z, size_t candidate) {
  return candidate > z->base && z->at - candidate <= ZC_DISTANCE;
}

static size_t zc_longest_match(ZcDeflate *z, size_t candidate, size_t best) {
  const uint8_t *scan = z->p + z->at;
  size_t left = z->filled - z->at, most = left < 258 ? left : 258;
  size_t limit = z->at - z->base > ZC_DISTANCE ? z->at - ZC_DISTANCE : z->base;
  size_t nice = z->nice < left ? z->nice : left;
  unsigned chain = best >= z->good ? z->chain >> 2 : z->chain;
  if (best >= left) {
    return left;
  }
  do {
    const uint8_t *match = z->p + candidate;
    /* The three-byte hash retains every bit of the last byte. Once the
     * first two match, a three-byte match is certain. */
    if ((best == 2 || !memcmp(match + best - 1, scan + best - 1, 2)) &&
        !memcmp(match, scan, 2)) {
      size_t length = 3;
      while (length + 8 <= most && !memcmp(match + length, scan + length, 8)) {
        length += 8;
      }
      if (length + 4 <= most && !memcmp(match + length, scan + length, 4)) {
        length += 4;
      }
      if (length + 2 <= most && !memcmp(match + length, scan + length, 2)) {
        length += 2;
      }
      if (length < most && match[length] == scan[length]) {
        length++;
      }
      if (length > best) {
        z->start = candidate;
        best = length;
        if (length >= nice) {
          break;
        }
      }
    }
    candidate = z->previous[candidate & (ZC_WINDOW - 1)];
  } while (candidate > limit && --chain);
  return best;
}

static void zc_deflate_fast(ZcDeflate *z, size_t longest) {
  for (;;) {
    if (z->filled - z->at < ZC_LOOKAHEAD) {
      zc_fill(z);
    }
    if (z->at == z->filled) {
      return;
    }
    size_t found = z->filled - z->at >= 3 ? zc_insert(z, z->at) : 0, length = 0;
    if (found && zc_reachable(z, found)) {
      length = zc_longest_match(z, found, 2);
    }
    int full;
    if (length >= 3) {
      full = zc_record(z, length - 3, z->at - z->start);
      size_t end = z->at + length;
      if (length <= longest && z->filled - end >= 3) {
        for (size_t at = z->at + 1; at < end; at++) {
          zc_insert(z, at);
        }
      }
      z->at = end;
    } else {
      full = zc_record(z, z->p[z->at++], 0);
    }
    if (full) {
      zc_flush_block(z, 0);
    }
  }
}

/* Emit a match only if the next position has no longer one. */
static void zc_deflate_lazy(ZcDeflate *z, size_t lazy) {
  size_t length = 2;
  int waiting = 0;
  for (;;) {
    if (z->filled - z->at < ZC_LOOKAHEAD) {
      zc_fill(z);
    }
    if (z->at == z->filled) {
      break;
    }
    size_t found = z->filled - z->at >= 3 ? zc_insert(z, z->at) : 0;
    size_t before = length, start = z->start;
    length = 2;
    if (found && before < lazy && zc_reachable(z, found)) {
      length = zc_longest_match(z, found, before);
      if (length == 3 && z->at - z->start > 4096) {
        length = 2;
      }
    }
    if (before >= 3 && length <= before) {
      size_t last = z->filled - 3, end = z->at + before - 1;
      int full = zc_record(z, before - 3, z->at - 1 - start);
      size_t stop = end <= last ? end : last + 1;
      for (size_t at = z->at + 1; at < stop; at++) {
        zc_insert(z, at);
      }
      z->at = end;
      waiting = 0;
      length = 2;
      if (full) {
        zc_flush_block(z, 0);
      }
    } else {
      if (waiting && zc_record(z, z->p[z->at - 1], 0)) {
        zc_flush_block(z, 0);
      }
      waiting = 1;
      z->at++;
    }
  }
  if (waiting) {
    zc_record(z, z->p[z->at - 1], 0);
  }
}

/* Write a raw stream. A non-final one ends in an empty stored block. */
static int zc_encode(Writer *w, const uint8_t *p, size_t size, int level, int final) {
  static const uint16_t levels[][4] = {
      {4, 4, 8, 4},      {4, 5, 16, 8},        {4, 6, 32, 32},
      {4, 4, 16, 16},    {8, 16, 32, 32},      {8, 16, 128, 128},
      {8, 32, 128, 256}, {32, 128, 258, 1024}, {32, 258, 258, 4096}};
  if (level < 0 || level > 9) {
    level = 6;
  }
  if (!level) {
    do {
      size_t n = size < 65535 ? size : 65535;
      size -= n;
      if (n || final) {
        zc_stored(w, p, n, final && !size);
      }
      p += n;
    } while (size);
  } else {
    ZcDeflate *z = calloc(1, sizeof *z);
    if (!z) {
      return 0;
    }
    const uint16_t *config = levels[level - 1];
    z->w = *w;
    z->p = p;
    z->size = size;
    z->good = config[0];
    z->nice = config[2];
    z->chain = config[3];
    zc_start_block(z);
    (level < 4 ? zc_deflate_fast : zc_deflate_lazy)(z, config[1]);
    if (final || z->count) {
      zc_flush_block(z, final);
    }
    *w = z->w;
    free(z);
  }
  if (!final) {
    zc_stored(w, p, 0, 0);
  }
  return 1;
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

/* One hash probe per position. Longer matches skip the entire run. */
static uint8_t *zc_lz4(const uint8_t *p, size_t size, int level, size_t *length) {
  unsigned shift = level > 5 ? 16 : level > 0 && level < 4 ? 20 : 18;
  size_t distance = level != 0 ? run_distance(p, size) : 0;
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
  int compact = slots == 4096 && size <= UINT16_MAX;
  uint16_t *positions = compact ? calloc(slots, sizeof *positions) : NULL;
  uint32_t *table = compact ? NULL : malloc(slots * sizeof *table + slots / 8);
  /* A match saves at least one byte, covering the extra literal length
     terminator. Long lengths consume one extension byte per 255 bytes. */
  uint8_t *out = malloc(size + size / 255 + 20);
  if (!out || (!positions && !table)) {
    free(positions);
    free(out);
    free(table);
    return NULL;
  }
  Writer w = {.p = out + 4};
  uint8_t *used = NULL;
  if (table) {
    used = (uint8_t *)(table + slots);
    memset(used, 0, slots / 8);
  }
  write32(out, size);
  size_t start = 0, i = 0;
  while (size - i >= 12 && level != 0) {
    uint32_t word = read32(p + i);
    unsigned slot = (word * 2654435761u) >> shift;
    size_t prev = i;
    if (positions) {
      prev = positions[slot] - 1u;
      positions[slot] = i + 1;
    } else {
      unsigned mask = 1u << (slot & 7);
      if (used[slot >> 3] & mask) {
        prev = table[slot] - 1u;
      }
      used[slot >> 3] |= mask;
      table[slot] = i + 1;
    }
    if (prev < i && i - prev <= 65535u && read32(p + prev) == word) {
      size_t count = 4, max = size - i - 5;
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
      sequence(&w, p + start, i - start, i - prev, count - 4);
      i += count;
      start = i;
    } else {
      i++;
    }
  }
  free(positions);
  free(table);
  sequence(&w, p + start, size - start, 0, 0);
  *length = w.p - out;
  return out;
}

static uint8_t *compress_block(ZcFormat format, const uint8_t *p, size_t size,
                               int level, int final, size_t *length) {
  if (size > (SIZE_MAX - 64) / 2 || size > UINT32_MAX) {
    return NULL;
  }
  if (format == ZC_LZ4) {
    return zc_lz4(p, size, level, length);
  }
  /* No block outgrows its stored form of five extra bytes, and a full block
     covers at least 16,383 bytes. */
  uint8_t *out = malloc(size + size / 1024 + 64);
  if (!out) {
    return NULL;
  }
  Writer w = {.p = out};
  if (format == ZC_ZLIB) {
    unsigned effort = level < 0 || level > 9 ? 2
                      : level < 2            ? 0
                      : level < 6            ? 1
                      : level == 6           ? 2
                                             : 3;
    unsigned header = 0x7800 | effort << 6;
    header += 31 - header % 31;
    *w.p++ = header >> 8;
    *w.p++ = header;
  }
  if (format == ZC_GZIP) {
    memcpy(out, "\x1f\x8b\x08\0\0\0\0\0\0\xff", 10);
    w.p += 10;
  }
  if (!zc_encode(&w, p, size, level, final)) {
    free(out);
    return NULL;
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

static ZcStatus gzip_header(const uint8_t **input, const uint8_t *end) {
  const uint8_t *p = *input;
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
  *input = p;
  return ZC_OK;
}

ZIRAN_ZIP_API ZcStatus zc_gzip_open(ZcGzipReader *reader, const uint8_t *input,
                                    size_t length) {
  memset(reader, 0, sizeof *reader);
  const uint8_t *end = input + length;
  ZcStatus status = gzip_header(&input, end);
  if (status != ZC_OK) {
    return status;
  }
  reader->data = input;
  reader->size = (size_t)(end - input);
  reader->raw = ziran_zip_reader(input, reader->size);
  return reader->raw ? ZC_OK : ZC_MEMORY;
}

ZIRAN_ZIP_API int zc_gzip_next(ZcGzipReader *reader, const uint8_t **data,
                               size_t *length) {
  size_t consumed;
  int status = ziran_zip_next(reader->raw, data, length, &consumed);
  if (status > 0) {
    reader->crc = ziran_zip_crc32(reader->crc, *data, *length);
    reader->produced += (uint32_t)*length;
    return 1;
  }
  if (status < 0 || reader->size - consumed < 8) {
    return -1;
  }
  const uint8_t *trailer = reader->data + consumed;
  return read32(trailer) == reader->crc && read32(trailer + 4) == reader->produced ? 0
                                                                                   : -1;
}

ZIRAN_ZIP_API void zc_gzip_close(ZcGzipReader *reader) {
  free(reader->raw);
  reader->raw = NULL;
}

static ZcStatus gzip_members(Output *out, const uint8_t *p, const uint8_t *end,
                             ZcGzipMember *member) {
  do {
    const uint8_t *header = p;
    ZcStatus status = gzip_header(&p, end);
    if (status != ZC_OK) {
      return status;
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

typedef struct {
  ZiranZipChunk chunk;
  void *state;
  uint32_t a, b;
} ZlibSink;

static int zlib_chunk(void *state, const unsigned char *p, size_t size) {
  ZlibSink *sink = state;
  uint32_t a = sink->a, b = sink->b;
  for (size_t at = 0; at < size;) {
    size_t end = size - at > 5552 ? at + 5552 : size;
    for (; at < end; at++) {
      a += p[at];
      b += a;
    }
    a %= 65521;
    b %= 65521;
  }
  sink->a = a;
  sink->b = b;
  return sink->chunk(sink->state, p, size);
}

ZIRAN_ZIP_API int zc_inflate_zlib_to(const uint8_t *p, size_t size, ZiranZipChunk chunk,
                                     void *state, size_t *consumed) {
  if (size < 6 || (p[0] & 15) != 8 || p[0] > 120 || (p[1] & 32) ||
      (p[0] * 256 + p[1]) % 31) {
    return 0;
  }
  ZlibSink sink = {chunk, state, 1, 0};
  size_t used = 0;
  int status =
      ziran_zip_inflate_member(p + 2, size - 2, SIZE_MAX, zlib_chunk, &sink, &used);
  if (status != 1) {
    return status;
  }
  const uint8_t *sum = p + 2 + used;
  if (size - 2 - used < 4 ||
      (sink.b << 16 | sink.a) !=
          ((uint32_t)sum[0] << 24 | sum[1] << 16 | sum[2] << 8 | sum[3])) {
    return 0;
  }
  *consumed = used + 6;
  return 1;
}

ZIRAN_ZIP_API uint8_t *zc_inflate_zlib(const uint8_t *p, size_t size, size_t limit,
                                       size_t *length, size_t *consumed) {
  Output o = {.data = malloc(1), .limit = limit};
  if (o.data && zc_inflate_zlib_to(p, size, append, &o, consumed) == 1) {
    *length = o.size;
    return o.data;
  }
  free(o.data);
  return NULL;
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
  if (format == ZC_ZLIB) {
    size_t used = 0, count = 0;
    uint8_t *out = zc_inflate_zlib(p, size, limit, &count, &used);
    if (out && used != size) {
      free(out);
      return NULL;
    }
    if (out) {
      *length = count;
    }
    return out;
  }
  if (format == ZC_GZIP) {
    ZcStatus status;
    return zc_gunzip(p, size, limit, length, &status);
  }
  Output o = {.data = malloc(1), .limit = limit};
  if (!o.data) {
    return NULL;
  }
  if (ziran_zip_inflate(p, size, SIZE_MAX, append, &o) != 1) {
    free(o.data);
    return NULL;
  }
  *length = o.size;
  return o.data;
}
