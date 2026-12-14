#!/usr/bin/env python3
"""Build a Linux / Windows port of Duke Nukem 1+2 Remastered from YOUR OWN
dump of the Evercade "Duke Nukem Collection 1" cartridge.

This tool ships no game content. Everything copyrighted comes from the cartridge
image you provide and is checked against known hashes; the open-source runtime
comes prebuilt with this tool (runtime/, see build_runtime.py) or is downloaded
while building (Debian packages). The result is for your personal use; don't
redistribute it.

Targets:
  linux    qemu-arm + virgl package for x86_64 Linux
  windows  native Windows build: Duke12.exe (dynarmic recompiler + SDL), no WSL
  wsl      the older Windows package that runs the Linux build inside WSL2

Requirements: Python 3.8+ and internet access. The windows target needs nothing
else. The linux and wsl targets also need podman or docker.

    ./build_port.py "Duke Nukem Collection 1 (World).img" --target both
"""
import argparse
import hashlib
import os
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

import debfetch
import ext4read

HERE = Path(__file__).resolve().parent
ASSETS = HERE / "assets"
RUNTIME = HERE / "runtime" / "windows"  # prebuilt by build_runtime.py
WORK_PREFIX = "duke12-build-tmp-"  # temporary work folder, created next to the output folder

# Debian armhf packages whose libraries the game links against (copied as guest code).
# Fetched straight from deb.debian.org; gcc-12-base only provides libgcc-s1's copyright file.
NATIVE_GUEST_PKGS = "libc6 libfreetype6 libpng16-16 libogg0 zlib1g libgcc-s1 libbrotli1 gcc-12-base".split()
NATIVE_GUEST_LIBS = ("libc.so.6 libm.so.6 libdl.so.2 libpthread.so.0 libgcc_s.so.1 libz.so.1 libpng16.so.16 "
                     "libfreetype.so.6 libogg.so.0 libbrotlidec.so.1 libbrotlicommon.so.1").split()

# Files taken from the cartridge, with the SHA-256 of the known-good dump.
CART_FILES = {
    "uranium/RigelEngine": "cab2a246a89281e01663d66128e12c803c725eb0ceb78fb187f18bb01d30033a",
    "uranium/data.duke": "a88d956eb1ee548f261f15e63f43f4a9bdf4aa6b5a20f5196984189f40164171",
    "uranium/misc.duke": "d2f8c788773a99b99e356fccf818fc0ae8b6a0466bbfe4bd93f2d4c258d58746",
    "uranium/music.duke": "eb5afb0c2c20946fc3dd5e2dc9e5d6bddd010178f482abfb3c4e30595eeb1c4f",
    "lib/libtheoradec.so.1": "edc1a453e61fca837afadc281bac184c1b198892f38260aa745d2642610dd301",
    "gamecontrollerdb.txt": "6fbfb1a1cb6eb0d9b3268bed317d1130286f7a0e5b63dc04f0290197624acd0a",
}

# The game exits unless /etc/rootfs_version hashes to real Evercade firmware.
# Make that check (function at 0x114f50) return true: `mov r0, r4` -> `mov r0, #1`.
PATCHES = {
    "uranium/RigelEngine": {
        "offset": 0x105270,
        "old": bytes.fromhex("0400a0e1"),
        "new": bytes.fromhex("0100a0e3"),
        "result_sha256": "6b35e7347ad0c396daaadd1b6e43e36f1c36f25ef2ec313d194e9a4bc8c6f25f",
    },
}

ARMHF_PKGS = """libc6 libsdl2-2.0-0 libfreetype6 libpng16-16 libogg0 zlib1g libgcc-s1 libstdc++6
libgl1-mesa-dri libegl1 libegl-mesa0 libgles2 libgl1 libglx-mesa0 libpulse0 libasound2
libasound2-plugins libx11-6 libxext6 libxcursor1 libxi6 libxrandr2 libxss1 libxfixes3
libxkbcommon0 libudev1 libwayland-client0 libwayland-egl1 libwayland-cursor0 libdecor-0-0""".split()
AMD64_PKGS = "python3 virgl-server libgl1-mesa-dri libegl-mesa0 libegl1 procps".split()

