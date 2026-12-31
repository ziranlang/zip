/* Portable bzip2 blocks. All workspace belongs to one call. */
#include "bzip.h"
#include <stdlib.h>
#include <string.h>

enum { BZ_SYMBOLS = 258, BZ_SPAN = 50, BZ_GROUPS = 6, BZ_BITS = 20 };

typedef struct {
  uint8_t *data;
  size_t size, capacity, limit;
  ZcStatus status;
} BzBuffer;

static int bz_space(BzBuffer *b, size_t n) {
  if (b->status != ZC_OK) {
    return 0;
  }
  if (n > b->limit - b->size) {
    b->status = ZC_LIMIT;
    return 0;
  }
  size_t need = b->size + n;
  if (need <= b->capacity) {
    return 1;
  }
  size_t cap = b->capacity ? b->capacity : 256;
  while (cap < need && cap <= SIZE_MAX / 2) {
    cap *= 2;
  }
  if (cap < need) {
    cap = need;
  }
  if (cap > b->limit) {
    cap = b->limit;
  }
  uint8_t *grown = realloc(b->data, cap);
  if (!grown) {
    b->status = ZC_MEMORY;
    return 0;
  }
  b->capacity = cap;
  b->data = grown;
  return 1;
}

static uint8_t *bz_result(BzBuffer *b, size_t *size, ZcStatus *status) {
  if (b->status == ZC_OK && !b->data) {
    b->data = malloc(1);
    if (!b->data) {
      b->status = ZC_MEMORY;
    }
  }
  if (status) {
    *status = b->status;
  }
  if (b->status != ZC_OK) {
    free(b->data);
    *size = 0;
    return NULL;
  }
  *size = b->size;
  return b->data;
}

/* The bzip2 checksum shifts the high bit out first. */
static void bz_crc_table(uint32_t table[256]) {
  for (unsigned i = 0; i < 256; ++i) {
    uint32_t v = (uint32_t)i << 24;
    for (int j = 0; j < 8; ++j) {
      v = (v << 1) ^ ((v >> 31) ? 0x04c11db7u : 0);
    }
    table[i] = v;
  }
}

static uint32_t bz_crc(const uint32_t table[256], const uint8_t *p, size_t n) {
  uint32_t crc = UINT32_MAX;
  for (size_t i = 0; i < n; ++i) {
    crc = (crc << 8) ^ table[(crc >> 24) ^ p[i]];
  }
  return ~crc;
}

static uint32_t bz_join(uint32_t stream, uint32_t block) {
  return ((stream << 1) | (stream >> 31)) ^ block;
}

typedef struct {
  const uint8_t *data;
  size_t pos, size;
  uint64_t bits;
  unsigned left;
  int short_input;
} BzReader;

static uint32_t bz_take(BzReader *in, unsigned width) {
  while (in->left < width) {
    if (in->pos == in->size) {
      in->short_input = 1;
      return 0;
    }
    in->bits = (in->bits << 8) | in->data[in->pos++];
    in->left += 8;
  }
  in->left -= width;
  return (uint32_t)(in->bits >> in->left) & (UINT32_MAX >> (32 - width));
}

typedef struct {
  uint32_t first[BZ_BITS + 1];
  unsigned short count[BZ_BITS + 1], offset[BZ_BITS + 1], symbols[BZ_SYMBOLS];
  unsigned min, max;
} BzTree;

