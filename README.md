# ZIP

Read ZIP archives, extract files and work with gzip data.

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

## ZIP archives

`open(root, name)` from `ziran/zip/zip` reads a regular archive previously
copied into the caller's private directory. Check `ready()` and `error()`,
then list `entries()`, `readText(entry, maxBytes)` or
`extract(entry, root, name)`. Close the archive when finished.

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
An archive contains at most 1,024 entries and 64 MiB of compressed input and
total expanded output. An entry's expansion ratio cannot exceed 1,024:1.
Extraction verifies the complete stream, declared sizes and CRC-32 before
writing. Text reads also validate UTF-8 and are limited to 1 MiB.

The destination is one basename in an existing private directory. `extract`
creates an exclusive regular file with private permissions. `extractChecked`
stages the verified replacement in the same directory. The caller supplies the
output path for both operations. Failed writes remove their partial output.
`root` must be an absolute directory with an ordinary directory as its final
component. Source archives must be regular files.

Archive parsing, raw DEFLATE, CRC-32, SHA-256 verification, byte buffering and
the public archive methods compile from C99 into the package's `.zx` image.
They run directly in native and browser ZX runners without a native ZIP
module, zlib or WebAssembly. The TypeScript entry supplies types and forwards
calls to those C functions.

`open`, `extract` and `extractChecked` use the explicit `zip.files` host service
for filesystem access. Its native, Android, Windows and browser implementations
handle regular files and durable writers; they contain no archive algorithms.
`beginBytes`, entry reads and `checkEntry` need no filesystem provider. Published
packages contain ZX and declarations plus the filesystem host source, without
the algorithm implementation sources. The module starts no services.

## From C

`archive.h` reads an archive from memory and `build.h` builds one. Both are plain C99.
`ziran_zip_parse_limited` takes another size limit than 64 MiB. Built archives carry a
fixed date, so equal input gives equal bytes. `python3 tests/run.py` checks them.
