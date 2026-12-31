# ZIP

Read and write ZIP archives, extract files and work with gzip data.

## Sequential TAR in C99

`ziran_tar.h` handles TAR records independently of their compression. Use
`zt_start` for file or directory headers and `zt_next` for reading. The host
streams each body, handles `zt_padding`, checks paths and decides which entry
types to allow. `tests/tar.c` exercises GNU long names, binary sizes and PAX
metadata. The reader limits names to 4096 bytes and each metadata record to
1 MiB. It rejects sparse PAX formats and leaves links and special file policy
to the caller.

The Python frontend's TAR implementation uses Python objects. The C99 reader
and writer use the same field layout with the ZIP module's existing gzip
streams. We checked the POSIX layout in glibc `tar.h` (LGPL-2.1-or-later),
Rust tar 0.4.45 (MIT or Apache-2.0) for interchange and libarchive 3.7.4
(BSD-2-Clause) as a host library. The portable implementation uses no host
archive library or third-party code.

## Streaming ZIP entries in C99

`ziran_zip_add_deflated` uses the existing raw DEFLATE block encoder and ZIP
writer. It writes even short files with method 8 and sends at most 128 KiB
of input per block. Set `ZiranZipBuild.write` for bounded output storage.
`ziran_zip_parse_bounded` sets byte and entry limits independently. Each entry
reports access permissions without special bits, or -1 if unspecified. Host
code owns file creation and permission changes. See `tests/build.c`.

## Gzip buffers

Map `node:zlib` to `ziran/zip/zlib` for `gzip`, `gunzip`, `gzipSync` and
`gunzipSync`. These accept a UTF-8 string or `Uint8Array` and return a Buffer
through a callback or as a synchronous result. `ziran/process/util` can
promisify the callback functions. They schedule the codec on the promise
queue and do the work on the calling thread.

`level` selects the compression effort from 0 to 9 or the default of -1.
The compressor uses fixed Huffman codes. Compressed bytes can differ from
Node's output. The decoder checks the checksum and size of each gzip member,
including concatenated members. `maxOutputLength` bounds the combined result.
This entry works on whole buffers. Streams and Zstandard remain unsupported.

## Reading gzip in C99

`zc_gzip_open` borrows the compressed buffer for one member. Call
`zc_gzip_next` until it returns zero, then call `zc_gzip_close`. Each positive
result lends up to 16 KiB until the next call. Only zero confirms the checksum
and size. Discard partial output on error and close even on early exit.
The reader reuses the existing C99 DEFLATE tables, history and header checks
so a sequential archive consumer can pause without buffering a whole member.
See `tests/deflate.c` for comparisons against system zlib.

## Zstandard in C99

Include `<zstd.h>` in a Ziran C99 program. `tests/zstd.c` shows the complete
streaming loop. Set the compression level and optional pledged size before
starting a frame. Advance input and output by their `pos` fields and repeat
`ZSTD_e_end` until it returns zero. On read, a nonzero, non-error result at
EOF still needs input or output space. Check for errors before publishing
output because the optional checksum follows the last block.