/* Symbols of one width are consecutive, ordered by their alphabet index. */
static int bz_tree(BzReader *in, BzTree *tree, unsigned n) {
  unsigned char lengths[BZ_SYMBOLS];
  int length = (int)bz_take(in, 5);
  memset(tree, 0, sizeof *tree);
  tree->min = BZ_BITS;
  for (unsigned i = 0; i < n; ++i) {
    for (;;) {
      if (length < 1 || length > BZ_BITS || in->short_input) {
        return 0;
      }
      if (!bz_take(in, 1)) {
        break;
      }
      length += bz_take(in, 1) ? -1 : 1;
    }
    lengths[i] = (unsigned char)length;
    tree->count[length]++;
    if ((unsigned)length < tree->min) {
      tree->min = (unsigned)length;
    }
    if ((unsigned)length > tree->max) {
      tree->max = (unsigned)length;
    }
  }
  unsigned code = 0, at = 0;
  for (unsigned len = 1; len <= tree->max; ++len) {
    tree->first[len] = code;
    tree->offset[len] = (unsigned short)at;
    if (code + tree->count[len] > (1u << len)) {
      return 0;
    }
    for (unsigned j = 0; j < n; ++j) {
      if (lengths[j] == len) {
        tree->symbols[at++] = (unsigned short)j;
      }
    }
    code = (code + tree->count[len]) << 1;
  }
  return !in->short_input;
}

static unsigned bz_symbol(BzReader *in, const BzTree *tree) {
  unsigned code = bz_take(in, tree->min);
  for (unsigned len = tree->min; len <= tree->max; ++len) {
    unsigned idx = code - tree->first[len];
    if (idx < tree->count[len]) {
      return tree->symbols[tree->offset[len] + idx];
    }
    if (len < tree->max) {
      code = (code << 1) | bz_take(in, 1);
    }
  }
  return BZ_SYMBOLS;
}

static uint8_t bz_front(uint8_t *alphabet, unsigned index) {
  uint8_t value = alphabet[index];
  memmove(alphabet + 1, alphabet, index);
  alphabet[0] = value;
  return value;
}

/* Fixed distances for decoding legacy randomized streams. BZ2_rNums
 * from libbzip2 1.0.8, stored here as 16-bit values. See BZIP2-LICENSE. */
static const uint16_t bz_distances[512] = {
    619, 720, 127, 481, 931, 816, 813, 233, 566, 247, 985, 724, 205, 454, 863, 491, 741,
    242, 949, 214, 733, 859, 335, 708, 621, 574, 73,  654, 730, 472, 419, 436, 278, 496,
    867, 210, 399, 680, 480, 51,  878, 465, 811, 169, 869, 675, 611, 697, 867, 561, 862,
    687, 507, 283, 482, 129, 807, 591, 733, 623, 150, 238, 59,  379, 684, 877, 625, 169,
    643, 105, 170, 607, 520, 932, 727, 476, 693, 425, 174, 647, 73,  122, 335, 530, 442,
    853, 695, 249, 445, 515, 909, 545, 703, 919, 874, 474, 882, 500, 594, 612, 641, 801,
    220, 162, 819, 984, 589, 513, 495, 799, 161, 604, 958, 533, 221, 400, 386, 867, 600,
    782, 382, 596, 414, 171, 516, 375, 682, 485, 911, 276, 98,  553, 163, 354, 666, 933,
    424, 341, 533, 870, 227, 730, 475, 186, 263, 647, 537, 686, 600, 224, 469, 68,  770,
    919, 190, 373, 294, 822, 808, 206, 184, 943, 795, 384, 383, 461, 404, 758, 839, 887,
    715, 67,  618, 276, 204, 918, 873, 777, 604, 560, 951, 160, 578, 722, 79,  804, 96,
    409, 713, 940, 652, 934, 970, 447, 318, 353, 859, 672, 112, 785, 645, 863, 803, 350,
    139, 93,  354, 99,  820, 908, 609, 772, 154, 274, 580, 184, 79,  626, 630, 742, 653,
    282, 762, 623, 680, 81,  927, 626, 789, 125, 411, 521, 938, 300, 821, 78,  343, 175,
    128, 250, 170, 774, 972, 275, 999, 639, 495, 78,  352, 126, 857, 956, 358, 619, 580,
    124, 737, 594, 701, 612, 669, 112, 134, 694, 363, 992, 809, 743, 168, 974, 944, 375,
    748, 52,  600, 747, 642, 182, 862, 81,  344, 805, 988, 739, 511, 655, 814, 334, 249,
    515, 897, 955, 664, 981, 649, 113, 974, 459, 893, 228, 433, 837, 553, 268, 926, 240,
    102, 654, 459, 51,  686, 754, 806, 760, 493, 403, 415, 394, 687, 700, 946, 670, 656,
    610, 738, 392, 760, 799, 887, 653, 978, 321, 576, 617, 626, 502, 894, 679, 243, 440,
    680, 879, 194, 572, 640, 724, 926, 56,  204, 700, 707, 151, 457, 449, 797, 195, 791,
    558, 945, 679, 297, 59,  87,  824, 713, 663, 412, 693, 342, 606, 134, 108, 571, 364,
    631, 212, 174, 643, 304, 329, 343, 97,  430, 751, 497, 314, 983, 374, 822, 928, 140,
    206, 73,  263, 980, 736, 876, 478, 430, 305, 170, 514, 364, 692, 829, 82,  855, 953,
    676, 246, 369, 970, 294, 750, 807, 827, 150, 790, 288, 923, 804, 378, 215, 828, 592,
    281, 565, 555, 710, 82,  896, 831, 547, 261, 524, 462, 293, 465, 502, 56,  661, 821,
    976, 991, 658, 869, 905, 758, 745, 193, 768, 550, 608, 933, 378, 286, 215, 979, 792,
    961, 61,  688, 793, 644, 986, 403, 106, 366, 905, 644, 372, 567, 466, 434, 645, 210,
    389, 550, 919, 135, 780, 773, 635, 389, 707, 100, 626, 958, 165, 504, 920, 176, 193,
    713, 857, 265, 203, 50,  668, 108, 645, 990, 626, 197, 510, 357, 358, 850, 858, 364,
    936, 638,
};

