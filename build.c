#include "build.h"
#include "codecs.h"
#include "deflate.h"

#include <stdlib.h>
#include <string.h>

/* APPNOTE.TXT, .ZIP File Format Specification 6.3. */

enum { ZIP_DATE = 1 << 5 | 1, ZIP_UTF8 = 0x800, ZIP_DESCRIPTOR = 8 };

static unsigned char *room_for(ZiranZipBuild *build, unsigned char **bytes,
                               size_t *length, size_t *room, size_t more) {
  /* Offsets have 32 bits. */
  if (build->failed || more > 0xffffffffu - *length) {
    build->failed = 1;
    return NULL;
  }
  if (*length + more > *room) {
    size_t next = *room ? *room : 4096;
    while (next < *length + more) {
      next = next > SIZE_MAX / 2 ? *length + more : next * 2;
    }
    unsigned char *larger = realloc(*bytes, next);
    if (!larger) {
      build->failed = 1;
      return NULL;
    }
    *bytes = larger;
    *room = next;
  }
  unsigned char *start = *bytes + *length;
  *length += more;
  return start;
}

static unsigned char *put16(unsigned char *at, uint32_t value) {
  *at++ = (unsigned char)value;
  *at++ = (unsigned char)(value >> 8);
  return at;
}

static unsigned char *put32(unsigned char *at, uint32_t value) {
  return put16(put16(at, value & 0xffff), value >> 16);
}

/* The archive itself: collected in memory, or handed on. */
static void emit(ZiranZipBuild *build, const void *bytes, size_t length) {
  if (!build->write) {
    unsigned char *at =
        room_for(build, &build->bytes, &build->length, &build->room, length);
    if (at && length) {
      memcpy(at, bytes, length);
    }
  } else if (build->failed || length > 0xffffffffu - build->length ||
             (length && !build->write(build->state, bytes, length))) {
    build->failed = 1;
  } else {
    build->length += length;
  }
}

/* What the local and the central header share. */
static unsigned char *put_common(unsigned char *at, int deflated, unsigned flags,
                                 uint32_t crc, size_t packed, size_t length,
                                 size_t name) {
  at = put16(at, 20);
  at = put16(at, ZIP_UTF8 | flags);
  at = put16(at, deflated ? 8 : 0);
  at = put16(at, 0);
  at = put16(at, ZIP_DATE);
  at = put32(at, crc);
  at = put32(at, (uint32_t)packed);
  at = put32(at, (uint32_t)length);
  return put16(at, (uint32_t)name);
}

static size_t central_name_length(const unsigned char *header) {
  return (size_t)header[28] | (size_t)header[29] << 8;
}

/* Zero denotes an unused slot. Always compare the name itself on a hit. */
static uint32_t name_slot(const ZiranZipBuild *build, const unsigned char *name,
                          size_t length) {
  uint32_t mask = build->name_capacity - 1;
  uint32_t slot = ziran_zip_crc32(0, name, length) & mask;
  while (build->names[slot]) {
    const unsigned char *header = build->directory + (build->names[slot] - 1);
    if (central_name_length(header) == length && !memcmp(header + 46, name, length)) {
      break;
    }
    slot = (slot + 1) & mask;
  }
  return slot;
}

/* Small directories need no index. Rebuild at half capacity, using only
 * offsets into the directory that the writer already keeps until finish. */
static void index_entry(ZiranZipBuild *build, size_t offset) {
  if (build->count < 32) {
    return;
  }
  if (build->count * 2 > build->name_capacity) {
    uint32_t capacity = build->name_capacity ? build->name_capacity * 2 : 128;
    uint32_t *names = calloc(capacity, sizeof *names);
    if (!names) {
      build->failed = 1;
      return;
    }
    free(build->names);
    build->names = names;
    build->name_capacity = capacity;
    offset = 0;
  }
  while (offset < build->directory_length) {
    const unsigned char *header = build->directory + offset;
    size_t length = central_name_length(header);
    uint32_t slot = name_slot(build, header + 46, length);
    build->names[slot] = (uint32_t)offset + 1;
    offset += 46 + length;
  }
}

/* Writes the local header of an entry and remembers the central one. */
static void add_entry(ZiranZipBuild *build, const char *name, int deflated,
                      unsigned flags, uint32_t crc, size_t packed, size_t length) {
  size_t name_length = strlen(name);
  uint32_t offset = (uint32_t)build->length;
  unsigned char local[30], *at = put32(local, 0x04034b50u);
  at = put_common(at, deflated, flags, crc, packed, length, name_length);
  put16(at, 0);
  if (!name_length || name_length > 0xffff || length > 0xfffffffeu || build->rest ||
      build->count == 0xffff) {
    build->failed = 1;
  }
  emit(build, local, sizeof local);
  emit(build, name, name_length);
  size_t directory_offset = build->directory_length;
  unsigned char *central = room_for(build, &build->directory, &build->directory_length,
                                    &build->directory_room, 46 + name_length);
  if (!central) {
    return;
  }
  central = put32(central, 0x02014b50u);
  central = put16(central, 20);
  central = put_common(central, deflated, flags, crc, packed, length, name_length);
  memset(central, 0, 12);
  central = put32(central + 12, offset);
  memcpy(central, name, name_length);
  build->count++;
  index_entry(build, directory_offset);
}

