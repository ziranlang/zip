"""Verify identical ZIPs and compare CPU times for indexed reads and writes."""
from pathlib import Path
from statistics import median
import subprocess
import tempfile
import zipfile

ROOT = Path(__file__).resolve().parents[2]
BASE = 'a1bd7652884db04a33d270d37f76607775f447cb'
CC = ['cc', '-std=c99', '-O2', '-Wall', '-Wextra', '-Werror', '-I.']


def compile_probe(exe, baseline):
    objects = []
    for unit in ('archive.c', 'build.c'):
        source = (subprocess.check_output(['git', 'show', BASE + ':' + unit], cwd=ROOT)
                  if baseline else (ROOT / unit).read_bytes())
        obj = exe.with_suffix('.' + unit + '.o')
        subprocess.run([*CC, '-x', 'c', '-c', '-', '-o', obj], input=source, cwd=ROOT, check=True)
        objects.append(obj)
    defines = ['-DBASELINE'] if baseline else []
    subprocess.run([*CC, *defines, 'tests/benchmarks/directory.c', *objects,
                    'codecs.c', 'deflate.c', '-o', exe], cwd=ROOT, check=True)


with tempfile.TemporaryDirectory() as tmp:
    before, after = [Path(tmp) / name for name in ('before', 'after')]
    times = {before: {}, after: {}}
    for exe in times:
        compile_probe(exe, exe == before)
        subprocess.check_output([exe, exe.with_suffix('.zip')])
    assert before.with_suffix('.zip').read_bytes() == after.with_suffix('.zip').read_bytes()
    with zipfile.ZipFile(after.with_suffix('.zip')) as archive:
        names = [f'diary/photos/{i * 7919 % 8192:06}.jpg' for i in range(8192)]
        assert archive.namelist() == names
        assert all(archive.read(name) == name.encode() for name in names)
    print('Identical archives, 8192 entries verified by Python')
    for pair in range(9):
        for exe in ((after, before) if pair % 2 else (before, after)):
            for row in subprocess.check_output([exe], text=True).splitlines():
                count, write, read = row.split()
                for phase, sample in [('write', write), ('read', read)]:
                    times[exe].setdefault((count, phase), []).append(float(sample))
    for key in times[before]:
        a, b = (median(times[exe][key]) for exe in (before, after))
        print(*key, f'{a:.3f} -> {b:.3f} us ({a/b:.2f}x)')