/* The low byte holds the last column of the sorted rotations. Stable counting
 * sort reconstructs the next row number in the remaining bits of each word. */
static ZcStatus bz_restore(BzBuffer *out, uint32_t *rows, unsigned n, unsigned start,
                           unsigned randomized) {
  if (start >= n) {
    return ZC_INVALID;
  }
  unsigned pos[257] = {0};
  for (unsigned i = 0; i < n; ++i) {
    pos[1 + (rows[i] & 255)]++;
  }
  for (unsigned i = 1; i < 256; ++i) {
    pos[i] += pos[i - 1];
  }
  for (unsigned i = 0; i < n; ++i) {
    unsigned c = rows[i] & 255;
    rows[pos[c]++] |= i << 8;
  }
  unsigned repeats = 0, previous = 256, offset = 0, next = bz_distances[0] - 2u;
  for (unsigned i = 0; i < n; ++i) {
    start = rows[start] >> 8;
    unsigned c = rows[start] & 255;
    if (randomized && i == next) {
      c ^= 1;
      offset = (offset + 1) % 512;
      next += bz_distances[offset];
    }
    if (repeats == 4) {
      if (!bz_space(out, c)) {
        return out->status;
      }
      memset(out->data + out->size, (int)previous, c);
      out->size += c;
      repeats = 0;
      previous = 256;
    } else {
      if (out->size == out->capacity && !bz_space(out, 1)) {
        return out->status;
      }
      out->data[out->size++] = (uint8_t)c;
      repeats = c == previous ? repeats + 1 : 1;
      previous = c;
    }
  }
  return repeats == 4 ? ZC_INVALID : ZC_OK;
}

