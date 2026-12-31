/* RFC 8878. A frame retains entropy tables and a sliding window across blocks.
 * All wire integers are little endian. No unaligned loads or host codec calls. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#define ZS_BLOCK 131072u
#define ZS_UNKNOWN ((uint64_t)-1)
#define ZS_ERROR ((size_t)-1)

typedef struct {
  const void *src;
  size_t size, pos;
} ZsIn;

typedef struct {
  void *dst;
  size_t size, pos;
} ZsOut;

static unsigned zs_min(unsigned a, unsigned b) {
  return a < b ? a : b;
}

static unsigned zs_log(unsigned x) {
  unsigned n = 0;
  while (x > 1) {
    x >>= 1;
    n++;
  }
  return n;
}

static uint64_t zs_le(const uint8_t *p, unsigned n) {
  uint64_t v = 0;
  while (n) {
    n--;
    v = (v << 8) | p[n];
  }
  return v;
}

static void zs_put(uint8_t *p, uint64_t x, unsigned n) {
  while (n) {
    *p++ = (uint8_t)x;
    x >>= 8;
    n--;
  }
}

static unsigned zs_header(unsigned f) {
  return 5 + !(f & 32) + ((1u << (f & 3)) >> 1) +
         ((f >> 6) ? 1u << (f >> 6) : !!(f & 32));
}

static uint64_t zs_size(const uint8_t *p, size_t len) {
  if (len < 5) {
    return ZS_UNKNOWN - 1;
  }
  unsigned magic = zs_le(p, 4), f = p[4], n = zs_header(f);
  if ((magic >> 4) == 0x184d2a5) {
    return len >= 8 ? 0 : ZS_UNKNOWN - 1;
  }
  if (magic != 0xfd2fb528u || (f & 8) || len < n) {
    return ZS_UNKNOWN - 1;
  }
  unsigned k = (f >> 6) ? 1u << (f >> 6) : !!(f & 32);
  if (!k) {
    return ZS_UNKNOWN;
  }
  return zs_le(p + n - k, k) + (k == 2 ? 256 : 0);
}

/* Literal and match lengths, and the three predefined FSE distributions. */
static const unsigned zs_ll[] = {
    0,   1,   2,   3,    4,    5,    6,    7,     8,     9,     10,    11, 12,
    13,  14,  15,  16,   18,   20,   22,   24,    28,    32,    40,    48, 64,
    128, 256, 512, 1024, 2048, 4096, 8192, 16384, 32768, 65536, 131072};
static const unsigned zs_ml[] = {
    3,  4,   5,   6,   7,    8,    9,    10,   11,    12,    13,    14,    15, 16,
    17, 18,  19,  20,  21,   22,   23,   24,   25,    26,    27,    28,    29, 30,
    31, 32,  33,  34,  35,   37,   39,   41,   43,    47,    51,    59,    67, 83,
    99, 131, 259, 515, 1027, 2051, 4099, 8195, 16387, 32771, 65539, 131075};
static const int zs_lnorm[] = {4, 3, 2, 2, 2, 2, 2, 2, 2,  2,  2,  2,
                               2, 1, 1, 1, 2, 2, 2, 2, 2,  2,  2,  2,
                               2, 3, 2, 1, 1, 1, 1, 1, -1, -1, -1, -1};
static const int zs_onorm[] = {1, 1, 1, 1, 1, 1, 2, 2, 2, 1,  1,  1,  1,  1, 1,
                               1, 1, 1, 1, 1, 1, 1, 1, 1, -1, -1, -1, -1, -1};
static const int zs_mnorm[] = {1, 4, 3, 2, 2,  2,  2,  2,  2,  1,  1, 1, 1, 1,
                               1, 1, 1, 1, 1,  1,  1,  1,  1,  1,  1, 1, 1, 1,
                               1, 1, 1, 1, 1,  1,  1,  1,  1,  1,  1, 1, 1, 1,
                               1, 1, 1, 1, -1, -1, -1, -1, -1, -1, -1};

typedef struct {
  unsigned sym, bits, base;
} ZsCell;

typedef struct {
  unsigned log, valid;
  ZsCell cells[512];
} ZsTable;

