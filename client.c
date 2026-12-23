#include "archive.c"
#include "deflate.c"
#include <ziran_sha256.h>

#include <math.h>
#include <ziran_value.h>

static zx_value get(zx_value object, const char *key) {
  return zxv_get(object, zxv_string(key));
}

static void set(zx_value object, const char *key, zx_value value) {
  zxv_set(object, zxv_string(key), value);
}

static void zip_fail(zx_value message) {
  zxv_throw(zxv_concat(zxv_string("zip: "), message));
}

static void fail_text(const char *message) {
  zip_fail(zxv_string(message));
}

static zx_value byte_array(const unsigned char *bytes, size_t length) {
  zx_value result = zxv_array();
  for (size_t at = 0; at < length; at++) {
    zxv_set(result, zxv_number(at), zxv_number(bytes[at]));
  }
  return result;
}

static zx_value join_text(zx_value parts) {
  size_t count = (size_t)zxv_length(parts);
  while (count > 1) {
    size_t used = 0;
    for (size_t at = 0; at < count; at += 2) {
      zx_value text = zxv_get(parts, zxv_number(at));
      if (at + 1 < count) {
        text = zxv_concat(text, zxv_get(parts, zxv_number(at + 1)));
      }
      zxv_set(parts, zxv_number(used++), text);
    }
    count = used;
  }
  return count ? zxv_get(parts, zxv_number(0)) : zxv_string("");
}

static zx_value text_bytes(const unsigned char *bytes, size_t length, int utf8) {
  zx_value parts = zxv_array();
  size_t used = 0;
  for (size_t at = 0; at < length;) {
    unsigned code = bytes[at++];
    if (utf8 && code >= 0x80) {
      unsigned following = zx_text_continuation_count(code);
      code &= 0x7f >> (following + 1);
      while (following--) {
        code = code * 64 + (bytes[at++] & 63);
      }
    }
    if (code > 0xffff) {
      code -= 0x10000;
      zxv_set(parts, zxv_number(used++), zxv_char(0xd800 + code / 1024));
      code = 0xdc00 + code % 1024;
    }
    zxv_set(parts, zxv_number(used++), zxv_char(code));
  }
  return join_text(parts);
}

static unsigned char *parse(zx_value bytes, ZiranZipArchive *archive) {
  size_t length = (size_t)zxv_length(bytes);
  unsigned char *input = malloc(length ? length : 1);
  if (!input) {
    fail_text("out of memory");
    return NULL;
  }
  for (size_t at = 0; at < length; at++) {
    input[at] = (unsigned char)zxv_char_code(bytes, at);
  }
  ziran_zip_parse(archive, input, length);
  return input;
}

static unsigned char *load(zx_value context, ZiranZipArchive *archive) {
  if (zxv_truth(get(context, "closed"))) {
    fail_text("archive is closed");
    return NULL;
  }
  zx_value error = get(context, "error");
  if (zxv_length(error)) {
    zip_fail(error);
    return NULL;
  }
  unsigned char *input = parse(get(context, "bytes"), archive);
  if (archive->error[0]) {
    zx_value error = zxv_string(archive->error);
    set(context, "error", error);
    ziran_zip_clear(archive);
    free(input);
    zip_fail(error);
    return NULL;
  }
  return input;
}

static void dispose(zx_value context, ZiranZipArchive *archive, unsigned char *input,
                    int throwing) {
  zx_value error = zxv_string(archive->error);
  if (archive->error[0]) {
    set(context, "error", error);
  }
  ziran_zip_clear(archive);
  free(input);
  if (throwing) {
    zip_fail(error);
  }
}

static size_t find_entry(ZiranZipArchive *archive, zx_value name) {
  if (!zxv_is_string(name)) {
    failure(archive, "expected an entry name");
    return archive->count;
  }
  for (size_t at = 0; at < archive->count; at++) {
    if (zxv_equal(zxv_string(archive->entries[at].name), name)) {
      return at;
    }
  }
  failure(archive, "entry is absent");
  return archive->count;
}

static zx_value ready(zx_value context, zx_value arguments) {
  (void)arguments;
  return zxv_boolean(!zxv_truth(get(context, "closed")) &&
                     !zxv_length(get(context, "error")));
}

static zx_value archive_error(zx_value context, zx_value arguments) {
  (void)arguments;
  return zxv_truth(get(context, "closed")) ? zxv_string("archive is closed")
                                           : get(context, "error");
}

static zx_value close_archive(zx_value context, zx_value arguments) {
  (void)arguments;
  set(context, "closed", zxv_boolean(1));
  set(context, "bytes", zxv_undefined());
  return zxv_undefined();
}