static ZcStatus bz_decode(BzReader *in, BzBuffer *out, uint32_t *rows, unsigned cap,
                          uint8_t *selectors) {
  uint8_t alphabet[256], order[BZ_GROUPS] = {0, 1, 2, 3, 4, 5};
  BzTree tree[BZ_GROUPS];
  unsigned randomized = bz_take(in, 1);
  unsigned start = bz_take(in, 24);
  if (start >= cap) {
    return ZC_INVALID;
  }
  unsigned used = bz_take(in, 16), letters = 0;
  for (unsigned i = 0; i < 16; ++i) {
    if (!(used & (0x8000u >> i))) {
      continue;
    }
    unsigned set = bz_take(in, 16);
    for (unsigned j = 0; j < 16; ++j) {
      if (set & (0x8000u >> j)) {
        alphabet[letters++] = (uint8_t)(16 * i + j);
      }
    }
  }
  unsigned groups = bz_take(in, 3), count = bz_take(in, 15);
  if (!letters || groups < 2 || groups > BZ_GROUPS || !count) {
    return ZC_INVALID;
  }
  for (unsigned i = 0; i < count; ++i) {
    unsigned k = 0;
    while (bz_take(in, 1)) {
      if (++k >= groups) {
        return ZC_INVALID;
      }
    }
    if (in->short_input) {
      return ZC_TRUNCATED;
    }
    selectors[i] = bz_front(order, k);
  }
  for (unsigned i = 0; i < groups; ++i) {
    if (!bz_tree(in, &tree[i], letters + 2)) {
      return ZC_INVALID;
    }
  }
  unsigned n = 0, factor = 1;
  for (unsigned i = 0; i < count; ++i) {
    for (unsigned j = 0; j < BZ_SPAN; ++j) {
      unsigned sym = bz_symbol(in, &tree[selectors[i]]);
      if (in->short_input) {
        return ZC_TRUNCATED;
      }
      if (sym == letters + 1) {
        return bz_restore(out, rows, n, start, randomized);
      }
      if (sym > letters || n == cap) {
        return ZC_INVALID;
      }
      if (sym < 2) {
        unsigned run = (sym + 1) * factor;
        if (run > cap - n) {
          return ZC_INVALID;
        }
        for (unsigned k = 0; k < run; ++k) {
          rows[n++] = alphabet[0];
        }
        factor *= 2;
      } else {
        rows[n++] = bz_front(alphabet, sym - 1);
        factor = 1;
      }
    }
  }
  return ZC_INVALID;
}

static ZcStatus bz_read_part(BzReader *in, BzBuffer *out, ZcBzRead *state,
                             uint32_t **space, const uint32_t table[256]) {
  if (!state->level) {
    /* Stop at the first differing byte. An incomplete valid prefix must
     * be distinguishable from garbage after a complete member. */
    if (bz_take(in, 8) != 'B' || bz_take(in, 8) != 'Z' || bz_take(in, 8) != 'h') {
      return ZC_INVALID;
    }
    unsigned level = bz_take(in, 8);
    if (level < '1' || level > '9') {
      return ZC_INVALID;
    }
    state->level = level - '0';
    return ZC_OK;
  }
  static const uint8_t markers[2][6] = {{0x31, 0x41, 0x59, 0x26, 0x53, 0x59},
                                        {0x17, 0x72, 0x45, 0x38, 0x50, 0x90}};
  unsigned first = bz_take(in, 8);
  unsigned final = first == markers[1][0];
  if (first != markers[final][0]) {
    return ZC_INVALID;
  }
  for (unsigned i = 1; i < 6; ++i) {
    if (bz_take(in, 8) != markers[final][i]) {
      return ZC_INVALID;
    }
  }
  uint32_t crc = bz_take(in, 32);
  if (in->short_input) {
    return ZC_TRUNCATED;
  }
  if (final) {
    if (state->combined != crc) {
      return ZC_INVALID;
    }
    state->finished = 1;
    return ZC_OK;
  }
  unsigned cap = 100000 * state->level;
  if (!*space) {
    *space = malloc(cap * sizeof **space + 32767);
  }
  if (!*space) {
    return ZC_MEMORY;
  }
  size_t before = out->size;
  ZcStatus status = bz_decode(in, out, *space, cap, (uint8_t *)(*space + cap));
  if (status != ZC_OK) {
    return status;
  }
  if (bz_crc(table, out->data + before, out->size - before) != crc) {
    return ZC_INVALID;
  }
  state->combined = bz_join(state->combined, crc);
  return ZC_OK;
}

