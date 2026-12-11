/* Genuine filesystem adapter behind the private zip.files binding. The
 * portable client owns archives, deflate and hashing; this provider only
 * reads whole archive sources and publishes verified output files. */

#include "../files/writer.h"
#include "../files/request.h"
#include "zx/runtime.h"

#ifdef _WIN32
#include "platform/windows/host.h"
#else
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <stdlib.h>
#include <string.h>

#define ZIP_FILES_CHUNK 65536u
#define ZIP_FILES_MIN_SOURCE 22u
#define ZIP_FILES_BYTE_LIMIT (64u * 1024u * 1024u)
#define ZIP_FILES_NAME_LIMIT 256u
#define ZIP_FILES_ERROR_LIMIT 192u

/* Original source semantics: a regular non-symlink file between 22 bytes and
 * 64 MiB. Every failure to open such a source reports the same error. */
#define ZIP_FILES_SOURCE_ERROR                                                         \
  "source must be a regular archive between 22 bytes and 64 MiB"

#ifdef _WIN32
typedef HANDLE ZipFilesHandle;
#define ZIP_FILES_INVALID_HANDLE INVALID_HANDLE_VALUE
#else
typedef int ZipFilesHandle;
#define ZIP_FILES_INVALID_HANDLE -1
#endif

typedef struct {
  FilesWriter *publisher;         /* replace=true: temporary file plus rename */
  ZipFilesHandle directory, file; /* replace=false: exclusive created output */
  char name[ZIP_FILES_NAME_LIMIT];
  size_t expected, used;
  int created, exclusive, finished, closed;
} ZipWriter;

static void writer_finalize(void *data);

static const ZxClass writer_class = {"ZipWriter", writer_finalize, NULL};

static ZxValue error_value(ZxRuntime *r, const char *message) {
  ZxValue keys[] = {zx_utf8(r, "error")};
  ZxValue values[] = {zx_utf8(r, message)};
  return zx_object(r, keys, values, 1);
}

/* Removes the provisional output and releases every native handle. Aborting
 * a finished writer keeps the published file; repeated calls do nothing. */
static void writer_abort(ZipWriter *writer) {
  if (!writer || writer->closed || writer->finished) {
    return;
  }
#ifdef _WIN32
  if (writer->file != INVALID_HANDLE_VALUE) {
    if (writer->created) {
      zx_windows_remove_handle(writer->file);
    }
    CloseHandle(writer->file);
    writer->file = INVALID_HANDLE_VALUE;
  }
  if (writer->directory != INVALID_HANDLE_VALUE) {
    CloseHandle(writer->directory);
    writer->directory = INVALID_HANDLE_VALUE;
  }
#else
  if (writer->file >= 0) {
    close(writer->file);
    writer->file = -1;
  }
  if (writer->directory >= 0) {
    /* Remove only a successfully created exclusive output; a failed
     * exclusive create must never touch an existing destination. */
    if (writer->created) {
      unlinkat(writer->directory, writer->name, 0);
    }
    close(writer->directory);
    writer->directory = -1;
  }
#endif
  if (writer->publisher) {
    files_writer_abort(writer->publisher);
  }
  writer->closed = 1;
}

static int writer_fail(ZipWriter *writer) {
  writer_abort(writer);
  return 0;
}

static void writer_finalize(void *data) {
  ZipWriter *writer = data;
  writer_abort(writer);
  if (writer->publisher) {
    files_writer_dispose(writer->publisher);
  }
  free(writer);
}

static ZipWriter *writer_new(size_t expected, int exclusive, const char *name) {
  ZipWriter *writer = calloc(1, sizeof *writer);
  if (!writer) {
    return NULL;
  }
#ifdef _WIN32
  writer->directory = writer->file = INVALID_HANDLE_VALUE;
#else
  writer->directory = writer->file = -1;
#endif
  writer->expected = expected;
  writer->exclusive = exclusive;
  strcpy(writer->name, name);
  return writer;
}

