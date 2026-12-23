/* Archives in files: read in place and written piece by piece, so that their size does
 * not matter for memory. */

#include "archive.h"
#include "build.h"
#include "deflate.h"
#include "files.h"
#include "../files/request.h"
#include "../files/writer.h"
#include "../text/ziran_text.h"
#include "zx/numeric_views.h"
#include "zx/sha256.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { PIECE = 65536, TEXT_DEFAULT = 65536, BYTES_DEFAULT = 1048576 };

static _Noreturn void fail(ZxRuntime *r, const char *message) {
  char text[256];
  snprintf(text, sizeof text, "zip: %s", message);
  zx_throw(r, zx_utf8(r, text));
}

static void method(ZxRuntime *r, ZxValue methods, const char *name, ZxNative value) {
  zx_set(r, methods, zx_utf8(r, name), zx_native_closure(r, value, NULL, 0));
}

static ZxValue argument(const ZxValue *args, size_t count, size_t index) {
  return index < count ? args[index] : zx_void();
}

typedef struct {
  char *root, *name;
  uint32_t bytes, entries;
} Place;

static void free_place(Place *place) {
  free(place->root);
  free(place->name);
}

/* An optional limit of a request, or 0 for an unusable one. */
static uint32_t limit(ZxRuntime *r, ZxValue request, const char *name, uint32_t usual,
                      uint32_t most) {
  ZxValue value = files_field(r, request, name);
  if (value.type == ZX_VOID) {
    return usual;
  }
  return files_integer(value, 1, (long)most) ? (uint32_t)value.number : 0;
}

/* The folder, basename and limits of a request, or an error. */
static const char *place(ZxRuntime *r, ZxValue request, Place *place) {
  ZxValue root = files_field(r, request, "root");
  ZxValue name = files_field(r, request, "name");
  place->bytes =
      limit(r, request, "maxBytes", ZIRAN_ZIP_BYTE_LIMIT, ZIRAN_ZIP_MOST_BYTES);
  place->entries =
      limit(r, request, "maxEntries", ZIRAN_ZIP_ENTRY_LIMIT, ZIRAN_ZIP_MOST_ENTRIES);
  if (!place->bytes || !place->entries) {
    return "invalid archive limits";
  }
  if (!files_root(root) || !files_basename(name)) {
    return "expected a directory and basename";
  }
  place->root = zip_request_text(r, root);
  place->name = zip_request_text(r, name);
  return place->root && place->name ? NULL : "expected a directory and basename";
}

/* ----------------------------------------------------------------- reading */

typedef struct {
  ZipSource *source;
  ZiranZipArchive archive;
} Reader;

static void close_reader(Reader *reader) {
  ziran_zip_clear(&reader->archive);
  zip_source_close(reader->source);
  reader->source = NULL;
}

static void finalize_reader(void *data) {
  close_reader(data);
  free(data);
}

static const ZxClass reader_class = {"ZipArchive", finalize_reader, NULL};

static Reader *get_reader(const ZxValue *args, size_t count) {
  return zx_check_userdata(args, count, 0, &reader_class, "zip.archive");
}

/* The archive for a method that reads it. */
static Reader *ready_reader(ZxRuntime *r, const ZxValue *args, size_t count) {
  Reader *reader = get_reader(args, count);
  if (!reader->source) {
    fail(r, "archive is closed");
  }
  if (reader->archive.error[0]) {
    fail(r, reader->archive.error);
  }
  return reader;
}

static size_t find_entry(ZxRuntime *r, Reader *reader, ZxValue name) {
  if (name.type != ZX_STRING) {
    fail(r, "expected an entry name");
  }
  char *wanted = zip_request_text(r, name);
  size_t at = 0, count = reader->archive.count;
  while (wanted && at < count &&
         strcmp(reader->archive.entries[at].name, wanted) != 0) {
    at++;
  }
  free(wanted);
  if (!wanted || at == count) {
    fail(r, "entry is absent");
  }
  return at;
}

static ZxValue archive_ready(ZxRuntime *r, ZxValue self, const ZxValue *args,
                             size_t count) {
  (void)r;
  (void)self;
  Reader *reader = get_reader(args, count);
  return zx_boolean(reader->source && !reader->archive.error[0]);
}