static void zs_build(ZsTable *t, const int *norm, unsigned count, unsigned log) {
  unsigned size = 1u << log, high = size, next[256], pos = 0, i;
  t->valid = 1;
  t->log = log;
  for (i = 0; i < count; i++) {
    if (norm[i] < 0) {
      high--;
      t->cells[high].sym = i;
      next[i] = 1;
    } else {
      next[i] = norm[i];
    }
  }
  for (i = 0; i < count; i++) {
    for (int j = 0; j < norm[i]; j++) {
      t->cells[pos].sym = i;
      do {
        pos = (pos + size / 2 + size / 8 + 3) & (size - 1);
      } while (pos >= high);
    }
  }
  for (i = 0; i < size; i++) {
    ZsCell *e = &t->cells[i];
    unsigned x = next[e->sym]++;
    e->bits = log - zs_log(x);
    e->base = (x << e->bits) - size;
  }
}

/* Encode from the last sequence backwards. Invert the small predefined
 * decoding tables to find the preceding state and its transition bits. */
typedef struct {
  uint8_t *p;
  unsigned pos;
} ZsWriter;

static void zs_write(ZsWriter *w, unsigned x, unsigned bits) {
  while (bits) {
    unsigned shift = w->pos & 7, n = zs_min(8 - shift, bits);
    if (!shift) {
      w->p[w->pos / 8] = 0;
    }
    w->p[w->pos / 8] |= (x & ((1u << n) - 1)) << shift;
    w->pos += n;
    bits -= n;
    x >>= n;
  }
}

static unsigned zs_state(ZsWriter *w, ZsTable *t, unsigned sym, unsigned next,
                         int last) {
  for (unsigned i = 0; i < (1u << t->log); i++) {
    ZsCell *e = &t->cells[i];
    if (e->sym == sym && (last || next - e->base < (1u << e->bits))) {
      if (!last) {
        zs_write(w, next - e->base, e->bits);
      }
      return i;
    }
  }
  return 0;
}

typedef struct {
  unsigned lit, len, dist;
} ZsSeq;

typedef struct {
  uint8_t data[ZS_BLOCK], pending[ZS_BLOCK + 32];
  unsigned used, start, end, active, final, level;
  uint64_t pledge, total;
  /* Optional caller-owned ZS_BLOCK byte ring for matching across flushes.
   * Set before starting a frame and retain until the frame is finished. */
  uint8_t *history;
  unsigned head;
  unsigned hash[32768];
  ZsSeq seq[16384];
  ZsTable ll, ml, of;
} ZsEncoder;

static ZsEncoder *zs_encoder(void) {
  ZsEncoder *c = calloc(1, sizeof(ZsEncoder));
  if (c) {
    c->pledge = ZS_UNKNOWN;
    c->level = 3;
    zs_build(&c->ll, zs_lnorm, 36, 6);
    zs_build(&c->ml, zs_mnorm, 53, 6);
    zs_build(&c->of, zs_onorm, 29, 5);
  }
  return c;
}

static unsigned zs_code(const unsigned *base, unsigned x) {
  unsigned i = 0;
  while (base[i + 1] <= x) {
    i++;
  }
  return i;
}