static ZxValue writer_write(ZxRuntime *r, ZxValue self, const ZxValue *args,
                            size_t count) {
  (void)r;
  (void)self;
  ZipWriter *writer = zx_check_userdata(args, count, 0, &writer_class, "zip.files");
  if (writer->closed || writer->finished) {
    return zx_boolean(0);
  }
  if (count < 2 || args[1].type != ZX_ARRAY) {
    return zx_boolean(writer_fail(writer));
  }
  size_t length = args[1].heap->length;
  if (length > ZIP_FILES_CHUNK || length > writer->expected - writer->used) {
    return zx_boolean(writer_fail(writer));
  }
  /* Validate the whole chunk before writing any of it. */
  for (size_t index = 0; index < length; index++) {
    if (!files_integer(args[1].heap->items[index], 0, 255)) {
      return zx_boolean(writer_fail(writer));
    }
  }
  unsigned char *bytes = malloc(length ? length : 1);
  if (!bytes) {
    return zx_boolean(writer_fail(writer));
  }
  for (size_t index = 0; index < length; index++) {
    bytes[index] = (unsigned char)args[1].heap->items[index].number;
  }
  int written = 1;
#ifdef _WIN32
  if (writer->exclusive) {
    size_t copied = 0;
    while (copied < length) {
      DWORD chunk;
      if (!WriteFile(writer->file, bytes + copied, (DWORD)(length - copied), &chunk,
                     NULL) ||
          !chunk) {
        written = 0;
        break;
      }
      copied += chunk;
    }
  } else {
    written = files_writer_write(writer->publisher, bytes, length, NULL, 0);
  }
#else
  if (writer->exclusive) {
    size_t copied = 0;
    while (copied < length) {
      ssize_t chunk = write(writer->file, bytes + copied, length - copied);
      if (chunk < 0 && errno == EINTR) {
        continue;
      }
      if (chunk <= 0) {
        written = 0;
        break;
      }
      copied += (size_t)chunk;
    }
  } else {
    written = files_writer_write(writer->publisher, bytes, length, NULL, 0);
  }
#endif
  free(bytes);
  if (!written) {
    return zx_boolean(writer_fail(writer));
  }
  writer->used += length;
  return zx_boolean(1);
}

static ZxValue writer_finish(ZxRuntime *r, ZxValue self, const ZxValue *args,
                             size_t count) {
  (void)r;
  (void)self;
  ZipWriter *writer = zx_check_userdata(args, count, 0, &writer_class, "zip.files");
  if (writer->closed || writer->finished) {
    return zx_boolean(0);
  }
  /* Only the complete expected data is flushed and published. */
  if (writer->used != writer->expected) {
    return zx_boolean(writer_fail(writer));
  }
  if (!writer->exclusive) {
    if (!files_writer_finish(writer->publisher, NULL, 0)) {
      return zx_boolean(writer_fail(writer));
    }
    writer->finished = 1;
    return zx_boolean(1);
  }
#ifdef _WIN32
  if (!FlushFileBuffers(writer->file)) {
    return zx_boolean(writer_fail(writer));
  }
  CloseHandle(writer->file);
  writer->file = INVALID_HANDLE_VALUE;
  writer->finished = 1;
  CloseHandle(writer->directory);
  writer->directory = INVALID_HANDLE_VALUE;
  return zx_boolean(1);
#else
  if (fsync(writer->file) != 0) {
    return zx_boolean(writer_fail(writer));
  }
  if (close(writer->file) != 0) {
    writer->file = -1;
    return zx_boolean(writer_fail(writer));
  }
  writer->file = -1;
  if (fsync(writer->directory) != 0) {
    return zx_boolean(writer_fail(writer));
  }
  writer->finished = 1;
  close(writer->directory);
  writer->directory = -1;
  return zx_boolean(1);
#endif
}

static ZxValue writer_abort_value(ZxRuntime *r, ZxValue self, const ZxValue *args,
                                  size_t count) {
  (void)r;
  (void)self;
  writer_abort(zx_check_userdata(args, count, 0, &writer_class, "zip.files"));
  return zx_void();
}