static zx_value entries(zx_value context, zx_value arguments) {
  (void)arguments;
  ZiranZipArchive archive = {0};
  unsigned char *input = load(context, &archive);
  if (!input) {
    return zxv_undefined();
  }
  zx_value result = zxv_array();
  for (size_t at = 0; at < archive.count; at++) {
    const ZiranZipEntry *entry = archive.entries + at;
    zx_value row = zxv_object();
    set(row, "name", zxv_string(entry->name));
    set(row, "size", zxv_number(entry->size));
    set(row, "compressedSize", zxv_number(entry->compressed_size));
    set(row, "directory", zxv_boolean(entry->directory));
    zxv_set(result, zxv_number(at), row);
  }
  dispose(context, &archive, input, 0);
  return result;
}

static zx_value read_entry(zx_value context, zx_value arguments, int text) {
  ZiranZipArchive archive = {0};
  unsigned char *input = load(context, &archive);
  if (!input) {
    return zxv_undefined();
  }
  size_t index = find_entry(&archive, zxv_get(arguments, zxv_number(0)));
  if (index == archive.count) {
    /* A missing name does not invalidate an otherwise usable archive. */
    zx_value message = zxv_string(archive.error);
    archive.error[0] = 0;
    dispose(context, &archive, input, 0);
    zip_fail(message);
    return zxv_undefined();
  }
  zx_value maximum = zxv_get(arguments, zxv_number(1));
  int default_limit =
      zxv_equal(maximum, zxv_undefined()) || zxv_equal(maximum, zxv_null());
  if (!default_limit && !zxv_is_number(maximum)) {
    dispose(context, &archive, input, 0);
    zx_value type = zxv_is_array(maximum) ? zxv_string("array") : zxv_typeof(maximum);
    zxv_throw(zxv_concat(
        zxv_concat(
            zxv_string(
                text ? "bad argument #3 to 'zip.readText' (number expected, got "
                     : "bad argument #3 to 'zip.readBytes' (number expected, got "),
            type),
        zxv_string(")")));
    return zxv_undefined();
  }
  double limit = default_limit ? (text ? 65536 : 1048576) : zxv_as_number(maximum);
  if (!(limit >= 1 && limit <= (text ? 1048576 : ZIRAN_ZIP_BYTE_LIMIT)) ||
      limit != floor(limit) || archive.entries[index].size > limit) {
    dispose(context, &archive, input, 0);
    fail_text(text ? "text exceeds its byte limit" : "entry exceeds its byte limit");
    return zxv_undefined();
  }
  unsigned char *bytes = ziran_zip_read(&archive, index);
  if (!bytes) {
    dispose(context, &archive, input, 1);
    return zxv_undefined();
  }
  size_t length = archive.entries[index].size;
  int valid = !text || zx_text_utf8_valid(bytes, length);
  zx_value result =
      valid ? (text ? text_bytes(bytes, length, 1) : byte_array(bytes, length))
            : zxv_undefined();
  free(bytes);
  dispose(context, &archive, input, 0);
  if (!valid) {
    fail_text("entry is not valid UTF-8 text");
  }
  return result;
}

static zx_value read_text(zx_value context, zx_value arguments) {
  return read_entry(context, arguments, 1);
}

static zx_value read_bytes(zx_value context, zx_value arguments) {
  return read_entry(context, arguments, 0);
}

typedef struct {
  ZxSha256 hash;
  zx_value writer;
} Checked;

static zx_value create_writer(zx_value context, zx_value root, zx_value name,
                              size_t size, int replace) {
  zx_value request = zxv_object();
  set(request, "op", zxv_string("create"));
  set(request, "root", root);
  set(request, "name", name);
  set(request, "size", zxv_number(size));
  set(request, "replace", zxv_boolean(replace));
  return zxv_call1(get(context, "files"), request);
}

static int write_chunk(void *state, const unsigned char *bytes, size_t length) {
  Checked *checked = state;
  zx_sha256_update(&checked->hash, bytes, length);
  return zxv_equal(checked->writer, zxv_undefined()) ||
         zxv_truth(zxv_call1(get(checked->writer, "write"), byte_array(bytes, length)));
}

