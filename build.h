#ifndef ZIRAN_ZIP_BUILD_H
#define ZIRAN_ZIP_BUILD_H

#include <stddef.h>
#include <stdint.h>

/* Takes the next LENGTH bytes of an archive, or returns 0. */
typedef int (*ZiranZipWrite)(void *state, const unsigned char *bytes, size_t length);

/* Builds a ZIP archive in memory. Initialize to zero. Equal input gives equal bytes:
   every entry carries the same date, 1 January 1980. */
typedef struct {
  unsigned char *bytes, *directory;
  size_t length, room, directory_length, directory_room;
  uint32_t count;
  int failed;
  /* Set WRITE to send the archive there piece by piece: BYTES stays NULL. */
  ZiranZipWrite write;
  void *state;
  /* What ziran_zip_begin announced and ziran_zip_put has not brought yet. */
  size_t rest;
  uint32_t announced, crc;
  /* Central header offsets plus one. The directory can move as it grows. */
  uint32_t *names, name_capacity;
} ZiranZipBuild;

/* Adds a file. NAME is UTF-8 with "/" between folders. LEVEL 0 stores the bytes as they
   are, as OpenDocument asks for its first entry. A failure stays until the end. */
void ziran_zip_add(ZiranZipBuild *build, const char *name, const void *bytes,
                   size_t length, int level);
/* Always use DEFLATE, even for short or incompressible data. The encoded
   payload goes to WRITE in bounded blocks followed by a data descriptor. */
void ziran_zip_add_deflated(ZiranZipBuild *build, const char *name, const void *bytes,
                            size_t length, int level);
/* Whether an entry of that name was added. */
int ziran_zip_has(const ZiranZipBuild *build, const char *name);
/* Adds a file of LENGTH bytes and that CRC-32, stored as it is, whose bytes follow in
   any number of ziran_zip_put calls. */
void ziran_zip_begin(ZiranZipBuild *build, const char *name, uint32_t crc,
                     size_t length);
void ziran_zip_put(ZiranZipBuild *build, const void *bytes, size_t length);
/* Completes an archive that goes to WRITE. Returns 0 after any failure. */
int ziran_zip_finish(ZiranZipBuild *build);
/* Returns the archive for the caller to free, or NULL after a failure. */
unsigned char *ziran_zip_build(ZiranZipBuild *build, size_t *length);
/* Frees what was built so far. */
void ziran_zip_abandon(ZiranZipBuild *build);

#endif
