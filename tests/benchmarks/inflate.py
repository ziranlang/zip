"""Compare the streaming decoder against a committed revision on identical inputs."""
from pathlib import Path
from statistics import median
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
BASE = sys.argv[1] if len(sys.argv) > 1 else '7dce2b1'


def measure(executable):
    output = subprocess.check_output([executable, '--bench'], text=True)
    rows = {}
    for line in output.splitlines():
        case, mode, elapsed, units = line.split()
        rows[case, mode, units] = float(elapsed)
    return rows


with tempfile.TemporaryDirectory() as tmp:
    programs = [Path(tmp) / name for name in ('before', 'after')]
    baseline = subprocess.check_output(['git', 'show', BASE + ':deflate.c'], cwd=ROOT)
    for exe, source in zip(programs, (baseline, (ROOT / 'deflate.c').read_bytes())):
        subprocess.run(['cc', '-std=c99', '-O2', '-Wall', '-Wextra', '-Werror', '-I.',
                        'tests/inflate.c', '-x', 'c', '-', '-lz', '-o', exe],
                       cwd=ROOT, input=source, check=True)
        subprocess.run([exe], check=True)
    samples = {exe: [] for exe in programs}
    for pair in range(9):
        for exe in programs[::1 if pair % 2 == 0 else -1]:
            samples[exe].append(measure(exe))
    for key in samples[programs[0]][0]:
        before, after = (median(row[key] for row in samples[exe]) for exe in programs)
        print(*key, f'{before:.3f} -> {after:.3f} ({before/after:.2f}x)')