static unsigned zs_pack(ZsEncoder *c, uint8_t *out) {
  unsigned n = c->used, anchor = 0, i = 0, count = 0, lits = 0;
  uint8_t *p = c->data;
  if (!c->history) {
    memset(c->hash, 0, sizeof(c->hash));
  }
  while (i + 4 <= n && count < 16384) {
    unsigned h =
        ((unsigned)zs_le(p + i, 4) * 2654435761u) >> (20 - zs_min(c->level, 3));
    unsigned prev = c->hash[h];
    /* Slots store a ring index plus one. An old slot after wraparound is
     * only a candidate: compare every byte before emitting a reference. */
    unsigned pos = (c->head + i) % ZS_BLOCK;
    c->hash[h] = pos + 1;
    if (!prev) {
      i++;
      continue;
    }
    unsigned distance = (pos + ZS_BLOCK - prev) % ZS_BLOCK + 1;
    unsigned len = 0;
    if (distance > i) {
      unsigned back = distance - i;
      while (len < back && i + len < n &&
             c->history[(prev - 1 + len) % ZS_BLOCK] == p[i + len]) {
        len++;
      }
    }
    if (i + len >= distance) {
      while (i + len < n && p[i + len - distance] == p[i + len]) {
        len++;
      }
    }
    if (len < 4) {
      i++;
      continue;
    }
    ZsSeq *s = &c->seq[count++];
    s->lit = i - anchor;
    s->len = len;
    s->dist = distance + 3;
    memcpy(out + 3 + lits, p + anchor, s->lit);
    lits += s->lit;
    i += len;
    anchor = i;
  }
  if (!count || lits + n - anchor + 8 >= n) {
    return 0;
  }
  memcpy(out + 3 + lits, p + anchor, n - anchor);
  lits += n - anchor;
  zs_put(out, (lits << 4) | 12, 3);
  unsigned at = 3 + lits;
  if (count >= 128) {
    out[at++] = 128 + (count >> 8);
  }
  out[at++] = count;
  out[at++] = 0;
  ZsWriter w = {out + at, 0};
  unsigned l = 0, m = 0, o = 0;
  for (i = count; i; i--) {
    if (at + w.pos / 8 + 12 >= n) {
      return 0;
    }
    ZsSeq *s = &c->seq[i - 1];
    unsigned a = zs_code(zs_ll, s->lit), b = zs_code(zs_ml, s->len),
             d = zs_log(s->dist);
    o = zs_state(&w, &c->of, d, o, i == count);
    m = zs_state(&w, &c->ml, b, m, i == count);
    l = zs_state(&w, &c->ll, a, l, i == count);
    zs_write(&w, s->lit - zs_ll[a], zs_log(zs_ll[a + 1] - zs_ll[a]));
    zs_write(&w, s->len - zs_ml[b], zs_log(zs_ml[b + 1] - zs_ml[b]));
    zs_write(&w, s->dist, d);
  }
  zs_write(&w, m, 6);
  zs_write(&w, o, 5);
  zs_write(&w, l, 6);
  zs_write(&w, 1, 1);
  return at + (w.pos + 7) / 8;
}

static unsigned zs_drain(ZsOut *out, const uint8_t *p, unsigned n) {
  if (n > out->size - out->pos) {
    n = out->size - out->pos;
  }
  if (n) {
    memcpy((uint8_t *)out->dst + out->pos, p, n);
    out->pos += n;
  }
  return n;
}

static unsigned zs_fill(ZsIn *in, uint8_t *p, unsigned n) {
  if (n > in->size - in->pos) {
    n = in->size - in->pos;
  }
  if (n) {
    memcpy(p, (const uint8_t *)in->src + in->pos, n);
    in->pos += n;
  }
  return n;
}

static size_t zs_encode(ZsEncoder *c, ZsOut *out, ZsIn *in, int mode) {
  if (!c || in->pos > in->size || out->pos > out->size || mode < 0 || mode > 2) {
    return ZS_ERROR;
  }
  if (!c->active) {
    c->head = 0;
    if (c->history) {
      memset(c->hash, 0, sizeof(c->hash));
    }
    if (mode == 2) {
      c->pledge = in->size - in->pos;
    }
    uint64_t n = c->pledge;
    uint8_t *p = c->pending;
    zs_put(p, 0xfd2fb528u, 4);
    if (n == ZS_UNKNOWN) {
      p[4] = 0;
      p[5] = 56;
      c->end = 6;
    } else {
      unsigned flag = n < 256 ? 0 : n < 65792 ? 1 : n <= 0xffffffffu ? 2 : 3;
      p[4] = (flag << 6) | (n <= ZS_BLOCK ? 32 : 0);
      unsigned at = 5;
      if (n > ZS_BLOCK) {
        p[at++] = 56;
      }
      zs_put(p + at, n - (flag == 1 ? 256 : 0), 1u << flag);
      c->end = at + (1u << flag);
    }
    c->active = 1;
  }
  for (;;) {
    c->start += zs_drain(out, c->pending + c->start, c->end - c->start);
    if (c->start < c->end) {
      return c->end - c->start;
    }
    c->start = c->end = 0;
    if (c->final) {
      c->active = c->final = 0;
      c->pledge = ZS_UNKNOWN;
      c->total = 0;
      return 0;
    }
    unsigned got = zs_fill(in, c->data + c->used, ZS_BLOCK - c->used);
    c->used += got;
    c->total += got;
    if (c->total > c->pledge) {
      return ZS_ERROR;
    }
    if (c->used < ZS_BLOCK && (!mode || (mode == 1 && !c->used))) {
      return 0;
    }
    c->final = mode == 2 && in->pos == in->size;
    if (c->final && c->pledge != ZS_UNKNOWN && c->total != c->pledge) {
      return ZS_ERROR;
    }
    unsigned packed = zs_pack(c, c->pending + 3);
    unsigned size = packed ? packed : c->used;
    if (!packed) {
      memcpy(c->pending + 3, c->data, size);
    }
    zs_put(c->pending, (size << 3) | (packed ? 4 : 0) | c->final, 3);
    if (c->history && !c->final) {
      unsigned first = zs_min(c->used, ZS_BLOCK - c->head);
      memcpy(c->history + c->head, c->data, first);
      memcpy(c->history, c->data + first, c->used - first);
      c->head = (c->head + c->used) % ZS_BLOCK;
    }
    c->end = 3 + size;
    c->used = 0;
  }
}

