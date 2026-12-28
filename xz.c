/* LZMA, LZMA2 and XZ. The encoder and decoder share one probability model
 * and the same state transitions for matches, repetitions and literals. */
#include "xz.h"
#include <stdlib.h>
#include <string.h>

typedef struct {
  uint8_t *data;
  size_t size, cap, limit;
  uint32_t memory_limit;
  ZcStatus error;
} LzBytes;

static int lz_room(LzBytes *b, size_t n) {
  if (b->error) {
    return 0;
  }
  if (n > b->limit - b->size) {
    b->error = ZC_LIMIT;
    return 0;
  }
  size_t need = b->size + n;
  if (need > b->cap) {
    size_t cap = b->cap ? b->cap : 256;
    while (cap < need && cap <= SIZE_MAX / 2) {
      cap *= 2;
    }
    if (cap < need) {
      cap = need;
    }
    if (cap > b->limit) {
      cap = b->limit;
    }
    uint8_t *p = realloc(b->data, cap);
    if (!p) {
      b->error = ZC_MEMORY;
      return 0;
    }
    b->data = p;
    b->cap = cap;
  }
  return 1;
}

static void lz_put(LzBytes *b, unsigned byte) {
  if (lz_room(b, 1)) {
    b->data[b->size++] = (uint8_t)byte;
  }
}

static void lz_append(LzBytes *b, const uint8_t *data, size_t n) {
  if (n && lz_room(b, n)) {
    memcpy(b->data + b->size, data, n);
    b->size += n;
  }
}

static uint8_t *lz_done(LzBytes *b, size_t *size, ZcStatus *status) {
  if (!b->error && !b->data) {
    b->data = malloc(1);
    if (!b->data) {
      b->error = ZC_MEMORY;
    }
  }
  if (status) {
    *status = b->error;
  }
  if (b->error) {
    free(b->data);
    *size = 0;
    return NULL;
  }
  *size = b->size;
  return b->data;
}

typedef struct {
  const uint8_t *data;
  size_t size, pos;
  ZcStatus error;
} LzInput;

static unsigned lz_get(LzInput *s) {
  if (s->pos == s->size) {
    if (!s->error) {
      s->error = ZC_TRUNCATED;
    }
    return 0;
  }
  return s->data[s->pos++];
}

static unsigned lz_be16(LzInput *s) {
  unsigned high = lz_get(s);
  return high * 256 + lz_get(s);
}

static void lz_put16(LzBytes *b, size_t value) {
  lz_put(b, (unsigned)(value >> 8));
  lz_put(b, (unsigned)value);
}

typedef uint16_t LzProb;

typedef struct {
  LzProb choice[2], low[16][8], mid[16][8], high[256];
} LzLen;

typedef struct {
  LzProb is_match[12][16], repeat[12], group[12][3], long_rep[12][16];
  LzProb literal[16][768], slot[4][64], tail[10][32], align[16];
  LzLen length[2];
  unsigned state;
  uint32_t recent[4];
} LzModel;

typedef struct {
  LzInput *in;
  LzBytes *out;
  uint32_t range, code;
  unsigned carry, cache;
  size_t pending;
} LzRange;

/* Delay a run of 0xff until the next byte determines the carry. */
static void lz_shift(LzRange *r) {
  if (r->code < 0xff000000u || r->carry) {
    unsigned byte = r->cache;
    while (r->pending) {
      lz_put(r->out, byte + r->carry);
      --r->pending;
      byte = 255;
    }
    r->cache = r->code >> 24;
  }
  ++r->pending;
  r->code <<= 8;
  r->carry = 0;
}

/* Zero is an unused probability slot, initialized to even odds on demand.
 * A null slot denotes a direct bit, with no probability update. */
static unsigned lz_bit(LzRange *r, LzProb *prob, unsigned bit) {
  unsigned p = prob && *prob ? *prob : 1024;
  uint32_t split = prob ? (r->range >> 11) * p : r->range >> 1;
  if (r->in) {
    bit = r->code >= split;
  }
  if (bit) {
    r->range = prob ? r->range - split : split;
    if (r->in) {
      r->code -= split;
    } else {
      r->code += split;
      if (r->code < split) {
        r->carry = 1;
      }
    }
    if (prob) {
      *prob = (LzProb)(p - (p >> 5));
    }
  } else {
    r->range = split;
    if (prob) {
      *prob = (LzProb)(p + ((2048 - p) >> 5));
    }
  }
  if (r->range < (1u << 24)) {
    r->range <<= 8;
    if (r->in) {
      r->code = (r->code << 8) | lz_get(r->in);
    } else {
      lz_shift(r);
    }
  }
  return bit;
}

