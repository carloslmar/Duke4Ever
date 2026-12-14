#!/usr/bin/env python3
"""Maintainer tool: compile the open-source native Windows runtime into runtime/windows/.

    ./build_runtime.py

build_port.py --target windows uses these prebuilt files, so people building their
port need no compiler at all. No containers here either: everything is downloaded
(pinned and checksummed) into a cache folder and compiled with llvm-mingw's clang,
which builds both the Windows exe and the ARM Linux stubs:

  llvm-mingw        clang + lld + mingw-w64 (host exe; ARM stubs via --target=arm-linux-gnueabihf)
  sdl2-compat       SDL2.dll / SDL3.dll, SDL2 headers and import library
  Boost             headers only (dynarmic)
  Debian bookworm   armhf sysroot for the ARM stubs (libc6-dev, libsdl2-dev, ...; via debfetch.py)
  dynarmic          git clone at a pinned commit

Requirements: Linux (x86_64 or aarch64) or macOS, Python 3.8+, git, cmake 3.20+, ninja,
internet access. About 1 GB of downloads and unpacked toolchain in the cache on first run
(~/.cache/duke12-runtime, or --cache), then nothing.

Output (contains no game content, safe to ship with the builder):
  runtime/windows/Duke12.exe, SDL2.dll, SDL3.dll   host side (dynarmic + SDL)
  runtime/windows/guest/libSDL2-2.0.so.0           ARM SDL2 stub (svc thunks to the host)
  runtime/windows/guest/libcairo.so.2              ARM no-op cairo for libtheoradec
  runtime/windows/licenses/                        license texts of the above
  runtime/windows/BUILDINFO.txt                    what it was built from
"""
import argparse
import hashlib
import os
import platform
import shutil
import subprocess
import sys
import tarfile
import tempfile
import time
import urllib.request
import zipfile
from pathlib import Path

import debfetch

HERE = Path(__file__).resolve().parent
NATIVE = HERE / "native"
OUT = HERE / "runtime" / "windows"

# ARM -> x86-64 recompiler used by the native runtime (0BSD licence).
DYNARMIC_REPO = "https://github.com/azahar-emu/dynarmic.git"
DYNARMIC_COMMIT = "a46601580d5512d324104f985b5f0209dc980ddc"

LLVM_MINGW_VER = "20261202"
LLVM_MINGW = {  # host platform -> (archive, sha256)
    ("Linux", "x86_64"): (f"llvm-mingw-{LLVM_MINGW_VER}-ucrt-ubuntu-22.04-x86_64.tar.xz",
                          "a6e2251b0e80035795726afe6b8f5be7c095826ff28434188ce18c4b82f0802b"),
    ("Linux", "aarch64"): (f"llvm-mingw-{LLVM_MINGW_VER}-ucrt-ubuntu-22.04-aarch64.tar.xz", None),
    ("Darwin", "x86_64"): (f"llvm-mingw-{LLVM_MINGW_VER}-ucrt-macos-universal.tar.xz", None),
    ("Darwin", "arm64"): (f"llvm-mingw-{LLVM_MINGW_VER}-ucrt-macos-universal.tar.xz", None),
}
SDL2COMPAT_VER = "2.32.76"
SDL2COMPAT = (f"https://github.com/libsdl-org/sdl2-compat/releases/download/release-{SDL2COMPAT_VER}/"
              f"sdl2-compat-devel-{SDL2COMPAT_VER}-VC.zip",
              "2c9123d394d6a1bdfd1724ec97d16e2305458a5850c2d959ebba8289a78789f4")
BOOST_VER = "1.86.0"
BOOST = (f"https://archives.boost.io/release/{BOOST_VER}/source/boost_{BOOST_VER.replace('.', '_')}.tar.bz2",
         "1bed88e40401b2cb7a1f76d4bab499e352fa4d0c5f31c0dbae64e24d34d7513b")
# Debian bookworm armhf packages that make up the sysroot the ARM stubs compile against.
GUEST_SYSROOT_PKGS = "libc6 libc6-dev linux-libc-dev libgcc-12-dev libgcc-s1 libsdl2-dev".split()

PRELUDE_HEADERS = ("algorithm array bit cstddef cstdint cstdlib cstring functional limits map memory "
                   "optional set string string_view tuple type_traits unordered_map utility vector").split()

GUEST_CFLAGS = ["--target=arm-linux-gnueabihf", "-march=armv7-a", "-mfpu=vfpv3-d16", "-mfloat-abi=hard",
                "-marm", "-fuse-ld=lld", "-O2", "-shared", "-fPIC"]


