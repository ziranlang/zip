#ifndef ZIRAN_ZIP_FILES_H
#define ZIRAN_ZIP_FILES_H

#include "zx/runtime.h"

/* The host half of ziran/zip: regular files behind the private zip.files binding. */

/* A regular file that is not a link, open for reading at any place. Its size is
   between MINIMUM and LIMIT. NULL for anything else. */
typedef struct ZipSource ZipSource;
ZipSource *zip_source_open(const char *root, const char *name, size_t minimum,
                           size_t limit);
size_t zip_source_length(const ZipSource *source);
/* Reads exactly LENGTH bytes at OFFSET, or returns 0: a ZiranZipRead. */
int zip_source_read(void *source, size_t offset, unsigned char *bytes, size_t length);
void zip_source_close(ZipSource *source);

/* A new file of exactly SIZE bytes. With REPLACE it takes the place of NAME only when
   finished, otherwise NAME must not exist yet. Unfinished output is removed. */
typedef struct ZipWriter ZipWriter;
ZipWriter *zip_writer_open(const char *root, const char *name, size_t size, int replace,
                           char *error, size_t error_size);
int zip_writer_write(ZipWriter *writer, const unsigned char *bytes, size_t length);
/* Without SYNC a power cut soon afterwards can still damage the file. */
int zip_writer_finish(ZipWriter *writer, int sync);
void zip_writer_abort(ZipWriter *writer);
void zip_writer_dispose(ZipWriter *writer);

/* A copy for the caller to free, or NULL for a text with a NUL. */
char *zip_request_text(ZxRuntime *r, ZxValue value);
ZxValue zip_error_value(ZxRuntime *r, const char *message);
ZxValue zip_archive_open(ZxRuntime *r, ZxValue request);
ZxValue zip_archive_create(ZxRuntime *r, ZxValue request);

#endif