/* FSE descriptions run forward, entropy streams run backward from a stop bit. */
typedef struct {
  const uint8_t *p;
  unsigned pos, limit, bad;
} ZsBits;

static unsigned zs_read(ZsBits *b, unsigned n) {
  if (n > b->limit - b->pos) {
    b->bad = 1;
    return 0;
  }
  unsigned shift = b->pos & 7;
  unsigned v = zs_le(b->p + b->pos / 8, (shift + n + 7) / 8) >> shift;
  b->pos += n;
  return v & ((1u << n) - 1);
}

static int zs_reverse(ZsBits *b, const uint8_t *p, unsigned n) {
  if (!n || !p[n - 1]) {
    return 0;
  }
  b->p = p;
  b->bad = 0;
  b->limit = n * 8;
  b->pos = (n - 1) * 8 + zs_log(p[n - 1]);
  return 1;
}

static unsigned zs_take(ZsBits *b, unsigned n) {
  if (n > b->pos) {
    b->bad = 1;
    return 0;
  }
  b->pos -= n;
  unsigned x = zs_read(b, n);
  b->pos -= n;
  return x;
}

static unsigned zs_fse(ZsTable *t, const uint8_t *p, unsigned n, unsigned max,
                       unsigned maxlog) {
  ZsBits b = {p, 0, n * 8, 0};
  unsigned log = 5 + zs_read(&b, 4);
  if (log > maxlog) {
    return 0;
  }
  int norm[256];
  unsigned left = 1u << log, i = 0;
  while (left && i <= max && !b.bad) {
    unsigned width = zs_log(left + 1), cut = (2u << width) - 2 - left;
    unsigned v = zs_read(&b, width);
    if (v >= cut && zs_read(&b, 1)) {
      v += (1u << width) - cut;
    }
    unsigned freq = v ? v - 1 : 1;
    if (freq > left) {
      return 0;
    }
    left -= freq;
    norm[i++] = (int)v - 1;
    if (v == 1) {
      unsigned skip;
      do {
        skip = zs_read(&b, 2);
        if (i + skip > max) {
          return 0;
        }
        for (unsigned j = 0; j < skip; j++) {
          norm[i++] = 0;
        }
      } while (skip == 3);
    }
  }
  if (left || b.bad) {
    return 0;
  }
  zs_build(t, norm, i, log);
  return (b.pos + 7) / 8;
}

typedef struct {
  unsigned log;
  uint8_t sym[2048], width[2048];
} ZsHuff;

