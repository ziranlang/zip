#ifndef ZIRAN_ZIP_ARCHIVE_H
#define ZIRAN_ZIP_ARCHIVE_H

#include <stddef.h>
#include <stdint.h>

#define ZIRAN_ZIP_BYTE_LIMIT (64u * 1024u * 1024u)
#define ZIRAN_ZIP_ENTRY_LIMIT 1024u
#define ZIRAN_ZIP_RATIO_LIMIT 1024u
/* The most a caller can allow: without ZIP64, and a file offset stays in 31 bits. */
#define ZIRAN_ZIP_MOST_BYTES 0x7fffffffu
#define ZIRAN_ZIP_MOST_ENTRIES 0xffffu

typedef struct {
  char *name;
  uint32_t crc;
  uint32_t compressed_size;
  uint32_t size;
  uint32_t data_offset;
  uint32_t local_offset;
  uint32_t local_end;
  uint16_t flags;
  uint16_t method;
  int directory;
  /* Access bits only, or -1 when the creator did not supply permissions. */
  int permissions;
} ZiranZipEntry;

/* Reads exactly LENGTH bytes at OFFSET of an archive, or returns 0. */
typedef int (*ZiranZipRead)(void *state, size_t offset, unsigned char *bytes,
                            size_t length);

typedef struct {
  /* The caller owns these bytes and keeps them alive until clear(). */
  const unsigned char *bytes;
  size_t length;
  ZiranZipEntry *entries;
  size_t count;
  uint32_t limit;
  char error[192];
  /* An archive that is not in memory: BYTES is NULL, and only its directory and one
     piece of an entry are ever loaded. */
  ZiranZipRead read;
  void *state;
  /* Sorted pointers into entries. The public entry order stays unchanged. */
  const ZiranZipEntry **names;
} ZiranZipArchive;

/* Initialize ARCHIVE to zero before the first parse. A failed parse can be
   cleared normally. Errors describe malformed or unsupported archives. */
int ziran_zip_parse(ZiranZipArchive *archive, const unsigned char *bytes,
                    size_t length);
/* The same with another limit in place of ZIRAN_ZIP_BYTE_LIMIT, for the archive as
   well as for all its files together. */
int ziran_zip_parse_limited(ZiranZipArchive *archive, const unsigned char *bytes,
                            size_t length, uint32_t limit);
/* In-memory input with explicit bounds on both bytes and directory entries. */
int ziran_zip_parse_bounded(ZiranZipArchive *archive, const unsigned char *bytes,
                            size_t length, uint32_t limit, uint32_t entries);
/* The same for an archive of LENGTH bytes that READ gets from a file. STATE stays
   alive until clear(). At most ENTRIES entries, instead of ZIRAN_ZIP_ENTRY_LIMIT. */
int ziran_zip_parse_source(ZiranZipArchive *archive, ZiranZipRead read, void *state,
                           size_t length, uint32_t limit, uint32_t entries);
void ziran_zip_clear(ZiranZipArchive *archive);
/* Exact UTF-8 name lookup. Returns archive->count when absent. */
size_t ziran_zip_find(const ZiranZipArchive *archive, const char *name);
/* Whether an entry can have this name: relative, UTF-8, without "." or ".." parts. */
int ziran_zip_valid_name(const unsigned char *name, size_t length);

/* Returns owned bytes only after validating the complete stream and CRC.
   Even an empty file returns an allocation. The caller frees the result. */
unsigned char *ziran_zip_read(ZiranZipArchive *archive, size_t index);

/* Chunks are provisional until the complete stream and CRC have passed.
   A sink must discard its output if this returns false. */
typedef int (*ZiranZipChunk)(void *, const unsigned char *, size_t);
int ziran_zip_stream(ZiranZipArchive *archive, size_t index, ZiranZipChunk chunk,
                     void *state);

#endif