static ZxValue archive_error(ZxRuntime *r, ZxValue self, const ZxValue *args,
                             size_t count) {
  (void)self;
  Reader *reader = get_reader(args, count);
  return zx_utf8(r, reader->source ? reader->archive.error : "archive is closed");
}

static ZxValue archive_close(ZxRuntime *r, ZxValue self, const ZxValue *args,
                             size_t count) {
  (void)r;
  (void)self;
  close_reader(get_reader(args, count));
  return zx_void();
}

static ZxValue archive_entries(ZxRuntime *r, ZxValue self, const ZxValue *args,
                               size_t count) {
  (void)self;
  Reader *reader = ready_reader(r, args, count);
  ZxValue rows = zx_array(r, NULL, 0);
  for (size_t at = 0; at < reader->archive.count; at++) {
    const ZiranZipEntry *entry = reader->archive.entries + at;
    ZxValue row = zx_object(r, NULL, NULL, 0);
    zx_set(r, rows, zx_number((double)at), row);
    zx_set(r, row, zx_utf8(r, "name"), zx_utf8(r, entry->name));
    zx_set(r, row, zx_utf8(r, "size"), zx_number(entry->size));
    zx_set(r, row, zx_utf8(r, "compressedSize"), zx_number(entry->compressed_size));
    zx_set(r, row, zx_utf8(r, "directory"), zx_boolean(entry->directory));
  }
  return rows;
}

/* The checked bytes of an entry for the caller to free. */
static unsigned char *read_entry(ZxRuntime *r, const ZxValue *args, size_t count,
                                 int text, size_t *length) {
  Reader *reader = ready_reader(r, args, count);
  size_t at = find_entry(r, reader, argument(args, count, 1));
  ZxValue most = argument(args, count, 2);
  double allowed = text ? TEXT_DEFAULT : BYTES_DEFAULT;
  if (most.type != ZX_VOID && most.type != ZX_NULL) {
    allowed = zx_check_number(args, count, 2, text ? "zip.readText" : "zip.readBytes");
    if (!files_integer(most, 1, (long)reader->archive.limit)) {
      allowed = 0;
    }
  }
  if (reader->archive.entries[at].size > allowed) {
    fail(r, text ? "text exceeds its byte limit" : "entry exceeds its byte limit");
  }
  unsigned char *bytes = ziran_zip_read(&reader->archive, at);
  if (!bytes) {
    fail(r, reader->archive.error);
  }
  *length = reader->archive.entries[at].size;
  return bytes;
}

static ZxValue read_text(ZxRuntime *r, ZxValue self, const ZxValue *args,
                         size_t count) {
  (void)self;
  size_t length;
  unsigned char *bytes = read_entry(r, args, count, 1, &length);
  if (!zx_text_utf8_valid(bytes, length)) {
    free(bytes);
    fail(r, "entry is not valid UTF-8 text");
  }
  ZxValue text = zx_utf8_bytes(r, (const char *)bytes, length);
  free(bytes);
  return text;
}

static ZxValue read_bytes(ZxRuntime *r, ZxValue self, const ZxValue *args,
                          size_t count) {
  (void)self;
  size_t length;
  unsigned char *bytes = read_entry(r, args, count, 0, &length);
  ZxValue result = zx_array(r, NULL, 0);
  for (size_t at = 0; at < length; at++) {
    zx_array_push(r, result, zx_number(bytes[at]));
  }
  free(bytes);
  return result;
}

typedef struct {
  ZxSha256 hash;
  ZipWriter *writer;
} Checked;

static int checked_chunk(void *state, const unsigned char *bytes, size_t length) {
  Checked *checked = state;
  zx_sha256_update(&checked->hash, bytes, length);
  return !checked->writer || zip_writer_write(checked->writer, bytes, length);
}