static uint8_t *bz_read(ZcBzRead *state, const uint8_t *src, size_t length,
                        size_t limit, size_t *size, size_t *consumed, ZcStatus *status,
                        int whole) {
  BzReader in = {.data = src, .size = length, .bits = state->bits, .left = state->left};
  BzBuffer out = {.limit = limit};
  uint32_t check[256], *space = NULL;
  *consumed = 0;
  bz_crc_table(check);
  if (state->level > 9 || state->left > 7 || state->finished) {
    out.status = ZC_INVALID;
  }
  while (out.status == ZC_OK) {
    out.status = bz_read_part(&in, &out, state, &space, check);
    if (in.short_input) {
      out.status = ZC_TRUNCATED;
    }
    if (!whole || state->finished) {
      break;
    }
  }
  free(space);
  uint8_t *result = bz_result(&out, size, status);
  if (result) {
    *consumed = in.pos;
    state->left = in.left;
    state->bits = (unsigned)in.bits & ((1u << in.left) - 1);
  }
  return result;
}

ZIRAN_ZIP_API uint8_t *zc_bzip_read(ZcBzRead *state, const uint8_t *src, size_t length,
                                    size_t limit, size_t *size, size_t *consumed,
                                    ZcStatus *status) {
  return bz_read(state, src, length, limit, size, consumed, status, 0);
}

ZIRAN_ZIP_API uint8_t *zc_bunzip_member(const uint8_t *src, size_t length, size_t limit,
                                        size_t *size, size_t *consumed,
                                        ZcStatus *status) {
  ZcBzRead state = {0};
  return bz_read(&state, src, length, limit, size, consumed, status, 1);
}

typedef struct {
  BzBuffer bytes;
  uint64_t bits;
  unsigned used;
} BzWriter;

static void bz_put(BzWriter *w, unsigned width, uint32_t value) {
  if (w->bytes.status != ZC_OK) {
    return;
  }
  w->bits = (w->bits << width) | value;
  w->used += width;
  while (w->used >= 8) {
    if (w->bytes.size == w->bytes.capacity && !bz_space(&w->bytes, 1)) {
      return;
    }
    w->used -= 8;
    w->bytes.data[w->bytes.size++] = (uint8_t)(w->bits >> w->used);
  }
}

/* Equal prefixes get the same rank. At each pass, shift the sorted rotations
 * back by the prefix length, then stable-sort on the new first half. Equal
 * rotations of periodic inputs need no tie-breaking once the full block fits. */
static uint32_t *bz_rotations(const uint8_t *block, unsigned n) {
  uint32_t *order = malloc(n * sizeof *order);
  uint32_t *work = malloc(3 * n * sizeof *work);
  if (!order || !work) {
    free(order);
    free(work);
    return NULL;
  }
  uint32_t *rank = work, *temp = work + n, *buckets = work + 2 * n;
  unsigned counts[256] = {0};
  for (unsigned i = 0; i < n; ++i) {
    ++counts[block[i]];
  }
  for (unsigned i = 1; i < 256; ++i) {
    counts[i] += counts[i - 1];
  }
  for (unsigned i = n; i; --i) {
    order[--counts[block[i - 1]]] = i - 1;
  }
  unsigned groups = 0;
  for (unsigned i = 0; i < n; ++i) {
    if (!i || block[order[i - 1]] != block[order[i]]) {
      ++groups;
    }
    rank[order[i]] = groups - 1;
  }
  for (unsigned width = 1; groups < n && width < n; width *= 2) {
    memset(buckets, 0, groups * sizeof *buckets);
    for (unsigned i = 0; i < n; ++i) {
      ++buckets[rank[i]];
    }
    for (unsigned i = 1; i < groups; ++i) {
      buckets[i] += buckets[i - 1];
    }
    for (unsigned i = n; i; --i) {
      unsigned p = order[i - 1];
      unsigned start = p < width ? p + n - width : p - width;
      temp[--buckets[rank[start]]] = start;
    }
    groups = 1;
    buckets[temp[0]] = 0;
    for (unsigned i = 1; i < n; ++i) {
      unsigned a = temp[i - 1], b = temp[i];
      if (rank[a] != rank[b] || rank[(a + width) % n] != rank[(b + width) % n]) {
        ++groups;
      }
      buckets[b] = groups - 1;
    }
    memcpy(order, temp, n * sizeof *order);
    uint32_t *old = rank;
    rank = buckets;
    buckets = old;
  }
  free(work);
  return order;
}

