# ZIP cost in XLSX and PNG exports

Run `python3 tests/benchmarks/exports.py` from `modules/zip` with Git history,
GNU ld, openpyxl and the sibling Spreadsheet, Formula and Raster modules.
Run `python3 tests/run.py` for sanitized zlib comparisons and archive checks.

## Initial comparison at `683b9dd`

The benchmark calls `workbook_save` on new five-column Orders sheets from the
Spreadsheet string workload and `zr_png` on a 256 × 256 RGBA gradient. It uses
level 6 raw DEFLATE for worksheet parts and level 6 zlib for PNG scanlines.
The two executables share all consumer objects. Only `codecs.c` and `deflate.c`
differ, compiled from ZIP `af784f6` and the working sources with `cc -std=c99 -O2`.
Linux x86-64, Spreadsheet `a4114f7`, Formula `42299ab`, Raster `22ef036`.

Median process CPU microseconds per export over 28 samples per version, two
baseline/current/current/baseline cycles, seven measurements after a warm-up per
process. GNU ld wraps `zc_compress` and `ziran_zip_crc32`. The PNG compressor
includes Adler-32. CRC covers the archive entries or PNG chunks. Totals include
serialization, allocation and timer overhead. Input construction, validation and
file I/O are outside the timers. Phase medians are independent.

| Export | Total before → after | Compressor before → after | CRC before → after | Total speedup |
| --- | ---: | ---: | ---: | ---: |
| XLSX 400 rows | 1545.5 → 1222.5 | 984.5 → 858 | 298 → 54.5 | 1.26× |
| XLSX 4,000 rows | 19544 → 14857.5 | 9774.5 → 7805 | 3024.5 → 789.5 | 1.32× |
| Raster PNG | 4838 → 4276 | 4221.5 → 3995 | 328.5 → 70 | 1.13× |

All 64 exports per workload matched byte for byte. Python zlib independently
inflated each compressed ZIP member and the PNG IDAT stream. ZipFile checked
entry CRCs, openpyxl checked all 22,000 cells across both sizes and Python
checked PNG chunk CRCs and all scanline bytes. Output SHA-256 values follow.

| File | Bytes | SHA-256 |
| --- | ---: | --- |
| orders-400.xlsx | 11836 | `192d2ca9e39c1ff01633b300123bf4dcdd29d670ca386dc81f231d4a76ef3c44` |
| orders-4000.xlsx | 101852 | `91729eeec7ae929a8f6d335ac4e9308c7f77fd9737cd1f12de158ac3701f90cf` |
| gradient.png | 209392 | `67badc4147dfeb8c1f02802b93cc3624762f4b9683c086e1d08625a9089687bc` |

DEFLATE still dominates these workloads. The CRC tables use 8 KiB of read-only
data in place of a 1 KiB mutable table. Host load varied between runs. These
results cover in-memory text workbooks and one synthetic image at one level.
They do not predict editor latency, other platforms or arbitrary archive contents.

## Match finder against `683b9dd`

The current `python3 tests/benchmarks/exports.py` compares the same workloads
against `683b9dd` on Linux. Six interleaved cycles give 84 measured exports
per version per workload. Median CPU times are in microseconds. Memory is the
median of 12 process high-water marks per version from `/proc/self/status`
(`VmHWM`), including the consumer, input and retained output. The benchmark
also measures `sizeof(ZcDeflate)` in each build without changing the public API.

| Export | Total before → after | Compressor before → after | Peak RSS KiB before → after |
| --- | ---: | ---: | ---: |
| XLSX 400 rows | 722.5 → 712 | 535 → 526.5 | 3874 → 4024 |
| XLSX 4,000 rows | 6696 → 6543.5 | 4743 → 4587.5 | 8092 → 8032 |
| Raster PNG | 2288.5 → 2236.5 | 2200.5 → 2147 | 3356 → 3444 |

The encoder still allocates 321,728 bytes for its state. Process peaks varied
in both directions. A trial using 16-bit chain distances saved 65,536 bytes
but slowed XLSX compression at both sizes and was discarded. The retained
change keeps the original chain order, skips redundant lookahead calls, uses a
local insertion cursor and checks the final match bytes in groups of four, two
and one. The first two bytes and the hash determine the third byte exactly.
The sanitizer suite includes equal hashes with different prefixes and varying
match tails across window boundaries.

