/* Builds an archive from the files named after the first argument, reads it back with
 * the module's own reader and writes it to the first. */

#include "../archive.h"
#include "../build.h"
#include "../codecs.h"
#include <assert.h>
#include "../deflate.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned char *load(const char *path, size_t *length) {
  FILE *file = fopen(path, "rb");
  if (!file) {
    exit(2);
  }
  fseek(file, 0, SEEK_END);
  *length = (size_t)ftell(file);
  rewind(file);
  unsigned char *bytes = malloc(*length + 1);
  if (!bytes || fread(bytes, 1, *length, file) != *length) {
    exit(2);
  }
  fclose(file);
  return bytes;
}

typedef struct {
  unsigned char *bytes;
  size_t length;
  int broken;
} Store;

static int write_store(void *state, const unsigned char *bytes, size_t length) {
  Store *store = state;
  if (store->broken) {
    return 0;
  }
  store->bytes = realloc(store->bytes, store->length + length + 1);
  memcpy(store->bytes + store->length, bytes, length);
  store->length += length;
  return 1;
}

static int read_store(void *state, size_t offset, unsigned char *bytes, size_t length) {
  Store *store = state;
  if (store->broken || offset > store->length || length > store->length - offset) {
    return 0;
  }
  memcpy(bytes, store->bytes + offset, length);
  return 1;
}

static void check(int value, const char *what) {
  if (!value) {
    fprintf(stderr, "%s\n", what);
    exit(1);
  }
}

/* An archive read from memory and through a source must be the same, also a broken one.
 */
static void compare(const unsigned char *bytes, size_t length) {
  Store store = {(unsigned char *)bytes, length, 0};
  ZiranZipArchive memory = {0}, source = {0};
  int parsed = ziran_zip_parse_limited(&memory, bytes, length, 1u << 28);
  check(parsed == ziran_zip_parse_source(&source, read_store, &store, length, 1u << 28,
                                         ZIRAN_ZIP_ENTRY_LIMIT),
        "one of them opens");
  check(!strcmp(memory.error, source.error), "errors differ");
  check(ziran_zip_find(&memory, "") == memory.count, "empty lookup");
  for (size_t at = 0; parsed && at < memory.count; at++) {
    check(ziran_zip_find(&memory, memory.entries[at].name) == at, "memory lookup");
    check(ziran_zip_find(&source, memory.entries[at].name) == at, "source lookup");
    unsigned char *left = ziran_zip_read(&memory, at);
    unsigned char *right = ziran_zip_read(&source, at);
    check(!left == !right && !strcmp(memory.error, source.error), "reads differ");
    check(!left || !memcmp(left, right, memory.entries[at].size), "contents differ");
    free(left);
    free(right);
    memory.error[0] = source.error[0] = 0;
  }
  store.broken = 1;
  if (parsed && memory.count && !memory.entries[0].directory) {
    check(!ziran_zip_stream(&source, 0, NULL, NULL) || !memory.entries[0].size,
          "a source that fails");
  }
  ziran_zip_clear(&memory);
  ziran_zip_clear(&source);
}

static void damage(const unsigned char *bytes, size_t length) {
  unsigned char *copy = malloc(length);
  unsigned random = 7;
  for (int round = 0; round < 3000; round++) {
    memcpy(copy, bytes, length);
    for (int change = 0; change < 1 + round % 3; change++) {
      random = random * 1103515245u + 12345u;
      /* Mostly the directory at the end, where the structure is. */
      size_t tail = round % 2 && length > 900 ? 900 : length;
      copy[length - 1 - random / 8 % tail] = (unsigned char)(random >> 23);
    }
    compare(copy, round % 5 ? length : length - random / 64 % length);
  }
  free(copy);
}