static uint32_t lz_tree(LzRange *r, LzProb *table, unsigned n, int reverse,
                        uint32_t value) {
  uint32_t path = 1, result = 0;
  for (unsigned i = 0; i < n; ++i) {
    unsigned shift = reverse ? i : n - i - 1;
    unsigned bit = lz_bit(r, table ? table + path : NULL, (value >> shift) & 1);
    path = 2 * path + bit;
    result |= (uint32_t)bit << shift;
  }
  return result;
}

static unsigned lz_length(LzRange *r, LzLen *m, unsigned pos, unsigned n) {
  if (!lz_bit(r, m->choice, n >= 10)) {
    return 2 + lz_tree(r, m->low[pos], 3, 0, n - 2);
  }
  if (!lz_bit(r, m->choice + 1, n >= 18)) {
    return 10 + lz_tree(r, m->mid[pos], 3, 0, n - 10);
  }
  return 18 + lz_tree(r, m->high, 8, 0, n - 18);
}

/* Distances are coded minus one. The all-ones value is the LZMA1 marker. */
static uint32_t lz_distance(LzRange *r, LzModel *m, unsigned n, uint32_t d) {
  unsigned slot = d;
  if (d >= 4) {
    unsigned bits = 0;
    for (uint32_t k = d; k > 3; k >>= 1) {
      ++bits;
    }
    slot = 2 * (bits + 1) + ((d >> bits) & 1);
  }
  slot = lz_tree(r, m->slot[n < 5 ? n - 2 : 3], 6, 0, slot);
  if (slot < 4) {
    return slot;
  }
  unsigned bits = slot / 2 - 1;
  uint32_t base = (uint32_t)(2 + (slot & 1)) << bits;
  if (slot < 14) {
    return base | lz_tree(r, m->tail[slot - 4], bits, 1, d);
  }
  uint32_t high = lz_tree(r, NULL, bits - 4, 0, d >> 4);
  return base | (high << 4) | lz_tree(r, m->align, 4, 1, d);
}

typedef struct {
  unsigned length;
  uint32_t distance;
  unsigned byte;
} LzToken;

static void lz_symbol(LzRange *r, LzModel *m, const ZcLzOptions *o,
                      const uint8_t *history, size_t pos, LzToken *t) {
  unsigned st = m->state, ps = (unsigned)pos & ((1u << o->pb) - 1);
  if (!lz_bit(r, &m->is_match[st][ps], t->length != 0)) {
    unsigned prev = pos ? history[pos - 1] : 0;
    unsigned ctx =
        (((unsigned)pos & ((1u << o->lp) - 1)) << o->lc) | (prev >> (8 - o->lc));
    LzProb *table = m->literal[ctx];
    unsigned path = 1, match = st >= 7;
    unsigned guide = match ? history[pos - 1 - m->recent[0]] : 0;
    for (int shift = 7; shift >= 0; --shift) {
      unsigned guess = (guide >> shift) & 1;
      unsigned offset = match ? 256 * (1 + guess) : 0;
      unsigned bit = lz_bit(r, table + offset + path, (t->byte >> shift) & 1);
      if (bit != guess) {
        match = 0;
      }
      path = 2 * path + bit;
    }
    t->byte = path - 256;
    t->length = 0;
    m->state = st < 4 ? 0 : st < 10 ? st - 3 : st - 6;
    return;
  }
  unsigned rep = 0;
  while (rep < 4 && m->recent[rep] != t->distance) {
    ++rep;
  }
  if (!lz_bit(r, m->repeat + st, rep != 4)) {
    t->length = lz_length(r, m->length, ps, t->length);
    t->distance = lz_distance(r, m, t->length, t->distance);
    rep = 3;
    m->state = st < 7 ? 7 : 10;
  } else {
    if (!lz_bit(r, m->group[st], rep != 0)) {
      rep = 0;
      if (!lz_bit(r, &m->long_rep[st][ps], t->length != 1)) {
        t->length = 1;
        t->distance = m->recent[0];
        m->state = st < 7 ? 9 : 11;
        return;
      }
    } else if (!lz_bit(r, m->group[st] + 1, rep >= 2)) {
      rep = 1;
    } else {
      rep = 2 + lz_bit(r, m->group[st] + 2, rep == 3);
    }
    t->distance = m->recent[rep];
    t->length = lz_length(r, m->length + 1, ps, t->length);
    m->state = st < 7 ? 8 : 11;
  }
  for (; rep; --rep) {
    m->recent[rep] = m->recent[rep - 1];
  }
  m->recent[0] = t->distance;
}

