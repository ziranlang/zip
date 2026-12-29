#include "../../codecs.h"
#include "../../deflate.h"
#include "../../../spreadsheet/workbook.h"
#define ZR_PORTABLE
#include "../../../raster/encode.h"
#include <assert.h>
#include <time.h>

size_t encoder_bytes(void);

/* Linux VmHWM starts at exec, excluding the Python parent's resident memory. */
static size_t peak_kib(void) {
  FILE *status = fopen("/proc/self/status", "r");
  assert(status);
  char line[256];
  size_t peak = 0;
  while (fgets(line, sizeof line, status)) {
    if (sscanf(line, "VmHWM: %zu kB", &peak) == 1) {
      break;
    }
  }
  assert(!fclose(status) && peak);
  return peak;
}

static clock_t encoding, checksums;
uint8_t *__real_zc_compress(ZcFormat, const uint8_t *, size_t, int, size_t *);
uint32_t __real_ziran_zip_crc32(uint32_t, const uint8_t *, size_t);

uint8_t *__wrap_zc_compress(ZcFormat format, const uint8_t *data, size_t n, int level,
                            size_t *length) {
  clock_t start = clock();
  uint8_t *out = __real_zc_compress(format, data, n, level, length);
  encoding += clock() - start;
  return out;
}

uint32_t __wrap_ziran_zip_crc32(uint32_t crc, const uint8_t *data, size_t n) {
  clock_t start = clock();
  uint32_t result = __real_ziran_zip_crc32(crc, data, n);
  checksums += clock() - start;
  return result;
}

static uint8_t *compress_png(const uint8_t *data, size_t n, size_t *length) {
  return zc_compress(ZC_ZLIB, data, n, 6, length);
}

static Workbook *orders(int rows) {
  Workbook *book = workbook_create(NULL);
  assert(book && workbook_rename_sheet(book, 0, "Orders"));
  for (int i = 0; i < rows; i++) {
    char order[32], product[64];
    snprintf(order, sizeof order, "Order-%06d", i);
    snprintf(product, sizeof product, "Café & tea <%d>", i % 73);
    const char *values[] = {order, product, i % 2 ? "South" : "North",
                            i % 3 ? " Awaiting delivery " : "Stock\nchecked",
                            "Standard delivery within five business days"};
    for (int col = 0; col < 5; col++) {
      assert(workbook_set_cell(book, 0, i, col, values[col], strlen(values[col])));
    }
  }
  return book;
}

int main(int argc, char **argv) {
  assert(argc == 3);
  int rows = atoi(argv[1]);
  Workbook *book = rows ? orders(rows) : NULL;
  static uint8_t pixels[256 * 256 * 4];
  for (unsigned i = 0; i < 65536; i++) {
    pixels[4 * i] = i % 256;
    pixels[4 * i + 1] = i / 256;
    pixels[4 * i + 2] = (i % 256) ^ (i / 256);
    pixels[4 * i + 3] = 255;
  }
  uint8_t *reference = NULL;
  size_t size = 0;
  for (int i = 0; i < 8; i++) {
    size_t n = 0;
    checksums = encoding = 0;
    clock_t start = clock();
    uint8_t *out = book ? workbook_save(book, WORKBOOK_XLSX, &n)
                        : zr_png(pixels, 256, 256, compress_png, ziran_zip_crc32, &n);
    clock_t elapsed = clock() - start;
    assert(out && n && encoding && checksums);
    if (!i) {
      reference = out;
      size = n;
    } else {
      assert(size == n && !memcmp(reference, out, size));
      free(out);
      double scale = 1e6 / CLOCKS_PER_SEC;
      printf("%.3f %.3f %.3f\n", elapsed * scale, encoding * scale, checksums * scale);
    }
  }
  FILE *file = fopen(argv[2], "wb");
  assert(file && fwrite(reference, 1, size, file) == size && !fclose(file));
  printf("%zu %zu\n", encoder_bytes(), peak_kib());
  free(reference);
  if (book) {
    workbook_free(book);
  }
  return 0;
}