/* The same archive piece by piece, its files stored and announced beforehand. */
static void pieces(int count, char **args) {
  Store store = {0};
  ZiranZipBuild build = {.write = write_store, .state = &store};
  ZiranZipArchive archive = {0};
  for (int at = 0; at < count; at++) {
    size_t size;
    unsigned char *bytes = load(args[at], &size);
    const char *name = strrchr(args[at], '/') + 1;
    check(!ziran_zip_has(&build, name), "an entry too early");
    ziran_zip_begin(&build, name, ziran_zip_crc32(0, bytes, size), size);
    for (size_t part = 0; part < size; part += 777) {
      ziran_zip_put(&build, bytes + part, size - part < 777 ? size - part : 777);
    }
    check(ziran_zip_has(&build, name), "an entry is missing");
    free(bytes);
  }
  check(ziran_zip_finish(&build) && !build.directory, "pieces");
  check(ziran_zip_parse_source(&archive, read_store, &store, store.length, 1u << 28,
                               ZIRAN_ZIP_ENTRY_LIMIT) &&
            archive.count == (size_t)count,
        archive.error);
  for (int at = 0; at < count; at++) {
    size_t size;
    unsigned char *right = load(args[at], &size);
    unsigned char *read = ziran_zip_read(&archive, (size_t)at);
    check(read && archive.entries[at].size == size && !memcmp(read, right, size),
          "pieces differ");
    free(read);
    free(right);
  }
  ziran_zip_clear(&archive);
  free(store.bytes);
}

static void refusals(void) {
  static const struct {
    uint32_t crc;
    size_t length, given;
    int broken;
  } cases[] = {{0, 3, 3, 0},
               {0x352441c2, 3, 2, 0},
               {0x352441c2, 2, 3, 0},
               {5, 0, 0, 0},
               {0x352441c2, 3, 3, 1}};

  for (size_t at = 0; at < sizeof cases / sizeof *cases; at++) {
    Store store = {.broken = cases[at].broken};
    ZiranZipBuild build = {.write = write_store, .state = &store};
    ziran_zip_begin(&build, "a", cases[at].crc, cases[at].length);
    ziran_zip_put(&build, "abc", cases[at].given);
    check(!ziran_zip_finish(&build), "a wrong file is accepted");
    free(store.bytes);
  }
}

/* Directory order is independent of local header order. A rearranged
 * directory must still reject a local record inside another file. */
static void permissions(void) {
  ZiranZipBuild build = {0};
  ZiranZipArchive archive = {0};
  size_t length;
  ziran_zip_add_deflated(&build, "script", "x", 1, 6);
  build.directory[5] = 3;
  build.directory[40] = 0355;
  build.directory[41] = 0217;
  unsigned char *data = ziran_zip_build(&build, &length);
  assert(data && !ziran_zip_parse_bounded(&archive, data, length, 1024, 0));
  assert(ziran_zip_parse_bounded(&archive, data, length, 1024, 1));
  assert(archive.entries[0].permissions == 0755 && archive.entries[0].method == 8);
  ziran_zip_clear(&archive);
  free(data);
  Store store = {.broken = 1};
  build.write = write_store;
  build.state = &store;
  ziran_zip_add_deflated(&build, "empty", NULL, 0, 6);
  assert(!ziran_zip_finish(&build));
}

static void reordered(void) {
  ZiranZipBuild build = {0};
  ZiranZipArchive archive = {0};
  ziran_zip_add(&build, "a", "1", 1, 0);
  ziran_zip_add(&build, "b", "2", 1, 0);
  unsigned char first[47];
  assert(build.directory_length == 2 * sizeof first);
  memcpy(first, build.directory, sizeof first);
  memcpy(build.directory, build.directory + sizeof first, sizeof first);
  memcpy(build.directory + sizeof first, first, sizeof first);
  size_t length;
  unsigned char *made = ziran_zip_build(&build, &length);
  assert(made && ziran_zip_parse(&archive, made, length));
  assert(ziran_zip_find(&archive, "a") == 1 && ziran_zip_find(&archive, "b") == 0);
  assert(ziran_zip_find(&archive, "A") == 2);
  /* Increase the first stored entry by one byte into the next local header.
   * Keep both advertised sizes equal in the local and central records. */
  size_t central = length - 22 - sizeof first;
  made[18] = made[22] = made[central + 20] = made[central + 24] = 2;
  assert(!ziran_zip_parse(&archive, made, length));
  assert(!strcmp(archive.error, "duplicate names or overlapping entries"));
  assert(ziran_zip_find(&archive, "a") == archive.count);
  ziran_zip_clear(&archive);
  free(made);
}

