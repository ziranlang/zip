#include "build.h"
#include "codecs.h"
#include "deflate.h"

#include <stdlib.h>
#include <string.h>

/* APPNOTE.TXT, .ZIP File Format Specification 6.3. */

enum { ZIP_DATE = 1 << 5 | 1, ZIP_UTF8 = 0x800 };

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

/* What the local and the central header share. */
static unsigned char *put_common(unsigned char *at, int deflated, uint32_t crc,
                                 size_t packed, size_t length, size_t name) {
  at = put16(at, 20);
  at = put16(at, ZIP_UTF8);
  at = put16(at, deflated ? 8 : 0);
  at = put16(at, 0);
  at = put16(at, ZIP_DATE);
  at = put32(at, crc);
  at = put32(at, (uint32_t)packed);
  at = put32(at, (uint32_t)length);
  return put16(at, (uint32_t)name);
}

void ziran_zip_add(ZiranZipBuild *build, const char *name, const void *bytes,
                   size_t length, int level) {
  size_t name_length = strlen(name), packed = length;
  uint8_t *made = NULL;
  if (build->failed || !name_length || name_length > 0xffff || length > 0xfffffffeu ||
      build->count == 0xffff) {
    build->failed = 1;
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
  int deflated = made != NULL;
  uint32_t crc = ziran_zip_crc32(0, bytes, length);
  uint32_t offset = (uint32_t)build->length;
  unsigned char *local = room_for(build, &build->bytes, &build->length, &build->room,
                                  30 + name_length + packed);
  if (local) {
    local = put32(local, 0x04034b50u);
    local = put_common(local, deflated, crc, packed, length, name_length);
    local = put16(local, 0);
    memcpy(local, name, name_length);
    if (packed) {
      memcpy(local + name_length, deflated ? made : bytes, packed);
    }
  }
  free(made);
  unsigned char *central =
      local ? room_for(build, &build->directory, &build->directory_length,
                       &build->directory_room, 46 + name_length)
            : NULL;
  if (!central) {
    return;
  }
  central = put32(central, 0x02014b50u);
  central = put16(central, 20);
  central = put_common(central, deflated, crc, packed, length, name_length);
  memset(central, 0, 12);
  central = put32(central + 12, offset);
  memcpy(central, name, name_length);
  build->count++;
}

unsigned char *ziran_zip_build(ZiranZipBuild *build, size_t *length) {
  uint32_t offset = (uint32_t)build->length;
  size_t size = build->directory_length;
  unsigned char *end =
      room_for(build, &build->bytes, &build->length, &build->room, size + 22);
  if (!end) {
    ziran_zip_abandon(build);
    return NULL;
  }
  if (size) {
    memcpy(end, build->directory, size);
  }
  end = put32(end + size, 0x06054b50u);
  end = put32(end, 0);
  end = put16(end, build->count);
  end = put16(end, build->count);
  end = put32(end, (uint32_t)size);
  end = put32(end, offset);
  put16(end, 0);
  unsigned char *bytes = build->bytes;
  *length = build->length;
  build->bytes = NULL;
  ziran_zip_abandon(build);
  return bytes;
}

void ziran_zip_abandon(ZiranZipBuild *build) {
  free(build->bytes);
  free(build->directory);
  memset(build, 0, sizeof *build);
}