All 192 exports per workload, including warm-ups, matched the hashes above.
The same zlib, openpyxl and pixel checks passed. These are modest improvements
of 1.5–2.3% in total CPU time, far short of 10×. Compare within this run only.
Absolute timings changed substantially with host load between experiments.

## Streaming DEFLATE reads

Run the probe from `modules/zip` with `cc -O2 -std=c99 tests/inflate.c deflate.c
-lz -o "$TMPDIR/inflate"` and `"$TMPDIR/inflate" --bench`. Without the option,
the probe compares partial reads, callback failures, window wraparound and the
unread suffix with system zlib. The sanitizer suite runs this comparison too.

On Linux x86-64, nine alternating pairs compared `dfd1ef1` and the updated
C99 decoder. Each process warmed up once and decoded each 1 MiB input 16
times in 4,093-byte pieces. Median process CPU microseconds per MiB include
checking every delivered byte. Generation with zlib 1.3.1 and file I/O are
outside the timer. Buffered reads use `ziran_zip_inflate_from`. Window reads
use `ziran_zip_inflate_window` with a caller-owned 32 KiB history.

| Input | Buffered before → after | Speedup | Window before → after | Speedup |
| --- | ---: | ---: | ---: | ---: |
| Stored noise, level 0 | 2368.00 → 36.31 | 65.21× | 2432.88 → 29.62 | 82.12× |
| Noise then an 8,191-byte cycle | 378.12 → 129.25 | 2.93× | 2005.00 → 98.25 | 20.41× |
| One repeated byte | 107.25 → 87.12 | 1.23× | 1900.56 → 55.31 | 34.36× |
| Random six-bit literals | 3186.06 → 3116.88 | 1.02× | 13358.81 → 2886.12 | 4.63× |

The last three inputs use level 6. The small change for buffered literals is
within run-to-run variation. These timings cover raw streams in memory and
exclude archive parsing, checksums, storage and application startup.

### Fixed tables and word refills

`python3 -B tests/benchmarks/inflate.py` compares `7dce2b1` with the current
decoder. Both builds first run the same correctness checks. Nine alternating
pairs on Linux x86-64 measured the medians below. Each short test decodes
8,192 complete fixed-code members and checks the output and consumed length,
leaving two trailing bytes unread. Compression is outside the timer.

| Member | Before (ns) | After (ns) | Speedup |
| --- | ---: | ---: | ---: |
| 32 bytes | 2320.557 | 134.399 | 17.27× |
| 4,096 bytes | 2582.764 | 665.283 | 3.88× |

The same run measured the 1 MiB inputs above in CPU microseconds per MiB.

| Input | Buffered before → after | Window before → after |
| --- | ---: | ---: |
| Stored noise | 30.875 → 32.250 | 27.688 → 26.750 |
| Noise then cycle | 105.812 → 98.750 | 92.562 → 82.438 |
| Repeated byte | 66.938 → 64.625 | 48.812 → 47.250 |
| Six-bit literals | 2563.438 → 2282.562 | 2418.188 → 2224.625 |

The largest gain is specific to small members that used to rebuild the same
Huffman tables and clear 48 KiB per call. Buffered stored noise was 4.5%
slower in this run. Stored blocks bypass the Huffman decoder entirely.

## Directory indexing

Run `python3 -B tests/benchmarks/directory.py` from `modules/zip`. The probe
compares `a1bd765` with the current code using nine alternating pairs after a
warm-up. These are median process CPU microseconds per archive on Linux x86-64
with `cc -O2`. Writing includes checking for duplicates before each stored
entry. Reading includes opening the archive through a memory-backed source,
looking up each entry in reverse order, reading it and checking its bytes and
CRC. Both phases include index construction and exclude disk I/O. Python
verified all 8,192 names, their order and payloads. The two archives were
byte-identical.

| Files | Write before → after | Speedup | Read before → after | Speedup |
| ---: | ---: | ---: | ---: | ---: |
| 16 | 0.662 → 0.631 | 1.05× | 2.102 → 1.855 | 1.13× |
| 1,024 | 914.750 → 120.250 | 7.61× | 956.250 → 221.500 | 4.32× |
| 8,192 | 42059 → 1139 | 36.93× | 45307 → 2225 | 20.36× |

The input uses short, equal-length names and payloads. Compression, larger
payloads and file I/O will reduce the proportion of time spent on names.
