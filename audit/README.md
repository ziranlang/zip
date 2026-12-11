# ZIP source audit

Internal source audit of the parser and native file boundary on 2026-12-10. The
reviewed source SHA-256 fingerprints are recorded in `report.json`. This report
is separate from the tests and is not an independent certification.

The parser checks offset arithmetic before reading central and local headers,
extra fields, compressed data and descriptors. It compares both header views,
rejects overlapping ranges and duplicate names, and bounds input, expanded
output, entry count and expansion ratio. Names pass the shared UTF-8 validator
and reject path traversal, absolute paths, backslashes, drive syntax and control
characters. Links, special files, encryption, split archives and ZIP64 fail
explicitly. Deflate must consume the whole stream and produce exactly the
declared bytes. CRC is checked before returned text or extraction output is
accepted. Empty stored and deflated directory streams are checked too.

Extraction chooses its destination basename independently of the archive name.
The source and final directory components reject symbolic links. An output is
created exclusively with mode 0600, never replaces an existing destination and
is removed on a failed write or flush. The archive is kept in memory, so later
source-file changes do not alter the parsed bytes.

## Open boundaries

- ZIP-1: The host supplies a trusted private directory. Ancestor components,
  hard links and mount changes rely on host permissions. The API does not grant
  sandbox confinement to an arbitrary caller-selected path.
- ZIP-2: Work and allocations are bounded but synchronous. A large import can
  occupy its caller thread; there is no cancellation or execution deadline.
- ZIP-3: CRC-32 detects corruption and supplies no authenticity. Applications
  must validate archive metadata, schema, account ownership and record limits.

## Evidence and limits

Local AddressSanitizer and UndefinedBehaviorSanitizer checks covered 187
deterministic valid and malformed archives, including truncation at every byte
boundary of a fixture, descriptors with and without signatures, directory
streams, unsafe names, special files, CRC corruption, limits and conflicting
headers. The final bounded libFuzzer run processed 25,569,157 inputs in 56 seconds
with a 16 KiB input cap and 121 MiB peak RSS, without a detected sanitizer
failure. Source, image and native API fixtures each passed 20 assertions;
extracted stored and deflated database bytes matched their source.

The Android and browser build descriptors were reviewed at `ac2ea7e17884`.
`archive.c` and `native.c` compile warning-free for Android arm64, armv7 and
x86_64 and for Emscripten with its zlib port; archive behavior was exercised on
Linux. The review excludes zlib internals, system picker implementations,
operating-system permissions and consumer database schemas. Finite checks do not prove the absence of defects.
The original review covered compression and CRC-32.

The checked-extraction follow-up reviewed the new stream callback and file
publication path. The callback receives provisional chunks of at most 16 KiB.
The parser checks the complete expanded size and CRC, and the writer publishes
only when the entry also matches the caller's expected SHA-256. A failed check
disposes the temporary file. Local checks covered stored and deflated content,
empty entries, CRC failure, incorrect expected sizes and hashes, and preserving
the existing destination on failure. All three entries from the original
Practice music pack matched their recorded sizes and digests. Callers supply
the expected digest from a trusted source. Archive input still occupies memory,
even when output is streamed, and the earlier directory boundary still applies.
