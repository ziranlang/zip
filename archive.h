#ifndef ZIRAN_ZIP_ARCHIVE_H
#define ZIRAN_ZIP_ARCHIVE_H

#include <stddef.h>
#include <stdint.h>

#define ZIRAN_ZIP_BYTE_LIMIT (64u * 1024u * 1024u)
#define ZIRAN_ZIP_ENTRY_LIMIT 1024u
#define ZIRAN_ZIP_RATIO_LIMIT 1024u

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
} ZiranZipEntry;

typedef struct {
  /* The caller owns these bytes and keeps them alive until clear(). */
  const unsigned char *bytes;
  size_t length;
  ZiranZipEntry *entries;
  size_t count;
  uint32_t limit;
  char error[192];
} ZiranZipArchive;

/* Initialize ARCHIVE to zero before the first parse. A failed parse can be
   cleared normally. Errors describe malformed or unsupported archives. */
int ziran_zip_parse(ZiranZipArchive *archive, const unsigned char *bytes,
                    size_t length);
/* The same with another limit in place of ZIRAN_ZIP_BYTE_LIMIT, for the archive as
   well as for all its files together. */
int ziran_zip_parse_limited(ZiranZipArchive *archive, const unsigned char *bytes,
                            size_t length, uint32_t limit);
void ziran_zip_clear(ZiranZipArchive *archive);

/* Returns owned bytes only after validating the complete stream and CRC.
   Even an empty file returns an allocation. The caller frees the result. */
unsigned char *ziran_zip_read(ZiranZipArchive *archive, size_t index);

/* Chunks are provisional until the complete stream and CRC have passed.
   A sink must discard its output if this returns false. */
typedef int (*ZiranZipChunk)(void *, const unsigned char *, size_t);
int ziran_zip_stream(ZiranZipArchive *archive, size_t index, ZiranZipChunk chunk,
                     void *state);

#endif
