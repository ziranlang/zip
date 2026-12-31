#ifndef ZIRAN_ZIP_TAR_H
#define ZIRAN_ZIP_TAR_H

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* Sequential TAR records. The caller owns the stream, file data and path policy.
 * Read exactly n bytes: 1 for success, 0 for clean EOF, -1 for a short read. */
typedef int (*ZiranTarRead)(void *, unsigned char *, size_t);

enum {
  ZT_BLOCK = 512,
  ZT_NAME = 4096,
  ZT_METADATA = 1048576,
  ZT_HEADER_CAPACITY = 2 * ZT_BLOCK + ZT_NAME + ZT_BLOCK
};

typedef struct {
  uint64_t size, mtime;
  unsigned mode, type;
  unsigned char name[ZT_NAME + 1];
} ZiranTarEntry;

static inline size_t zt_padding(uint64_t size) {
  return (size_t)((512 - (size & 511)) & 511);
}

static inline uint64_t zt_sum(const unsigned char *block) {
  uint64_t sum = 8 * 32;
  for (unsigned i = 0; i < 512; i++) {
    if (i < 148 || i >= 156) {
      sum += block[i];
    }
  }
  return sum;
}

static inline void zt_put_number(unsigned char *field, size_t width, uint64_t n) {
  if (n >> ((width - 1) * 3)) {
    while (width > 1) {
      field[--width] = (unsigned char)n;
      n >>= 8;
    }
    field[0] = (unsigned char)(128 | n);
    return;
  }
  field[--width] = 0;
  while (width) {
    field[--width] = (unsigned char)('0' + (n & 7));
    n >>= 3;
  }
}

static inline void zt_header(unsigned char *out, const unsigned char *name, size_t len,
                             unsigned type, uint64_t size, unsigned mode,
                             uint64_t mtime, unsigned uid, unsigned gid) {
  memset(out, 0, 512);
  memcpy(out, name, len < 100 ? len : 100);
  zt_put_number(out + 100, 8, mode & 07777);
  zt_put_number(out + 108, 8, uid);
  zt_put_number(out + 116, 8, gid);
  zt_put_number(out + 124, 12, size);
  zt_put_number(out + 136, 12, mtime);
  out[156] = (unsigned char)type;
  memcpy(out + 257, "ustar  ", 8);
  zt_put_number(out + 148, 7, zt_sum(out));
  out[155] = ' ';
}

/* Emit GNU long names as a separate padded record. Return zero on bad input.
 * Write SIZE body bytes, zt_padding(SIZE) zero bytes and, after the last
 * member, two zero blocks. OUT has ZT_HEADER_CAPACITY bytes. */
static inline size_t zt_start(unsigned char *out, const unsigned char *name, size_t len,
                              unsigned type, uint64_t size, unsigned mode,
                              uint64_t mtime, unsigned uid, unsigned gid) {
  if (!len || len > ZT_NAME || memchr(name, 0, len) || (type != '0' && type != '5') ||
      (type == '5' && size)) {
    return 0;
  }
  size_t at = 0;
  if (len > 100) {
    zt_header(out, (const unsigned char *)"././@LongLink", 13, 'L', len + 1, 0644, 0, 0,
              0);
    memcpy(out + 512, name, len);
    size_t tail = 1 + zt_padding(len + 1);
    memset(out + 512 + len, 0, tail);
    at = 512 + len + tail;
  }
  zt_header(out + at, name, len, type, size, mode, mtime, uid, gid);
  return at + 512;
}

static inline int zt_digits(const unsigned char *p, size_t n, unsigned base,
                            uint64_t *out) {
  uint64_t value = 0;
  if (!n) {
    return 0;
  }
  for (size_t i = 0; i < n; i++) {
    unsigned d = (unsigned)(p[i] - '0');
    if (d >= base || value > (UINT64_MAX - d) / base) {
      return 0;
    }
    value = value * base + d;
  }
  *out = value;
  return 1;
}

static inline int zt_number(const unsigned char *p, size_t n, uint64_t *out) {
  if (p[0] & 128) {
    if (p[0] & 64) {
      return 0;
    }
    uint64_t value = p[0] & 63;
    for (size_t i = 1; i < n; i++) {
      if (value > UINT64_MAX >> 8) {
        return 0;
      }
      value = (value << 8) | p[i];
    }
    *out = value;
    return 1;
  }
  while (n && *p == ' ') {
    p++;
    n--;
  }
  while (n && (!p[n - 1] || p[n - 1] == ' ')) {
    n--;
  }
  return zt_digits(p, n, 8, out);
}