static unsigned zs_tree(ZsHuff *h, const uint8_t *p, unsigned n) {
  if (!n) {
    return 0;
  }
  unsigned hdr = *p++, count = 0, used;
  uint8_t weights[256];
  n--;
  if (hdr >= 128) {
    count = hdr - 127;
    used = (count + 1) / 2;
    if (used > n) {
      return 0;
    }
    for (unsigned i = 0; i < count; i++) {
      weights[i] = (p[i / 2] >> (i % 2 ? 0 : 4)) & 15;
    }
  } else {
    if (hdr > n) {
      return 0;
    }
    used = hdr;
    ZsTable t;
    unsigned off = zs_fse(&t, p, hdr, 255, 6);
    ZsBits b;
    if (!off || !zs_reverse(&b, p + off, hdr - off)) {
      return 0;
    }
    unsigned a = zs_take(&b, t.log);
    unsigned d = zs_take(&b, t.log);
    if (b.bad) {
      return 0;
    }
    for (;;) {
      if (count >= 254) {
        return 0;
      }
      ZsCell *e = &t.cells[a];
      weights[count++] = e->sym;
      if (e->bits > b.pos) {
        weights[count++] = t.cells[d].sym;
        break;
      }
      a = d;
      d = e->base + zs_take(&b, e->bits);
    }
  }
  unsigned sum = 0;
  for (unsigned i = 0; i < count; i++) {
    unsigned w = weights[i];
    if (w > 11) {
      return 0;
    }
    if (w) {
      sum += 1u << (w - 1);
    }
  }
  if (!sum || sum >= 2048) {
    return 0;
  }
  h->log = zs_log(sum) + 1;
  unsigned rest = (1u << h->log) - sum;
  if (rest & (rest - 1)) {
    return 0;
  }
  weights[count++] = zs_log(rest) + 1;
  unsigned at = 0;
  for (unsigned w = 1; w <= h->log; w++) {
    for (unsigned i = 0; i < count; i++) {
      if (weights[i] == w) {
        unsigned k = 1u << (w - 1);
        memset(h->sym + at, i, k);
        memset(h->width + at, h->log + 1 - w, k);
        at += k;
      }
    }
    if (w == 1 && (at < 2 || (at & 1))) {
      return 0;
    }
  }
  return used + 1;
}

static int zs_hstream(ZsHuff *h, const uint8_t *p, unsigned n, uint8_t *dst,
                      unsigned size) {
  ZsBits b;
  if (!zs_reverse(&b, p, n)) {
    return 0;
  }
  for (unsigned i = 0; i < size; i++) {
    unsigned k = zs_min(b.pos, h->log);
    unsigned idx = zs_take(&b, k) << (h->log - k);
    if (h->width[idx] > k) {
      return 0;
    }
    b.pos += k - h->width[idx];
    dst[i] = h->sym[idx];
  }
  return b.pos == 0;
}

static unsigned zs_literals(ZsHuff *h, const uint8_t *p, unsigned n, uint8_t *dst,
                            unsigned *size) {
  if (!n) {
    return 0;
  }
  unsigned type = p[0] & 3, fmt = (p[0] >> 2) & 3;
  if (type < 2) {
    unsigned k = fmt == 3 ? 3 : fmt == 1 ? 2 : 1;
    if (k > n) {
      return 0;
    }
    unsigned len = zs_le(p, k) >> (k == 1 ? 3 : 4);
    unsigned src = type ? 1 : len;
    if (len > ZS_BLOCK || src > n - k) {
      return 0;
    }
    if (type) {
      memset(dst, p[k], len);
    } else {
      memcpy(dst, p + k, len);
    }
    *size = len;
    return k + src;
  }
  unsigned k = fmt < 2 ? 3 : fmt + 2;
  if (k > n) {
    return 0;
  }
  unsigned bits = k * 4 - 2;
  uint64_t header = zs_le(p, k) >> 4;
  unsigned len = header & ((1u << bits) - 1), bytes = header >> bits;
  if (len > ZS_BLOCK || bytes > n - k) {
    return 0;
  }
  unsigned end = k + bytes;
  *size = len;
  if (type == 2) {
    unsigned used = zs_tree(h, p + k, bytes);
    if (!used) {
      return 0;
    }
    k += used;
  }
  if (!h->log) {
    return 0;
  }
  if (!fmt) {
    return zs_hstream(h, p + k, end - k, dst, len) ? end : 0;
  }
  unsigned piece = (len + 3) / 4;
  if (3 * piece > len || end - k < 6) {
    return 0;
  }
  unsigned at = k + 6;
  for (unsigned i = 0; i < 4; i++) {
    unsigned part = i == 3 ? end - at : zs_le(p + k + 2 * i, 2);
    if (part > end - at || !zs_hstream(h, p + at, part, dst + i * piece,
                                       i == 3 ? len - 3 * piece : piece)) {
      return 0;
    }
    at += part;
  }
  return end;
}

