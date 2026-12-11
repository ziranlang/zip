#include "archive.h"
#include "writer.h"
#include "../text/ziran_text.h"
#include "zx/runtime.h"
#include "zx/sha256.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
  ZiranZipArchive archive;
  unsigned char *bytes;
  int closed;
} Zip;

static void finalize(void *data);
static const ZxClass zip_class = {"ZipArchive", finalize, NULL};

static void release(Zip *zip) {
  if (!zip->closed) {
    ziran_zip_clear(&zip->archive);
    free(zip->bytes);
    zip->bytes = NULL;
    zip->closed = 1;
  }
}

static void finalize(void *data) {
  Zip *zip = data;
  release(zip);
  free(zip);
}

static _Noreturn void fail(ZxRuntime *r, const char *message) {
  char text[256];
  snprintf(text, sizeof text, "zip: %s", message);
  zx_throw(r, zx_utf8(r, text));
}

static Zip *get_zip(ZxRuntime *r, const ZxValue *args, size_t count) {
  Zip *zip = zx_check_userdata(args, count, 0, &zip_class, "zip");
  if (zip->closed) {
    fail(r, "archive is closed");
  }
  if (zip->archive.error[0]) {
    fail(r, zip->archive.error);
  }
  return zip;
}

static int basename_valid(const char *name, size_t length) {
  return length > 0 && length <= 255 && strlen(name) == length &&
         strcmp(name, ".") != 0 && strcmp(name, "..") != 0 && !strchr(name, '/') &&
         !strchr(name, '\\');
}

