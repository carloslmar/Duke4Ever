"""Download Debian packages and read files out of them, in pure Python (no apt, no containers).

Packages are resolved from Debian's index files (the suite plus its -updates and -security
suites, fetched over HTTPS); the newest version wins, and every .deb is checked against the SHA-256 in the index.
"""
import hashlib
import io
import lzma
import posixpath
import re
import tarfile
import time
from functools import cmp_to_key
import urllib.request

MIRROR = "https://deb.debian.org/debian"
SECURITY = "https://deb.debian.org/debian-security"
USER_AGENT = "duke12-port-builder"


def fetch(url, tries=4):
    last = None
    for attempt in range(tries):
        try:
            req = urllib.request.Request(url, headers={"User-Agent": USER_AGENT})
            with urllib.request.urlopen(req, timeout=60) as r:
                return r.read()
        except OSError as e:  # URLError, timeouts, resets
            last = e
            time.sleep(2 * (attempt + 1))
    raise OSError(f"download failed: {url}: {last}")


# ---- Debian version ordering (dpkg's algorithm) ----
def _order(c):
    if c == "~":
        return -1
    if c.isdigit():
        return 0
    if c.isalpha():
        return ord(c)
    return ord(c) + 256


def _cmp_part(a, b):
    while a or b:
        na = re.match(r"[^\d]*", a).group()
        nb = re.match(r"[^\d]*", b).group()
        for i in range(max(len(na), len(nb))):
            ca = _order(na[i]) if i < len(na) else 0
            cb = _order(nb[i]) if i < len(nb) else 0
            if ca != cb:
                return ca - cb
        a, b = a[len(na):], b[len(nb):]
        da = re.match(r"\d*", a).group()
        db = re.match(r"\d*", b).group()
        if int(da or 0) != int(db or 0):
            return int(da or 0) - int(db or 0)
        a, b = a[len(da):], b[len(db):]
    return 0


def compare_versions(a, b):
    def split(v):
        epoch, _, rest = v.partition(":") if ":" in v else ("0", "", v)
        upstream, _, rev = rest.rpartition("-") if "-" in rest else (rest, "", "0")
        return int(epoch), upstream, rev
    ea, ua, ra = split(a)
    eb, ub, rb = split(b)
    return (ea > eb) - (ea < eb) or _cmp_part(ua, ub) or _cmp_part(ra, rb)


def _index(base, dist, arch, wanted):
    data = lzma.decompress(fetch(f"{base}/dists/{dist}/main/binary-{arch}/Packages.xz"))
    found = {}
    for para in data.decode("utf-8", "replace").split("\n\n"):
        fields = dict(re.findall(r"^([\w-]+): (.*)$", para, re.M))
        name = fields.get("Package")
        if name in wanted:
            found.setdefault(name, []).append(
                {"version": fields["Version"], "url": f"{base}/{fields['Filename']}", "sha256": fields["SHA256"]})
    return found


def resolve(suite, arch, packages):
    wanted = set(packages)
    cands = {}
    for base, dist in ((MIRROR, suite), (MIRROR, f"{suite}-updates"), (SECURITY, f"{suite}-security")):
        try:
            idx = _index(base, dist, arch, wanted)
        except OSError:
            if dist == suite:
                raise
            continue  # updates/security are optional extras
        for name, entries in idx.items():
            cands.setdefault(name, []).extend(entries)
    missing = wanted - cands.keys()
    if missing:
        raise OSError(f"not in Debian {suite}/{arch}: {', '.join(sorted(missing))}")
    return {n: max(e, key=cmp_to_key(lambda x, y: compare_versions(x["version"], y["version"]))) for n, e in cands.items()}


def download(pkg):
    data = fetch(pkg["url"])
    if hashlib.sha256(data).hexdigest() != pkg["sha256"]:
        raise OSError(f"{pkg['url']}: checksum mismatch")
    return data


def deb_members(deb):
    """{path: TarInfo-with-data} of a .deb's data.tar (paths without the leading './')."""
    if deb[:8] != b"!<arch>\n":
        raise ValueError("not a .deb")
    pos = 8
    while pos + 60 <= len(deb):
        name = deb[pos:pos + 16].decode().strip().rstrip("/")
        size = int(deb[pos + 48:pos + 58].decode().strip())
        body = deb[pos + 60:pos + 60 + size]
        pos += 60 + size + (size & 1)
        if name.startswith("data.tar"):
            out = {}
            with tarfile.open(fileobj=io.BytesIO(body), mode="r:*") as tf:
                for m in tf.getmembers():
                    path = posixpath.normpath(m.name.lstrip("./")) if m.name not in (".", "./") else ""
                    data = tf.extractfile(m).read() if m.isfile() else None
                    out[path] = (m, data)
            return out
    raise ValueError("no data.tar in .deb")


class Tree:
    """Merged file tree of several .debs, with symlinks resolved like an installed system
    (bookworm keeps /lib as a real directory, so no usrmerge aliasing is needed)."""

    def __init__(self):
        self.files = {}

    def add(self, deb):
        self.files.update(deb_members(deb))

    def read(self, path, depth=0):
        path = posixpath.normpath(path.lstrip("/"))
        if depth > 20:
            raise OSError(f"symlink loop at {path}")
        # resolve symlinked parent directories too
        parts = path.split("/")
        for i in range(1, len(parts)):
            head = "/".join(parts[:i])
            m = self.files.get(head)
            if m and m[0].issym():
                target = posixpath.join(posixpath.dirname(head), m[0].linkname)
                return self.read(posixpath.join(target, *parts[i:]), depth + 1)
        m = self.files.get(path)
        if m is None:
            raise FileNotFoundError(path)
        info, data = m
        if info.issym():
            target = info.linkname if info.linkname.startswith("/") else posixpath.join(
                posixpath.dirname(path), info.linkname)
            return self.read(target, depth + 1)
        if data is None:
            raise OSError(f"{path} isn't a file")
        return data

    def exists(self, path):
        try:
            self.read(path)
            return True
        except (OSError, FileNotFoundError):
            return False