RUNTIME_CONTAINERFILE = f"""\
FROM docker.io/library/debian:bookworm
RUN dpkg --add-architecture armhf && apt-get update -qq && \\
    DEBIAN_FRONTEND=noninteractive apt-get install -y -qq --no-install-recommends \\
      {' '.join(AMD64_PKGS)} {' '.join(p + ':armhf' for p in ARMHF_PKGS)} >/dev/null && \\
    apt-get clean && rm -rf /var/lib/apt/lists/* && \\
    useradd -m -u 1000 -s /bin/bash duke
COPY qemu-arm /usr/local/bin/qemu-arm
COPY etc/ /etc/
COPY opt/ /opt/
RUN chmod 755 /usr/local/bin/qemu-arm /opt/duke/*.sh /opt/duke/*.py && \\
    mkdir -p /opt/duke/duke12/home && chown -R duke:duke /opt/duke/duke12/home
"""


def log(msg):
    print(f"==> {msg}", flush=True)


def die(msg):
    print(f"error: {msg}", file=sys.stderr)
    sys.exit(1)


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def find_ext4_offset(image):
    """Byte offset of the cartridge's ext4 filesystem (MBR partition, or a bare ext4 image)."""
    with open(image, "rb") as f:
        head = f.read(2048)
        if len(head) >= 1082 and struct.unpack_from("<H", head, 1080)[0] == 0xEF53:
            return 0
        if head[510:512] == b"\x55\xaa":
            for i in range(4):
                entry = head[446 + 16 * i: 462 + 16 * i]
                ptype, start = entry[4], struct.unpack_from("<I", entry, 8)[0]
                if ptype == 0x83 and start:
                    f.seek(start * 512 + 1080)
                    if struct.unpack("<H", f.read(2))[0] == 0xEF53:
                        return start * 512
    die(f"{image}: no ext4 filesystem found (expected an Evercade cartridge dump)")


class Engine:
    def __init__(self, name):
        self.name = name

    def run(self, image, script, mounts=(), name=None, check=True):
        cmd = [self.name, "run", "--security-opt", "label=disable"]
        cmd += ["--name", name] if name else ["--rm"]
        for host, guest, mode in mounts:
            # --mount, not -v: Windows paths contain ':' (C:\...), which -v can't parse reliably.
            spec = f"type=bind,source={host},target={guest}"
            cmd += ["--mount", spec + (",readonly" if mode == "ro" else "")]
        cmd += [image, "bash", "-ec", script]
        return subprocess.run(cmd, check=check)

    def build(self, tag, context):
        subprocess.run([self.name, "build", "-q", "-t", tag, str(context)], check=True,
                       stdout=subprocess.DEVNULL)

    def export(self, tag, out_tar):
        cid = subprocess.run([self.name, "create", tag], check=True, capture_output=True,
                             text=True).stdout.strip()
        try:
            subprocess.run([self.name, "export", "-o", str(out_tar), cid], check=True)
        finally:
            subprocess.run([self.name, "rm", cid], stdout=subprocess.DEVNULL)

    def rmi(self, tag):
        subprocess.run([self.name, "rmi", "-f", tag], stdout=subprocess.DEVNULL,
                       stderr=subprocess.DEVNULL)


OWNER_FIX = ""


def owner_fix():
    # Rootful docker writes files as real root: hand them back to us. (Rootless podman/docker
    # already map container root to our user; chowning there would lock us out.)
    return OWNER_FIX


