#ifndef ZIRAN_ZIP_BUILD_H
#define ZIRAN_ZIP_BUILD_H

#include <stddef.h>
#include <stdint.h>

/* Builds a ZIP archive in memory. Initialize to zero. Equal input gives equal bytes:
   every entry carries the same date, 1 January 1980. */
typedef struct {
  unsigned char *bytes, *directory;
  size_t length, room, directory_length, directory_room;
  uint32_t count;
  int failed;
} ZiranZipBuild;

/* Adds a file. NAME is UTF-8 with "/" between folders. LEVEL 0 stores the bytes as they
   are, as OpenDocument asks for its first entry. A failure stays until the end. */
void ziran_zip_add(ZiranZipBuild *build, const char *name, const void *bytes,
                   size_t length, int level);
/* Returns the archive for the caller to free, or NULL after a failure. */
unsigned char *ziran_zip_build(ZiranZipBuild *build, size_t *length);
/* Frees what was built so far. */
void ziran_zip_abandon(ZiranZipBuild *build);

#endif