static zx_value extract(zx_value context, zx_value arguments) {
  ZiranZipArchive archive = {0};
  unsigned char *input = load(context, &archive);
  if (!input) {
    return zxv_undefined();
  }
  size_t index = find_entry(&archive, zxv_get(arguments, zxv_number(0)));
  if (index == archive.count) {
    zx_value message = zxv_string(archive.error);
    archive.error[0] = 0;
    dispose(context, &archive, input, 0);
    zip_fail(message);
    return zxv_undefined();
  }
  zx_value root = zxv_get(arguments, zxv_number(1));
  zx_value name = zxv_get(arguments, zxv_number(2));
  if (!zxv_is_string(root) || !zxv_is_string(name)) {
    dispose(context, &archive, input, 0);
    fail_text("expected a destination directory and basename");
    return zxv_undefined();
  }
  /* The exclusive destination is created only after complete CRC validation. */
  if (!ziran_zip_stream(&archive, index, NULL, NULL)) {
    dispose(context, &archive, input, 1);
    return zxv_undefined();
  }
  zx_value writer = create_writer(context, root, name, archive.entries[index].size, 0);
  zx_value message = get(writer, "error");
  if (zxv_is_string(message)) {
    dispose(context, &archive, input, 0);
    zip_fail(message);
    return zxv_undefined();
  }
  Checked checked = {.hash = zx_sha256_begin(), .writer = writer};
  int valid = ziran_zip_stream(&archive, index, write_chunk, &checked);
  if (valid) {
    zx_value options = zxv_get(arguments, zxv_number(3));
    int sync = zxv_equal(options, zxv_undefined()) ||
               !zxv_equal(get(options, "sync"), zxv_boolean(0));
    valid = zxv_truth(zxv_call1(get(writer, "finish"), zxv_boolean(sync)));
  }
  zxv_call0(get(writer, "abort"));
  dispose(context, &archive, input, 0);
  if (!valid) {
    fail_text("cannot durably write the complete entry");
  }
  return zxv_undefined();
}

static zx_value check_entry(zx_value context, zx_value arguments) {
  ZiranZipArchive archive = {0};
  unsigned char *input = load(context, &archive);
  if (!input) {
    return zxv_boolean(0);
  }
  size_t count = (size_t)zxv_length(arguments);
  zx_value size = zxv_get(arguments, zxv_number(1));
  zx_value digest = zxv_get(arguments, zxv_number(2));
  if ((count != 3 && count != 5) || !zxv_is_number(size) || !zxv_is_string(digest) ||
      zxv_length(digest) != 64) {
    dispose(context, &archive, input, 0);
    return zxv_boolean(0);
  }
  size_t index = find_entry(&archive, zxv_get(arguments, zxv_number(0)));
  if (index == archive.count) {
    zx_value message = zxv_string(archive.error);
    archive.error[0] = 0;
    dispose(context, &archive, input, 0);
    zip_fail(message);
    return zxv_boolean(0);
  }
  if (zxv_as_number(size) != archive.entries[index].size ||
      archive.entries[index].directory) {
    dispose(context, &archive, input, 0);
    return zxv_boolean(0);
  }
  char expected[65];
  for (size_t at = 0; at < 64; at++) {
    unsigned code = (unsigned)zxv_char_code(digest, at);
    if (!((code >= '0' && code <= '9') || (code >= 'a' && code <= 'f'))) {
      dispose(context, &archive, input, 0);
      return zxv_boolean(0);
    }
    expected[at] = (char)code;
  }
  expected[64] = 0;
  Checked checked = {.hash = zx_sha256_begin(), .writer = zxv_undefined()};
  if (count == 5) {
    zx_value root = zxv_get(arguments, zxv_number(3));
    zx_value name = zxv_get(arguments, zxv_number(4));
    if (!zxv_is_string(root) || !zxv_is_string(name)) {
      dispose(context, &archive, input, 0);
      return zxv_boolean(0);
    }
    checked.writer = create_writer(context, root, name, archive.entries[index].size, 1);
    if (zxv_is_string(get(checked.writer, "error"))) {
      dispose(context, &archive, input, 0);
      return zxv_boolean(0);
    }
  }
  int valid = ziran_zip_stream(&archive, index, write_chunk, &checked);
  if (valid) {
    char actual[65];
    zx_sha256_finish(checked.hash, actual);
    valid = !strcmp(expected, actual);
  }
  if (!zxv_equal(checked.writer, zxv_undefined())) {
    if (valid) {
      valid = zxv_truth(zxv_call0(get(checked.writer, "finish")));
    }
    zxv_call0(get(checked.writer, "abort"));
  }
  dispose(context, &archive, input, 0);
  return zxv_boolean(valid);
}

static zx_value archive_value(zx_value files, zx_value bytes, zx_value error) {
  zx_value context = zxv_object();
  set(context, "files", files);
  set(context, "bytes", bytes);
  set(context, "error", error);
  set(context, "closed", zxv_boolean(0));
  if (!zxv_length(error)) {
    ZiranZipArchive archive = {0};
    unsigned char *input = parse(bytes, &archive);
    dispose(context, &archive, input, 0);
  }
  zx_value result = zxv_object();
  set(result, "ready", zxv_bind(ready, context));
  set(result, "error", zxv_bind(archive_error, context));
  set(result, "entries", zxv_bind(entries, context));
  set(result, "readText", zxv_bind(read_text, context));
  set(result, "readBytes", zxv_bind(read_bytes, context));
  set(result, "extract", zxv_bind(extract, context));
  set(result, "checkEntry", zxv_bind(check_entry, context));
  set(result, "extractChecked", zxv_bind(check_entry, context));
  set(result, "close", zxv_bind(close_archive, context));
  return result;
}

