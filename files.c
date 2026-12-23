/* Genuine filesystem adapter behind the private zip.files binding: it opens archive
 * files, reads from them in place and publishes verified output files. */

#include "files.h"
#include "../files/writer.h"
#include "../files/request.h"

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
#define ZIP_FILES_BYTE_LIMIT 0x7fffffff
#define ZIP_FILES_NAME_LIMIT 256u
#define ZIP_FILES_ERROR_LIMIT 192u

#ifdef _WIN32
typedef HANDLE ZipFilesHandle;
#define ZIP_FILES_INVALID_HANDLE INVALID_HANDLE_VALUE
#else
typedef int ZipFilesHandle;
#define ZIP_FILES_INVALID_HANDLE -1
#endif

struct ZipSource {
  ZipFilesHandle file;
  size_t length;
};

struct ZipWriter {
  FilesWriter *publisher;         /* replace: temporary file plus rename */
  ZipFilesHandle directory, file; /* otherwise: exclusive created output */
  char name[ZIP_FILES_NAME_LIMIT];
  size_t expected, used;
  int created, exclusive, finished, closed;
};

ZxValue zip_error_value(ZxRuntime *r, const char *message) {
  ZxValue keys[] = {zx_utf8(r, "error")};
  ZxValue values[] = {zx_utf8(r, message)};
  return zx_object(r, keys, values, 1);
}

static void close_handle(ZipFilesHandle handle) {
#ifdef _WIN32
  CloseHandle(handle);
#else
  close(handle);
#endif
}