static int lz_properties(ZcLzOptions *o, unsigned v) {
  o->lc = v % 9;
  o->lp = v / 9 % 5;
  o->pb = v / 45;
  return o->lc + o->lp <= 4 && o->pb <= 4;
}

static unsigned lz_props(const ZcLzOptions *o) {
  return o->lc + 9 * (o->lp + 5 * o->pb);
}

static ZcStatus lz_read_range(LzInput *s, LzBytes *b, LzModel *m, const ZcLzOptions *o,
                              size_t base, size_t count, int marker) {
  LzRange r = {.in = s, .range = UINT32_MAX};
  if (lz_get(s)) {
    return ZC_INVALID;
  }
  for (unsigned i = 0; i < 4; ++i) {
    r.code = (r.code << 8) | lz_get(s);
  }
  if (s->error) {
    return s->error;
  }
  if (r.code == UINT32_MAX) {
    return ZC_INVALID;
  }
  size_t start = b->size;
  for (;;) {
    size_t n = b->size - start, pos = b->size - base;
    if (n == count && (!marker || (marker == 2 && !r.code))) {
      break;
    }
    LzToken t = {0};
    lz_symbol(&r, m, o, pos ? b->data + base : NULL, pos, &t);
    if (s->error) {
      return s->error;
    }
    if (t.length && t.distance == UINT32_MAX) {
      if (!marker || (marker == 2 && n != count)) {
        return ZC_INVALID;
      }
      break;
    }
    size_t amount = t.length ? t.length : 1;
    if (amount > count - n) {
      return ZC_INVALID;
    }
    int limited = amount > b->limit - b->size;
    if (limited) {
      amount = b->limit - b->size;
    }
    if (!lz_room(b, amount)) {
      return b->error;
    }
    if (!amount) {
      return ZC_LIMIT;
    }
    if (!t.length) {
      b->data[b->size++] = (uint8_t)t.byte;
    } else {
      if (t.distance >= pos || t.distance >= o->dictionary) {
        return ZC_INVALID;
      }
      size_t from = b->size - 1 - t.distance;
      for (unsigned i = 0; i < amount; ++i) {
        b->data[b->size++] = b->data[from++];
      }
    }
    if (limited) {
      return ZC_LIMIT;
    }
  }
  return r.code ? ZC_INVALID : ZC_OK;
}

static ZcStatus lz_read_chunks(LzInput *s, LzBytes *b, LzModel *m, ZcLzOptions o) {
  size_t base = b->size;
  int dictionary = 0, configured = 0;
  for (;;) {
    unsigned control = lz_get(s);
    if (!control) {
      return s->error;
    }
    if (control == 1 || control >= 224) {
      base = b->size;
      dictionary = 1;
      configured = 0;
    }
    if (!dictionary || (control > 2 && control < 128)) {
      return ZC_INVALID;
    }
    size_t amount = lz_be16(s) + 1;
    if (s->error) {
      return s->error;
    }
    if (control < 128) {
      size_t take = amount < s->size - s->pos ? amount : s->size - s->pos;
      if (take > b->limit - b->size) {
        take = b->limit - b->size;
      }
      lz_append(b, s->data + s->pos, take);
      if (!b->error && take != amount) {
        return take == s->size - s->pos ? ZC_TRUNCATED : ZC_LIMIT;
      }
      if (b->error) {
        return b->error;
      }
      s->pos += amount;
      continue;
    }
    amount += (control & 31u) << 16;
    size_t compressed = lz_be16(s) + 1;
    if (control >= 192) {
      unsigned prop = lz_get(s);
      if (!lz_properties(&o, prop)) {
        return ZC_INVALID;
      }
      configured = 1;
    }
    if (s->error) {
      return s->error;
    }
    if (!configured || compressed < 5) {
      return ZC_INVALID;
    }
    size_t available = s->size - s->pos;
    if (available > compressed) {
      available = compressed;
    }
    if (control >= 160) {
      memset(m, 0, sizeof *m);
    }
    LzInput piece = {s->data + s->pos, available, 0, ZC_OK};
    ZcStatus status = lz_read_range(&piece, b, m, &o, base, amount, 0);
    if (status == ZC_TRUNCATED && available < compressed) {
      return status;
    }
    if (status == ZC_TRUNCATED || (!status && piece.pos != compressed)) {
      return ZC_INVALID;
    }
    if (status) {
      return status;
    }
    s->pos += compressed;
  }
}