/* More entries than an archive has by default. */
static void many(void) {
  enum { COUNT = 3000 };

  Store store = {0};
  ZiranZipBuild build = {.write = write_store, .state = &store};
  ZiranZipArchive archive = {0};
  char name[32];
  for (int at = 0; at < COUNT; at++) {
    snprintf(name, sizeof name, "folder/%d", at * 7919 % COUNT);
    check(!ziran_zip_has(&build, name), "unexpected duplicate");
    ziran_zip_add(&build, name, name, strlen(name), 6);
    check(ziran_zip_has(&build, name), "missing after add");
  }
  for (int at = COUNT - 1; at >= 0; at--) {
    snprintf(name, sizeof name, "folder/%d", at);
    check(ziran_zip_has(&build, name), "missing after directory growth");
  }
  check(!ziran_zip_has(&build, "Folder/0"), "case folded");
  check(ziran_zip_finish(&build), "many");
  check(!ziran_zip_parse_source(&archive, read_store, &store, store.length, 1u << 28,
                                COUNT - 1),
        "too many entries");
  check(ziran_zip_parse_source(&archive, read_store, &store, store.length, 1u << 28,
                               COUNT) &&
            archive.count == COUNT,
        archive.error);
  for (size_t at = 0; at < COUNT; at++) {
    snprintf(name, sizeof name, "folder/%zu", at * 7919 % COUNT);
    check(ziran_zip_find(&archive, name) == at, "lost central directory order");
  }
  check(ziran_zip_find(&archive, "folder/") == COUNT, "false prefix match");
  check(ziran_zip_find(&archive, "folder/3000") == COUNT, "false exact match");
  ziran_zip_clear(&archive);
  /* Twice the same name, and the same file under two names. */
  ziran_zip_add(&build, "a", "x", 1, 0);
  ziran_zip_add(&build, "a", "x", 1, 0);
  size_t length;
  unsigned char *made = ziran_zip_build(&build, &length);
  check(made && !ziran_zip_parse(&archive, made, length), "a name twice");
  check(!strcmp(archive.error, "duplicate names or overlapping entries"),
        archive.error);
  ziran_zip_clear(&archive);
  free(made);
  free(store.bytes);
}

typedef struct {
  unsigned char ring[256];
  const unsigned char *cursor;
  size_t left, written;
  int reject;
} Pieces;

static size_t read_piece(void *arg, const unsigned char **bytes) {
  Pieces *p = arg;
  if (!p->left) {
    return 0;
  }
  *bytes = p->cursor++;
  p->left--;
  return 1;
}

static int write_piece(void *arg, const unsigned char *bytes, size_t length) {
  Pieces *p = arg;
  check(bytes == p->ring && length && length <= sizeof p->ring, "caller window");
  for (size_t at = 0; at < length; at++) {
    check(bytes[at] == "abcabc abcdefg\n"[p->written++ % 15], "window contents");
  }
  return !p->reject;
}

static void test_window(void) {
  /* 32 repetitions, including a back reference across the wrap. */
  const unsigned char raw[] = {75,  76,  74,  78,  76, 74,  86,  0,   226, 148, 212,
                               180, 116, 174, 196, 81, 238, 240, 226, 2,   0,   91};
  const unsigned char stored[] = {1, 3, 0, 252, 255, 'a', 'b'};
  for (int i = 0; i < 4; i++) {
    const unsigned char *bytes = i == 3 ? stored : raw;
    size_t size = i == 3 ? sizeof stored : i == 1 ? 2 : sizeof raw;
    Pieces p = {.cursor = bytes + size,
                .left = i == 1 ? sizeof raw - size : 0,
                .reject = i == 2};
    const char *error;
    int result = ziran_zip_inflate_window(&bytes, &size, read_piece, &p, p.ring,
                                          sizeof p.ring, write_piece, &p, &error);
    check(!error, "unexpected decode error");
    if (i == 3) {
      check(result == -2 && !bytes && !size && p.written == 2, "short input");
    } else if (i == 2) {
      check(result == -1 && bytes && p.written == 256, "rejected chunk");
    } else {
      check(result == 1 && p.written == 480 && bytes == raw + sizeof raw - 1 &&
                size + p.left == 1,
            "member boundary");
    }
  }
}

