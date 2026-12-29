"""Compare the same native Spreadsheet and Raster exports with two ZIP builds."""
import hashlib
from pathlib import Path
from statistics import median
import subprocess
import sys
import tempfile
from zipfile import ZipFile
import zlib

import openpyxl

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
sys.path.insert(0, str(ROOT.parent / 'spreadsheet' / 'tests'))
import run


def verify(path, rows):
    data = path.read_bytes()
    if rows:
        with ZipFile(path) as archive:
            assert archive.testzip() is None
            for entry in archive.infolist():
                if entry.compress_type == 8:
                    h = entry.header_offset
                    start = h + 30 + sum(int.from_bytes(data[i:i+2], 'little')
                                         for i in (h+26, h+28))
                    raw = data[start:start + entry.compress_size]
                    assert zlib.decompress(raw, -15) == archive.read(entry)
        book = openpyxl.load_workbook(path)
        assert book.sheetnames == ['Orders']
        assert list(book.active.values) == [
            (f'Order-{i:06}', f'Café & tea <{i%73}>', 'South' if i % 2 else 'North',
             ' Awaiting delivery ' if i % 3 else 'Stock\nchecked',
             'Standard delivery within five business days') for i in range(rows)]
        book.close()
    else:
        assert data[:8] == b'\x89PNG\r\n\x1a\n'
        at = 8
        chunks = {}
        while at < len(data):
            end = at + 8 + int.from_bytes(data[at:at+4], 'big')
            assert zlib.crc32(data[at+4:end]) == int.from_bytes(data[end:end+4], 'big')
            chunks[data[at+4:at+8]] = data[at+8:end]
            at = end + 4
        assert at == len(data) and list(chunks) == [b'IHDR', b'IDAT', b'IEND']
        assert zlib.decompress(chunks[b'IDAT']) == b''.join(
            b'\0' + bytes(v for x in range(256) for v in (x, y, x ^ y, 255))
            for y in range(256))
    print(path.name, len(data), hashlib.sha256(data).hexdigest())


with tempfile.TemporaryDirectory() as tmp:
    folder = Path(tmp)
    flags = ['cc', '-std=c99', '-O2']
    units = [ROOT / 'codecs.c', ROOT / 'deflate.c']
    common = folder / 'common.o'
    subprocess.run([*flags, '-r', '-nostdlib', HERE / 'exports.c',
                    *(p for p in run.SOURCES if p not in units), '-o', common], check=True)
    tools = [folder / 'baseline', folder / 'current']
    for tool in tools:
        objects = []
        for unit in units:
            source = (subprocess.check_output(['git', 'show', '683b9dd:' + unit.name], cwd=ROOT)
                      if tool == tools[0] else unit.read_bytes())
            if unit.name == 'codecs.c':
                source += b'\nsize_t encoder_bytes(void) { return sizeof(ZcDeflate); }\n'
            objects.append(folder / (unit.name + '.o'))
            subprocess.run([*flags, '-I', ROOT, '-x', 'c', '-c', '-', '-o', objects[-1]],
                           input=source, check=True)
        subprocess.run([*flags, '-Wl,--wrap=zc_compress', '-Wl,--wrap=ziran_zip_crc32',
                        common, *objects, '-lm', '-o', tool], check=True)
    for rows in (400, 4000, 0):
        path = folder / (f'orders-{rows}.xlsx' if rows else 'gradient.png')
        times = {tool: [] for tool in tools}
        memory = {tool: [] for tool in tools}
        reference = None
        for tool in (*tools, *reversed(tools)) * 6:
            lines = subprocess.check_output([tool, str(rows), path], text=True).splitlines()
            memory[tool].append(tuple(map(int, lines.pop().split())))
            assert len(lines) == 7
            times[tool].extend(tuple(map(float, line.split())) for line in lines)
            if reference is None:
                reference = path.read_bytes()
            assert path.read_bytes() == reference
        verify(path, rows)
        for tool, samples in times.items():
            print(tool.name, 'total compress crc (us)', *map(median, zip(*samples)),
                  'encoder bytes, peak RSS KiB', *map(median, zip(*memory[tool])))