static unsigned bz_zeros(uint16_t *symbols, unsigned n, unsigned run) {
  while (run) {
    --run;
    symbols[n++] = (uint16_t)(run & 1);
    run >>= 1;
  }
  return n;
}

static unsigned bz_transform(const uint8_t *block, unsigned n, const uint32_t *order,
                             uint16_t *symbols, uint16_t sets[16], unsigned *start,
                             unsigned *alphabet_size) {
  uint8_t alphabet[256];
  unsigned letters = 0, run = 0, used = 0;
  for (unsigned i = 0; i < n; ++i) {
    sets[block[i] >> 4] |= 0x8000u >> (block[i] & 15);
  }
  for (unsigned i = 0; i < 256; ++i) {
    if (sets[i >> 4] & (0x8000u >> (i & 15))) {
      alphabet[letters++] = (uint8_t)i;
    }
  }
  for (unsigned i = 0; i < n; ++i) {
    if (!order[i]) {
      *start = i;
    }
    uint8_t c = block[order[i] ? order[i] - 1 : n - 1];
    if (c == alphabet[0]) {
      ++run;
      continue;
    }
    used = bz_zeros(symbols, used, run);
    run = 0;
    unsigned k = 1;
    while (alphabet[k] != c) {
      ++k;
    }
    symbols[used++] = (uint16_t)(k + 1);
    bz_front(alphabet, k);
  }
  used = bz_zeros(symbols, used, run);
  symbols[used++] = (uint16_t)(letters + 1);
  *alphabet_size = letters + 2;
  return used;
}

typedef struct {
  unsigned freq[BZ_SYMBOLS], code[BZ_SYMBOLS];
  uint8_t length[BZ_SYMBOLS];
} BzCodes;

/* Pair the lightest two nodes until the root remains. Rebalancing weights
 * prevents overlong codes for very skewed frequency distributions. */
static void bz_lengths(BzCodes *book, unsigned n) {
  unsigned weights[2 * BZ_SYMBOLS], parent[2 * BZ_SYMBOLS];
  for (unsigned i = 0; i < n; ++i) {
    weights[i] = book->freq[i] ? book->freq[i] : 1;
  }
  unsigned root = 2 * n - 2;
  for (;;) {
    memset(parent, 0, sizeof parent);
    for (unsigned i = n; i <= root; ++i) {
      unsigned a = root + 1, b = root + 1;
      weights[root + 1] = UINT32_MAX;
      for (unsigned j = 0; j < i; ++j) {
        if (parent[j]) {
          continue;
        }
        if (weights[j] < weights[a]) {
          b = a;
          a = j;
        } else if (weights[j] < weights[b]) {
          b = j;
        }
      }
      parent[a] = parent[b] = i;
      weights[i] = weights[a] + weights[b];
    }
    unsigned deepest = 0;
    for (unsigned i = 0; i < n; ++i) {
      unsigned depth = 0;
      for (unsigned j = i; j != root; j = parent[j]) {
        ++depth;
      }
      book->length[i] = (uint8_t)depth;
      if (depth > deepest) {
        deepest = depth;
      }
    }
    if (deepest <= 17) {
      break;
    }
    for (unsigned i = 0; i < n; ++i) {
      weights[i] = (weights[i] + 1) / 2;
    }
  }
  unsigned code = 0;
  for (unsigned len = 1; len <= 17; ++len) {
    for (unsigned i = 0; i < n; ++i) {
      if (book->length[i] == len) {
        book->code[i] = code++;
      }
    }
    code <<= 1;
  }
}

/* Fit two alphabets to the actual spans. Start by separating the low MTF
 * indices from the tail. Subsequent passes use the previous code lengths. */
