#include "deflate.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
  const unsigned char *input;
  size_t length, offset;
  unsigned bits, count;
  size_t produced, expected, used;
  ZiranZipChunk chunk;
  void *state;
  ZiranZipInput more;
  void *source;
  /* An optional caller-owned history buffer also serves as the output chunk. */
  unsigned char *ring;
  size_t capacity;
  const char *error;
  int exhausted;
  /* Only produced bytes are read. Leave the history and output uninitialized. */
  unsigned char window[32768], output[16384];
} Inflate;

static void start_inflate(Inflate *stream, size_t expected, ZiranZipChunk chunk,
                          void *state) {
  memset(stream, 0, offsetof(Inflate, window));
  stream->expected = expected;
  stream->chunk = chunk;
  stream->state = state;
}

typedef struct {
  unsigned short count[16], symbols[288];
} Huffman;

/* Whether there is another byte of input. */
static int has_input(Inflate *stream) {
  if (stream->offset == stream->length && stream->more && !stream->exhausted) {
    stream->offset = 0;
    stream->length = stream->more(stream->source, &stream->input);
    stream->exhausted = !stream->length;
  }
  return stream->offset != stream->length;
}

static int bits(Inflate *stream, unsigned count) {
  while (stream->count < count) {
    if (!has_input(stream)) {
      return -1;
    }
    stream->bits |= (unsigned)stream->input[stream->offset++] << stream->count;
    stream->count += 8;
  }
  unsigned result = stream->bits & ((1u << count) - 1);
  stream->bits >>= count;
  stream->count -= count;
  return (int)result;
}

static int tree(Huffman *table, const unsigned char *lengths, unsigned count,
                int complete) {
  memset(table, 0, sizeof *table);
  unsigned maximum = 0;
  for (unsigned at = 0; at < count; at++) {
    unsigned length = lengths[at];
    if (length > 15) {
      return 0;
    }
    table->count[length]++;
    if (length > maximum) {
      maximum = length;
    }
  }
  int left = 1;
  for (unsigned length = 1; length <= 15; length++) {
    left = left * 2 - table->count[length];
    if (left < 0) {
      return 0;
    }
  }
  if (left && (complete || maximum > 1)) {
    return 0;
  }
  unsigned offsets[16] = {0};
  for (unsigned length = 1; length < 15; length++) {
    offsets[length + 1] = offsets[length] + table->count[length];
  }
  for (unsigned at = 0; at < count; at++) {
    unsigned length = lengths[at];
    if (length) {
      table->symbols[offsets[length]++] = (unsigned short)at;
    }
  }
  return 1;
}

static int symbol(Inflate *stream, const Huffman *table) {
  unsigned code = 0, first = 0, index = 0;
  for (unsigned length = 1; length <= 15; length++) {
    int bit = bits(stream, 1);
    if (bit < 0) {
      return -1;
    }
    code |= (unsigned)bit;
    unsigned count = table->count[length];
    if (code >= first && code - first < count) {
      return table->symbols[index + code - first];
    }
    index += count;
    first = (first + count) << 1;
    code <<= 1;
  }
  return -1;
}

static int flush_output(Inflate *stream) {
  size_t length = stream->used;
  stream->used = 0;
  return !stream->chunk ||
         stream->chunk(stream->state, stream->ring ? stream->ring : stream->output,
                       length);
}

static int output(Inflate *stream, unsigned char byte) {
  if (stream->produced == stream->expected) {
    return 0;
  }
  if (stream->ring) {
    if (stream->used == stream->capacity && !flush_output(stream)) {
      return -1;
    }
    stream->ring[stream->used++] = byte;
    stream->produced++;
    return 1;
  }
  stream->window[stream->produced++ & 32767] = byte;
  stream->output[stream->used++] = byte;
  if (stream->used == sizeof stream->output && !flush_output(stream)) {
    return -1;
  }
  return 1;
}

/* Stored bytes still belong to the history of subsequent compressed blocks.
 * An output chunk that began with bytes of the caller can span the end of the
 * history, so a copy ends there too. */
