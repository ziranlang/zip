"""Compares DEFLATE with zlib, then builds archives in memory and opens them with Python.

Both programs run with the sanitizers on."""

import pathlib
import random
import subprocess
import tempfile
import zipfile

HERE = pathlib.Path(__file__).resolve().parent
MODULE = HERE.parent


def main() -> int:
    chance = random.Random(3)
    files = {
        "mimetype": b"application/test",
        "empty": b"",
        "one": b"x",
        "text.xml": b"<row><cell>12</cell></row>" * 20000,
        "noise": chance.randbytes(100000),
        "größe.txt": "ä€😀".encode() * 99,
    }
    with tempfile.TemporaryDirectory() as folder:
        root = pathlib.Path(folder)
        program = root / "build"
        sources = [HERE / "build.c", *(MODULE / f"{n}.c" for n in "build archive codecs deflate".split())]
        subprocess.run(
            ["cc", "-g", "-O1", "-std=c99", "-Wall", "-Wextra", "-fsanitize=address,undefined",
             "-o", program, *sources], check=True)
        subprocess.run(
            ["cc", "-g", "-O1", "-std=c99", "-Wall", "-Wextra", "-fsanitize=address,undefined",
             "-o", root / "deflate", HERE / "deflate.c", MODULE / "codecs.c", MODULE / "deflate.c",
             "-lz"], check=True)
        subprocess.run(
            ["cc", "-g", "-O1", "-std=c99", "-Wall", "-Wextra", "-fsanitize=address,undefined",
             "-o", root / "inflate", HERE / "inflate.c", MODULE / "deflate.c", "-lz"], check=True)
        subprocess.run(
            ["cc", "-g", "-O1", "-std=c99", "-Wall", "-Wextra", "-Wno-unused-function",
             "-fsanitize=address,undefined", "-o", root / "offset", HERE / "offset.c", "-lz"], check=True)
        subprocess.run(
            ["cc", "-g", "-O1", "-std=c99", "-Wall", "-Wextra", "-fsanitize=address,undefined",
             "-o", root / "tar", HERE / "tar.c"], check=True)
        subprocess.run([root / "tar"], check=True)
        subprocess.run([root / "inflate"], check=True)
        subprocess.run([root / "offset"], check=True)
        subprocess.run([root / "deflate", MODULE / "codecs.c", MODULE / "README.md"], check=True)
        (root / "in").mkdir()
        for name, data in files.items():
            (root / "in" / name).write_bytes(data)
        made = []
        for names in ([], ["empty"], list(files)):
            target = root / "made.zip"
            subprocess.run([program, target, *(root / "in" / name for name in names)], check=True)
            made.append(target.read_bytes())
            with zipfile.ZipFile(target) as archive:
                assert archive.testzip() is None
                assert archive.namelist() == names
                assert all(archive.read(name) == files[name] for name in names)
                if len(names) > 1:
                    assert archive.getinfo("mimetype").compress_type == zipfile.ZIP_STORED
                    assert all(archive.getinfo(name).compress_type == zipfile.ZIP_DEFLATED for name in names[1:])
                    assert archive.getinfo("text.xml").compress_size < 20000
        print("zip: 3 of 3 archives")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