void ziran_zip_add(ZiranZipBuild *build, const char *name, const void *bytes,
                   size_t length, int level) {
  size_t packed = length;
  uint8_t *made = NULL;
  if (build->failed) {
    return;
  }
  if (level && length) {
    made = zc_compress(ZC_DEFLATE, bytes, length, level, &packed);
    if (!made) {
      build->failed = 1;
      return;
    }
    if (packed >= length) {
      free(made);
      made = NULL;
      packed = length;
    }
  }
  add_entry(build, name, made != NULL, 0, ziran_zip_crc32(0, bytes, length), packed,
            length);
  emit(build, made ? made : bytes, packed);
  free(made);
}

void ziran_zip_add_deflated(ZiranZipBuild *build, const char *name, const void *bytes,
                            size_t length, int level) {
  if (build->failed || length > 0xfffffffeu) {
    build->failed = 1;
    return;
  }
  size_t central = build->directory_length;
  add_entry(build, name, 1, ZIP_DESCRIPTOR, 0, 0, 0);
  size_t start = build->length;
  const uint8_t *p = length ? bytes : (const uint8_t *)"";
  size_t left = length;
  uint32_t crc = 0;
  do {
    if (build->failed) {
      return;
    }
    size_t block = left > 131072 ? 131072 : left, packed = 0;
    uint8_t *encoded = zc_deflate_block(p, block, level, block == left, &packed);
    if (!encoded) {
      build->failed = 1;
      return;
    }
    emit(build, encoded, packed);
    free(encoded);
    crc = ziran_zip_crc32(crc, p, block);
    p += block;
    left -= block;
  } while (left);
  if (build->failed) {
    return;
  }
  unsigned char descriptor[16];
  unsigned char *at = put32(descriptor, 0x08074b50u);
  at = put32(at, crc);
  at = put32(at, (uint32_t)(build->length - start));
  put32(at, (uint32_t)length);
  memcpy(build->directory + central + 16, descriptor + 4, 12);
  emit(build, descriptor, sizeof descriptor);
}

int ziran_zip_has(const ZiranZipBuild *build, const char *name) {
  size_t length = strlen(name);
  if (build->names) {
    uint32_t slot = name_slot(build, (const unsigned char *)name, length);
    return build->names[slot] != 0;
  }
  const unsigned char *at = build->directory;
  for (uint32_t entry = 0; entry < build->count; entry++) {
    size_t size = central_name_length(at);
    if (size == length && !memcmp(at + 46, name, length)) {
      return 1;
    }
    at += 46 + size;
  }
  return 0;
}

void ziran_zip_begin(ZiranZipBuild *build, const char *name, uint32_t crc,
                     size_t length) {
  add_entry(build, name, 0, 0, crc, length, length);
  build->rest = length;
  build->announced = crc;
  build->crc = 0;
  if (!length && crc) {
    build->failed = 1;
  }
}

void ziran_zip_put(ZiranZipBuild *build, const void *bytes, size_t length) {
  if (!length) {
    return;
  }
  if (length > build->rest) {
    build->failed = 1;
    return;
  }
  build->crc = ziran_zip_crc32(build->crc, bytes, length);
  build->rest -= length;
  if (!build->rest && build->crc != build->announced) {
    build->failed = 1;
  }
  emit(build, bytes, length);
}

/* The directory of all entries closes an archive. */
static int finish(ZiranZipBuild *build) {
  uint32_t offset = (uint32_t)build->length;
  size_t size = build->directory_length;
  if (build->rest) {
    build->failed = 1;
  }
  emit(build, build->directory, size);
  unsigned char footer[22], *at = put32(footer, 0x06054b50u);
  at = put32(at, 0);
  at = put16(at, build->count);
  at = put16(at, build->count);
  at = put32(at, (uint32_t)size);
  at = put32(at, offset);
  put16(at, 0);
  emit(build, footer, sizeof footer);
  return !build->failed;
}

int ziran_zip_finish(ZiranZipBuild *build) {
  int complete = finish(build);
  ziran_zip_abandon(build);
  return complete;
}

unsigned char *ziran_zip_build(ZiranZipBuild *build, size_t *length) {
  unsigned char *bytes = NULL;
  if (finish(build)) {
    bytes = build->bytes;
    *length = build->length;
    build->bytes = NULL;
  }
  ziran_zip_abandon(build);
  return bytes;
}

void ziran_zip_abandon(ZiranZipBuild *build) {
  free(build->bytes);
  free(build->directory);
  free(build->names);
  memset(build, 0, sizeof *build);
}