/* Index candidate positions by a two-, three- or four-byte prefix. Links
 * store position + 1. The ring owns only the most recent 64 Ki positions.
 * Older heads can still supply one match but have no accessible children. */
typedef struct {
  size_t head[32768];
  size_t link[65536][2];
  unsigned width, depth, nice, tree;
} LzSearch;

static unsigned lz_hash(const uint8_t *p, unsigned width) {
  unsigned value = p[0] * 251u + p[1];
  for (unsigned k = 2; k < width; ++k) {
    value = value * 251u + p[k];
  }
  return value & 32767;
}

static void lz_insert(LzSearch *s, const uint8_t *src, size_t pos, size_t end) {
  if (end - pos < s->width) {
    return;
  }
  size_t *head = s->head + lz_hash(src + pos, s->width);
  size_t prev = *head;
  *head = pos + 1;
  size_t *low = s->link[pos & 65535], *high = low + 1;
  if (!s->tree) {
    *low = prev;
    return;
  }
  /* Split the previous binary tree around the new suffix. Equal prefixes
   * at the search threshold can share the old node's two subtrees. */
  size_t limit = end - pos < s->nice ? end - pos : s->nice;
  for (unsigned k = 0; prev && k < s->depth; ++k) {
    size_t j = prev - 1;
    if (pos - j >= 65536) {
      break;
    }
    size_t *children = s->link[j & 65535];
    int cmp = memcmp(src + j, src + pos, limit);
    if (!cmp) {
      *low = children[0];
      *high = children[1];
      return;
    }
    if (cmp < 0) {
      *low = prev;
      low = children + 1;
      prev = *low;
    } else {
      *high = prev;
      high = children;
      prev = *high;
    }
  }
  *low = *high = 0;
}

static void lz_find(LzSearch *search, const LzModel *m, const ZcLzOptions *o,
                    const uint8_t *src, size_t i, size_t end, LzToken *best) {
  size_t limit = end - i > 273 ? 273 : end - i;
  for (unsigned k = 0; k < 4; ++k) {
    if (m->recent[k] >= i) {
      continue;
    }
    size_t j = i - 1 - m->recent[k];
    unsigned n = 0;
    while (n < limit && src[j + n] == src[i + n]) {
      ++n;
    }
    if (n > best->length && (!k || n >= 2)) {
      best->length = n;
      best->distance = m->recent[k];
      if (n == limit || n >= search->nice) {
        return;
      }
    }
  }
  if (limit < search->width) {
    return;
  }
  size_t head = search->head[lz_hash(src + i, search->width)];
  for (unsigned k = 0; head && k < search->depth; ++k) {
    size_t j = head - 1;
    if (i - j > o->dictionary) {
      break;
    }
    unsigned n = 0;
    while (n < limit && src[j + n] == src[i + n]) {
      ++n;
    }
    if (n >= 2 && n > best->length) {
      best->length = n;
      best->distance = (uint32_t)(i - j - 1);
    }
    if (n == limit || n >= search->nice || i - j >= 65536) {
      break;
    }
    int right = search->tree && src[j + n] < src[i + n];
    head = search->link[j & 65535][right];
  }
}

static void lz_write_range(LzBytes *b, LzModel *m, LzSearch *search,
                           const ZcLzOptions *o, const uint8_t *data, size_t start,
                           size_t end, int marker) {
  LzRange r = {.out = b, .range = UINT32_MAX, .pending = 1};
  memset(m, 0, sizeof *m);
  for (size_t i = start; i < end && !b->error;) {
    LzToken t = {.byte = data[i]};
    lz_find(search, m, o, data, i, end, &t);
    lz_insert(search, data, i, end);
    if (o->mode == 2 && t.length >= 2 && t.length < search->nice && i + 1 < end) {
      LzToken after = {0};
      lz_find(search, m, o, data, i + 1, end, &after);
      if (after.length > t.length + 1) {
        t.length = 0;
      }
    }
    lz_symbol(&r, m, o, data, i, &t);
    size_t next = i + (t.length ? t.length : 1);
    while (++i < next) {
      lz_insert(search, data, i, end);
    }
  }
  if (marker && !b->error) {
    LzToken stop = {.length = 2, .distance = UINT32_MAX};
    lz_symbol(&r, m, o, data, end, &stop);
  }
  for (unsigned i = 0; i < 5; ++i) {
    lz_shift(&r);
  }
}