static int directory_open(const char *root, size_t length) {
  if (!length || length > 4096 || root[0] != '/' || strlen(root) != length) {
    errno = EINVAL;
    return -1;
  }
  return open(root, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
}

static void load(Zip *zip, const char *root, size_t root_length, const char *name,
                 size_t name_length) {
  int directory = directory_open(root, root_length);
  int descriptor = -1;
  if (directory >= 0 && basename_valid(name, name_length)) {
    descriptor =
        openat(directory, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
  }
  if (directory >= 0) {
    close(directory);
  }
  struct stat information;
  if (descriptor < 0 || fstat(descriptor, &information) != 0 ||
      !S_ISREG(information.st_mode) || information.st_size < 22 ||
      information.st_size > ZIRAN_ZIP_BYTE_LIMIT) {
    if (descriptor >= 0) {
      close(descriptor);
    }
    snprintf(zip->archive.error, sizeof zip->archive.error,
             "source must be a regular archive between 22 bytes and 64 MiB");
    return;
  }
  size_t length = (size_t)information.st_size;
  zip->bytes = malloc(length);
  if (!zip->bytes) {
    close(descriptor);
    snprintf(zip->archive.error, sizeof zip->archive.error, "out of memory");
    return;
  }
  size_t offset = 0;
  while (offset < length) {
    ssize_t received = read(descriptor, zip->bytes + offset, length - offset);
    if (received < 0 && errno == EINTR) {
      continue;
    }
    if (received <= 0) {
      break;
    }
    offset += (size_t)received;
  }
  close(descriptor);
  if (offset != length) {
    snprintf(zip->archive.error, sizeof zip->archive.error,
             "cannot read the complete archive");
    return;
  }
  ziran_zip_parse(&zip->archive, zip->bytes, length);
}

static ZxValue ready(ZxRuntime *r, ZxValue self, const ZxValue *args, size_t count) {
  (void)r;
  (void)self;
  Zip *zip = zx_check_userdata(args, count, 0, &zip_class, "zip.ready");
  return zx_boolean(!zip->closed && !zip->archive.error[0]);
}

static ZxValue error(ZxRuntime *r, ZxValue self, const ZxValue *args, size_t count) {
  (void)self;
  Zip *zip = zx_check_userdata(args, count, 0, &zip_class, "zip.error");
  return zx_utf8(r, zip->closed ? "archive is closed" : zip->archive.error);
}

static ZxValue entries(ZxRuntime *r, ZxValue self, const ZxValue *args, size_t count) {
  (void)self;
  Zip *zip = get_zip(r, args, count);
  ZxValue result = zx_array(r, NULL, 0);
  for (size_t index = 0; index < zip->archive.count; index++) {
    const ZiranZipEntry *entry = zip->archive.entries + index;
    ZxValue keys[] = {zx_utf8(r, "name"), zx_utf8(r, "size"),
                      zx_utf8(r, "compressedSize"), zx_utf8(r, "directory")};
    ZxValue values[] = {zx_utf8(r, entry->name), zx_number(entry->size),
                        zx_number(entry->compressed_size),
                        zx_boolean(entry->directory)};
    zx_set(r, result, zx_number(index), zx_object(r, keys, values, 4));
  }
  return result;
}

static size_t entry_index(ZxRuntime *r, Zip *zip, ZxValue name) {
  if (name.type != ZX_STRING) {
    fail(r, "expected an entry name");
  }
  size_t length;
  char *text = zx_to_utf8_bytes(r, name, &length);
  size_t found = zip->archive.count;
  for (size_t index = 0; index < zip->archive.count; index++) {
    if (strlen(zip->archive.entries[index].name) == length &&
        memcmp(zip->archive.entries[index].name, text, length) == 0) {
      found = index;
      break;
    }
  }
  free(text);
  if (found == zip->archive.count) {
    fail(r, "entry is absent");
  }
  return found;
}

static ZxValue read_text(ZxRuntime *r, ZxValue self, const ZxValue *args,
                         size_t count) {
  (void)self;
  Zip *zip = get_zip(r, args, count);
  size_t index = entry_index(r, zip, count > 1 ? args[1] : zx_void());
  double limit = zx_optional_number(args, count, 2, 65536, "zip.readText");
  if (!isfinite(limit) || limit != floor(limit) || limit < 1 || limit > 1048576 ||
      zip->archive.entries[index].size > limit) {
    fail(r, "text exceeds its byte limit");
  }
  unsigned char *bytes = ziran_zip_read(&zip->archive, index);
  if (!bytes) {
    fail(r, zip->archive.error);
  }
  size_t length = zip->archive.entries[index].size;
  if (!zx_text_utf8_valid(bytes, length)) {
    free(bytes);
    fail(r, "entry is not valid UTF-8 text");
  }
  ZxValue result = zx_utf8_bytes(r, (const char *)bytes, length);
  free(bytes);
  return result;
}

static ZxValue read_bytes(ZxRuntime *r, ZxValue self, const ZxValue *args,
                          size_t count) {
  (void)self;
  Zip *zip = get_zip(r, args, count);
  size_t index = entry_index(r, zip, count > 1 ? args[1] : zx_void());
  double limit = zx_optional_number(args, count, 2, 1048576, "zip.readBytes");
  if (!isfinite(limit) || limit != floor(limit) || limit < 1 ||
      limit > ZIRAN_ZIP_BYTE_LIMIT || zip->archive.entries[index].size > limit) {
    fail(r, "entry exceeds its byte limit");
  }
  unsigned char *bytes = ziran_zip_read(&zip->archive, index);
  if (!bytes) {
    fail(r, zip->archive.error);
  }
  size_t length = zip->archive.entries[index].size;
  ZxValue result = zx_array(r, NULL, 0);
  for (size_t i = 0; i < length; i++) {
    zx_set(r, result, zx_number(i), zx_number(bytes[i]));
  }
  free(bytes);
  return result;
}

static ZxValue extract(ZxRuntime *r, ZxValue self, const ZxValue *args, size_t count) {
  (void)self;
  Zip *zip = get_zip(r, args, count);
  size_t index = entry_index(r, zip, count > 1 ? args[1] : zx_void());
  if (count < 4 || args[2].type != ZX_STRING || args[3].type != ZX_STRING) {
    fail(r, "expected a destination directory and basename");
  }
  size_t root_length, name_length;
  char *root = zx_to_utf8_bytes(r, args[2], &root_length);
  char *name = zx_to_utf8_bytes(r, args[3], &name_length);
  int directory =
      basename_valid(name, name_length) ? directory_open(root, root_length) : -1;
  free(root);
  if (directory < 0) {
    free(name);
    fail(r, "invalid destination directory or basename");
  }
  unsigned char *bytes = ziran_zip_read(&zip->archive, index);
  if (!bytes) {
    close(directory);
    free(name);
    fail(r, zip->archive.error);
  }
  int descriptor = openat(directory, name,
                          O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
  if (descriptor < 0) {
    free(bytes);
    close(directory);
    free(name);
    fail(r, "destination exists or cannot be created");
  }
  size_t length = zip->archive.entries[index].size;
  size_t offset = 0;
  while (offset < length) {
    ssize_t written = write(descriptor, bytes + offset, length - offset);
    if (written < 0 && errno == EINTR) {
      continue;
    }
    if (written <= 0) {
      break;
    }
    offset += (size_t)written;
  }
  free(bytes);
  int complete = offset == length && fsync(descriptor) == 0;
  if (close(descriptor) != 0) {
    complete = 0;
  }
  if (!complete) {
    unlinkat(directory, name, 0);
  } else if (fsync(directory) != 0) {
    unlinkat(directory, name, 0);
    complete = 0;
  }
  free(name);
  close(directory);
  if (!complete) {
    fail(r, "cannot durably write the complete entry");
  }
  return zx_void();
}

static ZxValue close_archive(ZxRuntime *r, ZxValue self, const ZxValue *args,
                             size_t count) {
  (void)r;
  (void)self;
  Zip *zip = zx_check_userdata(args, count, 0, &zip_class, "zip.close");
  release(zip);
  return zx_void();
}

typedef struct {
  ZxSha256 hash;
  FilesWriter *writer;
} CheckedEntry;

static int check_chunk(void *state, const unsigned char *bytes, size_t length) {
  CheckedEntry *entry = state;
  zx_sha256_update(&entry->hash, bytes, length);
  return !entry->writer || files_writer_write(entry->writer, bytes, length, NULL, 0);
}

/* checkEntry(entry, size, digest) or extractChecked(entry, size, digest, root, name).
 */
static ZxValue check_entry(ZxRuntime *r, ZxValue self, const ZxValue *args,
                           size_t count) {
  (void)self;
  Zip *zip = get_zip(r, args, count);
  if ((count != 4 && count != 6) || args[2].type != ZX_NUMBER ||
      args[3].type != ZX_STRING || args[3].heap->length != 64) {
    return zx_boolean(0);
  }
  size_t index = entry_index(r, zip, args[1]);
  size_t size = zip->archive.entries[index].size;
  if (args[2].number != (double)size || zip->archive.entries[index].directory) {
    return zx_boolean(0);
  }
  char expected[65];
  for (size_t i = 0; i < 64; i++) {
    uint16_t byte = args[3].heap->text[i];
    if (!((byte >= '0' && byte <= '9') || (byte >= 'a' && byte <= 'f'))) {
      return zx_boolean(0);
    }
    expected[i] = (char)byte;
  }
  expected[64] = 0;
  CheckedEntry checked = {.hash = zx_sha256_begin()};
  if (count == 6) {
    if (args[4].type != ZX_STRING || args[5].type != ZX_STRING) {
      return zx_boolean(0);
    }
    size_t root_length, name_length;
    char *root = zx_to_utf8_bytes(r, args[4], &root_length);
    char *name = zx_to_utf8_bytes(r, args[5], &name_length);
    int directory =
        basename_valid(name, name_length) ? directory_open(root, root_length) : -1;
    free(root);
    if (directory >= 0) {
      checked.writer = files_writer_open_at(directory, name, size ? size : 1, NULL, 0);
      close(directory);
    }
    free(name);
    if (!checked.writer) {
      return zx_boolean(0);
    }
  }
  int valid = ziran_zip_stream(&zip->archive, index, check_chunk, &checked);
  if (valid) {
    char actual[65];
    zx_sha256_finish(checked.hash, actual);
    valid = strcmp(actual, expected) == 0;
  }
  if (valid && checked.writer) {
    valid = files_writer_finish(checked.writer, NULL, 0);
  }
  files_writer_dispose(checked.writer);
  return zx_boolean(valid);
}

static void bind(ZxRuntime *r, ZxValue methods, const char *name, ZxNative function) {
  zx_set(r, methods, zx_utf8(r, name), zx_native_closure(r, function, NULL, 0));
}

static ZxValue archive_value(ZxRuntime *r, Zip *zip) {
  ZxValue methods = zx_object(r, NULL, NULL, 0);
  bind(r, methods, "ready", ready);
  bind(r, methods, "error", error);
  bind(r, methods, "entries", entries);
  bind(r, methods, "readText", read_text);
  bind(r, methods, "readBytes", read_bytes);
  bind(r, methods, "extract", extract);
  bind(r, methods, "checkEntry", check_entry);
  bind(r, methods, "extractChecked", check_entry);
  bind(r, methods, "close", close_archive);
  return zx_userdata(r, &zip_class, zip, methods);
}

typedef struct {
  Zip *zip;
  size_t expected;
  size_t used;
} ZipBuffer;

static void buffer_close(ZipBuffer *buffer) {
  if (buffer->zip) {
    finalize(buffer->zip);
    buffer->zip = NULL;
  }
}

static void buffer_finalize(void *data) {
  buffer_close(data);
  free(data);
}

static const ZxClass buffer_class = {"ZipBuffer", buffer_finalize, NULL};

static ZxValue append_bytes(ZxRuntime *r, ZxValue self, const ZxValue *args,
                            size_t count) {
  (void)r;
  (void)self;
  ZipBuffer *buffer = zx_check_userdata(args, count, 0, &buffer_class, "zip.append");
  if (!buffer->zip) {
    return zx_boolean(0);
  }
  if (count < 2 || args[1].type != ZX_ARRAY || args[1].heap->length > 1048576 ||
      args[1].heap->length > buffer->expected - buffer->used) {
    buffer_close(buffer);
    return zx_boolean(0);
  }
  for (size_t i = 0; i < args[1].heap->length; i++) {
    ZxValue byte = args[1].heap->items[i];
    if (byte.type != ZX_NUMBER || !isfinite(byte.number) || byte.number < 0 ||
        byte.number > 255 || byte.number != floor(byte.number)) {
      buffer_close(buffer);
      return zx_boolean(0);
    }
    buffer->zip->bytes[buffer->used++] = (unsigned char)byte.number;
  }
  return zx_boolean(1);
}

static ZxValue finish_bytes(ZxRuntime *r, ZxValue self, const ZxValue *args,
                            size_t count) {
  (void)self;
  ZipBuffer *buffer = zx_check_userdata(args, count, 0, &buffer_class, "zip.finish");
  if (!buffer->zip || buffer->used != buffer->expected ||
      !ziran_zip_parse(&buffer->zip->archive, buffer->zip->bytes, buffer->used)) {
    buffer_close(buffer);
    return zx_void();
  }
  Zip *zip = buffer->zip;
  buffer->zip = NULL;
  return archive_value(r, zip);
}

static ZxValue cancel_bytes(ZxRuntime *r, ZxValue self, const ZxValue *args,
                            size_t count) {
  (void)r;
  (void)self;
  buffer_close(zx_check_userdata(args, count, 0, &buffer_class, "zip.cancel"));
  return zx_void();
}

static ZxValue begin_bytes(ZxRuntime *r, ZxValue self, const ZxValue *args,
                           size_t count) {
  (void)self;
  if (!count || args[0].type != ZX_NUMBER || !isfinite(args[0].number) ||
      args[0].number != floor(args[0].number) || args[0].number < 22 ||
      args[0].number > ZIRAN_ZIP_BYTE_LIMIT) {
    return zx_void();
  }
  ZipBuffer *buffer = calloc(1, sizeof *buffer);
  if (!buffer) {
    fail(r, "out of memory");
  }
  buffer->zip = calloc(1, sizeof *buffer->zip);
  buffer->expected = (size_t)args[0].number;
  if (buffer->zip) {
    buffer->zip->bytes = malloc(buffer->expected);
  }
  if (!buffer->zip || !buffer->zip->bytes) {
    buffer_finalize(buffer);
    fail(r, "out of memory");
  }
  ZxValue methods = zx_object(r, NULL, NULL, 0);
  bind(r, methods, "append", append_bytes);
  bind(r, methods, "finish", finish_bytes);
  bind(r, methods, "close", cancel_bytes);
  return zx_userdata(r, &buffer_class, buffer, methods);
}

static ZxValue open_archive(ZxRuntime *r, ZxValue self, const ZxValue *args,
                            size_t count) {
  (void)self;
  if (count < 2 || args[0].type != ZX_STRING || args[1].type != ZX_STRING) {
    fail(r, "expected a source directory and basename");
  }
  size_t root_length, name_length;
  char *root = zx_to_utf8_bytes(r, args[0], &root_length);
  char *name = zx_to_utf8_bytes(r, args[1], &name_length);
  Zip *zip = calloc(1, sizeof *zip);
  if (!zip) {
    free(root);
    free(name);
    fail(r, "out of memory");
  }
  load(zip, root, root_length, name, name_length);
  free(root);
  free(name);
  return archive_value(r, zip);
}

void zx_zip_register(ZxRuntime *r, void *platform) {
  (void)platform;
  zx_register_native(r, "zip.open", open_archive);
  zx_register_native(r, "zip.beginBytes", begin_bytes);
}
