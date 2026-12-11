#include "archive.h"
#include "../text/ziran_text.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

static uint16_t little16(const unsigned char *bytes) {
  return (uint16_t)((uint16_t)bytes[0] | ((uint16_t)bytes[1] << 8));
}

static uint32_t little32(const unsigned char *bytes) {
  return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) | ((uint32_t)bytes[2] << 16) |
         ((uint32_t)bytes[3] << 24);
}

static int failure(ZiranZipArchive *archive, const char *message) {
  snprintf(archive->error, sizeof archive->error, "%s", message);
  return 0;
}

static int fits(size_t offset, size_t size, size_t end) {
  return offset <= end && size <= end - offset;
}

static int valid_name(const unsigned char *name, size_t length) {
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
                       size_t central_offset) {
  size_t start = entry->local_offset;
  if (!fits(start, 30, central_offset)) {
    return failure(archive, "local header is outside the file area");
  }
  const unsigned char *header = archive->bytes + start;
  if (little32(header) != 0x04034b50u || little16(header + 6) != entry->flags ||
      little16(header + 8) != entry->method) {
    return failure(archive, "local and central headers disagree");
  }
  size_t name_length = little16(header + 26);
  size_t extra_length = little16(header + 28);
  size_t data = start + 30;
  if (name_length != strlen(entry->name) ||
      !fits(data, name_length + extra_length, central_offset) ||
      memcmp(archive->bytes + data, entry->name, name_length) != 0 ||
      !valid_extra(archive->bytes + data + name_length, extra_length)) {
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
    const unsigned char *descriptor = archive->bytes + end;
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

static int central_entry(ZiranZipArchive *archive, size_t index, size_t *offset,
                         size_t central_end, size_t central_offset, uint64_t *total) {
  if (!fits(*offset, 46, central_end)) {
    return failure(archive, "truncated central header");
  }
  const unsigned char *header = archive->bytes + *offset;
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
  uint32_t mode = little32(header + 38) >> 16;
  uint32_t kind = mode & 0170000u;
  if (kind != 0 && kind != 0100000u && kind != 0040000u) {
    return failure(archive, "links and special files are unsupported");
  }
  size_t name_length = little16(header + 28);
  size_t extra_length = little16(header + 30);
  size_t comment_length = little16(header + 32);
  size_t name_offset = *offset + 46;
  if (!fits(name_offset, name_length + extra_length + comment_length, central_end) ||
      !valid_name(archive->bytes + name_offset, name_length) ||
      !valid_extra(archive->bytes + name_offset + name_length, extra_length)) {
    return failure(archive, "invalid entry name or extra fields");
  }
  entry->name = malloc(name_length + 1);
  if (!entry->name) {
    return failure(archive, "out of memory");
  }
  memcpy(entry->name, archive->bytes + name_offset, name_length);
  entry->name[name_length] = 0;
  entry->directory = entry->name[name_length - 1] == '/';
  if ((kind == 0040000u && !entry->directory) ||
      (kind == 0100000u && entry->directory) ||
      (entry->directory && (entry->size != 0 || entry->crc != 0))) {
    return failure(archive, "invalid directory entry");
  }
  *total += entry->size;
  if (entry->size > ZIRAN_ZIP_BYTE_LIMIT ||
      entry->compressed_size > ZIRAN_ZIP_BYTE_LIMIT || *total > ZIRAN_ZIP_BYTE_LIMIT ||
      (uint64_t)entry->size >
          (uint64_t)entry->compressed_size * ZIRAN_ZIP_RATIO_LIMIT ||
      (entry->method == 0 && entry->size != entry->compressed_size)) {
    return failure(archive, "entry exceeds size or compression ratio limits");
  }
  if (!local_entry(archive, entry, central_offset)) {
    return 0;
  }
  if (entry->directory && !stream_entry(archive, entry, NULL, NULL)) {
    return failure(archive, "directory stream is corrupt");
  }
  for (size_t earlier = 0; earlier < index; earlier++) {
    const ZiranZipEntry *other = archive->entries + earlier;
    if (strcmp(entry->name, other->name) == 0 ||
        (entry->local_offset < other->local_end &&
         other->local_offset < entry->local_end)) {
      return failure(archive, "duplicate names or overlapping entries");
    }
  }
  *offset = name_offset + name_length + extra_length + comment_length;
  return 1;
}

int ziran_zip_parse(ZiranZipArchive *archive, const unsigned char *bytes,
                    size_t length) {
  ziran_zip_clear(archive);
  archive->bytes = bytes;
  archive->length = length;
  if (!bytes || length < 22 || length > ZIRAN_ZIP_BYTE_LIMIT) {
    return failure(archive, "archive is truncated or exceeds 64 MiB");
  }
  size_t minimum = length > 65557 ? length - 65557 : 0;
  size_t end = length - 22;
  for (;;) {
    if (little32(bytes + end) == 0x06054b50u &&
        fits(end, (size_t)22 + little16(bytes + end + 20), length) &&
        end + 22 + little16(bytes + end + 20) == length) {
      break;
    }
    if (end == minimum) {
      return failure(archive, "missing end of central directory");
    }
    end--;
  }
  const unsigned char *footer = bytes + end;
  size_t count = little16(footer + 10);
  size_t central_size = little32(footer + 12);
  size_t central_offset = little32(footer + 16);
  if (little16(footer + 4) != 0 || little16(footer + 6) != 0 ||
      little16(footer + 8) != count || count > ZIRAN_ZIP_ENTRY_LIMIT ||
      !fits(central_offset, central_size, end) ||
      central_offset + central_size != end) {
    return failure(archive, "invalid, oversized or multi-disk central directory");
  }
  archive->entries = calloc(count ? count : 1, sizeof *archive->entries);
  if (!archive->entries) {
    return failure(archive, "out of memory");
  }
  archive->count = count;
  size_t offset = central_offset;
  uint64_t total = 0;
  for (size_t index = 0; index < count; index++) {
    if (!central_entry(archive, index, &offset, end, central_offset, &total)) {
      return 0;
    }
  }
  return offset == end || failure(archive, "unclaimed central directory bytes");
}

void ziran_zip_clear(ZiranZipArchive *archive) {
  for (size_t index = 0; index < archive->count; index++) {
    free(archive->entries[index].name);
  }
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

static int stream_entry(ZiranZipArchive *archive, const ZiranZipEntry *entry,
                        ZiranZipChunk chunk, void *state) {
  enum { CHUNK = 16384 };

  const unsigned char *input = archive->bytes + entry->data_offset;
  uLong crc = crc32(0, Z_NULL, 0);
  if (entry->method == 0) {
    for (size_t offset = 0; offset < entry->size;) {
      size_t length = entry->size - offset;
      if (length > CHUNK) {
        length = CHUNK;
      }
      crc = crc32(crc, input + offset, (uInt)length);
      if (chunk && !chunk(state, input + offset, length)) {
        return 0;
      }
      offset += length;
    }
  } else {
    z_stream stream = {.next_in = (Bytef *)input, .avail_in = entry->compressed_size};
    if (inflateInit2(&stream, -MAX_WBITS) != Z_OK) {
      return failure(archive, "cannot start entry decompression");
    }
    unsigned char bytes[CHUNK];
    int complete = 0, accepted = 1;
    while (accepted) {
      stream.next_out = bytes;
      stream.avail_out = sizeof bytes;
      int result = inflate(&stream, Z_NO_FLUSH);
      size_t length = sizeof bytes - stream.avail_out;
      if (stream.total_out > entry->size ||
          (result != Z_OK && result != Z_STREAM_END)) {
        break;
      }
      if (length) {
        crc = crc32(crc, bytes, (uInt)length);
        accepted = !chunk || chunk(state, bytes, length);
      }
      if (result == Z_STREAM_END) {
        complete = stream.total_out == entry->size && stream.avail_in == 0;
        break;
      }
    }
    inflateEnd(&stream);
    if (!accepted) {
      return 0;
    }
    if (!complete) {
      return failure(archive, "entry stream or CRC is corrupt");
    }
  }
  return (uint32_t)crc == entry->crc ||
         failure(archive, "entry stream or CRC is corrupt");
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
