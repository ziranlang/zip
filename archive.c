#include "archive.h"
#include "deflate.h"
#ifndef ZIRAN_TEXT_H
#include "../text/ziran_text.h"
#endif

#include <stdlib.h>
#include <string.h>

static uint16_t little16(const unsigned char *bytes) {
  return (uint16_t)((uint16_t)bytes[0] | ((uint16_t)bytes[1] << 8));
}

static uint32_t little32(const unsigned char *bytes) {
  return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) | ((uint32_t)bytes[2] << 16) |
         ((uint32_t)bytes[3] << 24);
}

static int failure(ZiranZipArchive *archive, const char *message) {
  size_t length = strlen(message);
  if (length >= sizeof archive->error) {
    length = sizeof archive->error - 1;
  }
  memcpy(archive->error, message, length);
  archive->error[length] = 0;
  return 0;
}

static int fits(size_t offset, size_t size, size_t end) {
  return offset <= end && size <= end - offset;
}

/* The end of an archive with the longest comment, or a local name with extra fields. */
enum { ZIP_ROOM = 4096 + 65535, ZIP_CHUNK = 16384 };

/* LENGTH bytes at OFFSET: where they are in memory, or read into ROOM. */
static const unsigned char *view(ZiranZipArchive *archive, size_t offset, size_t length,
                                 unsigned char *room) {
  if (!archive->read) {
    return archive->bytes + offset;
  }
  if (!archive->read(archive->state, offset, room, length)) {
    failure(archive, "cannot read the archive");
    return NULL;
  }
  return room;
}

int ziran_zip_valid_name(const unsigned char *name, size_t length) {
  if (length == 0 || length > 4096 || name[0] == '/' ||
      !zx_text_utf8_valid(name, length)) {
    return 0;
  }
  for (size_t index = 0; index < length; index++) {
    if (name[index] == 0 || name[index] == '\\' || name[index] == ':' ||
        name[index] < 32 || name[index] == 127) {
      return 0;
    }
  }
  for (size_t start = 0; start < length;) {
    size_t end = start;
    while (end < length && name[end] != '/') {
      end++;
    }
    size_t size = end - start;
    if (size == 0 || (size == 1 && name[start] == '.') ||
        (size == 2 && name[start] == '.' && name[start + 1] == '.')) {
      return 0;
    }
    start = end + 1;
  }
  return 1;
}

static int valid_extra(const unsigned char *bytes, size_t size) {
  size_t offset = 0;
  while (offset < size) {
    if (!fits(offset, 4, size)) {
      return 0;
    }
    uint16_t tag = little16(bytes + offset);
    uint16_t length = little16(bytes + offset + 2);
    offset += 4;
    if (tag == 1 || !fits(offset, length, size)) {
      return 0;
    }
    offset += length;
  }
  return 1;
}

static int local_entry(ZiranZipArchive *archive, ZiranZipEntry *entry,
                       size_t central_offset, unsigned char *room) {
  size_t start = entry->local_offset;
  if (!fits(start, 30, central_offset)) {
    return failure(archive, "local header is outside the file area");
  }
  unsigned char fields[30], after[16];
  const unsigned char *header = view(archive, start, sizeof fields, fields);
  if (!header) {
    return 0;
  }
  if (little32(header) != 0x04034b50u || little16(header + 6) != entry->flags ||
      little16(header + 8) != entry->method) {
    return failure(archive, "local and central headers disagree");
  }
  size_t name_length = little16(header + 26);
  size_t extra_length = little16(header + 28);
  size_t data = start + 30;
  const unsigned char *name = NULL;
  if (name_length == strlen(entry->name) &&
      fits(data, name_length + extra_length, central_offset)) {
    name = view(archive, data, name_length + extra_length, room);
    if (!name) {
      return 0;
    }
  }
  if (!name || memcmp(name, entry->name, name_length) != 0 ||
      !valid_extra(name + name_length, extra_length)) {
    return failure(archive, "invalid local name or extra fields");
  }
  data += name_length + extra_length;
  if (!fits(data, entry->compressed_size, central_offset)) {
    return failure(archive, "entry data is outside the file area");
  }
  size_t end = data + entry->compressed_size;
  if (entry->flags & 8u) {
    if ((little32(header + 14) != 0 && little32(header + 14) != entry->crc) ||
        (little32(header + 18) != 0 &&
         little32(header + 18) != entry->compressed_size) ||
        (little32(header + 22) != 0 && little32(header + 22) != entry->size)) {
      return failure(archive, "local sizes or CRC disagree with descriptor");
    }
    if (!fits(end, 12, central_offset)) {
      return failure(archive, "missing data descriptor");
    }
    size_t rest = central_offset - end;
    const unsigned char *descriptor =
        view(archive, end, rest < sizeof after ? rest : sizeof after, after);
    if (!descriptor) {
      return 0;
    }
    int plain_descriptor = little32(descriptor) == entry->crc &&
                           little32(descriptor + 4) == entry->compressed_size &&
                           little32(descriptor + 8) == entry->size;
    if (!plain_descriptor && little32(descriptor) == 0x08074b50u) {
      end += 4;
      if (!fits(end, 12, central_offset)) {
        return failure(archive, "truncated data descriptor");
      }
      descriptor += 4;
    }
    if (little32(descriptor) != entry->crc ||
        little32(descriptor + 4) != entry->compressed_size ||
        little32(descriptor + 8) != entry->size) {
      return failure(archive, "data descriptor disagrees with central header");
    }
    end += 12;
  } else if (little32(header + 14) != entry->crc ||
             little32(header + 18) != entry->compressed_size ||
             little32(header + 22) != entry->size) {
    return failure(archive, "local sizes or CRC disagree with central header");
  }
  entry->data_offset = (uint32_t)data;
  entry->local_end = (uint32_t)end;
  return 1;
}

