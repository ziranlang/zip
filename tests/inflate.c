/* Exercise the streaming decoders against raw streams from system zlib. */
#include "../deflate.h"
#include <assert.h>
#include <stdio.h>
#include <time.h>
#include <zlib.h>

enum { SIZE = 1024 * 1024 };

static unsigned char plain[SIZE], packed[SIZE + 4096], window[32768];

typedef struct {
  size_t cursor, end, step, written, reject;
} Transfer;

static size_t read_input(void *state, const unsigned char **data) {
  Transfer *t = state;
  size_t n = t->end - t->cursor;
  if (n > t->step) {
    n = t->step;
  }
  *data = packed + t->cursor;
  t->cursor += n;
  return n;
}

static int receive(void *state, const unsigned char *data, size_t n) {
  Transfer *t = state;
  assert(n && n <= SIZE - t->written && !memcmp(data, plain + t->written, n));
  t->written += n;
  return t->written != t->reject;
}

static unsigned read_zlib(void *state, z_const unsigned char **data) {
  const unsigned char *part;
  unsigned n = (unsigned)read_input(state, &part);
  *data = (unsigned char *)part;
  return n;
}

static int write_zlib(void *state, unsigned char *data, unsigned n) {
  return !receive(state, data, n);
}

static void compare_window(size_t size, size_t step, size_t reject, int bits) {
  Transfer reference = {.end = size, .step = step, .reject = reject},
           actual = reference;
  z_stream z = {0};
  assert(inflateBackInit(&z, bits, window) == Z_OK);
  int result = inflateBack(&z, read_zlib, &reference, write_zlib, &reference);
  assert(result == Z_STREAM_END || result == Z_BUF_ERROR);
  int expected = result == Z_STREAM_END ? 1 : z.next_in ? -1 : -2;
  const unsigned char *p = NULL;
  size_t left = 0;
  const char *error;
  int status = ziran_zip_inflate_window(&p, &left, read_input, &actual, window,
                                        1u << bits, receive, &actual, &error);
  assert(status == expected && !error && actual.written == reference.written);
  if (p != z.next_in || left != z.avail_in || actual.cursor != reference.cursor) {
    fprintf(stderr, "step %zu reject %zu: input %zu/%zu, unread %zu/%u\n", step, reject,
            actual.cursor, reference.cursor, left, z.avail_in);
    assert(0);
  }
  assert(inflateBackEnd(&z) == Z_OK);
}

static size_t compress_raw(int level, unsigned length, int strategy) {
  z_stream z = {0};
  assert(deflateInit2(&z, level, Z_DEFLATED, -15, 8, strategy) == Z_OK);
  z.next_out = packed;
  z.avail_out = sizeof packed;
  z.next_in = plain;
  z.avail_in = length;
  assert(deflate(&z, Z_FINISH) == Z_STREAM_END);
  assert(deflateEnd(&z) == Z_OK);
  return z.total_out;
}

static size_t encode(int level) {
  return compress_raw(level, SIZE, Z_DEFAULT_STRATEGY);
}

static void check_fixed(int bench) {
  /* Repeat the first 80 bytes to discourage stored blocks. The long
   * case includes every possible byte value. */
  for (unsigned i = 0; i < 4096; i++) {
    plain[i] = (unsigned char)(i < 160 ? i % 80 : i - 160);
  }
  const unsigned sizes[] = {0, 1, 32, 143, 144, 145, 257, 258, 259, 4096};
  for (unsigned i = 0; i < sizeof sizes / sizeof *sizes; i++) {
    unsigned length = sizes[i];
    size_t n = compress_raw(6, length, Z_FIXED);
    assert((packed[0] & 7) == 3);
    packed[n] = 0xff;
    packed[n + 1] = 0xa5;
    if (!bench) {
      compare_window(n + 2, 1, 0, 15);
      compare_window(n + 2, n + 2, 0, 15);
      for (size_t cut = 0; cut < n; cut++) {
        compare_window(cut, 7, 0, 15);
      }
      assert(!ziran_zip_inflate(packed, n + 2, length, NULL, NULL));
      if (length) {
        assert(!ziran_zip_inflate(packed, n, length - 1, NULL, NULL));
      }
    }
    int rounds = bench && (length == 32 || length == 4096) ? 8192 : 1;
    clock_t start = clock();
    for (int j = 0; j < rounds; j++) {
      Transfer t = {0};
      size_t consumed = 0;
      assert(ziran_zip_inflate_member(packed, n + 2, length, receive, &t, &consumed) ==
             1);
      assert(consumed == n && t.written == length);
    }
    if (rounds > 1) {
      printf("fixed-%u member %.3f ns/member\n", length,
             (clock() - start) * 1e9 / CLOCKS_PER_SEC / rounds);
    }
  }
}