static int stored_bytes(Inflate *stream, size_t remaining) {
  unsigned char *out = stream->ring ? stream->ring : stream->output;
  size_t capacity = stream->ring ? stream->capacity : sizeof stream->output;
  while (remaining) {
    if (!has_input(stream)) {
      return 0;
    }
    /* inflateBack obtains input before flushing the caller's window. A rejected
     * window must leave the next byte available to the caller. */
    if (stream->used == capacity && !flush_output(stream)) {
      return -1;
    }
    size_t count = stream->length - stream->offset;
    if (count > remaining) {
      count = remaining;
    }
    if (count > capacity - stream->used) {
      count = capacity - stream->used;
    }
    size_t cursor = stream->produced & 32767;
    if (!stream->ring && count > sizeof stream->window - cursor) {
      count = sizeof stream->window - cursor;
    }
    const unsigned char *input = stream->input + stream->offset;
    memcpy(out + stream->used, input, count);
    if (!stream->ring) {
      memcpy(stream->window + cursor, input, count);
    }
    stream->offset += count;
    stream->produced += count;
    stream->used += count;
    remaining -= count;
    if (!stream->ring && stream->used == capacity && !flush_output(stream)) {
      return -1;
    }
  }
  return 1;
}

static const unsigned short zc_lengths[] = {3,  4,  5,  6,   7,   8,   9,   10,  11, 13,
                                            15, 17, 19, 23,  27,  31,  35,  43,  51, 59,
                                            67, 83, 99, 115, 131, 163, 195, 227, 258};
static const unsigned char zc_length_bits[] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1,
                                               1, 1, 2, 2, 2, 2, 3, 3, 3, 3,
                                               4, 4, 4, 4, 5, 5, 5, 5, 0};