static ZcStatus lz_write_payload(LzBytes *b, const uint8_t *data, size_t size,
                                 const ZcLzOptions *o, int chunks) {
  LzModel *m = malloc(sizeof *m);
  LzSearch *search = calloc(1, sizeof *search);
  if (search) {
    search->width = o->finder ? o->finder & 15 : 3;
    search->tree = o->finder >= 16;
    search->depth = o->depth ? o->depth : 32;
    search->nice = o->nice ? o->nice : 273;
  }
  if (!m || !search) {
    b->error = ZC_MEMORY;
  } else if (!chunks) {
    lz_write_range(b, m, search, o, data, 0, size, 1);
  } else {
    LzBytes part = {.limit = SIZE_MAX};
    int properties = 0;
    for (size_t pos = 0; pos < size && !b->error;) {
      size_t n = size - pos > 65536 ? 65536 : size - pos;
      part.size = 0;
      lz_write_range(&part, m, search, o, data, pos, pos + n, 0);
      if (part.error) {
        b->error = part.error;
        break;
      }
      /* LZMA2 represents incompressible chunks with control 1 or 2. */
      if (part.size + 2 + !properties >= n) {
        lz_put(b, pos ? 2 : 1);
        lz_put16(b, n - 1);
        lz_append(b, data + pos, n);
      } else {
        lz_put(b, !pos ? 224 : properties ? 160 : 192);
        lz_put16(b, n - 1);
        lz_put16(b, part.size - 1);
        if (!properties) {
          lz_put(b, lz_props(o));
        }
        properties = 1;
        lz_append(b, part.data, part.size);
      }
      pos += n;
    }
    free(part.data);
    lz_put(b, 0);
  }
  free(m);
  free(search);
  return b->error;
}

#include "../crypto/digest32.h"

static const uint8_t xz_magic[6] = {0xfd, '7', 'z', 'X', 'Z', 0};