static int zs_table(ZsTable *t, unsigned mode, const uint8_t *p, unsigned n,
                    unsigned *at, unsigned max, const int *norm) {
  if (mode == 3) {
    return t->valid;
  }
  if (mode == 0) {
    zs_build(t, norm, max == 31 ? 29 : max + 1, max == 31 ? 5 : 6);
    return 1;
  }
  if (*at >= n) {
    return 0;
  }
  if (mode == 1) {
    unsigned x = p[*at];
    (*at)++;
    if (x > max) {
      return 0;
    }
    t->log = 0;
    t->valid = 1;
    t->cells[0].sym = x;
    t->cells[0].bits = t->cells[0].base = 0;
    return 1;
  }
  unsigned size = zs_fse(t, p + *at, n - *at, max, max == 31 ? 8 : 9);
  *at += size;
  return size != 0;
}

typedef struct {
  uint64_t lanes[4], total;
  uint8_t tail[32];
  unsigned used;
} ZsHash;

typedef struct {
  uint8_t input[ZS_BLOCK], lit[ZS_BLOCK], data[ZS_BLOCK];
  uint8_t *window;
  /* Zero selects the normal 128 MiB ceiling. Check before allocating. */
  unsigned window_limit;
  unsigned capacity, head, history, rep1, rep2, rep3, stage, have, need, block, last,
      type, used, pos, checksum;
  uint64_t expected, total;
  ZsHash hash;
  ZsHuff huff;
  ZsTable ll, ml, of;
} ZsDecoder;

static unsigned zs_length(ZsBits *b, const unsigned *base, unsigned code) {
  return base[code] + zs_take(b, zs_log(base[code + 1] - base[code]));
}

static int zs_unpack(ZsDecoder *d) {
  const uint8_t *p = d->input;
  unsigned n = d->block, lits = 0, at = zs_literals(&d->huff, p, n, d->lit, &lits);
  if (!at || at >= n) {
    return 0;
  }
  unsigned count = p[at++], written = 0, lit = 0;
  if (count) {
    if (count == 255) {
      if (n - at < 2) {
        return 0;
      }
      count = 32512 + zs_le(p + at, 2);
      at += 2;
    } else if (count >= 128) {
      if (at >= n) {
        return 0;
      }
      count = (count - 128) * 256 + p[at++];
    }
    if (at >= n || count > ZS_BLOCK / 3) {
      return 0;
    }
    unsigned modes = p[at++];
    if ((modes & 3) || !zs_table(&d->ll, modes >> 6, p, n, &at, 35, zs_lnorm) ||
        !zs_table(&d->of, (modes >> 4) & 3, p, n, &at, 31, zs_onorm) ||
        !zs_table(&d->ml, (modes >> 2) & 3, p, n, &at, 52, zs_mnorm)) {
      return 0;
    }
    ZsBits b;
    if (!zs_reverse(&b, p + at, n - at)) {
      return 0;
    }
    unsigned l = zs_take(&b, d->ll.log);
    unsigned o = zs_take(&b, d->of.log);
    unsigned m = zs_take(&b, d->ml.log);
    while (count--) {
      ZsCell *le = &d->ll.cells[l], *oe = &d->of.cells[o], *me = &d->ml.cells[m];
      unsigned dist = (1u << oe->sym) + zs_take(&b, oe->sym);
      unsigned match = zs_length(&b, zs_ml, me->sym);
      unsigned run = zs_length(&b, zs_ll, le->sym);
      if (count) {
        l = le->base + zs_take(&b, le->bits);
        m = me->base + zs_take(&b, me->bits);
        o = oe->base + zs_take(&b, oe->bits);
      }
      if (b.bad || run > lits - lit || run > ZS_BLOCK - written ||
          match > ZS_BLOCK - written - run) {
        return 0;
      }
      if (dist >= 4) {
        dist -= 3;
        d->rep3 = d->rep2;
        d->rep2 = d->rep1;
        d->rep1 = dist;
      } else {
        unsigned id = dist + !run;
        dist = id == 1 ? d->rep1 : id == 2 ? d->rep2 : id == 3 ? d->rep3 : d->rep1 - 1;
        if (id > 2) {
          d->rep3 = d->rep2;
        }
        if (id > 1) {
          d->rep2 = d->rep1;
        }
        d->rep1 = dist;
      }
      memcpy(d->data + written, d->lit + lit, run);
      written += run;
      lit += run;
      if (!dist || dist > written + d->history || dist > d->capacity) {
        return 0;
      }
      while (match--) {
        d->data[written] =
            dist <= written
                ? d->data[written - dist]
                : d->window[(d->head + d->capacity + written - dist) % d->capacity];
        written++;
      }
    }
    if (b.pos) {
      return 0;
    }
  } else if (at != n) {
    return 0;
  }
  if (lits - lit > ZS_BLOCK - written) {
    return 0;
  }
  memcpy(d->data + written, d->lit + lit, lits - lit);
  d->used = written + lits - lit;
  return 1;
}

