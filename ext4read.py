"""Read-only ext2/3/4 reader: enough to copy regular files out of a cartridge image.

Pure Python, no mounting, no debugfs, no containers. Like debugfs, it doesn't replay
the journal (cartridges are written once and the files are checked by hash anyway).
"""
import os
import struct

EXTENTS_FL = 0x80000
INLINE_DATA_FL = 0x10000000
INCOMPAT_64BIT = 0x80
S_IFMT, S_IFDIR, S_IFREG = 0o170000, 0o040000, 0o100000


class Ext4Error(Exception):
    pass


class Ext4:
    def __init__(self, f, offset=0):
        self.f = f
        self.base = offset
        sb = self._read(1024, 1024)
        if struct.unpack_from("<H", sb, 56)[0] != 0xEF53:
            raise Ext4Error("no ext2/3/4 superblock")
        self.block_size = 1024 << struct.unpack_from("<I", sb, 24)[0]
        self.first_data_block = struct.unpack_from("<I", sb, 20)[0]
        self.inodes_per_group = struct.unpack_from("<I", sb, 40)[0]
        rev = struct.unpack_from("<I", sb, 76)[0]
        self.inode_size = struct.unpack_from("<H", sb, 88)[0] if rev >= 1 else 128
        incompat = struct.unpack_from("<I", sb, 96)[0]
        self.desc_size = 32
        if incompat & INCOMPAT_64BIT:
            self.desc_size = struct.unpack_from("<H", sb, 254)[0] or 64
        self._itable = {}

    def _read(self, pos, size):
        self.f.seek(self.base + pos)
        data = self.f.read(size)
        if len(data) != size:
            raise Ext4Error("image is truncated")
        return data

    def _block(self, n, count=1):
        return self._read(n * self.block_size, count * self.block_size)

    def _inode_table(self, group):
        if group not in self._itable:
            pos = (self.first_data_block + 1) * self.block_size + group * self.desc_size
            d = self._read(pos, self.desc_size)
            lo = struct.unpack_from("<I", d, 8)[0]
            hi = struct.unpack_from("<I", d, 0x28)[0] if self.desc_size >= 64 else 0
            self._itable[group] = lo | hi << 32
        return self._itable[group]

    def inode(self, ino):
        group, index = divmod(ino - 1, self.inodes_per_group)
        raw = self._read(self._inode_table(group) * self.block_size + index * self.inode_size, 128)
        mode = struct.unpack_from("<H", raw, 0)[0]
        size = struct.unpack_from("<I", raw, 4)[0] | struct.unpack_from("<I", raw, 108)[0] << 32
        flags = struct.unpack_from("<I", raw, 32)[0]
        return {"mode": mode, "size": size, "flags": flags, "iblock": raw[40:100]}

    # ---- block mapping: yields (logical block, physical block or None for a hole, count) ----
    def _extents(self, node):
        magic, entries, _max, depth = struct.unpack_from("<HHHH", node, 0)
        if magic != 0xF30A:
            raise Ext4Error("bad extent header")
        for i in range(entries):
            e = node[12 + 12 * i: 24 + 12 * i]
            if depth == 0:
                lblk, length, hi, lo = struct.unpack("<IHHI", e)
                uninit = length > 32768
                if uninit:
                    length -= 32768
                yield lblk, None if uninit else (lo | hi << 32), length
            else:
                _lblk, lo, hi = struct.unpack_from("<IIH", e)
                yield from self._extents(self._block(lo | hi << 32))

    def _blockmap(self, iblock):
        ptrs = self.block_size // 4
        ids = struct.unpack("<15I", iblock)

        def walk(blk, level, lblk):
            if level == 0:
                yield lblk, blk or None, 1
                return
            span = ptrs ** (level - 1)
            if not blk:
                yield lblk, None, ptrs * span
                return
            for i, b in enumerate(struct.unpack(f"<{ptrs}I", self._block(blk))):
                yield from walk(b, level - 1, lblk + i * span)

        for i in range(12):
            yield i, ids[i] or None, 1
        start = 12
        for level, blk in ((1, ids[12]), (2, ids[13]), (3, ids[14])):
            yield from walk(blk, level, start)
            start += ptrs ** level

    def _runs(self, ino):
        if ino["flags"] & INLINE_DATA_FL:
            raise Ext4Error("inline-data files aren't supported")
        if ino["flags"] & EXTENTS_FL:
            return self._extents(ino["iblock"])
        return self._blockmap(ino["iblock"])

    def iter_data(self, ino):
        """File contents in chunks (holes come back as zeros)."""
        remaining = ino["size"]
        pos = 0  # logical block we've produced up to
        bs = self.block_size
        for lblk, pblk, count in sorted(self._runs(ino), key=lambda r: r[0]):
            if remaining <= 0:
                break
            if lblk > pos:  # hole before this run
                n = min((lblk - pos) * bs, remaining)
                yield bytes(n)
                remaining -= n
                pos = lblk
            skip = pos - lblk
            if skip >= count:
                continue
            todo = count - skip
            while todo and remaining > 0:
                chunk = min(todo, max(1, (1 << 20) // bs))
                n = min(chunk * bs, remaining)
                yield bytes(n) if pblk is None else self._block(pblk + skip, chunk)[:n]
                skip += chunk
                todo -= chunk
                pos += chunk
                remaining -= n
        if remaining > 0:
            yield bytes(remaining)

    def listdir(self, ino):
        data = b"".join(self.iter_data(ino))
        out = {}
        i = 0
        while i + 8 <= len(data):
            child, rec_len, name_len = struct.unpack_from("<IHB", data, i)
            if rec_len < 8:
                break
            if child:
                out[data[i + 8:i + 8 + name_len].decode("utf-8", "surrogateescape")] = child
            i += rec_len
        return out

    def lookup(self, path):
        ino = 2  # root directory
        for part in [p for p in path.split("/") if p]:
            node = self.inode(ino)
            if node["mode"] & S_IFMT != S_IFDIR:
                raise FileNotFoundError(path)
            ino = self.listdir(node).get(part)
            if ino is None:
                raise FileNotFoundError(path)
        return ino

    def extract(self, path, dest):
        node = self.inode(self.lookup(path))
        if node["mode"] & S_IFMT != S_IFREG:
            raise Ext4Error(f"{path} isn't a regular file")
        with open(dest, "wb") as out:
            for chunk in self.iter_data(node):
                out.write(chunk)
        # Keep the permission bits (the executables must stay executable for qemu-arm).
        os.chmod(dest, node["mode"] & 0o777)