static inline size_t zt_string(const unsigned char *p, size_t n) {
  const unsigned char *end = memchr(p, 0, n);
  return end ? (size_t)(end - p) : n;
}

static inline int zt_name(ZiranTarEntry *entry, const unsigned char *p, size_t n) {
  if (!n || n > ZT_NAME || memchr(p, 0, n)) {
    return 0;
  }
  memcpy(entry->name, p, n);
  entry->name[n] = 0;
  return 1;
}

/* POSIX extended records count their own decimal length and final newline. */
static inline int zt_pax(ZiranTarEntry *entry, const unsigned char *p, size_t n,
                         int global, int *has_size) {
  while (n) {
    const unsigned char *space = memchr(p, ' ', n);
    uint64_t count;
    if (!space || !zt_digits(p, (size_t)(space - p), 10, &count) || count > n ||
        count < (size_t)(space - p) + 4 || p[count - 1] != '\n') {
      return 0;
    }
    const unsigned char *key = space + 1, *end = p + count - 1;
    const unsigned char *eq = memchr(key, '=', (size_t)(end - key));
    if (!eq || eq == key) {
      return 0;
    }
    size_t length = (size_t)(end - eq - 1);
    if (eq - key == 4 && !memcmp(key, "path", 4)) {
      if (global || !zt_name(entry, eq + 1, length)) {
        return 0;
      }
    } else if (eq - key == 4 && !memcmp(key, "size", 4)) {
      if (global || !zt_digits(eq + 1, length, 10, &entry->size)) {
        return 0;
      }
      *has_size = 1;
    } else if (eq - key >= 10 && !memcmp(key, "GNU.sparse", 10)) {
      return 0;
    }
    p += count;
    n -= (size_t)count;
  }
  return 1;
}

/* Read one header and any preceding metadata, leaving the stream at its body.
 * Return 1 for an entry, 0 at EOF or the first zero block, -1 on failure.
 * No path or entry type is safe to extract until the host validates it. */
static inline int zt_next(ZiranTarRead read, void *state, ZiranTarEntry *entry) {
  unsigned char block[512];
  int has_size = 0, pending = 0;
  memset(entry, 0, sizeof *entry);
  for (;;) {
    int status = read(state, block, sizeof block);
    if (status != 1) {
      return status == 0 && !pending ? 0 : -1;
    }
    size_t i = 0;
    while (i < 512 && !block[i]) {
      i++;
    }
    if (i == 512) {
      return pending ? -1 : 0;
    }
    uint64_t sum, size, mode;
    if (!zt_number(block + 148, 8, &sum) || sum != zt_sum(block) ||
        !zt_number(block + 124, 12, &size)) {
      return -1;
    }
    unsigned type = block[156];
    if (type == 'L' || type == 'x' || type == 'g' || type == 'K') {
      if (!size || size > ZT_METADATA) {
        return -1;
      }
      size_t padded = (size_t)size + zt_padding(size);
      unsigned char *extra = malloc(padded);
      if (!extra) {
        return -1;
      }
      int ok = read(state, extra, padded) == 1;
      if (ok && type == 'L') {
        ok = zt_name(entry, extra, (size_t)size - (extra[size - 1] == 0));
      } else if (ok && (type == 'x' || type == 'g')) {
        ok = zt_pax(entry, extra, (size_t)size, type == 'g', &has_size);
      }
      free(extra);
      if (!ok) {
        return -1;
      }
      pending |= type != 'g';
      continue;
    }
    if (!entry->name[0]) {
      size_t prefix =
          !memcmp(block + 257, "ustar\0", 6) ? zt_string(block + 345, 155) : 0;
      size_t len = zt_string(block, 100), at = 0;
      if (prefix) {
        memcpy(entry->name, block + 345, prefix);
        entry->name[prefix] = '/';
        at = prefix + 1;
      }
      memcpy(entry->name + at, block, len);
      entry->name[at + len] = 0;
    }
    entry->type = type ? type : '0';
    if (!has_size) {
      entry->size = size;
    }
    entry->mode = zt_number(block + 100, 8, &mode) ? (unsigned)(mode & 0777) : 0644;
    zt_number(block + 136, 12, &entry->mtime);
    return 1;
  }
}
#endif
