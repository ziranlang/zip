#include "../ziran_tar.h"

typedef struct {
  const unsigned char *p;
  size_t n;
} Source;

static int take(void *state, unsigned char *out, size_t size) {
  Source *s = state;
  if (size > s->n) {
    return s->n ? -1 : 0;
  }
  memcpy(out, s->p, size);
  s->p += size;
  s->n -= size;
  return 1;
}

static int check_extra(unsigned char *buf, const char *record, int valid) {
  ZiranTarEntry entry;
  size_t n = strlen(record);
  zt_header(buf, (const unsigned char *)"pax", 3, 'x', n, 0644, 0, 0, 0);
  memcpy(buf + 512, record, n);
  zt_header(buf + 1024, (const unsigned char *)"name", 4, '0', 1, 0644, 0, 0, 0);
  Source src = {buf, 1536};
  int status = zt_next(take, &src, &entry);
  if (!valid) {
    return status < 0;
  }
  return status == 1 && !strcmp((const char *)entry.name, "long/path") &&
         entry.size == 23;
}

int main(void) {
  unsigned char buf[ZT_HEADER_CAPACITY], name[ZT_NAME + 1];
  ZiranTarEntry entry;
  memset(name, 'a', sizeof name);
  size_t sizes[] = {1, 99, 100, 101, 511, 512, 513, ZT_NAME};
  for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; i++) {
    size_t len = sizes[i];
    uint64_t size = i == 7 ? UINT64_MAX : len;
    size_t n = zt_start(buf, name, len, '0', size, 07755, 1234, 4, 5);
    Source src = {buf, n};
    if (!n || n > sizeof buf || zt_next(take, &src, &entry) != 1 || src.n ||
        entry.size != size || entry.mode != 0755 || entry.mtime != 1234 ||
        memcmp(name, entry.name, len) || entry.name[len]) {
      return 1;
    }
    src = (Source){buf, n - 1};
    if (zt_next(take, &src, &entry) >= 0) {
      return 2;
    }
    buf[0] ^= 1;
    src = (Source){buf, n};
    if (zt_next(take, &src, &entry) >= 0) {
      return 3;
    }
  }
  if (zt_start(buf, name, sizeof name, '0', 1, 0, 0, 0, 0)) {
    return 4;
  }
  if (!check_extra(buf, "18 path=long/path\n11 size=23\n", 1) ||
      !check_extra(buf, "0 path=test\n", 0) || !check_extra(buf, "11 size=-1\n", 0) ||
      !check_extra(buf, "99 path=test\n", 0)) {
    return 5;
  }
  memset(buf, 0, sizeof buf);
  Source end = {buf, sizeof buf};
  return zt_next(take, &end, &entry) != 0;
}