def find_engine(choice):
    global OWNER_FIX
    name = choice or next((e for e in ("podman", "docker") if shutil.which(e)), None)
    if not name or not shutil.which(name):
        die("the linux and wsl targets need podman or docker (the windows target doesn't)")
    if subprocess.run([name, "info"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode != 0:
        die(f"{name} is installed but not running (start Docker Desktop / 'podman machine start')")
    if name == "docker" and hasattr(os, "getuid"):
        info = subprocess.run(["docker", "info", "-f", "{{.SecurityOptions}}"],
                              capture_output=True, text=True).stdout
        if "rootless" not in info:
            OWNER_FIX = f"chown -R {os.getuid()}:{os.getgid()} /work"
    return Engine(name)


def extract_cart(image, work):
    offset = find_ext4_offset(image)
    log(f"Reading cartridge filesystem (ext4 at offset {offset:#x})")
    cart = work / "cart"
    with open(image, "rb") as f:
        try:
            fs = ext4read.Ext4(f, offset)
            for rel in CART_FILES:
                dest = cart / rel
                dest.parent.mkdir(parents=True, exist_ok=True)
                try:
                    fs.extract(rel, dest)
                except FileNotFoundError:
                    pass  # reported below
        except ext4read.Ext4Error as e:
            die(f"{image}: can't read the cartridge filesystem: {e}")
    log("Verifying game files")
    bad = []
    for rel, want in CART_FILES.items():
        p = cart / rel
        if not p.is_file():
            bad.append(f"{rel}: missing")
        elif sha256(p) != want:
            bad.append(f"{rel}: unexpected contents (different cartridge revision or bad dump?)")
    if bad:
        die("cartridge check failed:\n  " + "\n  ".join(bad))
    return cart


def apply_patches(game_dir):
    for rel, p in PATCHES.items():
        path = game_dir / rel
        data = bytearray(path.read_bytes())
        cur = bytes(data[p["offset"]:p["offset"] + len(p["old"])])
        if cur != p["old"]:
            die(f"{rel}: patch site doesn't match")
        data[p["offset"]:p["offset"] + len(p["new"])] = p["new"]
        path.write_bytes(data)
        if sha256(path) != p["result_sha256"]:
            die(f"{rel}: patched file has an unexpected hash")
    log("Patched platform check")


def build_shim(engine, work):
    log("Compiling controller/frame-cap shim (armhf)")
    (work / "src").mkdir(exist_ok=True)
    shutil.copy(ASSETS / "src/padshim.c", work / "src/padshim.c")
    engine.run("docker.io/library/debian:bookworm", f"""
dpkg --add-architecture armhf && apt-get update -qq
DEBIAN_FRONTEND=noninteractive apt-get install -y -qq --no-install-recommends \
  gcc-arm-linux-gnueabihf libc6-dev:armhf libsdl2-dev:armhf >/dev/null 2>&1
arm-linux-gnueabihf-gcc -O2 -Wall -shared -fPIC -o /work/libpadshim.so /work/src/padshim.c \
  -I/usr/include/SDL2 -D_REENTRANT -ldl -lpthread
{owner_fix()}""", mounts=[(work, "/work", "rw")])
    return work / "libpadshim.so"


def fetch_qemu(engine, work):
    log("Fetching qemu-arm (Debian trixie, static)")
    engine.run("docker.io/library/debian:trixie", f"""
apt-get update -qq
DEBIAN_FRONTEND=noninteractive apt-get install -y -qq --no-install-recommends qemu-user >/dev/null 2>&1
cp -L /usr/bin/qemu-arm /work/qemu-arm
{owner_fix()}""", mounts=[(work, "/work", "rw")])
    return work / "qemu-arm"


def stage_runtime(work, cart, shim, qemu):
    stage = work / "stage"
    duke = stage / "opt/duke"
    game = duke / "duke12"
    (game / "uranium").mkdir(parents=True)
    (game / "lib").mkdir(parents=True)
    for rel in CART_FILES:
        shutil.copy(cart / rel, game / rel)
    apply_patches(game)
    shutil.copy(shim, game / "lib/libpadshim.so")
    shutil.copy(qemu, stage / "qemu-arm")
    for f in ("duke12-wsl.sh", "padrelay.py"):
        shutil.copy(ASSETS / "wsl" / f, duke / f)
    (stage / "etc").mkdir()
    shutil.copy(ASSETS / "wsl/wsl.conf", stage / "etc/wsl.conf")
    # Select the Evercade VS profile (1080p assets).
    (stage / "etc/rootfs_version").write_text("Evercade VS\n")
    (stage / "Containerfile").write_text(RUNTIME_CONTAINERFILE)
    return stage


def build_rootfs(engine, work, stage):
    log("Building runtime (Debian bookworm amd64+armhf; downloads ~300 MB)")
    tag = "localhost/duke12-port-runtime"
    engine.build(tag, stage)
    tar = work / "rootfs.tar"
    try:
        engine.export(tag, tar)
    finally:
        engine.rmi(tag)
    return tar


def check_runtime():
    need = ["Duke12.exe", "SDL2.dll", "SDL3.dll", "guest/libSDL2-2.0.so.0", "guest/libcairo.so.2"]
    missing = [n for n in need if not (RUNTIME / n).is_file()]
    if missing:
        die(f"the prebuilt Windows runtime is incomplete ({', '.join(missing)} missing from {RUNTIME}); "
            "run build_runtime.py to compile it")


def fetch_guest_libs(work):
    """The game's ARM dependencies, straight from Debian bookworm armhf packages."""
    log("Downloading Debian armhf libraries for the ARM side (about 3.5 MB)")
    try:
        pkgs = debfetch.resolve("bookworm", "armhf", NATIVE_GUEST_PKGS)
        tree = debfetch.Tree()
        for name in NATIVE_GUEST_PKGS:
            print(f"    {name} {pkgs[name]['version']}", flush=True)
            tree.add(debfetch.download(pkgs[name]))
    except (OSError, ValueError) as e:
        die(f"couldn't get the Debian packages: {e}")
    guest = work / "guest"
    lib = guest / "lib/arm-linux-gnueabihf"
    lib.mkdir(parents=True)
    lic = guest / "licenses"
    lic.mkdir()
    try:
        (guest / "lib/ld-linux-armhf.so.3").write_bytes(tree.read("lib/ld-linux-armhf.so.3"))
        for name in NATIVE_GUEST_LIBS:
            (lib / name).write_bytes(tree.read(f"lib/arm-linux-gnueabihf/{name}") if tree.exists(
                f"lib/arm-linux-gnueabihf/{name}") else tree.read(f"usr/lib/arm-linux-gnueabihf/{name}"))
        for name in NATIVE_GUEST_PKGS:
            if name != "gcc-12-base":
                (lic / f"debian-{name}.txt").write_bytes(tree.read(f"usr/share/doc/{name}/copyright"))
    except (OSError, FileNotFoundError) as e:
        die(f"unexpected Debian package contents: {e}")
    return guest


def make_windows_native(cart, guest, out):
    log(f"Writing native Windows port to {out}")
    root = out / "rootfs"
    (root / "uranium").mkdir(parents=True)
    (root / "etc").mkdir()
    shutil.copytree(guest / "lib", root / "lib")
    for f in (RUNTIME / "guest").iterdir():
        shutil.copy(f, root / "lib/arm-linux-gnueabihf" / f.name)
    for rel in CART_FILES:
        dst = root / "lib/arm-linux-gnueabihf" / Path(rel).name if rel.startswith("lib/") else root / rel
        shutil.copy(cart / rel, dst)
    apply_patches(root)
    # Select the Evercade VS profile (1080p assets).
    (root / "etc/rootfs_version").write_text("Evercade VS\n")
    for f in ("Duke12.exe", "SDL2.dll", "SDL3.dll"):
        shutil.copy(RUNTIME / f, out / f)
    shutil.copytree(RUNTIME / "licenses", out / "licenses")
    shutil.copytree(guest / "licenses", out / "licenses", dirs_exist_ok=True)
    data = (ASSETS / "windows/README.txt").read_bytes().replace(b"\r\n", b"\n").replace(b"\n", b"\r\n")
    (out / "README.txt").write_bytes(data)


def make_linux(rootfs_tar, out):
    log(f"Writing Linux port to {out}")
    dest = out / "rootfs"
    dest.mkdir(parents=True)
    subprocess.run(["tar", "-xf", str(rootfs_tar), "-C", str(dest), "--no-same-owner",
                    "--exclude=dev/*"], check=True)
    for f in ("duke12.sh", "padbridge.py"):
        shutil.copy(ASSETS / "linux" / f, out / f)
        (out / f).chmod(0o755)


def make_wsl(rootfs_tar, out):
    log(f"Writing Windows (WSL2) package to {out}")
    out.mkdir(parents=True)
    shutil.copy(rootfs_tar, out / "duke12-wsl.tar")
    for f in (ASSETS / "windows-wsl").iterdir():
        data = f.read_bytes()
        if f.suffix in (".cmd", ".txt"):
            data = data.replace(b"\r\n", b"\n").replace(b"\n", b"\r\n")
        (out / f.name).write_bytes(data)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("image", type=Path, help="your dump of the Duke Nukem Collection 1 cartridge (.img/.iso)")
    ap.add_argument("--target", default="linux",
                    help="linux, windows, wsl, or several separated by commas; "
                         "both = linux,windows; all = linux,windows,wsl (default: linux)")
    ap.add_argument("--out", type=Path, default=Path("duke12-port"), help="output folder (default: ./duke12-port)")
    ap.add_argument("--engine", choices=["podman", "docker"], help="container engine for the linux/wsl targets (default: autodetect)")
    ap.add_argument("--keep-work", action="store_true", help="keep the temporary work folder")
    args = ap.parse_args()

    image = args.image.resolve()
    if not image.is_file():
        die(f"{image}: not found")
    out = args.out.resolve()
    if out.exists() and any(out.iterdir()):
        die(f"{out} already exists and isn't empty")
    targets = set()
    for t in args.target.split(","):
        t = t.strip()
        expand = {"both": {"linux", "windows"}, "all": {"linux", "windows", "wsl"}}.get(t, {t})
        if not expand <= {"linux", "windows", "wsl"}:
            die(f"unknown target '{t}' (use linux, windows, wsl, both or all)")
        targets |= expand
    if "linux" in targets and os.name == "nt":
        die("the Linux target has to be built on Linux (its files need Linux permissions and symlinks)")
    if "windows" in targets:
        check_runtime()
    engine = None
    if targets & {"linux", "wsl"}:
        engine = find_engine(args.engine)

    work = Path(tempfile.mkdtemp(prefix=WORK_PREFIX, dir=out.parent if out.parent.exists() else None))
    # Let a GUI or `kill` cancel cleanly: SIGTERM unwinds through the finally below.
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(143))
    try:
        cart = extract_cart(image, work)
        out.mkdir(parents=True, exist_ok=True)
        if targets & {"linux", "wsl"}:
            shim = build_shim(engine, work)
            qemu = fetch_qemu(engine, work)
            stage = stage_runtime(work, cart, shim, qemu)
            rootfs = build_rootfs(engine, work, stage)
            if "linux" in targets:
                make_linux(rootfs, out / "linux")
            if "wsl" in targets:
                make_wsl(rootfs, out / "windows-wsl")
        if "windows" in targets:
            guest = fetch_guest_libs(work)
            make_windows_native(cart, guest, out / "windows")
    finally:
        if args.keep_work:
            log(f"Work folder kept: {work}")
        else:
            shutil.rmtree(work, ignore_errors=True)
    log("Done. This build contains game data from your cartridge: keep it to yourself.")
    if "linux" in targets:
        print(f"    Linux:   {out / 'linux' / 'duke12.sh'}")
    if "windows" in targets:
        print(f"    Windows: copy {out / 'windows'} to the PC and run Duke12.exe")
    if "wsl" in targets:
        print(f"    WSL:     copy {out / 'windows-wsl'} to the PC, run Install.cmd, then Duke12.cmd")


if __name__ == "__main__":
    main()
