# Changelog

## [Unreleased]

- Read sequential TAR records and write GNU headers, including long paths.

- Stream DEFLATE entries to ZIP sinks and expose safe access permissions when reading.

- Read a gzip member in bounded chunks and verify its checksum and size at EOF.

- Retain Zstandard matches across flushes and limit decoder windows before allocation.

- Process isolated bzip2 literals without starting a separate run for each byte.

- `uncompress` in C programs reads all valid streams again. Some streams of more than 32 KiB were refused.

- Stream Zstandard frames from C99, including frame sizes and checksum validation.

- Speed up adding and finding files in large ZIP archives while preserving directory order.

- Reuse fixed DEFLATE tables across reads and preserve unread input when a streaming reader rejects an output window.

- Compress ZIP files faster with faster DEFLATE matching and eight-byte CRC-32 updates.

- C programs can read and write bzip2, XZ, legacy LZMA and raw LZMA streams.

- Decode DEFLATE with lookup tables and add `zc_inflate_zlib_to`, which hands over one large zlib stream in pieces.
- C programs can read one zlib stream from a larger file with `zc_inflate_zlib`.
- Compress DEFLATE, zlib and gzip with lazy matching and dynamic Huffman codes. Levels 0 to 9 write the same stream as zlib.

- LZ4 skips the match table for repeating blocks and reads long length extensions in groups.

- Decode raw DEFLATE members in a caller-owned window and retain trailing input.

- Read individual gzip members with timestamps and checksum diagnostics, and flush DEFLATE output between writes.

- Compress LZ4 blocks up to 65,535 bytes faster at levels 1–3 with an 8 KiB match table.

- Files extracted to a browser library survive a page reload.

- `extract` takes `{ sync: false }`, which unpacks many files several times faster.
- Write archives straight into a file with `create`, and read them in place with `open`:
  up to 2 GiB and 65,535 entries when the caller allows it.
- Build ZIP archives in memory from C with `build.h`, and let C readers set the size limit.

- Pin `files a339c98d`.

- Pin Files and Text to the latest committed sibling revisions.

- Align the files dependency with folder browsing so a single application can
  open ZIP archives and browse local folders with the same files provider.