static const unsigned short zc_distances[] = {
    1,    2,    3,    4,    5,    7,    9,    13,    17,    25,
    33,   49,   65,   97,   129,  193,  257,  385,   513,   769,
    1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
static const unsigned char zc_distance_bits[] = {0, 0, 0,  0,  1,  1,  2,  2,  3,  3,
                                                 4, 4, 5,  5,  6,  6,  7,  7,  8,  8,
                                                 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

enum { ZC_QUICK_LITERAL = 10, ZC_QUICK_DISTANCE = 8 };

/* Index every short code by its next input bits. An entry holds the symbol and
 * its length, or zero for a longer or unused code. */
static void zc_quick_table(uint16_t *quick, unsigned width, const Huffman *table) {
  unsigned code = 0, index = 0;
  memset(quick, 0, sizeof *quick << width);
  for (unsigned length = 1; length <= width; length++) {
    for (unsigned at = 0; at < table->count[length]; at++, code++) {
      unsigned back = 0;
      for (unsigned bit = 0; bit < length; bit++) {
        back |= ((code >> bit) & 1) << (length - 1 - bit);
      }
      for (; back < 1u << width; back += 1u << length) {
        quick[back] = (uint16_t)(table->symbols[index + at] << 4 | length);
      }
    }
    index += table->count[length];
    code <<= 1;
  }
}

/* Find a code that is too long for the table. Zero means none matches. */
static unsigned zc_long_code(uint64_t hold, const Huffman *table) {
  unsigned code = 0, first = 0, index = 0;
  for (unsigned length = 1; length <= 15; length++) {
    code |= (unsigned)(hold >> (length - 1)) & 1;
    unsigned count = table->count[length];
    if (code >= first && code - first < count) {
      return (unsigned)table->symbols[index + code - first] << 4 | length;
    }
    index += count;
    first = (first + count) << 1;
    code <<= 1;
  }
  return 0;
}

/* RFC 1951 fixed codes, expanded in wire order. The nine-bit prefix is
 * canonical here, so a seven-bit code occupies four entries, an eight-bit
 * code two. Fixed blocks need neither a tree build nor a long-code walk. */
#define ZC_FIXED(n)                                                                    \
  ((n) < 96    ? (256 + (n) / 4) * 16 + 7                                              \
   : (n) < 384 ? ((n) / 2 - 48) * 16 + 8                                               \
   : (n) < 400 ? ((n) / 2 + 88) * 16 + 8                                               \
               : ((n) - 256) * 16 + 9)
#define ZC_OFFSET(n) ((n) * 16 + 5)
#define ZC_REV2(f, n, d) f(n), f(n + d)
#define ZC_REV4(f, n, d) ZC_REV2(f, n, 2 * d), ZC_REV2(f, n + d, 2 * d)
#define ZC_REV8(f, n, d) ZC_REV4(f, n, 2 * d), ZC_REV4(f, n + d, 2 * d)
#define ZC_REV16(f, n, d) ZC_REV8(f, n, 2 * d), ZC_REV8(f, n + d, 2 * d)
#define ZC_REV32(f, n, d) ZC_REV16(f, n, 2 * d), ZC_REV16(f, n + d, 2 * d)
#define ZC_REV64(f, n, d) ZC_REV32(f, n, 2 * d), ZC_REV32(f, n + d, 2 * d)
#define ZC_REV128(f, n, d) ZC_REV64(f, n, 2 * d), ZC_REV64(f, n + d, 2 * d)
#define ZC_REV256(f, n, d) ZC_REV128(f, n, 2 * d), ZC_REV128(f, n + d, 2 * d)
#define ZC_REV512(f, n, d) ZC_REV256(f, n, 2 * d), ZC_REV256(f, n + d, 2 * d)
static const uint16_t fixed_literals[512] = {ZC_REV512(ZC_FIXED, 0, 1)};
static const uint16_t fixed_distances[32] = {ZC_REV32(ZC_OFFSET, 0, 1)};
#undef ZC_REV512
#undef ZC_REV256
#undef ZC_REV128
#undef ZC_REV64
#undef ZC_REV32
#undef ZC_REV16
#undef ZC_REV8
#undef ZC_REV4
#undef ZC_REV2
#undef ZC_OFFSET
#undef ZC_FIXED

typedef struct {
  const uint16_t *entries;
  unsigned mask;
  const Huffman *tree;
} Codebook;

/* At an input or output boundary, fetch only bytes the symbol actually
 * needs. A zero-padded lookup can finish before reading the next chunk. */
static int next_code(Inflate *stream, const Codebook *book) {
  for (;;) {
    unsigned entry = book->entries[stream->bits & book->mask];
    if (!entry) {
      return symbol(stream, book->tree);
    }
    unsigned width = entry & 15;
    if (width <= stream->count) {
      stream->bits >>= width;
      stream->count -= width;
      return (int)(entry >> 4);
    }
    if (!has_input(stream)) {
      return -1;
    }
    stream->bits |= (unsigned)stream->input[stream->offset++] << stream->count;
    stream->count += 8;
  }
}

/* The destination fits before the next wrap. The source can start in the
 * previous lap, including less than one match length ahead of the write head. */
static void window_match(unsigned char *window, size_t capacity, size_t cursor,
                         size_t back, size_t length) {
  if (back > cursor) {
    size_t tail = back - cursor;
    size_t count = length < tail ? length : tail;
    memmove(window + cursor, window + (capacity - tail), count);
    if (length == count) {
      return;
    }
    cursor += count;
    length -= count;
  }
  ziran_zip_match(window + cursor, back, length);
}

/* The input can be unaligned. Assemble in wire order on every host. */
static uint64_t input_word(const unsigned char *p) {
  return (uint64_t)p[0] | (uint64_t)p[1] << 8 | (uint64_t)p[2] << 16 |
         (uint64_t)p[3] << 24 | (uint64_t)p[4] << 32 | (uint64_t)p[5] << 40 |
         (uint64_t)p[6] << 48 | (uint64_t)p[7] << 56;
}

/* Decode while whole symbols fit in the input and output at hand. Returns 1 at
 * the end of the block. Anything unusual is left unread for codes(). */
static int zc_quick_codes(Inflate *stream, const Codebook *literal,
                          const Codebook *distance) {
  const unsigned char *input = stream->input;
  size_t offset = stream->offset, produced = stream->produced, used = stream->used;
  unsigned char *window = stream->ring ? stream->ring : stream->window;
  size_t capacity = stream->ring ? stream->capacity : sizeof stream->window;
  size_t limit = stream->ring ? capacity : sizeof stream->output;
  /* Stop before the end of the history, wherever the output chunk ends. */
  size_t left = capacity - (produced & (capacity - 1));
  if (!stream->ring && left < limit - used) {
    limit = used + left;
  }
  uint64_t hold = stream->bits;
  unsigned count = stream->count;
  int ended = 0;
  while (stream->length - offset >= 8 && limit - used > 258 &&
         stream->expected - produced > 258) {
    if (count < 48) {
      /* A length/distance pair takes at most 48 bits. Count only complete
       * bytes, so the next refill overlaps any partial high byte. */
      unsigned bytes = (64 - count) / 8;
      hold |= input_word(input + offset) << count;
      offset += bytes;
      count += bytes * 8;
    }
    unsigned entry = literal->entries[hold & literal->mask];
    if (!entry && !(entry = zc_long_code(hold, literal->tree))) {
      break;
    }
    unsigned value = entry >> 4, taken = entry & 15;
    size_t cursor = produced & (capacity - 1);
    if (value < 256) {
      window[cursor] = (unsigned char)value;
      used++;
      produced++;
      hold >>= taken;
      count -= taken;
      continue;
    }
    if (value == 256) {
      hold >>= taken;
      count -= taken;
      ended = 1;
      break;
    }
    if (value > 285) {
      break;
    }
    unsigned slot = value - 257, extra = zc_length_bits[slot];
    uint64_t rest = hold >> taken;
    unsigned length = zc_lengths[slot] + ((unsigned)rest & ((1u << extra) - 1));
    rest >>= extra;
    taken += extra;
    entry = distance->entries[rest & distance->mask];
    if (!entry && !(entry = zc_long_code(rest, distance->tree))) {
      break;
    }
    value = entry >> 4;
    if (value >= 30) {
      break;
    }
    rest >>= entry & 15;
    extra = zc_distance_bits[value];
    size_t back = zc_distances[value] + ((unsigned)rest & ((1u << extra) - 1));
    if (back > produced || back > capacity) {
      break;
    }
    taken += (entry & 15) + extra;
    hold >>= taken;
    count -= taken;
    window_match(window, capacity, cursor, back, length);
    produced += length;
    used += length;
  }
  /* The decoded span is in one piece. Copy it once, keeping the caller's output
   * separate from subsequent matches. */
  if (!stream->ring && used != stream->used) {
    memcpy(stream->output + stream->used, window + (stream->produced & 32767),
           used - stream->used);
  }
  /* Return the whole bytes read ahead. */
  stream->offset = offset - (count >> 3);
  stream->count = count & 7;
  stream->bits = (unsigned)hold & ((1u << stream->count) - 1);
  stream->produced = produced;
  stream->used = used;
  return ended;
}

static int codes(Inflate *stream, const Codebook *literal, const Codebook *distance,
                 int pull) {
  for (;;) {
    if (stream->expected - stream->produced > 258 &&
        stream->length - stream->offset >= 8 &&
        zc_quick_codes(stream, literal, distance)) {
      return 1;
    }
    /* Pause between symbols, with enough room for any length/distance pair.
     * The fast loop above also leaves the last byte of the output free. */
    if (pull && sizeof stream->output - stream->used <= 258) {
      return 2;
    }
    int value = next_code(stream, literal);
    if (value < 0 || value > 285) {
      stream->error = "invalid literal/length code";
      return 0;
    }
    if (value == 256) {
      return 1;
    }
    if (value < 256) {
      int accepted = output(stream, (unsigned char)value);
      if (accepted != 1) {
        return accepted;
      }
      continue;
    }
    unsigned slot = (unsigned)value - 257;
    int extra = bits(stream, zc_length_bits[slot]);
    if (extra < 0) {
      return 0;
    }
    unsigned length = zc_lengths[slot] + (unsigned)extra;
    value = next_code(stream, distance);
    if (value < 0 || value >= 30) {
      stream->error = "invalid distance code";
      return 0;
    }
    extra = bits(stream, zc_distance_bits[value]);
    if (extra < 0) {
      return 0;
    }
    unsigned back = zc_distances[value] + (unsigned)extra;
    if (back > stream->produced || (stream->ring && back > stream->capacity)) {
      stream->error = "invalid distance too far back";
      return 0;
    }
    if (length > stream->expected - stream->produced) {
      return 0;
    }
    size_t space = stream->ring ? stream->capacity - stream->used
                                : sizeof stream->output - stream->used;
    size_t cursor = stream->produced & 32767;
    if (!stream->ring && space > sizeof stream->window - cursor) {
      space = sizeof stream->window - cursor;
    }
    if (length < space || (stream->ring && length == space)) {
      if (stream->ring) {
        window_match(stream->ring, stream->capacity, stream->used, back, length);
      } else {
        window_match(stream->window, sizeof stream->window, cursor, back, length);
        memcpy(stream->output + stream->used, stream->window + cursor, length);
      }
      stream->produced += length;
      stream->used += length;
      continue;
    }
    while (length--) {
      size_t from = stream->produced - back;
      unsigned char byte = stream->ring ? stream->ring[from & (stream->capacity - 1)]
                                        : stream->window[from & 32767];
      int accepted = output(stream, byte);
      if (accepted != 1) {
        return accepted;
      }
    }
  }
}

static int dynamic(Inflate *stream, Huffman *literal, Huffman *distance) {
  static const unsigned char order[] = {16, 17, 18, 0, 8,  7, 9,  6, 10, 5,
                                        11, 4,  12, 3, 13, 2, 14, 1, 15};
  int a = bits(stream, 5), b = bits(stream, 5), c = bits(stream, 4);
  if (a < 0 || b < 0 || c < 0 || a > 29 || b > 29) {
    stream->error = "too many length or distance symbols";
    return 0;
  }
  unsigned literals = (unsigned)a + 257, distances = (unsigned)b + 1;
  unsigned char lengths[320] = {0};
  for (unsigned at = 0; at < (unsigned)c + 4; at++) {
    int value = bits(stream, 3);
    if (value < 0) {
      return 0;
    }
    lengths[order[at]] = (unsigned char)value;
  }
  int valid = tree(literal, lengths, 19, 1);
  if (!valid && stream->ring && literal->count[0] == 19) {
    /* With an empty code alphabet, zlib reads a one-bit placeholder per
     * length before reporting the missing end code. Preserve the distinction
     * between truncated input and a complete but malformed header. */
    for (unsigned at = 0; at < literals + distances; at++) {
      if (bits(stream, 1) < 0) {
        return 0;
      }
    }
    stream->error = "invalid code -- missing end-of-block";
    return 0;
  }
  if (!valid) {
    stream->error = "invalid code lengths set";
    return 0;
  }
  unsigned used = 0;
  while (used < literals + distances) {
    int value = symbol(stream, literal);
    if (value < 0) {
      return 0;
    }
    if (value < 16) {
      lengths[used++] = (unsigned char)value;
      continue;
    }
    if (value == 16 && !used) {
      stream->error = "invalid bit length repeat";
      return 0;
    }
    int extra = bits(stream, value == 16 ? 2 : value == 17 ? 3 : 7);
    if (extra < 0) {
      return 0;
    }
    unsigned repeat = (unsigned)extra + (value == 18 ? 11 : 3);
    unsigned char previous = value == 16 ? lengths[used - 1] : 0;
    if (repeat > literals + distances - used) {
      stream->error = "invalid bit length repeat";
      return 0;
    }
    while (repeat--) {
      lengths[used++] = previous;
    }
  }
  if (!lengths[256]) {
    stream->error = "invalid code -- missing end-of-block";
  } else if (!tree(literal, lengths, literals, 0)) {
    stream->error = "invalid literal/lengths set";
  } else if (!tree(distance, lengths + literals, distances, 0)) {
    stream->error = "invalid distances set";
  } else {
    return 1;
  }
  return 0;
}

/* CONSUMED takes the length of a member with bytes after it. */
typedef struct {
  Huffman literal, distance;
  uint16_t literals[1 << ZC_QUICK_LITERAL], distances[1 << ZC_QUICK_DISTANCE];
  Codebook lit, dist;
  int last, kind;
  size_t remaining;
} InflateBlock;

static int begin_block(Inflate *stream, InflateBlock *block) {
  block->last = bits(stream, 1);
  block->kind = bits(stream, 2);
  if (block->last < 0 || block->kind < 0 || block->kind == 3) {
    stream->error = "invalid block type";
    return 0;
  }
  if (!block->kind) {
    stream->bits = stream->count = 0;
    int size = bits(stream, 16), inverse = bits(stream, 16);
    if (size < 0 || inverse < 0 || ((unsigned)size ^ (unsigned)inverse) != 65535 ||
        (size_t)size > stream->expected - stream->produced) {
      stream->error = "invalid stored block lengths";
      return 0;
    }
    block->remaining = (size_t)size;
  } else if (block->kind == 1) {
    block->lit = (Codebook){fixed_literals, 511, NULL};
    block->dist = (Codebook){fixed_distances, 31, NULL};
  } else {
    if (!dynamic(stream, &block->literal, &block->distance)) {
      return 0;
    }
    zc_quick_table(block->literals, ZC_QUICK_LITERAL, &block->literal);
    zc_quick_table(block->distances, ZC_QUICK_DISTANCE, &block->distance);
    block->lit =
        (Codebook){block->literals, (1u << ZC_QUICK_LITERAL) - 1, &block->literal};
    block->dist =
        (Codebook){block->distances, (1u << ZC_QUICK_DISTANCE) - 1, &block->distance};
  }
  return 1;
}

struct ZiranZipReader {
  Inflate stream;
  InflateBlock block;
  int active, done;
};

ZIRAN_ZIP_API ZiranZipReader *ziran_zip_reader(const unsigned char *input,
                                               size_t length) {
  ZiranZipReader *reader = malloc(sizeof *reader);
  if (reader) {
    start_inflate(&reader->stream, SIZE_MAX, NULL, NULL);
    reader->stream.input = input;
    reader->stream.length = length;
    reader->active = reader->done = 0;
  }
  return reader;
}

ZIRAN_ZIP_API int ziran_zip_next(ZiranZipReader *reader, const unsigned char **data,
                                 size_t *length, size_t *consumed) {
  Inflate *stream = &reader->stream;
  InflateBlock *block = &reader->block;
  stream->used = 0;
  while (!reader->done && sizeof stream->output - stream->used > 258) {
    if (!reader->active && !begin_block(stream, block)) {
      reader->done = -1;
      break;
    }
    reader->active = 1;
    if (block->kind) {
      int status = codes(stream, &block->lit, &block->dist, 1);
      if (status == 2) {
        break;
      }
      if (status != 1) {
        reader->done = -1;
        break;
      }
    } else {
      /* Leave one slot free so stored_bytes never flushes the borrowed chunk. */
      size_t take = sizeof stream->output - stream->used - 1;
      if (take > block->remaining) {
        take = block->remaining;
      }
      if (take > SIZE_MAX - stream->produced || stored_bytes(stream, take) != 1) {
        reader->done = -1;
        break;
      }
      block->remaining -= take;
      if (block->remaining) {
        break;
      }
    }
    reader->active = 0;
    reader->done = block->last;
  }
  *consumed = stream->offset;
  *data = stream->output;
  *length = stream->used;
  return reader->done < 0 ? -1 : stream->used != 0;
}

static int inflate_stream(Inflate *stream, size_t *consumed) {
  InflateBlock block;
  do {
    if (!begin_block(stream, &block)) {
      return 0;
    }
    int accepted = block.kind ? codes(stream, &block.lit, &block.dist, 0)
                              : stored_bytes(stream, block.remaining);
    if (accepted != 1) {
      return accepted;
    }
  } while (!block.last);
  if ((!consumed && has_input(stream)) ||
      (stream->expected != SIZE_MAX && stream->produced != stream->expected)) {
    return 0;
  }
  if (consumed) {
    *consumed = stream->offset;
  }
  if (stream->ring) {
    return 1;
  }
  return !stream->used || !stream->chunk ||
                 stream->chunk(stream->state, stream->output, stream->used)
             ? 1
             : -1;
}

ZIRAN_ZIP_API int ziran_zip_inflate_window(const unsigned char **bytes, size_t *length,
                                           ZiranZipInput more, void *source,
                                           unsigned char *ring, size_t capacity,
                                           ZiranZipChunk chunk, void *state,
                                           const char **error) {
  *error = NULL;
  if (!more || !chunk || !ring || !capacity || (capacity & (capacity - 1))) {
    return 0;
  }
  Inflate stream;
  start_inflate(&stream, SIZE_MAX, chunk, state);
  stream.input = *bytes;
  stream.length = *bytes ? *length : 0;
  stream.more = more;
  stream.source = source;
  stream.ring = ring;
  stream.capacity = capacity;
  size_t consumed;
  int status = inflate_stream(&stream, &consumed);
  if (stream.used && !chunk(state, ring, stream.used) && status == 1) {
    status = -1;
  }
  *bytes = stream.exhausted ? NULL : stream.input + stream.offset;
  *length = stream.length - stream.offset;
  if (stream.exhausted) {
    return -2;
  }
  *error = stream.error;
  return status;
}

ZIRAN_ZIP_API int ziran_zip_inflate_member(const unsigned char *input, size_t length,
                                           size_t expected, ZiranZipChunk chunk,
                                           void *state, size_t *consumed) {
  Inflate stream;
  start_inflate(&stream, expected, chunk, state);
  stream.input = input;
  stream.length = length;
  return inflate_stream(&stream, consumed);
}

ZIRAN_ZIP_API int ziran_zip_inflate_from(ZiranZipInput input, void *source,
                                         size_t expected, ZiranZipChunk chunk,
                                         void *state) {
  Inflate stream;
  start_inflate(&stream, expected, chunk, state);
  stream.more = input;
  stream.source = source;
  return inflate_stream(&stream, NULL);
}

ZIRAN_ZIP_API int ziran_zip_inflate(const unsigned char *input, size_t length,
                                    size_t expected, ZiranZipChunk chunk, void *state) {
  return ziran_zip_inflate_member(input, length, expected, chunk, state, NULL);
}

/* CRC-32 is linear over XOR. Expand the contributions of the eight single
 * bits into each 256-entry table at compile time, without mutable startup state.
 * Row n advances each bit by 8*(n+1) reflected steps with polynomial 0xedb88320. */
#define CRC_BITS_1(x, a) (x), (x) ^ a
#define CRC_BITS_2(x, a, b) CRC_BITS_1(x, a), CRC_BITS_1((x) ^ b, a)
#define CRC_BITS_3(x, a, b, c) CRC_BITS_2(x, a, b), CRC_BITS_2((x) ^ c, a, b)
#define CRC_BITS_4(x, a, b, c, d) CRC_BITS_3(x, a, b, c), CRC_BITS_3((x) ^ d, a, b, c)
#define CRC_BITS_5(x, a, b, c, d, e)                                                   \
  CRC_BITS_4(x, a, b, c, d), CRC_BITS_4((x) ^ e, a, b, c, d)
#define CRC_BITS_6(x, a, b, c, d, e, f)                                                \
  CRC_BITS_5(x, a, b, c, d, e), CRC_BITS_5((x) ^ f, a, b, c, d, e)
#define CRC_BITS_7(x, a, b, c, d, e, f, g)                                             \
  CRC_BITS_6(x, a, b, c, d, e, f), CRC_BITS_6((x) ^ g, a, b, c, d, e, f)
#define CRC_BITS_8(x, a, b, c, d, e, f, g, h)                                          \
  CRC_BITS_7(x, a, b, c, d, e, f, g), CRC_BITS_7((x) ^ h, a, b, c, d, e, f, g)
static const uint32_t crc_slice[8][256] = {
    {CRC_BITS_8(0, 0x77073096u, 0xee0e612cu, 0x076dc419u, 0x0edb8832u, 0x1db71064u,
                0x3b6e20c8u, 0x76dc4190u, 0xedb88320u)},
    {CRC_BITS_8(0, 0x191b3141u, 0x32366282u, 0x646cc504u, 0xc8d98a08u, 0x4ac21251u,
                0x958424a2u, 0xf0794f05u, 0x3b83984bu)},
    {CRC_BITS_8(0, 0x01c26a37u, 0x0384d46eu, 0x0709a8dcu, 0x0e1351b8u, 0x1c26a370u,
                0x384d46e0u, 0x709a8dc0u, 0xe1351b80u)},
    {CRC_BITS_8(0, 0xb8bc6765u, 0xaa09c88bu, 0x8f629757u, 0xc5b428efu, 0x5019579fu,
                0xa032af3eu, 0x9b14583du, 0xed59b63bu)},
    {CRC_BITS_8(0, 0x3d6029b0u, 0x7ac05360u, 0xf580a6c0u, 0x30704bc1u, 0x60e09782u,
                0xc1c12f04u, 0x58f35849u, 0xb1e6b092u)},
    {CRC_BITS_8(0, 0xcb5cd3a5u, 0x4dc8a10bu, 0x9b914216u, 0xec53826du, 0x03d6029bu,
                0x07ac0536u, 0x0f580a6cu, 0x1eb014d8u)},
    {CRC_BITS_8(0, 0xa6770bb4u, 0x979f1129u, 0xf44f2413u, 0x33ef4e67u, 0x67de9cceu,
                0xcfbd399cu, 0x440b7579u, 0x8816eaf2u)},
    {CRC_BITS_8(0, 0xccaa009eu, 0x4225077du, 0x844a0efau, 0xd3e51bb5u, 0x7cbb312bu,
                0xf9766256u, 0x299dc2edu, 0x533b85dau)},
};
#undef CRC_BITS_1
#undef CRC_BITS_2
#undef CRC_BITS_3
#undef CRC_BITS_4
#undef CRC_BITS_5
#undef CRC_BITS_6
#undef CRC_BITS_7
#undef CRC_BITS_8

ZIRAN_ZIP_API uint32_t ziran_zip_crc32(uint32_t crc, const unsigned char *bytes,
                                       size_t length) {
  crc = ~crc;
  while (length >= 8) {
    crc ^= (uint32_t)bytes[0] | (uint32_t)bytes[1] << 8 | (uint32_t)bytes[2] << 16 |
           (uint32_t)bytes[3] << 24;
    crc = crc_slice[7][crc & 255] ^ crc_slice[6][(crc >> 8) & 255] ^
          crc_slice[5][(crc >> 16) & 255] ^ crc_slice[4][crc >> 24] ^
          crc_slice[3][bytes[4]] ^ crc_slice[2][bytes[5]] ^ crc_slice[1][bytes[6]] ^
          crc_slice[0][bytes[7]];
    bytes += 8;
    length -= 8;
  }
  while (length--) {
    crc = crc_slice[0][(crc ^ *bytes++) & 255] ^ (crc >> 8);
  }
  return ~crc;
}