static void bz_codebooks(BzCodes books[2], const uint16_t *symbols, unsigned n,
                         unsigned alphabet, uint8_t *which) {
  unsigned cut = 2 + (alphabet - 2) / 4;
  for (unsigned j = 0; j < alphabet; ++j) {
    books[0].length[j] = j < cut ? 1 : 8;
    books[1].length[j] = j < cut ? 8 : 1;
  }
  for (int pass = 0; pass < 4; ++pass) {
    for (unsigned t = 0; t < 2; ++t) {
      memset(books[t].freq, 0, sizeof books[t].freq);
    }
    for (unsigned i = 0; i < n; i += BZ_SPAN) {
      unsigned end = n - i > BZ_SPAN ? i + BZ_SPAN : n;
      unsigned cost[2] = {0, 0};
      for (unsigned j = i; j < end; ++j) {
        cost[0] += books[0].length[symbols[j]];
        cost[1] += books[1].length[symbols[j]];
      }
      unsigned t = cost[1] < cost[0];
      which[i / BZ_SPAN] = (uint8_t)t;
      for (unsigned j = i; j < end; ++j) {
        ++books[t].freq[symbols[j]];
      }
    }
    for (unsigned t = 0; t < 2; ++t) {
      bz_lengths(&books[t], alphabet);
    }
  }
}

static void bz_emit(BzWriter *w, const uint16_t *symbols, unsigned n, unsigned alphabet,
                    const uint16_t sets[16], unsigned start, uint32_t crc,
                    uint8_t *which) {
  BzCodes books[2];
  bz_codebooks(books, symbols, n, alphabet, which);
  bz_put(w, 24, 0x314159);
  bz_put(w, 24, 0x265359);
  bz_put(w, 32, crc);
  bz_put(w, 1, 0);
  bz_put(w, 24, start);
  for (unsigned i = 0; i < 16; ++i) {
    bz_put(w, 1, sets[i] != 0);
  }
  for (unsigned i = 0; i < 16; ++i) {
    if (sets[i]) {
      bz_put(w, 16, sets[i]);
    }
  }
  unsigned spans = (n + BZ_SPAN - 1) / BZ_SPAN;
  bz_put(w, 3, 2);
  bz_put(w, 15, spans);
  unsigned previous = 0;
  for (unsigned i = 0; i < spans; ++i) {
    if (which[i] != previous) {
      bz_put(w, 1, 1);
    }
    bz_put(w, 1, 0);
    previous = which[i];
  }
  for (unsigned t = 0; t < 2; ++t) {
    unsigned length = books[t].length[0];
    bz_put(w, 5, length);
    for (unsigned i = 0; i < alphabet; ++i) {
      unsigned next = books[t].length[i];
      for (; length < next; ++length) {
        bz_put(w, 2, 2);
      }
      for (; length > next; --length) {
        bz_put(w, 2, 3);
      }
      bz_put(w, 1, 0);
    }
  }
  for (unsigned i = 0; i < n; ++i) {
    BzCodes *book = &books[which[i / BZ_SPAN]];
    bz_put(w, book->length[symbols[i]], book->code[symbols[i]]);
  }
}

static ZcStatus bz_encode(BzWriter *w, const uint8_t *block, unsigned n, uint32_t crc) {
  uint32_t *order = bz_rotations(block, n);
  if (!order) {
    return ZC_MEMORY;
  }
  uint16_t *symbols = malloc((n + 1) * sizeof *symbols);
  if (!symbols) {
    free(order);
    return ZC_MEMORY;
  }
  uint16_t sets[16] = {0};
  unsigned start = 0, alphabet;
  unsigned used = bz_transform(block, n, order, symbols, sets, &start, &alphabet);
  /* The rotation order is dead. Its allocation fits one selector per span. */
  bz_emit(w, symbols, used, alphabet, sets, start, crc, (uint8_t *)order);
  free(symbols);
  free(order);
  return w->bytes.status;
}

