"""Check bzip2, XZ and legacy LZMA in both directions with CPython."""

import bz2
import lzma
from pathlib import Path
import random
import subprocess
import tempfile


def main():
    here = Path(__file__).resolve().parent
    module = here.parent
    cases = [b'', b'\0', b'hello\0world\xff' * 100, bytes(range(256)) * 812,
             random.Random(359).randbytes(135001)]
    with tempfile.TemporaryDirectory() as tmp:
        probe = Path(tmp) / 'archive-codecs'
        subprocess.run([
            'cc', '-std=c99', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-no-pie',
            '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
            '-I', module, here / 'archive-codecs.c', module / 'bzip.c', module / 'xz.c',
            '-o', probe,
        ], check=True)
        for raw in cases:
            for method, levels in [('bz2', (1, 9)), ('xz', (0, 1, 4, 10)), ('alone', (0,))]:
                for level in levels:
                    if method == 'bz2':
                        ref = bz2.compress(raw, level)
                        reader = bz2.BZ2Decompressor()
                    else:
                        fmt = lzma.FORMAT_XZ if method == 'xz' else lzma.FORMAT_ALONE
                        ref = lzma.compress(raw, format=fmt, check=level, preset=0)
                        reader = lzma.LZMADecompressor(format=fmt)
                    encoded = subprocess.check_output(
                        [probe, method, str(level), str(len(raw))], input=raw + ref)
                    assert reader.decompress(encoded) == raw
                    assert reader.eof and not reader.unused_data
                    if method == 'xz':
                        assert reader.check == level
    print('35 bzip2, XZ and LZMA member comparisons passed')


if __name__ == '__main__':
    main()