static void run(size_t n, size_t step, int ring) {
  Transfer t = {.end = n, .step = step};
  if (ring) {
    const unsigned char *p = NULL;
    const char *error;
    size_t left = 0;
    assert(ziran_zip_inflate_window(&p, &left, read_input, &t, window, sizeof window,
                                    receive, &t, &error) == 1 &&
           !error && !left);
  } else {
    assert(ziran_zip_inflate_from(read_input, &t, SIZE, receive, &t) == 1);
  }
  assert(t.written == SIZE && t.cursor == n);
}

static void measure(const char *name, size_t n) {
  for (int ring = 0; ring <= 1; ring++) {
    run(n, 4093, ring);
    clock_t start = clock();
    for (int i = 0; i < 16; i++) {
      run(n, 4093, ring);
    }
    printf("%s %s %.3f us/MiB\n", name, ring ? "window" : "buffered",
           (clock() - start) * 1e6 / CLOCKS_PER_SEC / 16);
  }
}

static void check_stored(size_t n) {
  const size_t steps[] = {1, 7, 256, 4093, 16384, 32769, sizeof packed};
  for (size_t i = 0; i < sizeof steps / sizeof *steps; i++) {
    size_t step = steps[i];
    compare_window(n + 2, step, 0, 8);
    compare_window(n - 3, step, 0, 15);
    compare_window(n, step, 256, 8);
    compare_window(n, step, 65536, 15);
    run(n, step, 0);
  }
  Transfer stop = {.end = n, .step = 4093, .reject = 16384};
  assert(ziran_zip_inflate_from(read_input, &stop, SIZE, receive, &stop) == -1);
  assert(stop.written == stop.reject);
  assert(!ziran_zip_inflate(packed, n, SIZE - 1, NULL, NULL));
  assert(!ziran_zip_inflate(packed, n - 1, SIZE, NULL, NULL));
}

int main(int argc, char **argv) {
  int bench = argc == 2 && !strcmp(argv[1], "--bench");
  check_fixed(bench);
  uint32_t x = 47;
  for (size_t i = 0; i < SIZE; i++) {
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    plain[i] = (unsigned char)x;
  }
  size_t n = encode(0);
  if (bench) {
    measure("stored", n);
  } else {
    check_stored(n);
  }
  /* A stored prefix followed by matches that need it in the history window. */
  for (size_t i = 65536; i < SIZE; i++) {
    plain[i] = plain[i - 8191];
  }
  n = encode(6);
  assert((packed[0] & 7) == 0 && n < SIZE / 8);
  run(n, 71, 0);
  run(n, 97, 1);
  if (bench) {
    measure("mixed", n);
  } else {
    compare_window(n + 2, 4093, 0, 15);
    /* A match can start at or just ahead of the write head in a small ring. */
    for (size_t period = 512; period >= 497; period--) {
      for (size_t i = period; i < SIZE; i++) {
        plain[i] = plain[i - period];
      }
      n = encode(6);
      compare_window(n + 2, 1031, 0, 9);
      compare_window(n + 2, 7, 0, 9);
    }
  }
  memset(plain, 'x', SIZE);
  n = encode(6);
  if (bench) {
    measure("repeated", n);
  } else {
    compare_window(n + 2, 4093, 0, 15);
    compare_window(n + 2, 1, 0, 8);
  }
  for (size_t i = 0; i < SIZE; i++) {
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    plain[i] = (unsigned char)(x & 63);
  }
  n = encode(6);
  if (bench) {
    measure("literals", n);
  } else {
    compare_window(n + 2, 4093, 0, 15);
    run(n, 113, 0);
  }
  return 0;
}