static ZxValue writer_value(ZxRuntime *r, ZipWriter *writer) {
  ZxValue methods = zx_object(r, NULL, NULL, 0);
  zx_set(r, methods, zx_utf8(r, "write"), zx_native_closure(r, writer_write, NULL, 0));
  zx_set(r, methods, zx_utf8(r, "finish"),
         zx_native_closure(r, writer_finish, NULL, 0));
  zx_set(r, methods, zx_utf8(r, "abort"),
         zx_native_closure(r, writer_abort_value, NULL, 0));
  return zx_userdata(r, &writer_class, writer, methods);
}

/* Converts one validated request string to filesystem UTF-8 bytes. */
static char *request_text(ZxRuntime *r, ZxValue value, size_t *length) {
  size_t size = 0;
  char *bytes = zx_to_utf8_bytes(r, value, &size);
  if (bytes && strlen(bytes) != size) {
    free(bytes);
    return NULL;
  }
  *length = size;
  return bytes;
}

static ZxValue open_request(ZxRuntime *r, ZxValue request) {
  ZxValue root = files_field(r, request, "root");
  ZxValue name = files_field(r, request, "name");
  if (!files_root(root) || !files_basename(name)) {
    return error_value(r, ZIP_FILES_SOURCE_ERROR);
  }
  size_t root_length = 0, name_length = 0;
  char *root_path = request_text(r, root, &root_length);
  char *base = request_text(r, name, &name_length);
  if (!root_path || !base) {
    free(root_path);
    free(base);
    return error_value(r, ZIP_FILES_SOURCE_ERROR);
  }
#ifdef _WIN32
  ZipFilesHandle directory = zx_windows_open_directory(root_path);
  ZipFilesHandle file = INVALID_HANDLE_VALUE;
  if (directory != INVALID_HANDLE_VALUE) {
    file = zx_windows_open_child(directory, base, 0, GENERIC_READ, OPEN_EXISTING);
    CloseHandle(directory);
  }
#else
  ZipFilesHandle directory =
      open(root_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
  ZipFilesHandle file = -1;
  if (directory >= 0) {
    file = openat(directory, base, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    close(directory);
  }
#endif
  free(root_path);
  free(base);
  if (file == ZIP_FILES_INVALID_HANDLE) {
    return error_value(r, ZIP_FILES_SOURCE_ERROR);
  }
#ifdef _WIN32
  LARGE_INTEGER information;
  int regular = GetFileSizeEx(file, &information) &&
                information.QuadPart >= (LONGLONG)ZIP_FILES_MIN_SOURCE &&
                information.QuadPart <= (LONGLONG)ZIP_FILES_BYTE_LIMIT;
#else
  struct stat information;
  int regular = fstat(file, &information) == 0 && S_ISREG(information.st_mode) &&
                information.st_size >= (off_t)ZIP_FILES_MIN_SOURCE &&
                information.st_size <= (off_t)ZIP_FILES_BYTE_LIMIT;
#endif
  if (!regular) {
#ifdef _WIN32
    CloseHandle(file);
#else
    close(file);
#endif
    return error_value(r, ZIP_FILES_SOURCE_ERROR);
  }
#ifdef _WIN32
  size_t length = (size_t)information.QuadPart;
#else
  size_t length = (size_t)information.st_size;
#endif
  unsigned char *bytes = malloc(length);
  if (!bytes) {
#ifdef _WIN32
    CloseHandle(file);
#else
    close(file);
#endif
    return error_value(r, "out of memory");
  }
  size_t offset = 0;
  while (offset < length) {
#ifdef _WIN32
    DWORD received;
    if (!ReadFile(file, bytes + offset, (DWORD)(length - offset), &received, NULL) ||
        !received) {
      break;
    }
    offset += received;
#else
    ssize_t received = read(file, bytes + offset, length - offset);
    if (received < 0 && errno == EINTR) {
      continue;
    }
    if (received <= 0) {
      break;
    }
    offset += (size_t)received;
#endif
  }
#ifdef _WIN32
  CloseHandle(file);
#else
  close(file);
#endif
  if (offset != length) {
    free(bytes);
    return error_value(r, "cannot read the complete archive");
  }
  /* Every string unit carries one original byte between 0 and 255. */
  uint16_t *units = malloc(length * sizeof *units);
  if (!units) {
    free(bytes);
    return error_value(r, "out of memory");
  }
  for (size_t index = 0; index < length; index++) {
    units[index] = (uint16_t)(unsigned char)bytes[index];
  }
  ZxValue keys[] = {zx_utf8(r, "bytes")};
  ZxValue values[] = {zx_string(r, units, length)};
  free(units);
  free(bytes);
  return zx_object(r, keys, values, 1);
}

static ZxValue create_request(ZxRuntime *r, ZxValue request) {
  ZxValue root = files_field(r, request, "root");
  ZxValue name = files_field(r, request, "name");
  ZxValue size = files_field(r, request, "size");
  ZxValue replace = files_field(r, request, "replace");
  if (!files_root(root) || !files_basename(name) ||
      !files_integer(size, 0, (long)ZIP_FILES_BYTE_LIMIT) ||
      replace.type != ZX_BOOLEAN) {
    return error_value(r, "invalid create request");
  }
  size_t root_length = 0, name_length = 0;
  char *root_path = request_text(r, root, &root_length);
  char *base = request_text(r, name, &name_length);
  if (!root_path || !base) {
    free(root_path);
    free(base);
    return error_value(r, "invalid create request");
  }
  size_t expected = (size_t)size.number;
  ZipWriter *writer = writer_new(expected, replace.number == 0, base);
  if (!writer) {
    free(root_path);
    free(base);
    return error_value(r, "out of memory");
  }
  char error[ZIP_FILES_ERROR_LIMIT];
  if (writer->exclusive) {
#ifdef _WIN32
    writer->directory = zx_windows_open_directory(root_path);
    if (writer->directory == INVALID_HANDLE_VALUE) {
      writer_finalize(writer);
      free(root_path);
      free(base);
      return error_value(r, "cannot open the destination directory");
    }
    /* DELETE access lets the abort path remove the provisional output. */
    writer->file = zx_windows_open_child(writer->directory, base, 0,
                                         GENERIC_WRITE | DELETE, CREATE_NEW);
    if (writer->file == INVALID_HANDLE_VALUE) {
      writer_finalize(writer);
      free(root_path);
      free(base);
      return error_value(r, "destination exists or cannot be created");
    }
    writer->created = 1;
#else
    writer->directory =
        open(root_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (writer->directory < 0) {
      writer_finalize(writer);
      free(root_path);
      free(base);
      return error_value(r, "cannot open the destination directory");
    }
    writer->file = openat(writer->directory, base,
                          O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (writer->file < 0) {
      writer_finalize(writer);
      free(root_path);
      free(base);
      return error_value(r, "destination exists or cannot be created");
    }
    writer->created = 1;
#endif
  } else {
    writer->publisher = files_writer_open(root_path, base, expected ? expected : 1,
                                          error, sizeof error);
    if (!writer->publisher) {
      writer_finalize(writer);
      free(root_path);
      free(base);
      return error_value(r, error);
    }
  }
  free(root_path);
  free(base);
  return writer_value(r, writer);
}

static ZxValue zip_files(ZxRuntime *r, ZxValue self, const ZxValue *args,
                         size_t count) {
  (void)self;
  ZxValue request = count ? args[0] : zx_void();
  ZxValue op = files_field(r, request, "op");
  if (files_word(op, "open")) {
    return open_request(r, request);
  }
  if (files_word(op, "create")) {
    return create_request(r, request);
  }
  return error_value(r, "unsupported zip.files request");
}

void zx_zip_files_register(ZxRuntime *r, void *platform) {
  (void)platform;
  zx_register_native(r, "zip.files", zip_files);
}