static void test_lz4_runs(void) {
  unsigned char bytes[65547];
  const size_t sizes[] = {1023, 1024, 2048, 2060, 65535, 65536, sizeof bytes};
  const unsigned periods[] = {1, 3, 14, 15, 16, 63, 64, 65};
  for (size_t j = 0; j < sizeof periods / sizeof *periods; j++) {
    for (size_t i = 0; i < sizeof sizes / sizeof *sizes; i++) {
      size_t n = sizes[i];
      for (size_t k = 0; k < n; k++) {
        bytes[k] = k % periods[j];
      }
      for (unsigned pass = 0; pass < 3; pass++) {
        if (pass) {
          bytes[n - 4 - pass] ^= 128;
        }
        size_t length, got;
        uint8_t *block = zc_compress(ZC_LZ4, bytes, n, -1, &length);
        assert(block && length < n);
        uint8_t *decoded = zc_decompress(ZC_LZ4, block, length, n, &got);
        assert(decoded && got == n && !memcmp(decoded, bytes, n));
        assert(!zc_decompress(ZC_LZ4, block, length, n - 1, &got));
        assert(!zc_decompress(ZC_LZ4, block, length - 1, n, &got));
        free(decoded);
        free(block);
      }
    }
  }
  uint8_t truncated[] = {0, 16, 0, 0, 0xf0, 255, 255, 255, 255, 255, 255, 255, 255};
  size_t got;
  assert(!zc_decompress(ZC_LZ4, truncated, sizeof truncated, 4096, &got));
}

int main(int count, char **args) {
  test_lz4_runs();
  test_window();
  ZiranZipBuild build = {0};
  ZiranZipArchive archive = {0};
  size_t length;
  for (int at = 2; at < count; at++) {
    size_t size;
    unsigned char *bytes = load(args[at], &size);
    const char *name = strrchr(args[at], '/') + 1;
    if (at == 2) {
      ziran_zip_add(&build, name, bytes, size, 0);
    } else {
      ziran_zip_add_deflated(&build, name, bytes, size, 6);
    }
    free(bytes);
  }
  unsigned char *made = ziran_zip_build(&build, &length);
  if (!made || !ziran_zip_parse_limited(&archive, made, length, 1u << 28) ||
      archive.count != (size_t)count - 2) {
    fprintf(stderr, "%s\n", made ? archive.error : "not built");
    return 1;
  }
  for (size_t at = 0; at < archive.count; at++) {
    size_t size;
    unsigned char *right = load(args[at + 2], &size);
    unsigned char *read = ziran_zip_read(&archive, at);
    if (!read || archive.entries[at].size != size || memcmp(read, right, size)) {
      return 1;
    }
    free(read);
    free(right);
  }
  ziran_zip_clear(&archive);
  compare(made, length);
  if (count > 3) {
    damage(made, length);
    pieces(count - 2, args + 2);
    refusals();
    permissions();
    reordered();
    many();
  }
  if (ziran_zip_parse_limited(&archive, made, length, 21)) {
    return 1;
  }
  ziran_zip_clear(&archive);
  ziran_zip_add(&build, "", "", 0, 0);
  if (ziran_zip_build(&build, &length)) {
    return 1;
  }
  FILE *file = fopen(args[1], "wb");
  if (!file || fwrite(made, 1, length, file) != length || fclose(file)) {
    return 2;
  }
  free(made);
  return 0;
}