static int stream_entry(ZiranZipArchive *archive, const ZiranZipEntry *entry,
                        ZiranZipChunk chunk, void *state);

/* DIRECTORY has the archive's bytes from CENTRAL_OFFSET to CENTRAL_END. */
static int central_entry(ZiranZipArchive *archive, size_t index, size_t *offset,
                         const unsigned char *directory, size_t central_end,
                         size_t central_offset, uint64_t *total, unsigned char *room) {
  if (!fits(*offset, 46, central_end)) {
    return failure(archive, "truncated central header");
  }
  const unsigned char *header = directory + (*offset - central_offset);
  if (little32(header) != 0x02014b50u || little16(header + 34) != 0) {
    return failure(archive, "invalid or multi-disk central header");
  }
  ZiranZipEntry *entry = archive->entries + index;
  entry->flags = little16(header + 8);
  entry->method = little16(header + 10);
  entry->crc = little32(header + 16);
  entry->compressed_size = little32(header + 20);
  entry->size = little32(header + 24);
  entry->local_offset = little32(header + 42);
  if ((entry->flags & ~0x080eu) != 0 || (entry->method != 0 && entry->method != 8) ||
      (entry->method == 0 && (entry->flags & 6u) != 0)) {
    return failure(archive, "unsupported encryption, compression or flags");
  }
  uint32_t attributes = little32(header + 38);
  uint32_t mode = attributes >> 16;
  entry->permissions = -1;
  if (attributes && header[5] == 3) {
    entry->permissions = (int)(mode & 0777u);
  } else if (attributes && header[5] == 0) {
    entry->permissions = (attributes & 16u) ? 0775 : 0664;
    if (attributes & 1u) {
      entry->permissions &= ~0222;
    }
  }
  uint32_t kind = mode & 0170000u;
  if (kind != 0 && kind != 0100000u && kind != 0040000u) {
    return failure(archive, "links and special files are unsupported");
  }
  size_t name_length = little16(header + 28);
  size_t extra_length = little16(header + 30);
  size_t comment_length = little16(header + 32);
  size_t name_offset = *offset + 46;
  const unsigned char *name = header + 46;
  if (!fits(name_offset, name_length + extra_length + comment_length, central_end) ||
      !ziran_zip_valid_name(name, name_length) ||
      !valid_extra(name + name_length, extra_length)) {
    return failure(archive, "invalid entry name or extra fields");
  }
  entry->name = malloc(name_length + 1);
  if (!entry->name) {
    return failure(archive, "out of memory");
  }
  memcpy(entry->name, name, name_length);
  entry->name[name_length] = 0;
  entry->directory = entry->name[name_length - 1] == '/';
  if ((kind == 0040000u && !entry->directory) ||
      (kind == 0100000u && entry->directory) ||
      (entry->directory && (entry->size != 0 || entry->crc != 0))) {
    return failure(archive, "invalid directory entry");
  }
  *total += entry->size;
  if (entry->size > archive->limit || entry->compressed_size > archive->limit ||
      *total > archive->limit ||
      (uint64_t)entry->size >
          (uint64_t)entry->compressed_size * ZIRAN_ZIP_RATIO_LIMIT ||
      (entry->method == 0 && entry->size != entry->compressed_size)) {
    return failure(archive, "entry exceeds size or compression ratio limits");
  }
  if (!local_entry(archive, entry, central_offset, room)) {
    return 0;
  }
  if (entry->directory && !stream_entry(archive, entry, NULL, NULL)) {
    return failure(archive, "directory stream is corrupt");
  }
  *offset = name_offset + name_length + extra_length + comment_length;
  return 1;
}

static int by_name(const void *left, const void *right) {
  const ZiranZipEntry *const *a = left, *const *b = right;
  return strcmp((*a)->name, (*b)->name);
}