ZipSource *zip_source_open(const char *root, const char *name, size_t minimum,
                           size_t limit) {
  ZipFilesHandle file = ZIP_FILES_INVALID_HANDLE;
#ifdef _WIN32
  ZipFilesHandle directory = zx_windows_open_directory(root);
  if (directory != INVALID_HANDLE_VALUE) {
    file = zx_windows_open_child(directory, name, 0, GENERIC_READ, OPEN_EXISTING);
    CloseHandle(directory);
  }
#else
  ZipFilesHandle directory =
      open(root, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
  if (directory >= 0) {
    file = openat(directory, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    close(directory);
  }
#endif
  if (file == ZIP_FILES_INVALID_HANDLE) {
    return NULL;
  }
#ifdef _WIN32
  LARGE_INTEGER information;
  int regular = GetFileSizeEx(file, &information) != 0;
  unsigned long long length = regular ? (unsigned long long)information.QuadPart : 0;
#else
  struct stat information;
  int regular = fstat(file, &information) == 0 && S_ISREG(information.st_mode) &&
                information.st_size >= 0;
  unsigned long long length = regular ? (unsigned long long)information.st_size : 0;
#endif
  ZipSource *source =
      regular && length >= minimum && length <= limit ? malloc(sizeof *source) : NULL;
  if (!source) {
    close_handle(file);
    return NULL;
  }
  source->file = file;
  source->length = (size_t)length;
  return source;
}

size_t zip_source_length(const ZipSource *source) {
  return source->length;
}

int zip_source_read(void *state, size_t offset, unsigned char *bytes, size_t length) {
  ZipSource *source = state;
  while (length) {
#ifdef _WIN32
    OVERLAPPED place = {0};
    place.Offset = (DWORD)offset;
    DWORD received;
    if (!ReadFile(source->file, bytes, (DWORD)length, &received, &place) || !received) {
      return 0;
    }
#else
    ssize_t received = pread(source->file, bytes, length, (off_t)offset);
    if (received < 0 && errno == EINTR) {
      continue;
    }
    if (received <= 0) {
      return 0;
    }
#endif
    bytes += received;
    offset += (size_t)received;
    length -= (size_t)received;
  }
  return 1;
}

void zip_source_close(ZipSource *source) {
  if (source) {
    close_handle(source->file);
    free(source);
  }
}

/* Removes the provisional output and releases every native handle. Aborting
 * a finished writer keeps the published file; repeated calls do nothing. */
void zip_writer_abort(ZipWriter *writer) {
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
  zip_writer_abort(writer);
  return 0;
}

void zip_writer_dispose(ZipWriter *writer) {
  zip_writer_abort(writer);
  if (writer->publisher) {
    files_writer_dispose(writer->publisher);
  }
  free(writer);
}

ZipWriter *zip_writer_open(const char *root, const char *name, size_t size, int replace,
                           char *error, size_t error_size) {
  ZipWriter *writer =
      strlen(name) < ZIP_FILES_NAME_LIMIT ? calloc(1, sizeof *writer) : NULL;
  const char *message = "out of memory";
  if (writer) {
    writer->directory = writer->file = ZIP_FILES_INVALID_HANDLE;
    writer->expected = size;
    writer->exclusive = !replace;
    strcpy(writer->name, name);
    if (replace) {
      writer->publisher =
          files_writer_open(root, name, size ? size : 1, error, error_size);
      if (writer->publisher) {
        return writer;
      }
      zip_writer_dispose(writer);
      return NULL;
    }
    message = "cannot open the destination directory";
#ifdef _WIN32
    writer->directory = zx_windows_open_directory(root);
    if (writer->directory != INVALID_HANDLE_VALUE) {
      message = "destination exists or cannot be created";
      /* DELETE access lets the abort path remove the provisional output. */
      writer->file = zx_windows_open_child(writer->directory, name, 0,
                                           GENERIC_WRITE | DELETE, CREATE_NEW);
    }
#else
    writer->directory = open(root, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (writer->directory >= 0) {
      message = "destination exists or cannot be created";
      writer->file = openat(writer->directory, name,
                            O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    }
#endif
    if (writer->file != ZIP_FILES_INVALID_HANDLE) {
      writer->created = 1;
      return writer;
    }
    zip_writer_dispose(writer);
  }
  if (error_size) {
    snprintf(error, error_size, "%s", message);
  }
  return NULL;
}

int zip_writer_write(ZipWriter *writer, const unsigned char *bytes, size_t length) {
  if (writer->closed || writer->finished) {
    return 0;
  }
  if (length > ZIP_FILES_CHUNK || length > writer->expected - writer->used) {
    return writer_fail(writer);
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
  if (!written) {
    return writer_fail(writer);
  }
  writer->used += length;
  return 1;
}

int zip_writer_finish(ZipWriter *writer, int sync) {
  if (writer->closed || writer->finished) {
    return 0;
  }
  /* Only the complete expected data is flushed and published. */
  if (writer->used != writer->expected) {
    return writer_fail(writer);
  }
  if (!writer->exclusive) {
    if (sync ? !files_writer_finish(writer->publisher, NULL, 0)
             : !files_writer_publish(writer->publisher, NULL, 0)) {
      return writer_fail(writer);
    }
    writer->finished = 1;
    return 1;
  }
#ifdef _WIN32
  if (sync && !FlushFileBuffers(writer->file)) {
    return writer_fail(writer);
  }
  CloseHandle(writer->file);
  writer->file = INVALID_HANDLE_VALUE;
  writer->finished = 1;
  CloseHandle(writer->directory);
  writer->directory = INVALID_HANDLE_VALUE;
  return 1;
#else
  if (sync && fsync(writer->file) != 0) {
    return writer_fail(writer);
  }
  if (close(writer->file) != 0) {
    writer->file = -1;
    return writer_fail(writer);
  }
  writer->file = -1;
#ifdef __EMSCRIPTEN__
  /* Exclusive extraction bypasses FilesWriter. Closing its descriptor only
     updates the in-memory file, so wait for the browser transaction too. */
  if (sync && !files_web_library_commit()) {
#else
  if (sync && fsync(writer->directory) != 0) {
#endif
    return writer_fail(writer);
  }
  writer->finished = 1;
  close(writer->directory);
  writer->directory = -1;
  return 1;
#endif
}

static void finalize_writer(void *data) {
  zip_writer_dispose(data);
}

static const ZxClass writer_class = {"ZipWriter", finalize_writer, NULL};

static ZipWriter *get_writer(const ZxValue *args, size_t count) {
  return zx_check_userdata(args, count, 0, &writer_class, "zip.files");
}

static ZxValue write_value(ZxRuntime *r, ZxValue self, const ZxValue *args,
                           size_t count) {
  (void)r;
  (void)self;
  ZipWriter *writer = get_writer(args, count);
  if (count < 2 || args[1].type != ZX_ARRAY || args[1].heap->length > ZIP_FILES_CHUNK) {
    return zx_boolean(writer_fail(writer));
  }
  size_t length = args[1].heap->length;
  unsigned char *bytes = malloc(length ? length : 1);
  /* Validate the whole chunk before writing any of it. */
  for (size_t index = 0; bytes && index < length; index++) {
    ZxValue byte = args[1].heap->items[index];
    if (!files_integer(byte, 0, 255)) {
      free(bytes);
      return zx_boolean(writer_fail(writer));
    }
    bytes[index] = (unsigned char)byte.number;
  }
  int written = bytes ? zip_writer_write(writer, bytes, length) : writer_fail(writer);
  free(bytes);
  return zx_boolean(written);
}

static ZxValue finish_value(ZxRuntime *r, ZxValue self, const ZxValue *args,
                            size_t count) {
  (void)r;
  (void)self;
  int sync = count < 2 || args[1].type != ZX_BOOLEAN || args[1].number;
  return zx_boolean(zip_writer_finish(get_writer(args, count), sync));
}

static ZxValue abort_value(ZxRuntime *r, ZxValue self, const ZxValue *args,
                           size_t count) {
  (void)r;
  (void)self;
  zip_writer_abort(get_writer(args, count));
  return zx_void();
}

char *zip_request_text(ZxRuntime *r, ZxValue value) {
  size_t length = 0;
  char *bytes = zx_to_utf8_bytes(r, value, &length);
  if (bytes && strlen(bytes) != length) {
    free(bytes);
    return NULL;
  }
  return bytes;
}

static ZxValue create_request(ZxRuntime *r, ZxValue request) {
  ZxValue root = files_field(r, request, "root");
  ZxValue name = files_field(r, request, "name");
  ZxValue size = files_field(r, request, "size");
  ZxValue replace = files_field(r, request, "replace");
  if (!files_root(root) || !files_basename(name) ||
      !files_integer(size, 0, ZIP_FILES_BYTE_LIMIT) || replace.type != ZX_BOOLEAN) {
    return zip_error_value(r, "invalid create request");
  }
  char *root_path = zip_request_text(r, root), *base = zip_request_text(r, name);
  char error[ZIP_FILES_ERROR_LIMIT] = "invalid create request";
  ZipWriter *writer = root_path && base
                          ? zip_writer_open(root_path, base, (size_t)size.number,
                                            replace.number != 0, error, sizeof error)
                          : NULL;
  free(root_path);
  free(base);
  if (!writer) {
    return zip_error_value(r, error);
  }
  ZxValue methods = zx_object(r, NULL, NULL, 0);
  zx_set(r, methods, zx_utf8(r, "write"), zx_native_closure(r, write_value, NULL, 0));
  zx_set(r, methods, zx_utf8(r, "finish"), zx_native_closure(r, finish_value, NULL, 0));
  zx_set(r, methods, zx_utf8(r, "abort"), zx_native_closure(r, abort_value, NULL, 0));
  return zx_userdata(r, &writer_class, writer, methods);
}

static ZxValue zip_files(ZxRuntime *r, ZxValue self, const ZxValue *args,
                         size_t count) {
  (void)self;
  ZxValue request = count ? args[0] : zx_void();
  ZxValue op = files_field(r, request, "op");
  return files_word(op, "open")      ? zip_archive_open(r, request)
         : files_word(op, "archive") ? zip_archive_create(r, request)
         : files_word(op, "create")
             ? create_request(r, request)
             : zip_error_value(r, "unsupported zip.files request");
}

void zx_zip_files_register(ZxRuntime *r, void *platform) {
  (void)platform;
  zx_register_native(r, "zip.files", zip_files);
}