/* The writer for an entry, or NULL with ERROR. */
static ZipWriter *entry_writer(ZxRuntime *r, ZxValue root, ZxValue name, size_t size,
                               int replace, char *error, size_t error_size) {
  snprintf(error, error_size, "expected a destination directory and basename");
  if (!files_root(root) || !files_basename(name)) {
    return NULL;
  }
  char *folder = zip_request_text(r, root), *base = zip_request_text(r, name);
  ZipWriter *writer =
      folder && base ? zip_writer_open(folder, base, size, replace, error, error_size)
                     : NULL;
  free(folder);
  free(base);
  return writer;
}

/* Whether the options leave out { sync: false }. */
static int syncing(ZxRuntime *r, ZxValue options) {
  ZxValue sync =
      options.type == ZX_OBJECT ? zx_get(r, options, zx_utf8(r, "sync")) : zx_void();
  return sync.type != ZX_BOOLEAN || sync.number;
}

static ZxValue extract(ZxRuntime *r, ZxValue self, const ZxValue *args, size_t count) {
  (void)self;
  Reader *reader = ready_reader(r, args, count);
  size_t at = find_entry(r, reader, argument(args, count, 1));
  /* The exclusive destination is created only after complete CRC validation. */
  if (!ziran_zip_stream(&reader->archive, at, NULL, NULL)) {
    fail(r, reader->archive.error);
  }
  char error[192];
  Checked checked = {.hash = zx_sha256_begin()};
  checked.writer =
      entry_writer(r, argument(args, count, 2), argument(args, count, 3),
                   reader->archive.entries[at].size, 0, error, sizeof error);
  if (!checked.writer) {
    fail(r, error);
  }
  int valid = ziran_zip_stream(&reader->archive, at, checked_chunk, &checked) &&
              zip_writer_finish(checked.writer, syncing(r, argument(args, count, 4)));
  zip_writer_dispose(checked.writer);
  if (!valid) {
    fail(r, "cannot durably write the complete entry");
  }
  return zx_void();
}

/* Checks an entry's size and SHA-256, and with a destination also writes it. */
static int check(ZxRuntime *r, const ZxValue *args, size_t count, int writing) {
  Reader *reader = ready_reader(r, args, count);
  ZxValue size = argument(args, count, 2), digest = argument(args, count, 3);
  size_t at = find_entry(r, reader, argument(args, count, 1));
  if (size.type != ZX_NUMBER || size.number != reader->archive.entries[at].size ||
      reader->archive.entries[at].directory || digest.type != ZX_STRING) {
    return 0;
  }
  Checked checked = {.hash = zx_sha256_begin()};
  if (writing) {
    char error[192];
    checked.writer =
        entry_writer(r, argument(args, count, 4), argument(args, count, 5),
                     reader->archive.entries[at].size, 1, error, sizeof error);
    if (!checked.writer) {
      return 0;
    }
  }
  int valid = ziran_zip_stream(&reader->archive, at, checked_chunk, &checked);
  char actual[65];
  zx_sha256_finish(checked.hash, actual);
  valid = valid && files_word(digest, actual);
  if (checked.writer) {
    valid = valid && zip_writer_finish(checked.writer, 1);
    zip_writer_dispose(checked.writer);
  }
  return valid;
}

static ZxValue check_entry(ZxRuntime *r, ZxValue self, const ZxValue *args,
                           size_t count) {
  (void)self;
  return zx_boolean(check(r, args, count, 0));
}

static ZxValue extract_checked(ZxRuntime *r, ZxValue self, const ZxValue *args,
                               size_t count) {
  (void)self;
  return zx_boolean(check(r, args, count, 1));
}

ZxValue zip_archive_open(ZxRuntime *r, ZxValue request) {
  Place from = {0};
  const char *error = place(r, request, &from);
  Reader *reader = error ? NULL : calloc(1, sizeof *reader);
  if (reader) {
    reader->source = zip_source_open(from.root, from.name, 22, from.bytes);
    if (reader->source) {
      ziran_zip_parse_source(&reader->archive, zip_source_read, reader->source,
                             zip_source_length(reader->source), from.bytes,
                             from.entries);
    } else {
      free(reader);
      reader = NULL;
      error = "source must be a regular archive within its byte limit";
    }
  }
  free_place(&from);
  if (!reader) {
    return zip_error_value(r, error ? error : "out of memory");
  }
  ZxValue methods = zx_object(r, NULL, NULL, 0);
  method(r, methods, "ready", archive_ready);
  method(r, methods, "error", archive_error);
  method(r, methods, "entries", archive_entries);
  method(r, methods, "readText", read_text);
  method(r, methods, "readBytes", read_bytes);
  method(r, methods, "extract", extract);
  method(r, methods, "checkEntry", check_entry);
  method(r, methods, "extractChecked", extract_checked);
  method(r, methods, "close", archive_close);
  return zx_userdata(r, &reader_class, reader, methods);
}