static int by_place(const void *left, const void *right) {
  const ZiranZipEntry *const *a = left, *const *b = right;
  return ((*a)->local_offset > (*b)->local_offset) -
         ((*a)->local_offset < (*b)->local_offset);
}

static int separate_entries(ZiranZipArchive *archive) {
  size_t count = archive->count;
  if (!count) {
    return 1;
  }
  const ZiranZipEntry **order = malloc(count * sizeof *order);
  if (!order) {
    return failure(archive, "out of memory");
  }
  int ordered = 1;
  for (size_t index = 0; index < count; index++) {
    order[index] = archive->entries + index;
    if (index && order[index - 1]->local_end > order[index]->local_offset) {
      ordered = 0;
    }
  }
  /* Most directories already follow the order of the local headers. */
  if (!ordered) {
    qsort(order, count, sizeof *order, by_place);
    for (size_t index = 1; index < count; index++) {
      if (order[index - 1]->local_end > order[index]->local_offset) {
        free(order);
        return failure(archive, "duplicate names or overlapping entries");
      }
    }
  }
  qsort(order, count, sizeof *order, by_name);
  for (size_t index = 1; index < count; index++) {
    if (!strcmp(order[index - 1]->name, order[index]->name)) {
      free(order);
      return failure(archive, "duplicate names or overlapping entries");
    }
  }
  archive->names = order;
  return 1;
}

size_t ziran_zip_find(const ZiranZipArchive *archive, const char *name) {
  size_t first = 0, end = archive->names ? archive->count : 0;
  while (first < end) {
    size_t mid = first + (end - first) / 2;
    const ZiranZipEntry *entry = archive->names[mid];
    int cmp = strcmp(entry->name, name);
    if (!cmp) {
      return (size_t)(entry - archive->entries);
    }
    if (cmp < 0) {
      first = mid + 1;
    } else {
      end = mid;
    }
  }
  return archive->count;
}

/* ROOM has ZIP_ROOM bytes for an archive that is not in memory. */
static int parse_archive(ZiranZipArchive *archive, uint32_t entries,
                         unsigned char *room) {
  size_t length = archive->length;
  if (length < 22 || length > archive->limit) {
    return failure(archive, archive->limit == ZIRAN_ZIP_BYTE_LIMIT
                                ? "archive is truncated or exceeds 64 MiB"
                                : "archive is truncated or too large");
  }
  size_t minimum = length > 65557 ? length - 65557 : 0;
  size_t end = length - 22;
  const unsigned char *tail = view(archive, minimum, length - minimum, room);
  if (!tail) {
    return 0;
  }
  const unsigned char *footer;
  for (;;) {
    footer = tail + (end - minimum);
    if (little32(footer) == 0x06054b50u && end + 22 + little16(footer + 20) == length) {
      break;
    }
    if (end == minimum) {
      return failure(archive, "missing end of central directory");
    }
    end--;
  }
  size_t count = little16(footer + 10);
  size_t central_size = little32(footer + 12);
  size_t central_offset = little32(footer + 16);
  if (little16(footer + 4) != 0 || little16(footer + 6) != 0 ||
      little16(footer + 8) != count || count > entries ||
      central_size > ZIRAN_ZIP_BYTE_LIMIT || !fits(central_offset, central_size, end) ||
      central_offset + central_size != end) {
    return failure(archive, "invalid, oversized or multi-disk central directory");
  }
  archive->entries = calloc(count ? count : 1, sizeof *archive->entries);
  if (!archive->entries) {
    return failure(archive, "out of memory");
  }
  archive->count = count;
  unsigned char *loaded = NULL;
  if (archive->read) {
    loaded = malloc(central_size ? central_size : 1);
    if (!loaded) {
      return failure(archive, "out of memory");
    }
  }
  const unsigned char *directory = view(archive, central_offset, central_size, loaded);
  size_t offset = central_offset, index = 0;
  uint64_t total = 0;
  while (directory && index < count &&
         central_entry(archive, index, &offset, directory, end, central_offset, &total,
                       room)) {
    index++;
  }
  free(loaded);
  if (!directory || index < count) {
    return 0;
  }
  if (offset != end) {
    return failure(archive, "unclaimed central directory bytes");
  }
  return separate_entries(archive);
}

int ziran_zip_parse(ZiranZipArchive *archive, const unsigned char *bytes,
                    size_t length) {
  return ziran_zip_parse_limited(archive, bytes, length, ZIRAN_ZIP_BYTE_LIMIT);
}

int ziran_zip_parse_limited(ZiranZipArchive *archive, const unsigned char *bytes,
                            size_t length, uint32_t limit) {
  return ziran_zip_parse_bounded(archive, bytes, length, limit, ZIRAN_ZIP_ENTRY_LIMIT);
}

