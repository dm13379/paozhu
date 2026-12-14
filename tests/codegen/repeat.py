"""Exercise the actual generators on a disposable copy of the project inputs."""

import argparse
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import time


ROOT = Path(__file__).resolve().parents[2]


def snapshot(work):
    return {
        path.relative_to(work): (hashlib.sha256(path.read_bytes()).digest(), path.stat().st_mtime_ns)
        for folder in ("common", "controller/include", "viewsrc", "models", "orm", "schema", "libs")
        for path in (work / folder).rglob("*")
        if path.is_file()
    }


def exercise(work, pre, cli):
    for folder in ("controller/src", "libs", "view", "vendor/httpserver/include"):
        shutil.copytree(ROOT / folder, work / folder)
    for folder in ("common", "controller/include", "models", "conf", "docs"):
        (work / folder).mkdir()
    shutil.copyfile(ROOT / "docs/sqlite_lite.db", work / "docs/sqlite_lite.db")
    (work / "conf/orm.conf").write_text(
        "[lite]\ntype=main\nhost=./docs/sqlite_lite.db\ndbname=lite\ndbtype=sqlite\n",
        encoding="utf-8",
    )
    commands = [(pre,), (cli, "view", "force"), (cli, "json"), (cli, "orm", "lite")]
    for run in range(2):
        for command in commands:
            start = time.perf_counter()
            subprocess.run(command, cwd=work, check=True, stdout=subprocess.DEVNULL)
            print(*command, f"{(time.perf_counter() - start) * 1000:.2f} ms")
        current = snapshot(work)
        if run == 0:
            previous = current
        elif current != previous:
            changed = [p for p in previous.keys() | current.keys() if previous.get(p) != current.get(p)]
            raise RuntimeError(f"Second generation changed content or timestamps: {changed}")

    for name in ("common/json_reflect_headers.h", "common/autocontrolmethod.hpp",
                 "orm/lite/include/world_base.h", "viewsrc/view/techempower/fortunes.cpp"):
        if not (work / name).stat().st_size:
            raise RuntimeError(f"Empty generator output: {name}")

    header = next((work / "controller/include").rglob("*.h"))
    expected = header.read_bytes()
    metadata = header.stat()
    header.write_bytes(b"")
    os.utime(header, ns=(metadata.st_atime_ns, metadata.st_mtime_ns))
    subprocess.run([pre], cwd=work, check=True)
    if not expected or header.read_bytes() != expected:
        raise RuntimeError(f"Stale controller header was not repaired: {header}")

    table = work / "common/autocontrolmethod.hpp"
    table.unlink()
    table.mkdir()
    if subprocess.run([pre], cwd=work).returncode == 0:
        raise RuntimeError("Route generation reported success on an unwritable destination")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("pre", type=Path)
    parser.add_argument("cli", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(dir=ROOT) as directory:
        exercise(Path(directory), args.pre.resolve(strict=True), args.cli.resolve(strict=True))