/* ----------------------------------------------------------------- writing */

typedef struct {
  FilesWriter *file;
  ZiranZipBuild build;
  /* An archive that is written can be read with the same limits. */
  uint32_t bytes, entries;
  uint64_t total;
} Writer;

static void abort_archive(Writer *writer) {
  ziran_zip_abandon(&writer->build);
  if (writer->file) {
    files_writer_dispose(writer->file);
    writer->file = NULL;
  }
}

static void finalize_archive(void *data) {
  abort_archive(data);
  free(data);
}

static const ZxClass archive_class = {"ZipWriter", finalize_archive, NULL};

static int write_out(void *state, const unsigned char *bytes, size_t length) {
  while (length) {
    size_t piece = length < FILES_WRITER_CHUNK ? length : FILES_WRITER_CHUNK;
    if (!files_writer_write(state, bytes, piece, NULL, 0)) {
      return 0;
    }
    bytes += piece;
    length -= piece;
  }
  return 1;
}

static Writer *open_writer(ZxRuntime *r, const ZxValue *args, size_t count) {
  Writer *writer = zx_check_userdata(args, count, 0, &archive_class, "zip.create");
  if (!writer->file) {
    fail(r, "archive is closed");
  }
  return writer;
}

static _Noreturn void fail_archive(ZxRuntime *r, Writer *writer, const char *message) {
  abort_archive(writer);
  fail(r, message);
}

/* The name of a new entry, for the caller to free. */
static char *new_entry(ZxRuntime *r, Writer *writer, ZxValue value) {
  char *name = value.type == ZX_STRING ? zip_request_text(r, value) : NULL;
  const char *error =
      !name || !ziran_zip_valid_name((const unsigned char *)name, strlen(name)) ||
              name[strlen(name) - 1] == '/'
          ? "invalid entry name"
      : ziran_zip_has(&writer->build, name)    ? "the archive already has that entry"
      : writer->build.count == writer->entries ? "too many entries"
                                               : NULL;
  if (error) {
    free(name);
    fail_archive(r, writer, error);
  }
  return name;
}

static int within(Writer *writer, size_t length) {
  writer->total += length;
  return writer->total <= writer->bytes;
}

static const char *copy_entry(Writer *writer, const char *name, ZipSource *source) {
  size_t length = zip_source_length(source);
  if (!within(writer, length)) {
    return "archive exceeds its byte limit";
  }
  unsigned char *piece = malloc(PIECE);
  if (!piece) {
    return "out of memory";
  }
  /* The header with the CRC-32 comes first, so the file is read twice. */
  uint32_t crc = 0;
  const char *error = NULL;
  for (int copying = 0; copying < 2 && !error; copying++) {
    if (copying) {
      ziran_zip_begin(&writer->build, name, crc, length);
    }
    for (size_t at = 0; at < length && !error; at += PIECE) {
      size_t size = length - at < PIECE ? length - at : PIECE;
      if (!zip_source_read(source, at, piece, size)) {
        error = "cannot read the complete file";
      } else if (copying) {
        ziran_zip_put(&writer->build, piece, size);
      } else {
        crc = ziran_zip_crc32(crc, piece, size);
      }
    }
  }
  free(piece);
  return error ? error : writer->build.failed ? "cannot write the archive" : NULL;
}