int ziran_zip_parse_bounded(ZiranZipArchive *archive, const unsigned char *bytes,
                            size_t length, uint32_t limit, uint32_t entries) {
  ziran_zip_clear(archive);
  archive->bytes = bytes;
  archive->length = length;
  archive->limit = limit;
  return bytes ? parse_archive(archive, entries, NULL)
               : failure(archive, "archive is truncated or too large");
}

int ziran_zip_parse_source(ZiranZipArchive *archive, ZiranZipRead read, void *state,
                           size_t length, uint32_t limit, uint32_t entries) {
  ziran_zip_clear(archive);
  archive->read = read;
  archive->state = state;
  archive->length = length;
  archive->limit = limit;
  unsigned char *room = malloc(ZIP_ROOM);
  int parsed =
      room ? parse_archive(archive, entries, room) : failure(archive, "out of memory");
  free(room);
  return parsed;
}

void ziran_zip_clear(ZiranZipArchive *archive) {
  for (size_t index = 0; index < archive->count; index++) {
    free(archive->entries[index].name);
  }
  free(archive->names);
  free(archive->entries);
  memset(archive, 0, sizeof *archive);
}

static const ZiranZipEntry *file_entry(ZiranZipArchive *archive, size_t index) {
  if (archive->error[0] || index >= archive->count) {
    failure(archive, "archive is invalid or entry is absent");
    return NULL;
  }
  const ZiranZipEntry *entry = archive->entries + index;
  if (entry->directory) {
    failure(archive, "cannot read a directory as a file");
    return NULL;
  }
  return entry;
}

typedef struct {
  uint32_t crc;
  ZiranZipChunk chunk;
  void *state;
} Stream;

static int stream_chunk(void *state, const unsigned char *bytes, size_t length) {
  Stream *stream = state;
  stream->crc = ziran_zip_crc32(stream->crc, bytes, length);
  return !stream->chunk || stream->chunk(stream->state, bytes, length);
}

/* The packed bytes of an entry, one piece after the other. */
typedef struct {
  ZiranZipArchive *archive;
  size_t offset, rest;
  unsigned char *room;
} Packed;

static size_t next_packed(void *state, const unsigned char **bytes) {
  Packed *packed = state;
  size_t length = packed->rest < ZIP_CHUNK ? packed->rest : ZIP_CHUNK;
  if (!length ||
      !(*bytes = view(packed->archive, packed->offset, length, packed->room))) {
    return 0;
  }
  packed->offset += length;
  packed->rest -= length;
  return length;
}

static int unpack(ZiranZipArchive *archive, const ZiranZipEntry *entry, Packed *packed,
                  Stream *stream) {
  if (entry->method) {
    int result =
        ziran_zip_inflate_from(next_packed, packed, entry->size, stream_chunk, stream);
    if (result < 0 || archive->error[0]) {
      return 0;
    }
    if (!result) {
      return failure(archive, "entry stream or CRC is corrupt");
    }
  } else {
    const unsigned char *bytes = NULL;
    size_t length;
    while ((length = next_packed(packed, &bytes)) > 0) {
      if (!stream_chunk(stream, bytes, length)) {
        return 0;
      }
    }
  }
  if (archive->error[0]) {
    return 0;
  }
  return stream->crc == entry->crc ||
         failure(archive, "entry stream or CRC is corrupt");
}

static int stream_entry(ZiranZipArchive *archive, const ZiranZipEntry *entry,
                        ZiranZipChunk chunk, void *state) {
  Stream stream = {.chunk = chunk, .state = state};
  Packed packed = {archive, entry->data_offset, entry->compressed_size, NULL};
  if (archive->read && !(packed.room = malloc(ZIP_CHUNK))) {
    return failure(archive, "out of memory");
  }
  int unpacked = unpack(archive, entry, &packed, &stream);
  free(packed.room);
  return unpacked;
}

int ziran_zip_stream(ZiranZipArchive *archive, size_t index, ZiranZipChunk chunk,
                     void *state) {
  const ZiranZipEntry *entry = file_entry(archive, index);
  return entry && stream_entry(archive, entry, chunk, state);
}

static int collect(void *state, const unsigned char *bytes, size_t length) {
  unsigned char **end = state;
  memcpy(*end, bytes, length);
  *end += length;
  return 1;
}

unsigned char *ziran_zip_read(ZiranZipArchive *archive, size_t index) {
  const ZiranZipEntry *entry = file_entry(archive, index);
  if (!entry) {
    return NULL;
  }
  unsigned char *output = malloc((size_t)entry->size + 1);
  if (!output) {
    failure(archive, "out of memory");
    return NULL;
  }
  unsigned char *end = output;
  if (!ziran_zip_stream(archive, index, collect, &end)) {
    free(output);
    return NULL;
  }
  output[entry->size] = 0;
  return output;
}
