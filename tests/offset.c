/* A caller can begin inside the first output chunk, as uncompress in zlib.h does to see
 * an exact fit. Chunks then span the end of the history. */
#include "../deflate.c"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <zlib.h>

enum { SIZE = 400000 };

static unsigned char plain[SIZE], packed[SIZE + 4096], result[SIZE];

typedef struct {
  size_t size, skip;
} Received;

static int receive(void *state, const unsigned char *data, size_t n) {
  Received *r = state;
  data += r->skip;
  n -= r->skip;
  r->skip = 0;
  assert(n <= SIZE - r->size);
  memcpy(result + r->size, data, n);
  r->size += n;
  return 1;
}

int main(void) {
  static Inflate stream;
  unsigned state = 5, count = 0;
  for (size_t i = 0; i < SIZE; i++) {
    state = state * 1103515245u + 12345u;
    /* Long runs, texts with repeated parts, and noise. */
    plain[i] = i / 9000 % 3 == 0   ? 'x'
               : i / 9000 % 3 == 1 ? (unsigned char)("abcdefgh"[state >> 16 & 7])
                                   : (unsigned char)(state >> 16);
  }
  for (int level = 0; level <= 9; level += 3) {
    uLongf size = sizeof packed;
    assert(compress2(packed, &size, plain, SIZE, level) == Z_OK);
    for (size_t start = 0; start < sizeof stream.output; start += 241) {
      Received received = {0, start};
      start_inflate(&stream, SIZE, receive, &received);
      stream.input = packed + 2;
      stream.length = size - 6;
      stream.used = start;
      size_t consumed = 0;
      assert(inflate_stream(&stream, &consumed) == 1 && consumed == size - 6);
      assert(received.size == SIZE && !memcmp(result, plain, SIZE));
      count++;
    }
  }
  printf("inflate: %u starts inside a chunk\n", count);
  return 0;
}