static ZxValue write_file(ZxRuntime *r, ZxValue self, const ZxValue *args,
                          size_t count) {
  (void)self;
  Writer *writer = open_writer(r, args, count);
  ZxValue root = argument(args, count, 1), base = argument(args, count, 2);
  char *name = new_entry(r, writer, argument(args, count, 3));
  const char *error = "expected a source directory and basename";
  if (files_root(root) && files_basename(base)) {
    char *folder = zip_request_text(r, root), *file = zip_request_text(r, base);
    ZipSource *source =
        folder && file ? zip_source_open(folder, file, 0, writer->bytes) : NULL;
    free(folder);
    free(file);
    error = source ? copy_entry(writer, name, source)
                   : "source must be a regular file within the byte limit";
    zip_source_close(source);
  }
  free(name);
  if (error) {
    fail_archive(r, writer, error);
  }
  return zx_void();
}

/* The bytes of a text, an array of bytes or a Uint8Array, for the caller to free. */
static unsigned char *content(ZxRuntime *r, ZxValue value, size_t most,
                              size_t *length) {
  int kind;
  const void *elements = zx_numeric_elements(value, &kind, length);
  if (elements || value.type == ZX_ARRAY) {
    if (elements && kind != ZX_TA_U8 && kind != ZX_TA_CLAMPED) {
      return NULL;
    }
    if (!elements) {
      *length = value.heap->length;
    }
    unsigned char *bytes = *length <= most ? malloc(*length + 1) : NULL;
    if (bytes && elements) {
      memcpy(bytes, elements, *length);
    }
    for (size_t at = 0; bytes && !elements && at < *length; at++) {
      ZxValue byte = value.heap->items[at];
      if (!files_integer(byte, 0, 255)) {
        free(bytes);
        return NULL;
      }
      bytes[at] = (unsigned char)byte.number;
    }
    return bytes;
  }
  return files_text(value, most, 1)
             ? (unsigned char *)zx_to_utf8_bytes(r, value, length)
             : NULL;
}

static ZxValue write_content(ZxRuntime *r, ZxValue self, const ZxValue *args,
                             size_t count) {
  (void)self;
  Writer *writer = open_writer(r, args, count);
  char *name = new_entry(r, writer, argument(args, count, 1));
  size_t length = 0;
  unsigned char *bytes = content(r, argument(args, count, 2), writer->bytes, &length);
  const char *error = !bytes ? "expected text or bytes within the byte limit"
                      : !within(writer, length) ? "archive exceeds its byte limit"
                                                : NULL;
  if (!error) {
    ziran_zip_add(&writer->build, name, bytes, length, 6);
    error = writer->build.failed ? "cannot write the archive" : NULL;
  }
  free(bytes);
  free(name);
  if (error) {
    fail_archive(r, writer, error);
  }
  return zx_void();
}

static ZxValue finish_archive(ZxRuntime *r, ZxValue self, const ZxValue *args,
                              size_t count) {
  (void)self;
  Writer *writer = open_writer(r, args, count);
  if (!ziran_zip_finish(&writer->build) ||
      !files_writer_publish(writer->file, NULL, 0)) {
    fail_archive(r, writer, "cannot write the archive");
  }
  abort_archive(writer);
  return zx_void();
}

static ZxValue abort_value(ZxRuntime *r, ZxValue self, const ZxValue *args,
                           size_t count) {
  (void)r;
  (void)self;
  abort_archive(zx_check_userdata(args, count, 0, &archive_class, "zip.create"));
  return zx_void();
}

ZxValue zip_archive_create(ZxRuntime *r, ZxValue request) {
  Place to = {0};
  char text[192] = "out of memory";
  const char *error = place(r, request, &to);
  Writer *writer = error ? NULL : calloc(1, sizeof *writer);
  if (writer) {
    writer->bytes = to.bytes;
    writer->entries = to.entries;
    writer->file = files_writer_open(to.root, to.name, to.bytes, text, sizeof text);
    writer->build.write = write_out;
    writer->build.state = writer->file;
    if (!writer->file) {
      free(writer);
      writer = NULL;
    }
  }
  free_place(&to);
  if (!writer) {
    return zip_error_value(r, error ? error : text);
  }
  ZxValue methods = zx_object(r, NULL, NULL, 0);
  method(r, methods, "write", write_file);
  method(r, methods, "writestr", write_content);
  method(r, methods, "close", finish_archive);
  method(r, methods, "abort", abort_value);
  return zx_userdata(r, &archive_class, writer, methods);
}