static uint32_t xz_int(const uint8_t *p) {
  return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void xz_put_int(LzBytes *b, uint32_t v) {
  for (unsigned i = 0; i < 4; ++i) {
    lz_put(b, v >> (i * 8));
  }
}

static uint32_t xz_crc32(const uint8_t *p, size_t size) {
  uint32_t v = UINT32_MAX;
  for (size_t i = 0; i < size; ++i) {
    v ^= p[i];
    for (unsigned j = 0; j < 8; ++j) {
      v = (v >> 1) ^ ((v & 1) ? 0xedb88320u : 0);
    }
  }
  return ~v;
}

static void xz_crc_put(LzBytes *b, size_t start) {
  if (!b->error) {
    xz_put_int(b, xz_crc32(b->data + start, b->size - start));
  }
}

static int xz_known_check(unsigned id) {
  return id == 0 || id == 1 || id == 4 || id == 10;
}

static unsigned xz_check(uint8_t *dst, unsigned id, const uint8_t *p, size_t n) {
  if (!id) {
    return 0;
  }
  if (id == 10) {
    uint32_t digest[8];
    zx_digest32_words(ZX_CRYPTO_SHA256, p, n, digest);
    for (unsigned i = 0; i < 32; ++i) {
      dst[i] = (uint8_t)(digest[i / 4] >> (24 - i % 4 * 8));
    }
    return 32;
  }
  if (id == 1) {
    uint32_t v = xz_crc32(p, n);
    for (unsigned i = 0; i < 4; ++i) {
      dst[i] = (uint8_t)(v >> (i * 8));
    }
    return 4;
  }
  uint64_t v = UINT64_MAX;
  for (size_t i = 0; i < n; ++i) {
    v ^= p[i];
    for (unsigned j = 0; j < 8; ++j) {
      v = (v >> 1) ^ ((v & 1) ? UINT64_C(0xc96c5795d7870f42) : 0);
    }
  }
  v = ~v;
  for (unsigned i = 0; i < 8; ++i) {
    dst[i] = (uint8_t)(v >> (i * 8));
  }
  return 8;
}

static void xz_vli(LzBytes *b, uint64_t value) {
  while (value >= 128) {
    lz_put(b, (unsigned)value | 128);
    value >>= 7;
  }
  lz_put(b, (unsigned)value);
}

static uint64_t xz_take_vli(LzInput *s) {
  uint64_t v = 0;
  for (unsigned shift = 0; shift < 63; shift += 7) {
    unsigned byte = lz_get(s);
    if (s->error) {
      return 0;
    }
    v |= (uint64_t)(byte & 127) << shift;
    if (!(byte & 128)) {
      if (shift && !byte) {
        s->error = ZC_INVALID;
      }
      return v;
    }
  }
  s->error = ZC_INVALID;
  return 0;
}

static uint32_t xz_dictionary(unsigned code) {
  return code == 40 ? UINT32_MAX : (uint32_t)(2 + (code & 1)) << (code / 2 + 11);
}

static unsigned xz_dictionary_code(uint32_t n) {
  unsigned code = 0;
  while (xz_dictionary(code) < n) {
    ++code;
  }
  return code;
}

static void xz_undelta(uint8_t *p, size_t n, unsigned dist) {
  if (dist) {
    for (size_t k = dist; k < n; ++k) {
      p[k] += p[k - dist];
    }
  }
}

static ZcStatus xz_payload(LzBytes *b, const uint8_t *p, size_t n, const ZcLzOptions *o,
                           int chunks) {
  if (!n || !o->delta) {
    return lz_write_payload(b, p, n, o, chunks);
  }
  uint8_t *buf = malloc(n);
  if (!buf) {
    return ZC_MEMORY;
  }
  for (size_t i = 0; i < n; ++i) {
    buf[i] = p[i] - (i < o->delta ? 0 : p[i - o->delta]);
  }
  ZcStatus status = lz_write_payload(b, buf, n, o, chunks);
  free(buf);
  return status;
}

/* Index records are kept in their canonical encoded form. Comparing the
 * exact bytes also checks variable length integers and record ordering. */
static void xz_index(LzBytes *b, size_t count, const LzBytes *records, unsigned id) {
  size_t start = b->size;
  lz_put(b, 0);
  xz_vli(b, count);
  lz_append(b, records->data, records->size);
  while (!b->error && (b->size - start) % 4) {
    lz_put(b, 0);
  }
  xz_crc_put(b, start);
  if (b->error) {
    return;
  }
  size_t back = (b->size - start) / 4 - 1;
  if (back > UINT32_MAX) {
    b->error = ZC_LIMIT;
    return;
  }
  uint8_t footer[6] = {0};
  for (unsigned i = 0; i < 4; ++i) {
    footer[i] = (uint8_t)(back >> (8 * i));
  }
  footer[5] = (uint8_t)id;
  xz_put_int(b, xz_crc32(footer, 6));
  lz_append(b, footer, 6);
  lz_put(b, 'Y');
  lz_put(b, 'Z');
}

static void xz_header(LzBytes *b, unsigned check) {
  lz_append(b, xz_magic, sizeof xz_magic);
  lz_put(b, 0);
  lz_put(b, check);
  xz_crc_put(b, 6);
}

static void xz_block_header(LzBytes *b, const ZcLzOptions *o) {
  size_t block = b->size;
  lz_put(b, 2);
  lz_put(b, o->delta ? 1 : 0);
  if (o->delta) {
    lz_put(b, 3);
    lz_put(b, 1);
    lz_put(b, o->delta - 1);
  }
  lz_put(b, 33);
  lz_put(b, 1);
  lz_put(b, xz_dictionary_code(o->dictionary));
  while (!b->error && b->size % 4) {
    lz_put(b, 0);
  }
  xz_crc_put(b, block);
}

static ZcStatus xz_write_block(LzBytes *b, const uint8_t *data, size_t size,
                               const ZcLzOptions *o, unsigned check, LzBytes *records) {
  size_t block = b->size;
  ZcStatus status = xz_payload(b, data, size, o, 1);
  if (status) {
    return status;
  }
  uint8_t digest[32];
  unsigned n = xz_check(digest, check, data, size);
  xz_vli(records, b->size - block + 12 + n);
  xz_vli(records, size);
  while (!b->error && b->size % 4) {
    lz_put(b, 0);
  }
  lz_append(b, digest, n);
  return records->error ? records->error : b->error;
}

static ZcStatus xz_write(LzBytes *b, const uint8_t *data, size_t size,
                         const ZcLzOptions *o, unsigned check) {
  if (!xz_known_check(check)) {
    return ZC_INVALID;
  }
  xz_header(b, check);
  LzBytes records = {.limit = SIZE_MAX};
  if (size && !b->error) {
    xz_block_header(b, o);
    if (!b->error) {
      b->error = xz_write_block(b, data, size, o, check, &records);
    }
  }
  if (!b->error) {
    xz_index(b, size != 0, &records, check);
  }
  free(records.data);
  return b->error;
}

static ZcStatus xz_block(LzInput *s, LzBytes *b, LzModel *m, unsigned check,
                         LzBytes *records) {
  size_t start = s->pos, base = b->size;
  const uint8_t *header = s->data + start;
  size_t length = (header[0] + 1u) * 4;
  if (length > s->size - start) {
    return ZC_TRUNCATED;
  }
  if (xz_crc32(header, length - 4) != xz_int(header + length - 4)) {
    return ZC_INVALID;
  }
  LzInput h = {header, length - 4, 2, ZC_OK};
  unsigned flags = header[1];
  if ((flags & 60) || (flags & 3) > 1) {
    return ZC_INVALID;
  }
  uint64_t packed = (flags & 64) ? xz_take_vli(&h) : 0;
  uint64_t raw = (flags & 128) ? xz_take_vli(&h) : 0;
  ZcLzOptions o = {0};
  if (flags & 1) {
    if (xz_take_vli(&h) != 3 || xz_take_vli(&h) != 1) {
      return ZC_INVALID;
    }
    o.delta = lz_get(&h) + 1;
  }
  if (xz_take_vli(&h) != 33 || xz_take_vli(&h) != 1) {
    return ZC_INVALID;
  }
  unsigned dict = lz_get(&h);
  if (h.error || dict > 40) {
    return ZC_INVALID;
  }
  o.dictionary = xz_dictionary(dict);
  /* Match the reference decoder's advertised memory requirement, including
   * the stream, range decoder and optional delta filter state. */
  if (b->memory_limit != UINT32_MAX &&
      (uint64_t)o.dictionary + 66200 + (o.delta ? 352 : 0) > b->memory_limit) {
    return ZC_MEMORY;
  }
  while (h.pos < h.size) {
    if (lz_get(&h)) {
      return ZC_INVALID;
    }
  }
  s->pos += length;
  ZcStatus status = lz_read_chunks(s, b, m, o);
  if (status) {
    if (b->size > base) {
      xz_undelta(b->data + base, b->size - base, o.delta);
    }
    return status;
  }
  size_t n = b->size - base, bytes = s->pos - start;
  if (((flags & 64) && packed != bytes - length) || ((flags & 128) && raw != n)) {
    return ZC_INVALID;
  }
  uint8_t *data = n ? b->data + base : NULL;
  xz_undelta(data, n, o.delta);
  while (s->pos % 4) {
    if (lz_get(s)) {
      return ZC_INVALID;
    }
    if (s->error) {
      return s->error;
    }
  }
  uint8_t digest[32];
  unsigned k = xz_check(digest, check, data, n);
  if (k > s->size - s->pos) {
    return ZC_TRUNCATED;
  }
  if (memcmp(s->data + s->pos, digest, k)) {
    return ZC_INVALID;
  }
  s->pos += k;
  xz_vli(records, bytes + k);
  xz_vli(records, n);
  return records->error;
}

static ZcStatus xz_read(LzInput *s, LzBytes *b, LzModel *m) {
  if (memcmp(s->data, xz_magic, s->size < 6 ? s->size : 6)) {
    return ZC_INVALID;
  }
  if (s->size < 12) {
    return ZC_TRUNCATED;
  }
  unsigned check = s->data[7];
  if (s->data[6] || !xz_known_check(check) ||
      xz_crc32(s->data + 6, 2) != xz_int(s->data + 8)) {
    return ZC_INVALID;
  }
  s->pos = 12;
  LzBytes records = {.limit = SIZE_MAX}, expected = {.limit = SIZE_MAX};
  size_t count = 0;
  ZcStatus status = ZC_OK;
  while (s->pos < s->size && s->data[s->pos]) {
    status = xz_block(s, b, m, check, &records);
    if (status) {
      break;
    }
    ++count;
  }
  if (!status) {
    xz_index(&expected, count, &records, check);
    size_t n = s->size - s->pos;
    if (expected.error) {
      status = expected.error;
    } else if (memcmp(s->data + s->pos, expected.data,
                      n < expected.size ? n : expected.size)) {
      status = ZC_INVALID;
    } else if (n < expected.size) {
      status = ZC_TRUNCATED;
    } else {
      s->pos += expected.size;
    }
  }
  free(records.data);
  free(expected.data);
  return status;
}

static int lz_options(const ZcLzOptions *o) {
  return o && o->dictionary >= 4096 && o->lc <= 4 && o->lp <= 4 - o->lc && o->pb <= 4 &&
         o->delta <= 256 && o->mode <= 2 &&
         (!o->finder || o->finder == 3 || o->finder == 4 ||
          (o->finder >= 18 && o->finder <= 20)) &&
         (!o->nice || (o->nice >= 2 && o->nice <= 273));
}

ZIRAN_ZIP_API uint8_t *zc_lz_encode(const uint8_t *p, size_t n, ZcLzFormat fmt,
                                    const ZcLzOptions *o, unsigned check, size_t *size,
                                    ZcStatus *status) {
  LzBytes b = {.limit = SIZE_MAX};
  if (!lz_options(o) || (n && !p) || (fmt != ZC_XZ && check)) {
    b.error = ZC_INVALID;
  } else if (fmt == ZC_XZ) {
    b.error = xz_write(&b, p, n, o, check);
  } else if (fmt == ZC_ALONE && !o->delta) {
    lz_put(&b, lz_props(o));
    xz_put_int(&b, o->dictionary);
    for (unsigned i = 0; i < 8; ++i) {
      lz_put(&b, 255);
    }
    if (!b.error) {
      b.error = xz_payload(&b, p, n, o, 0);
    }
  } else if (fmt == ZC_RAW1 || fmt == ZC_RAW2) {
    b.error = xz_payload(&b, p, n, o, fmt == ZC_RAW2);
  } else {
    b.error = ZC_INVALID;
  }
  return lz_done(&b, size, status);
}

static ZcStatus lz_alone(LzInput *s, LzBytes *b, LzModel *m) {
  ZcLzOptions o = {0};
  if (!lz_properties(&o, lz_get(s))) {
    return ZC_INVALID;
  }
  if (s->size < 13) {
    return ZC_TRUNCATED;
  }
  o.dictionary = xz_int(s->data + 1);
  if (o.dictionary < 4096) {
    o.dictionary = 4096;
  }
  uint64_t n = xz_int(s->data + 5) | ((uint64_t)xz_int(s->data + 9) << 32);
  if (b->memory_limit != UINT32_MAX &&
      (uint64_t)o.dictionary + 66016 > b->memory_limit) {
    return ZC_MEMORY;
  }
  s->pos = 13;
  if (n == UINT64_MAX) {
    return lz_read_range(s, b, m, &o, 0, SIZE_MAX, 1);
  }
  if (n > SIZE_MAX) {
    return ZC_LIMIT;
  }
  return lz_read_range(s, b, m, &o, 0, (size_t)n, 2);
}

/* Streaming consumers replay a member prefix and retain only the new
 * output. These bytes are provisional until the last block check and
 * stream index have arrived. Ordinary decodes never expose partial data. */
static uint8_t *lz_prefix(const uint8_t *p, size_t n, ZcLzFormat fmt,
                          const ZcLzOptions *o, size_t limit, uint32_t memory_limit,
                          int partial, size_t *size, size_t *used, ZcStatus *status) {
  LzInput s = {p, n, 0, ZC_OK};
  LzBytes b = {.limit = limit, .memory_limit = memory_limit};
  LzModel *m = calloc(1, sizeof *m);
  *used = 0;
  if (!m) {
    b.error = ZC_MEMORY;
  } else if (!n) {
    b.error = ZC_TRUNCATED;
  } else if (!p) {
    b.error = ZC_INVALID;
  } else {
    if (fmt == ZC_AUTO) {
      fmt = p[0] == xz_magic[0] ? ZC_XZ : ZC_ALONE;
    }
    if (fmt == ZC_XZ) {
      b.error = xz_read(&s, &b, m);
    } else if (fmt == ZC_ALONE) {
      b.error = lz_alone(&s, &b, m);
    } else if ((fmt == ZC_RAW1 || fmt == ZC_RAW2) && lz_options(o)) {
      b.error = fmt == ZC_RAW2 ? lz_read_chunks(&s, &b, m, *o)
                               : lz_read_range(&s, &b, m, o, 0, SIZE_MAX, 1);
      xz_undelta(b.data, b.size, o->delta);
    } else {
      b.error = ZC_INVALID;
    }
  }
  free(m);
  if (partial && (b.error == ZC_LIMIT || b.error == ZC_TRUNCATED)) {
    ZcStatus why = b.error;
    b.error = ZC_OK;
    uint8_t *bytes = lz_done(&b, size, status);
    if (bytes && status) {
      *status = why;
    }
    return bytes;
  }
  uint8_t *result = lz_done(&b, size, status);
  if (result) {
    *used = s.pos;
  }
  return result;
}

ZIRAN_ZIP_API uint8_t *zc_lz_decode(const uint8_t *p, size_t n, ZcLzFormat fmt,
                                    const ZcLzOptions *o, size_t limit, size_t *size,
                                    size_t *used, ZcStatus *status) {
  return lz_prefix(p, n, fmt, o, limit, UINT32_MAX, 0, size, used, status);
}