static void close_buffer(zx_value context) {
  set(context, "parts", zxv_undefined());
  set(context, "open", zxv_boolean(0));
}

static zx_value append_bytes(zx_value context, zx_value arguments) {
  if (!zxv_truth(get(context, "open"))) {
    return zxv_boolean(0);
  }
  zx_value bytes = zxv_get(arguments, zxv_number(0));
  size_t used = (size_t)zxv_as_number(get(context, "used"));
  size_t expected = (size_t)zxv_as_number(get(context, "size"));
  if (!zxv_is_array(bytes) || zxv_length(bytes) > 1048576 ||
      zxv_length(bytes) > expected - used) {
    close_buffer(context);
    return zxv_boolean(0);
  }
  zx_value characters = zxv_array();
  size_t length = (size_t)zxv_length(bytes);
  for (size_t at = 0; at < length; at++) {
    zx_value item = zxv_get(bytes, zxv_number(at));
    if (!zxv_is_number(item)) {
      close_buffer(context);
      return zxv_boolean(0);
    }
    double byte = zxv_as_number(item);
    if (!(byte >= 0 && byte <= 255) || byte != floor(byte)) {
      close_buffer(context);
      return zxv_boolean(0);
    }
    zxv_set(characters, zxv_number(at), zxv_char((unsigned)byte));
  }
  zx_value parts = get(context, "parts");
  zxv_set(parts, zxv_number(zxv_length(parts)), join_text(characters));
  set(context, "used", zxv_number(used + length));
  return zxv_boolean(1);
}

static zx_value finish_bytes(zx_value context, zx_value arguments) {
  (void)arguments;
  if (!zxv_truth(get(context, "open")) ||
      !zxv_equal(get(context, "used"), get(context, "size"))) {
    close_buffer(context);
    return zxv_undefined();
  }
  zx_value bytes = join_text(get(context, "parts"));
  close_buffer(context);
  zx_value archive = archive_value(get(context, "files"), bytes, zxv_string(""));
  return zxv_truth(zxv_call0(get(archive, "ready"))) ? archive : zxv_undefined();
}

static zx_value cancel_bytes(zx_value context, zx_value arguments) {
  (void)arguments;
  close_buffer(context);
  return zxv_undefined();
}

zx_value zx_zip_begin(zx_value files, zx_value size) {
  if (!zxv_is_number(size)) {
    return zxv_undefined();
  }
  double expected = zxv_as_number(size);
  if (!(expected >= 22 && expected <= ZIRAN_ZIP_BYTE_LIMIT) ||
      expected != floor(expected)) {
    return zxv_undefined();
  }
  zx_value context = zxv_object();
  set(context, "parts", zxv_array());
  set(context, "open", zxv_boolean(1));
  set(context, "used", zxv_number(0));
  set(context, "size", size);
  set(context, "files", files);
  zx_value result = zxv_object();
  set(result, "append", zxv_bind(append_bytes, context));
  set(result, "finish", zxv_bind(finish_bytes, context));
  set(result, "close", zxv_bind(cancel_bytes, context));
  return result;
}

/* Asks the file host for an archive in a file. */
static zx_value archive_file(const char *op, zx_value files, zx_value root,
                             zx_value name, zx_value limits) {
  zx_value request = zxv_object();
  set(request, "op", zxv_string(op));
  set(request, "root", root);
  set(request, "name", name);
  if (!zxv_equal(limits, zxv_undefined())) {
    set(request, "maxBytes", get(limits, "maxBytes"));
    set(request, "maxEntries", get(limits, "maxEntries"));
  }
  return zxv_call1(files, request);
}

zx_value zx_zip_open(zx_value files, zx_value root, zx_value name, zx_value limits) {
  if (!zxv_is_string(root) || !zxv_is_string(name)) {
    fail_text("expected a source directory and basename");
    return zxv_undefined();
  }
  zx_value archive = archive_file("open", files, root, name, limits);
  zx_value message = get(archive, "error");
  return zxv_is_string(message) ? archive_value(files, zxv_undefined(), message)
                                : archive;
}

zx_value zx_zip_create(zx_value files, zx_value root, zx_value name, zx_value limits) {
  zx_value writer = archive_file("archive", files, root, name, limits);
  zx_value message = get(writer, "error");
  if (zxv_is_string(message)) {
    zip_fail(message);
  }
  return writer;
}