def log(msg):
    print(f"==> {msg}", flush=True)


def run(cmd, quiet=False):
    """Run cmd; with quiet, show its output only if it fails."""
    cmd = [str(c) for c in cmd]
    if not quiet:
        subprocess.run(cmd, check=True)
        return
    r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace")
    if r.returncode:
        print(r.stdout[-20000:], file=sys.stderr)
        sys.exit(f"failed ({r.returncode}): {' '.join(cmd[:3])} ...")


def download(url, sha256, cache):
    """Fetch url into the cache once; verify its SHA-256 (when pinned) every time."""
    dest = cache / url.rsplit("/", 1)[1]
    if not dest.is_file():
        print(f"    downloading {url}", flush=True)
        part = dest.with_name(dest.name + ".part")
        for attempt in range(4):
            try:
                req = urllib.request.Request(url, headers={"User-Agent": debfetch.USER_AGENT})
                with urllib.request.urlopen(req, timeout=60) as r, open(part, "wb") as f:
                    shutil.copyfileobj(r, f, 1 << 20)
                break
            except OSError as e:
                if attempt == 3:
                    sys.exit(f"download failed: {url}: {e}")
                time.sleep(2 * (attempt + 1))
        part.replace(dest)
    h = hashlib.sha256()
    with open(dest, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    if sha256 and h.hexdigest() != sha256:
        dest.unlink()
        sys.exit(f"{url}: checksum mismatch (got {h.hexdigest()}); deleted, run again")
    return dest, h.hexdigest()


def unpack(archive, dest, members=None):
    """Unpack once into dest (a marker file makes interrupted unpacks start over)."""
    done = dest / ".unpacked"
    if done.is_file():
        return dest
    shutil.rmtree(dest, ignore_errors=True)
    dest.mkdir(parents=True)
    print(f"    unpacking {archive.name}", flush=True)
    if archive.suffix == ".zip":
        with zipfile.ZipFile(archive) as z:
            z.extractall(dest)
    else:
        with tarfile.open(archive) as t:
            sel = [m for m in t.getmembers() if members is None or members(m.name)]
            if hasattr(tarfile, "data_filter"):
                t.extractall(dest, sel, filter="tar")
            else:
                t.extractall(dest, sel)
    done.touch()
    return dest


def only_child(d):
    kids = [p for p in d.iterdir() if p.is_dir()]
    if len(kids) != 1:
        sys.exit(f"unexpected layout in {d}")
    return kids[0]


def guest_sysroot(cache):
    """Debian bookworm armhf headers and link libraries, unpacked from the .debs."""
    pkgs = debfetch.resolve("bookworm", "armhf", GUEST_SYSROOT_PKGS)
    key = hashlib.sha256(" ".join(f"{n}={pkgs[n]['version']}" for n in sorted(pkgs)).encode()).hexdigest()[:12]
    root = cache / f"sysroot-armhf-{key}"
    if not (root / ".unpacked").is_file():
        shutil.rmtree(root, ignore_errors=True)
        root.mkdir(parents=True)
        for name in GUEST_SYSROOT_PKGS:
            print(f"    {name} {pkgs[name]['version']}", flush=True)
            for path, (info, data) in debfetch.deb_members(debfetch.download(pkgs[name])).items():
                if not path:
                    continue
                p = root / path
                if info.isdir():
                    p.mkdir(parents=True, exist_ok=True)
                    continue
                p.parent.mkdir(parents=True, exist_ok=True)
                if p.is_symlink() or p.exists():
                    p.unlink()
                if info.issym():
                    target = info.linkname
                    if target.startswith("/"):  # keep it inside the sysroot
                        target = os.path.relpath(root / target.lstrip("/"), p.parent)
                    p.symlink_to(target)
                elif data is not None:
                    p.write_bytes(data)
        (root / ".unpacked").touch()
    return root, pkgs


def fetch_dynarmic(cache):
    d = cache / f"dynarmic-{DYNARMIC_COMMIT[:12]}"
    if (d / ".fetched").is_file():
        return d
    shutil.rmtree(d, ignore_errors=True)
    print(f"    cloning {DYNARMIC_REPO} @ {DYNARMIC_COMMIT[:12]}", flush=True)
    run(["git", "init", "-q", d])
    run(["git", "-C", d, "remote", "add", "origin", DYNARMIC_REPO])
    run(["git", "-C", d, "fetch", "-q", "--depth", "1", "origin", DYNARMIC_COMMIT])
    run(["git", "-C", d, "checkout", "-q", "FETCH_HEAD"])
    run(["git", "-C", d, "submodule", "-q", "update", "--init", "--recursive", "--depth", "1"])
    (d / ".fetched").touch()
    return d


def native_digest():
    h = hashlib.sha256()
    for p in sorted(NATIVE.rglob("*")):
        if p.is_file() and "__pycache__" not in p.parts:
            h.update(str(p.relative_to(NATIVE)).encode() + b"\0" + p.read_bytes())
    return h.hexdigest()


def write_cmake_packages(d, sdl, boost):
    """Minimal package configs: the SDL2 one shipped in the VC zip is MSVC-only, and Boost
    from a source tarball has none (CMake 3.30+ no longer ships FindBoost)."""
    def cm(p):
        return p.as_posix()
    (d / "SDL2").mkdir(parents=True)
    (d / "SDL2/SDL2Config.cmake").write_text(f"""\
if(NOT TARGET SDL2::SDL2)
  add_library(SDL2::SDL2 SHARED IMPORTED)
  set_target_properties(SDL2::SDL2 PROPERTIES
    IMPORTED_IMPLIB "{cm(sdl / 'lib/x64/SDL2.lib')}"
    IMPORTED_LOCATION "{cm(sdl / 'lib/x64/SDL2.dll')}"
    INTERFACE_INCLUDE_DIRECTORIES "{cm(sdl / 'include')}")
endif()
set(SDL2_FOUND TRUE)
""")
    (d / "SDL2/SDL2ConfigVersion.cmake").write_text(
        f'set(PACKAGE_VERSION "{SDL2COMPAT_VER}")\nset(PACKAGE_VERSION_COMPATIBLE TRUE)\n')
    (d / "Boost").mkdir(parents=True)
    (d / "Boost/BoostConfig.cmake").write_text(f"""\
if(NOT TARGET Boost::boost)
  add_library(Boost::boost INTERFACE IMPORTED)
  set_target_properties(Boost::boost PROPERTIES INTERFACE_INCLUDE_DIRECTORIES "{cm(boost)}")
  add_library(Boost::headers ALIAS Boost::boost)
endif()
set(Boost_FOUND TRUE)
set(Boost_INCLUDE_DIRS "{cm(boost)}")
""")
    (d / "Boost/BoostConfigVersion.cmake").write_text(
        f'set(PACKAGE_VERSION "{BOOST_VER}")\nset(PACKAGE_VERSION_COMPATIBLE TRUE)\n')


DEFAULT_CACHE = Path(os.environ.get("XDG_CACHE_HOME") or Path.home() / ".cache") / "duke12-runtime"


def toolchain(cache):
    """llvm-mingw for this host: (root folder, archive, archive sha256)."""
    host = (platform.system(), platform.machine())
    if host not in LLVM_MINGW:
        sys.exit(f"no llvm-mingw toolchain for {host[0]} {host[1]}; use Linux x86_64/aarch64 or macOS")
    name, sha = LLVM_MINGW[host]
    arc, got = download(f"https://github.com/mstorsjo/llvm-mingw/releases/download/{LLVM_MINGW_VER}/{name}",
                        sha, cache)
    return only_child(unpack(arc, cache / name.split(".tar")[0])), arc, got


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--cache", type=Path, default=DEFAULT_CACHE,
                    help="download/toolchain cache (default: ~/.cache/duke12-runtime)")
    args = ap.parse_args()
    for tool in ("git", "cmake", "ninja"):
        if not shutil.which(tool):
            sys.exit(f"{tool} is required (install it with your package manager)")
    cache = args.cache.resolve()
    cache.mkdir(parents=True, exist_ok=True)

    log("Getting the toolchain and libraries (cached after the first run)")
    tc, tc_arc, tc_sha = toolchain(cache)
    sdl_arc, _ = download(*SDL2COMPAT, cache)
    sdl = only_child(unpack(sdl_arc, cache / f"sdl2-compat-{SDL2COMPAT_VER}"))
    boost_arc, _ = download(*BOOST, cache)
    boost = only_child(unpack(boost_arc, cache / f"boost-{BOOST_VER}", lambda n: n.split("/")[1:2] == ["boost"]))
    sysroot, debs = guest_sysroot(cache)
    dynarmic = fetch_dynarmic(cache)

    bin_ = tc / "bin"
    clang = bin_ / "clang"
    with tempfile.TemporaryDirectory(prefix="duke12-runtime-") as tmp:
        work = Path(tmp)
        out = work / "out"
        (out / "guest").mkdir(parents=True)
        (out / "licenses").mkdir()
        gen = work / "gen"
        run([sys.executable, NATIVE / "tools/gen_thunks.py", NATIVE / "tools/sdl_thunks.txt",
             sdl / "include/SDL_opengles2_gl2.h", gen])

        log("Compiling Duke12.exe (llvm-mingw + dynarmic)")
        pkgs = work / "cmake"
        write_cmake_packages(pkgs, sdl, boost)
        build = work / "build"
        # dynarmic (and its bundled fmt) count on standard headers arriving transitively,
        # which current libc++ no longer does.
        prelude = work / "std_prelude.h"
        prelude.write_text("".join(f"#include <{h}>\n" for h in PRELUDE_HEADERS))
        run(["cmake", "-S", NATIVE / "host", "-B", build, "-G", "Ninja", "-Wno-dev",
             "-DCMAKE_BUILD_TYPE=Release", "-DDUKE_GUI=ON", "-DCMAKE_SYSTEM_NAME=Windows",
             "-DCMAKE_SYSTEM_PROCESSOR=x86_64", "-DCMAKE_POLICY_VERSION_MINIMUM=3.5",
             f"-DCMAKE_CXX_FLAGS=-include {prelude.as_posix()}",
             f"-DCMAKE_C_COMPILER={bin_ / 'x86_64-w64-mingw32-clang'}",
             f"-DCMAKE_CXX_COMPILER={bin_ / 'x86_64-w64-mingw32-clang++'}",
             f"-DCMAKE_RC_COMPILER={bin_ / 'x86_64-w64-mingw32-windres'}",
             f"-DSDL2_DIR={pkgs / 'SDL2'}", f"-DBoost_DIR={pkgs / 'Boost'}",
             f"-DDYNARMIC_DIR={dynarmic}", f"-DDUKE_GEN_DIR={gen}"], quiet=True)
        run(["ninja", "-C", build, "duke12"], quiet=True)
        run([bin_ / "llvm-strip", "-o", out / "Duke12.exe", build / "duke12.exe"])
        for dll in ("SDL2.dll", "SDL3.dll"):
            shutil.copy(sdl / "lib/x64" / dll, out / dll)

        log("Compiling the ARM stubs (clang, Debian bookworm armhf sysroot)")
        guest = NATIVE / "guest"
        run([clang, *GUEST_CFLAGS, f"--sysroot={sysroot}", "-Wall", "-D_REENTRANT", "-Wl,--no-undefined",
             "-Wl,-soname,libSDL2-2.0.so.0", "-o", out / "guest/libSDL2-2.0.so.0",
             guest / "sdlstub.c", gen / "guest_thunks.S", gen / "guest_gl_names.c", "-lpthread"])
        run([clang, *GUEST_CFLAGS, f"--sysroot={sysroot}", "-Wl,-soname,libcairo.so.2",
             "-o", out / "guest/libcairo.so.2", guest / "cairostub.c"])
        for f in out.glob("guest/*"):
            run([bin_ / "llvm-strip", "--strip-unneeded", f])

        shutil.copy(dynarmic / "LICENSE.txt", out / "licenses/dynarmic.txt")
        shutil.copy(sdl / "LICENSE.txt", out / "licenses/SDL.txt")
        shutil.copy(tc / "LICENSE.TXT", out / "licenses/llvm-mingw.txt")  # libc++, mingw-w64, winpthreads
        info = ["Prebuilt native Windows runtime for the Duke12 port builder. No game content.", "",
                f"native/ sources sha256: {native_digest()}",
                f"dynarmic: {DYNARMIC_REPO} @ {DYNARMIC_COMMIT}",
                f"toolchain: llvm-mingw {LLVM_MINGW_VER} ({tc_arc.name} sha256 {tc_sha})",
                f"SDL: sdl2-compat {SDL2COMPAT_VER} (SDL2.dll, SDL3.dll from {SDL2COMPAT[0].rsplit('/', 1)[1]})",
                f"Boost headers: {BOOST_VER}", "",
                "Debian bookworm armhf sysroot (ARM stubs):",
                *(f"  {n} {debs[n]['version']}" for n in GUEST_SYSROOT_PKGS), ""]
        (out / "BUILDINFO.txt").write_text("\n".join(info))
        if OUT.exists():
            shutil.rmtree(OUT)
        OUT.parent.mkdir(exist_ok=True)
        shutil.copytree(out, OUT)
    log(f"Done: {OUT}")


if __name__ == "__main__":
    main()
