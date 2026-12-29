/* Time the name checks used by a file writer, then open and read every entry
 * through the file reader's source callback. Keep disk I/O outside the timer. */
#include "../../archive.h"
#include "../../build.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef BASELINE
/* The lookup loop in archive-native.c before the directory index. */
static size_t locate(const ZiranZipArchive *archive, const char *name) {
  size_t at = 0;
  while (at < archive->count && strcmp(archive->entries[at].name, name)) {
    at++;
  }
  return at;
}
#else
#define locate ziran_zip_find
#endif

typedef struct {
  unsigned char *bytes;
  size_t length;
} Data;

static int read_at(void *state, size_t offset, unsigned char *out, size_t length) {
  Data *data = state;
  assert(offset <= data->length && length <= data->length - offset);
  memcpy(out, data->bytes + offset, length);
  return 1;
}

static void measure(unsigned count, unsigned rounds, const char *path) {
  char(*names)[40] = malloc(count * sizeof *names);
  assert(names);
  for (unsigned i = 0; i < count; i++) {
    snprintf(names[i], sizeof *names, "diary/photos/%06u.jpg", i * 7919 % count);
  }
  Data data = {0};
  clock_t start = clock();
  for (unsigned round = 0; round < rounds; round++) {
    free(data.bytes);
    ZiranZipBuild build = {0};
    for (unsigned i = 0; i < count; i++) {
      assert(!ziran_zip_has(&build, names[i]));
      ziran_zip_add(&build, names[i], names[i], strlen(names[i]), 0);
    }
    data.bytes = ziran_zip_build(&build, &data.length);
    assert(data.bytes);
  }
  clock_t written = clock();
  for (unsigned round = 0; round < rounds; round++) {
    ZiranZipArchive archive = {0};
    assert(ziran_zip_parse_source(&archive, read_at, &data, data.length,
                                  ZIRAN_ZIP_BYTE_LIMIT, count));
    for (unsigned i = count; i--;) {
      size_t at = locate(&archive, names[i]);
      assert(at == i);
      unsigned char *bytes = ziran_zip_read(&archive, at);
      assert(bytes && archive.entries[at].size == strlen(names[i]));
      assert(!memcmp(bytes, names[i], strlen(names[i])));
      free(bytes);
    }
    ziran_zip_clear(&archive);
  }
  clock_t read = clock();
  double scale = 1e6 / CLOCKS_PER_SEC / rounds;
  printf("%u %.3f %.3f\n", count, (written - start) * scale, (read - written) * scale);
  if (path) {
    FILE *out = fopen(path, "wb");
    assert(out && fwrite(data.bytes, 1, data.length, out) == data.length);
    assert(!fclose(out));
  }
  free(data.bytes);
  free(names);
}

int main(int argc, char **argv) {
  measure(16, 512, NULL);
  measure(1024, 4, NULL);
  measure(8192, 1, argc == 2 ? argv[1] : NULL);
  return 0;
}
