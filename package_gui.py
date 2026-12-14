#!/usr/bin/env python3
"""Package the builder GUI as standalone downloads (no Python needed to run them).

    ./package_gui.py [--platform linux|windows|both] [--out dist]

Output:
  dist/Duke12PortBuilder-windows-x64.zip       unzip, run Duke12PortBuilder.exe
  dist/Duke12PortBuilder-linux-x86_64.tar.gz   unpack, run ./Duke12PortBuilder (glibc 2.17+, X11)

Each is a folder with a relocatable CPython that includes Tk (python-build-standalone),
this repository's code in app/ (including the prebuilt runtime from build_runtime.py) and
a launcher. Nothing in them is game content, so they can be shared.

No containers, no Wine, no PyInstaller: everything is downloaded (pinned, checksummed) and
assembled on any Linux or macOS machine. The Windows launcher is compiled with the llvm-mingw
toolchain that build_runtime.py caches.
"""
import argparse
import shutil
import stat
import sys
import tarfile
import tempfile
import zipfile
from pathlib import Path

import build_runtime as br

HERE = Path(__file__).resolve().parent
NAME = "Duke12PortBuilder"

PBS_TAG = "20261211"
PBS_PY = "3.12.16"
PYTHON = {  # python-build-standalone install_only_stripped builds
    "windows": (f"cpython-{PBS_PY}+{PBS_TAG}-x86_64-pc-windows-msvc-install_only_stripped.tar.gz",
                "7e10570ab4d0c7b21560f86ddf8b2214f4192a9ec4428c57b8250adab68755cd"),
    "linux": (f"cpython-{PBS_PY}+{PBS_TAG}-x86_64-unknown-linux-gnu-install_only_stripped.tar.gz",
              "cd332a11067f6b347839bc5f88a350b0bc00437a1e1db7629d66e03a7d4fba56"),
}
# Parts of the standard library the builder never uses.
PRUNE = ["test", "idlelib", "turtledemo", "ensurepip", "lib2to3", "pydoc_data", "site-packages", "venv"]
APP_FILES = ["build_port_gui.py", "build_port.py", "debfetch.py", "ext4read.py"]

LINUX_LAUNCHER = """\
#!/bin/sh
# Starts the builder GUI with the Python bundled next to this script.
here=$(cd "$(dirname "$0")" && pwd)
exec "$here/python/bin/python3" "$here/app/build_port_gui.py" "$@"
"""


def python(plat, cache, dest):
    arc, _ = br.download(f"https://github.com/astral-sh/python-build-standalone/releases/download/{PBS_TAG}/"
                         f"{PYTHON[plat][0]}", PYTHON[plat][1], cache)
    src = br.only_child(br.unpack(arc, cache / PYTHON[plat][0].split(".tar")[0]))  # .../python
    shutil.copytree(src, dest, symlinks=True)
    lib = dest / "Lib" if plat == "windows" else next((dest / "lib").glob("python3.*"))
    for name in PRUNE:
        shutil.rmtree(lib / name, ignore_errors=True)
    shutil.rmtree(dest / "include", ignore_errors=True)
    for d in list(dest.rglob("__pycache__")):
        shutil.rmtree(d, ignore_errors=True)


def app(dest):
    dest.mkdir()
    for f in APP_FILES:
        shutil.copy(HERE / f, dest / f)
    shutil.copytree(HERE / "assets", dest / "assets")
    shutil.copytree(HERE / "runtime", dest / "runtime")


def package_windows(cache, out, work):
    tc, _, _ = br.toolchain(cache)
    root = work / NAME
    root.mkdir()
    br.run([tc / "bin/x86_64-w64-mingw32-clang", "-O2", "-municode", "-mwindows", "-s",
            "-o", root / f"{NAME}.exe", HERE / "launcher/launcher.c"], quiet=True)
    python("windows", cache, root / "python")
    app(root / "app")
    zpath = out / f"{NAME}-windows-x64.zip"
    zpath.unlink(missing_ok=True)
    with zipfile.ZipFile(zpath, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
        for p in sorted(root.rglob("*")):
            if p.is_file():
                z.write(p, p.relative_to(work).as_posix())
    return zpath


def package_linux(cache, out, work):
    root = work / NAME
    root.mkdir()
    launcher = root / NAME
    launcher.write_text(LINUX_LAUNCHER)
    launcher.chmod(launcher.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)
    python("linux", cache, root / "python")
    app(root / "app")
    tpath = out / f"{NAME}-linux-x86_64.tar.gz"
    tpath.unlink(missing_ok=True)

    def owner(ti):
        ti.uid = ti.gid = 0
        ti.uname = ti.gname = ""
        return ti
    with tarfile.open(tpath, "w:gz", compresslevel=9) as t:
        t.add(root, NAME, filter=owner)
    return tpath


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--platform", choices=["linux", "windows", "both"], default="both")
    ap.add_argument("--out", type=Path, default=HERE / "dist")
    ap.add_argument("--cache", type=Path, default=br.DEFAULT_CACHE, help="download cache (shared with build_runtime.py)")
    args = ap.parse_args()
    if not (HERE / "runtime/windows/Duke12.exe").is_file():
        sys.exit("runtime/windows is missing: run ./build_runtime.py first")
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    cache = args.cache.resolve()
    cache.mkdir(parents=True, exist_ok=True)
    made = []
    for plat in (["linux", "windows"] if args.platform == "both" else [args.platform]):
        br.log(f"Packaging the {plat.capitalize()} GUI")
        with tempfile.TemporaryDirectory(prefix="duke12-gui-") as tmp:
            made.append((package_windows if plat == "windows" else package_linux)(cache, out, Path(tmp)))
    for p in made:
        print(f"    {p}  ({p.stat().st_size / 1e6:.1f} MB)")
    br.log("Done")


if __name__ == "__main__":
    main()