`zstd.c` implements [RFC 8878](https://www.rfc-editor.org/rfc/rfc8878)
with an LZ match finder and predefined FSE tables for encoding.
By default matches stay within a block. For persistent streams, set
`ZsEncoder.history` to a caller-owned `ZS_BLOCK` byte buffer before encoding.
Flushes retain up to 128 KiB of matches. A new frame clears the match index.
Set `ZsDecoder.window_limit` in bytes to reject larger windows before allocation.
Zero keeps the default ceiling. `tests/zstd-interop.c` exercises both settings
against libzstd, including partial writes and independent frame resets.
Levels 1–3 increase the hash table range. Higher levels use the same search
as level 3. The decoder supports raw, RLE and compressed blocks, Huffman
literals, repeat tables, skippable frames and windows through 128 MiB.
Dictionary IDs requiring external dictionaries are rejected.

ZIP already owns the portable stream codecs. None implements this format.
We checked libzstd 1.5.7 (BSD-3-Clause or GPL-2.0) for wire tables and API
behavior and Go 1.24 internal/zstd (BSD-3-Clause) for entropy decoding.
The C99 implementation uses no external codec at runtime. To compare both
wire directions with libzstd, run `cc -std=c99 tests/zstd-interop.c -lzstd
-o build/zstd-interop && build/zstd-interop` from this directory.

## ZIP archives

`open(root, name, limits)` from `ziran/zip/zip` reads a regular archive previously
copied into the caller's private directory. Check `ready()` and `error()`,
then list `entries()`, `readText(entry, maxBytes)` or
`extract(entry, root, name)`. Close the archive when finished. The archive stays in its
file: only the directory and one piece of an entry are in memory.

`create(root, name, limits)` writes an archive piece by piece into a file.
`write(root, name, entry)` adds a file as it is, for pictures and music.
`writestr(entry, data)` adds text or bytes and compresses them. `close()` puts the
complete archive in its place; until then a file of that name stays as it was. Any error
throws and removes the unfinished archive, as `abort()` does. `close()` does not wait for
the disk. An archive that must survive a power failure right away needs another copy.

`limits` are `{ maxBytes, maxEntries }`: 64 MiB and 1,024 entries unless given, at most
2 GiB less one byte and 65,535. `maxBytes` counts for the archive as well as for all its
files together. Without ZIP64 nothing larger can be written or read. What `create`
writes, `open` reads with the same limits.

`beginBytes(size)` assembles a ZIP from downloaded byte chunks on every target.
The buffer owns its portable ZX storage; append chunks of at most 1 MiB, then call
`finish()` once to consume the exact completed input and open the archive.
Invalid bytes, overflow, truncated input or a malformed directory fail closed.
Call `close()` to cancel; both buffers and archives also release on collection.
`readBytes(entry, maxBytes)` returns binary content after full CRC validation.
It defaults to 1 MiB and accepts an explicit limit up to 64 MiB.

Use `checkEntry(entry, size, sha256)` to verify an entry against an expected
SHA-256 digest and size. `extractChecked(entry, size, sha256, root, name)` does
the same and writes the verified output to a private file. It processes the
entry in chunks and atomically replaces the destination after verification.

Stored and deflate entries are supported. Entry names must be valid UTF-8;
absolute paths, parent components, symbolic links, special files, duplicate
names, overlapping ranges, encryption, split archives and ZIP64 are rejected.
An entry's expansion ratio cannot exceed 1,024:1. Extraction verifies the complete
stream, declared sizes and CRC-32 before writing. Text reads also validate UTF-8. They
allow 64 KiB unless `maxBytes` says more: up to the limit of an archive in a file, and
1 MiB for one from `beginBytes`.

The destination is one basename in an existing private directory. `extract`
creates an exclusive regular file with private permissions. `extractChecked`
stages the verified replacement in the same directory. The caller supplies the
output path for both operations. Failed writes remove their partial output.
`root` must be an absolute directory with an ordinary directory as its final
component. Source archives must be regular files.

Archive parsing, raw DEFLATE, CRC-32 and SHA-256 verification are portable C99. For
`beginBytes` they compile into the package's `.zx` image and run directly in native and
browser ZX runners without a native ZIP module, zlib or WebAssembly. The TypeScript entry
supplies types and forwards calls.

`open` and `create` use the explicit `zip.files` host service, on native, Android, Windows
and browser hosts. There the same C99 code reads and writes the file itself, so that the
bytes of a large archive never pass through the program. `extract` and `extractChecked`
write durable files; `extract(entry, root, name, { sync: false })` doesn't wait for the
disk and suits many files that can be unpacked again. The module starts no services.

## From C

`bzip.h` and `xz.h` expose portable bzip2 and LZMA codecs. Link `bzip.c` or
`xz.c` and call `zc_bunzip_member` or `zc_lz_decode` with an output limit.
`used` identifies the start of any following member. Free successful results,
including empty ones. `zc_bzip_read` and `zc_bzip_write` also support block
streaming. `zc_lz_encode` writes XZ, legacy LZMA, raw LZMA1 or raw LZMA2.
XZ supports unfiltered and delta-filtered LZMA2 with no check, CRC32, CRC64
or SHA-256. Other filter chains are rejected. Run `python3 tests/archive-codecs.py`
for two-way comparisons with Python under address and undefined behavior sanitizers.

The existing DEFLATE engine cannot decode the bzip2 block transform or LZMA
range coding. These C99 implementations use the common codec status codes and
`ziran/crypto` for SHA-256. They require no host compression libraries. The
[legacy randomization table](https://sourceware.org/git/?p=bzip2.git;a=blob;f=randtable.c;hb=bzip2-1.0.8)
comes from libbzip2 1.0.8 under the [bzip2 license](BZIP2-LICENSE). The XZ
implementation follows the [XZ format](https://tukaani.org/xz/xz-file-format.txt)
and [legacy format](https://github.com/tukaani-project/xz/blob/master/doc/lzma-file-format.txt).
The liblzma decoders were consulted for stream state transitions. No liblzma
source is included.

`archive.h` reads an archive and `build.h` builds one. Both are plain C99.
`ziran_zip_parse_limited` takes another size limit than 64 MiB, and
`ziran_zip_parse_source` reads through a callback instead of from memory. A builder with
`write` set hands the archive on while it is built. Built archives carry a fixed date, so
equal input gives equal bytes. `python3 tests/run.py` checks them, `tests/archive.ts` the
files.

`ziran_zip_inflate_window` in `deflate.h` streams one raw DEFLATE member into
a caller-owned window. Supply a power-of-two capacity, up to 32 KiB of which
can be referenced by subsequent matches. Leave the bytes unchanged between
callbacks. The decoder returns the unused suffix of the final input piece.
A failed decode can still deliver a partial prefix, so check the return value
before publishing output.

### Archive names

`ziran_zip_find` uses exact UTF-8 names and returns the original directory
index, or the entry count if absent. It keeps the sorted pointers already
used for duplicate detection until `ziran_zip_clear`. This costs one pointer
per entry while the archive is open. The builder indexes central header
offsets starting at 32 entries. It reuses ZIP's CRC-32 for bucket selection
and checks the full name on every match. At the 65,535-entry limit the
writer table occupies 512 KiB. Recompile C callers with the new headers
because both archive and builder structs grew.

We reviewed [libzip 1.11.4 name lookup](https://github.com/nih-at/libzip/blob/v1.11.4/lib/zip_name_locate.c)
and its [BSD-3-Clause hash table](https://github.com/nih-at/libzip/blob/v1.11.4/lib/zip_hash.c).
The C99 implementation here uses the existing directory buffers and sorted
entry list. It requires no third-party code or host dependencies. Callers
with format-specific case folding still apply their own comparison rules.
