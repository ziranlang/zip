/* Builds an archive from the files named after the first argument, reads it back with
 * the module's own reader and writes it to the first. */

#include "../archive.h"
#include "../build.h"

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

int main(int count, char **args) {
  ZiranZipBuild build = {0};
  ZiranZipArchive archive = {0};
  size_t length;
  for (int at = 2; at < count; at++) {
    size_t size;
    unsigned char *bytes = load(args[at], &size);
    ziran_zip_add(&build, strrchr(args[at], '/') + 1, bytes, size, at == 2 ? 0 : 6);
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