/* Zstandard content checksums use the low 32 bits of XXH64, seed zero. */
#define ZS_P1 11400714785074694791ULL
#define ZS_P2 14029467366897019727ULL
#define ZS_P3 1609587929392839161ULL
#define ZS_P4 9650029242287828579ULL
#define ZS_P5 2870177450012600261ULL

static uint64_t zs_rot(uint64_t x, unsigned n) {
  return (x << n) | (x >> (64 - n));
}

static uint64_t zs_round(uint64_t h, uint64_t x) {
  return zs_rot(h + x * ZS_P2, 31) * ZS_P1;
}

static void zs_update(ZsHash *h, const uint8_t *p, unsigned n) {
  h->total += n;
  while (n) {
    unsigned k = zs_min(n, 32 - h->used);
    memcpy(h->tail + h->used, p, k);
    p += k;
    n -= k;
    h->used += k;
    if (h->used == 32) {
      for (unsigned i = 0; i < 4; i++) {
        h->lanes[i] = zs_round(h->lanes[i], zs_le(h->tail + 8 * i, 8));
      }
      h->used = 0;
    }
  }
}

static unsigned zs_digest(ZsHash *h) {
  uint64_t v = ZS_P5;
  if (h->total >= 32) {
    v = zs_rot(h->lanes[0], 1) + zs_rot(h->lanes[1], 7) + zs_rot(h->lanes[2], 12) +
        zs_rot(h->lanes[3], 18);
    for (unsigned i = 0; i < 4; i++) {
      v = (v ^ zs_round(0, h->lanes[i])) * ZS_P1 + ZS_P4;
    }
  }
  v += h->total;
  unsigned at = 0;
  while (at + 8 <= h->used) {
    v = zs_rot(v ^ zs_round(0, zs_le(h->tail + at, 8)), 27) * ZS_P1 + ZS_P4;
    at += 8;
  }
  if (at + 4 <= h->used) {
    v = zs_rot(v ^ (zs_le(h->tail + at, 4) * ZS_P1), 23) * ZS_P2 + ZS_P3;
    at += 4;
  }
  while (at < h->used) {
    v = zs_rot(v ^ (h->tail[at++] * ZS_P5), 11) * ZS_P1;
  }
  v = (v ^ (v >> 33)) * ZS_P2;
  v = (v ^ (v >> 29)) * ZS_P3;
  return (unsigned)(v ^ (v >> 32));
}

static int zs_begin(ZsDecoder *d) {
  unsigned f = d->input[4], wd = d->input[5];
  d->expected = zs_size(d->input, d->need);
  if (d->expected == ZS_UNKNOWN - 1 ||
      zs_le(d->input + 5 + !(f & 32), (1u << (f & 3)) >> 1)) {
    return 0;
  }
  uint64_t cap = d->expected;
  if (!(f & 32)) {
    cap = 1ULL << (10 + (wd >> 3));
    cap += (cap >> 3) * (wd & 7);
  }
  if (cap > 134217728 || (d->window_limit && cap > d->window_limit)) {
    return 0;
  }
  if (cap != d->capacity) {
    free(d->window);
    d->window = NULL;
    d->capacity = 0;
    if (cap) {
      d->window = malloc(cap);
      if (!d->window) {
        return 0;
      }
      d->capacity = cap;
    }
  }
  d->history = d->head = d->total = 0;
  d->rep1 = 1;
  d->rep2 = 4;
  d->rep3 = 8;
  d->ll.valid = d->ml.valid = d->of.valid = d->huff.log = 0;
  d->checksum = f & 4;
  if (d->checksum) {
    ZsHash *h = &d->hash;
    h->used = h->total = 0;
    h->lanes[0] = ZS_P1 + ZS_P2;
    h->lanes[1] = ZS_P2;
    h->lanes[2] = 0;
    h->lanes[3] = 0 - ZS_P1;
  }
  return 1;
}