static void bz_write_block(BzWriter *out, ZcBzWrite *state) {
  if (!state->started) {
    bz_put(out, 24, 0x425a68);
    bz_put(out, 8, '0' + state->level);
    state->started = 1;
  }
  if (state->size && out->bytes.status == ZC_OK) {
    out->bytes.status = bz_encode(out, state->block, state->size, state->checksum);
    state->combined = bz_join(state->combined, state->checksum);
    state->size = 0;
    state->checksum = 0;
  }
}

static void bz_run(BzWriter *out, ZcBzWrite *state, const uint32_t table[256]) {
  unsigned n = state->run, c = state->byte;
  unsigned literal = n < 4 ? n : 4;
  memset(state->block + state->size, (int)c, literal);
  state->size += literal;
  if (n >= 4) {
    state->block[state->size++] = (uint8_t)(n - 4);
  }
  uint32_t crc = ~state->checksum;
  for (unsigned i = 0; i < n; ++i) {
    crc = (crc << 8) ^ table[(crc >> 24) ^ c];
  }
  state->checksum = ~crc;
  state->run = 0;
  /* Keep room for a full run even if a write ends in its middle. */
  if (state->size >= state->level * 100000u - 19) {
    bz_write_block(out, state);
  }
}

ZIRAN_ZIP_API uint8_t *zc_bzip_write(ZcBzWrite *state, const uint8_t *src,
                                     size_t length, int finish, size_t *size,
                                     ZcStatus *status) {
  BzWriter w = {.bytes = {.limit = SIZE_MAX}, .bits = state->bits, .used = state->left};
  if (state->finished || state->level < 1 || state->level > 9 || state->left > 7 ||
      state->run > 255 || state->byte > 255 ||
      state->size >= state->level * 100000u - 19 || (state->size && !state->block)) {
    w.bytes.status = ZC_INVALID;
    return bz_result(&w.bytes, size, status);
  }
  uint32_t table[256];
  bz_crc_table(table);
  unsigned cap = state->level * 100000u;
  if (length < cap / 2 && state->size + 2 * length + 5 < cap) {
    cap = state->size + 2 * (unsigned)length + 5;
  }
  uint8_t *block = realloc(state->block, cap);
  if (!block) {
    w.bytes.status = ZC_MEMORY;
    return bz_result(&w.bytes, size, status);
  }
  state->block = block;
  unsigned threshold = state->level * 100000u - 19;
  for (size_t i = 0; i < length && w.bytes.status == ZC_OK; ++i) {
    /* A different next byte completes a single literal. Keep the last byte
     * pending so a run can still continue across calls and block boundaries. */
    if (state->run == 1 && state->byte != src[i]) {
      unsigned c = state->byte;
      state->block[state->size++] = (uint8_t)c;
      uint32_t crc = ~state->checksum;
      state->checksum = ~((crc << 8) ^ table[(crc >> 24) ^ c]);
      if (state->size >= threshold) {
        bz_write_block(&w, state);
      }
      state->byte = src[i];
      continue;
    }
    if (state->run && (state->byte != src[i] || state->run == 255)) {
      bz_run(&w, state, table);
    }
    state->byte = src[i];
    ++state->run;
  }
  if (finish) {
    if (state->run && w.bytes.status == ZC_OK) {
      bz_run(&w, state, table);
    }
    bz_write_block(&w, state);
    bz_put(&w, 24, 0x177245);
    bz_put(&w, 24, 0x385090);
    bz_put(&w, 32, state->combined);
    if (w.used) {
      bz_put(&w, 8 - w.used, 0);
    }
    state->finished = 1;
    free(state->block);
    state->block = NULL;
  }
  state->left = w.used;
  if (w.bytes.status == ZC_OK) {
    state->bits = (unsigned)w.bits & ((1u << w.used) - 1);
  }
  return bz_result(&w.bytes, size, status);
}

ZIRAN_ZIP_API uint8_t *zc_bzip(const uint8_t *src, size_t length, int level,
                               size_t *size, ZcStatus *status) {
  ZcBzWrite state = {.level = (unsigned)level};
  return zc_bzip_write(&state, src, length, 1, size, status);
}
