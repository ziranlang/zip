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