static int zs_block(ZsDecoder *d) {
  if (d->type == 2) {
    if (!zs_unpack(d)) {
      return 0;
    }
  } else {
    d->used = d->block;
    if (d->type) {
      memset(d->data, d->input[0], d->used);
    } else {
      memcpy(d->data, d->input, d->used);
    }
  }
  d->total += d->used;
  if (d->used > d->capacity || d->total > d->expected ||
      (d->last && d->expected != ZS_UNKNOWN && d->total != d->expected)) {
    return 0;
  }
  if (d->checksum) {
    zs_update(&d->hash, d->data, d->used);
  }
  if (!d->last && d->used) {
    unsigned n = zs_min(d->used, d->capacity - d->head);
    memcpy(d->window + d->head, d->data, n);
    memcpy(d->window, d->data + n, d->used - n);
    d->history = zs_min(d->capacity, d->history + d->used);
    d->head = (d->head + d->used) % d->capacity;
  }
  return 1;
}

enum { ZS_MAGIC, ZS_HEADER, ZS_BLOCK_HEADER, ZS_BODY, ZS_OUTPUT, ZS_CHECK, ZS_SKIP };

static size_t zs_decode(ZsDecoder *d, ZsOut *out, ZsIn *in) {
  if (!d || in->pos > in->size || out->pos > out->size) {
    return ZS_ERROR;
  }
  for (;;) {
    if (d->stage == ZS_OUTPUT) {
      d->pos += zs_drain(out, d->data + d->pos, d->used - d->pos);
      if (d->pos < d->used) {
        return 1;
      }
      d->pos = 0;
      if (d->last && !d->checksum) {
        d->stage = ZS_MAGIC;
        return 0;
      }
      d->stage = d->last ? ZS_CHECK : ZS_BLOCK_HEADER;
      d->need = d->last ? 4 : 3;
    }
    if (d->stage == ZS_SKIP) {
      size_t k = in->size - in->pos;
      if (k > d->need) {
        k = d->need;
      }
      in->pos += k;
      d->need -= k;
      if (d->need) {
        return d->need;
      }
      d->stage = ZS_MAGIC;
      return 0;
    }
    if (d->stage == ZS_MAGIC) {
      d->need = 5;
    }
    d->have += zs_fill(in, d->input + d->have, d->need - d->have);
    if (d->stage == ZS_MAGIC && d->have == 4) {
      unsigned magic = zs_le(d->input, 4);
      if (magic != 0xfd2fb528u && (magic >> 4) != 0x184d2a5) {
        return ZS_ERROR;
      }
    }
    if (d->have < d->need) {
      return d->need - d->have;
    }
    if (d->stage == ZS_MAGIC) {
      unsigned magic = zs_le(d->input, 4);
      if (magic == 0xfd2fb528u) {
        d->need = zs_header(d->input[4]);
      } else if ((magic >> 4) == 0x184d2a5) {
        d->need = 8;
      } else {
        return ZS_ERROR;
      }
      d->stage = ZS_HEADER;
      continue;
    }
    d->have = 0;
    if (d->stage == ZS_HEADER) {
      if (zs_le(d->input, 4) != 0xfd2fb528u) {
        d->stage = ZS_SKIP;
        d->need = zs_le(d->input + 4, 4);
        continue;
      }
      if (!zs_begin(d)) {
        return ZS_ERROR;
      }
      d->stage = ZS_BLOCK_HEADER;
      d->need = 3;
    } else if (d->stage == ZS_BLOCK_HEADER) {
      unsigned x = zs_le(d->input, 3);
      d->last = x & 1;
      d->type = (x >> 1) & 3;
      d->block = x >> 3;
      if (d->type == 3 || d->block > ZS_BLOCK || d->block > d->capacity) {
        return ZS_ERROR;
      }
      d->stage = ZS_BODY;
      d->need = d->type == 1 ? 1 : d->block;
    } else if (d->stage == ZS_BODY) {
      if (!zs_block(d)) {
        return ZS_ERROR;
      }
      d->stage = ZS_OUTPUT;
    } else {
      if (zs_le(d->input, 4) != zs_digest(&d->hash)) {
        return ZS_ERROR;
      }
      d->stage = ZS_MAGIC;
      return 0;
    }
  }
}
