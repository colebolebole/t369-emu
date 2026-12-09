"""Build a FAT16 disk image of the phone's user file system (drive /a/) from T369UVJK3.cfg + .tfs.

The emulator serves this image to the firmware's TFS4 file system in place of the OneNAND
partition (XSR volume 0, partition 8), so the firmware's own FAT code reads the real files.
Directories and names come from the .cfg (including empty directories); names use long file
name (VFAT) entries whenever they are not plain upper-case 8.3.

usage: py -I make_fat.py <file.cfg> <file.tfs> <out.img> [size_mb]
"""
import os
import re
import struct
import sys

SECTOR = 512
SPC = 4                      # sectors per cluster (2 KB clusters)
CLUSTER = SECTOR * SPC
ROOT_ENTRIES = 512
RESERVED = 1
NFATS = 2
DATE = ((2010 - 1980) << 9) | (11 << 5) | 1   # 2010-11-01
TIME = (12 << 11)


def decode(name):
    name = re.sub(r"%00([0-9a-fA-F]{2})", lambda m: chr(int(m.group(1), 16)), name)
    return re.sub(r"#(.)", lambda m: m.group(1).upper(), name)


def read_cfg(cfg_path):
    dirs, files, name = [], [], None
    with open(cfg_path, encoding="latin-1") as f:
        for line in f:
            line = line.rstrip("\r\n")
            if line.startswith("DIR_NAME : "):
                dirs.append(decode(line[11:]))
            elif line.startswith("FILE_NAME : "):
                name = decode(line[12:])
            elif line.startswith("FILE_SIZE : "):
                files.append((name, int(line[12:])))
    return dirs, files


class Node:
    def __init__(self, name, is_dir, data=b""):
        self.name, self.is_dir, self.data = name, is_dir, data
        self.children = {}          # lower-case name -> Node
        self.order = []
        self.cluster = 0


def add(root, path, is_dir, data=b""):
    parts = [p for p in path.split("/") if p]
    node = root
    for i, p in enumerate(parts):
        last = i == len(parts) - 1
        key = p.lower()
        if key not in node.children:
            child = Node(p, is_dir or not last, data if last and not is_dir else b"")
            node.children[key] = child
            node.order.append(child)
        node = node.children[key]


SHORT_OK = re.compile(r"^[A-Z0-9_$~!#%&'(){}@^`-]{1,8}(\.[A-Z0-9_$~!#%&'(){}@^`-]{1,3})?$")


def short_name(name, used):
    """Return (11-byte short name, needs_lfn)."""
    if SHORT_OK.match(name) and name not in (".", ".."):
        base, _, ext = name.partition(".")
        sn = base.ljust(8) + ext.ljust(3)
        if sn not in used:
            used.add(sn)
            return sn.encode("ascii"), False
    clean = lambda s: re.sub(r"[^A-Z0-9_$~!#%&'(){}@^`-]", "", s.upper().replace(" ", ""))
    if "." in name.lstrip("."):
        base, ext = name.rsplit(".", 1)
    else:
        base, ext = name, ""
    base, ext = clean(base) or "F", clean(ext)[:3]
    for n in range(1, 100000):
        tail = f"~{n}"
        sn = (base[: 8 - len(tail)] + tail).ljust(8) + ext.ljust(3)
        if sn not in used:
            used.add(sn)
            return sn.encode("ascii"), True
    raise RuntimeError("too many short names")


def lfn_checksum(sn):
    s = 0
    for b in sn:
        s = (((s & 1) << 7) + (s >> 1) + b) & 0xFF
    return s


def lfn_entries(name, sn):
    u = name.encode("utf-16-le")
    chars = [u[i:i + 2] for i in range(0, len(u), 2)]
    if len(chars) % 13:                           # terminator, then 0xFFFF padding
        chars.append(b"\0\0")
        while len(chars) % 13:
            chars.append(b"\xff\xff")
    pieces = [chars[i:i + 13] for i in range(0, len(chars), 13)]
    cs = lfn_checksum(sn)
    out = []
    for idx in range(len(pieces), 0, -1):
        p = pieces[idx - 1]
        seq = idx | (0x40 if idx == len(pieces) else 0)
        e = bytes([seq]) + b"".join(p[0:5]) + bytes([0x0F, 0, cs]) + b"".join(p[5:11]) + b"\0\0" + b"".join(p[11:13])
        out.append(e)
    return out


def dir_entry(sn, attr, cluster, size):
    return sn + struct.pack("<BBBHHHHHHHI", attr, 0, 0, TIME, DATE, DATE, 0, TIME, DATE, cluster, size)


def main(cfg_path, tfs_path, out_path, size_mb="64"):
    dirs, files = read_cfg(cfg_path)
    if sum(s for _, s in files) != os.path.getsize(tfs_path):
        sys.exit("size mismatch between .cfg and .tfs")
    root = Node("", True)
    for d in dirs:
        add(root, d, True)
    with open(tfs_path, "rb") as tfs:
        for name, size in files:
            add(root, name, False, tfs.read(size))

    total = int(size_mb) * 1024 * 1024 // SECTOR
    root_secs = ROOT_ENTRIES * 32 // SECTOR
    fat_secs = 1
    while True:                                    # FAT size that covers every cluster
        data_secs = total - RESERVED - NFATS * fat_secs - root_secs
        nclus = data_secs // SPC
        need = ((nclus + 2) * 2 + SECTOR - 1) // SECTOR
        if need <= fat_secs:
            break
        fat_secs = need
    if not 4085 <= nclus < 65525:
        sys.exit(f"{nclus} clusters is not a FAT16 size")
    data_start = RESERVED + NFATS * fat_secs + root_secs
    fat = [0] * (nclus + 2)
    fat[0], fat[1] = 0xFFF8, 0xFFFF
    img = bytearray(total * SECTOR)
    next_free = [2]

    def alloc(nbytes):
        n = max(1, (nbytes + CLUSTER - 1) // CLUSTER)
        first = next_free[0]
        if first + n > nclus + 2:
            sys.exit("image too small")
        for c in range(first, first + n):
            fat[c] = c + 1
        fat[first + n - 1] = 0xFFFF
        next_free[0] += n
        return first

    def cl_off(c):
        return (data_start + (c - 2) * SPC) * SECTOR

    # files first get clusters (in tree order), then directories are laid out
    def build(node, parent_cluster, is_root):
        used, entries = set(), []
        if not is_root:
            entries.append(dir_entry(b".          ", 0x10, node.cluster, 0))
            entries.append(dir_entry(b"..         ", 0x10, parent_cluster, 0))
        for ch in node.order:
            sn, need_lfn = short_name(ch.name, used)
            if ch.is_dir:
                ch.cluster = -1                    # filled after the size of the dir is known
            elif ch.data:
                ch.cluster = alloc(len(ch.data))
                img[cl_off(ch.cluster):cl_off(ch.cluster) + len(ch.data)] = ch.data
            if need_lfn:
                entries.extend(lfn_entries(ch.name, sn))
            entries.append((sn, ch))
        return entries

    def layout(node, parent_cluster, is_root):
        entries = build(node, parent_cluster, is_root)
        for ch in node.order:                      # directories need their cluster before encoding
            if ch.is_dir:
                n_entries = 2 + sum(1 + (len(c.name) + 12) // 13 + 1 for c in ch.order)
                ch.cluster = alloc(n_entries * 32)
        raw = bytearray()
        for e in entries:
            if isinstance(e, tuple):
                sn, ch = e
                raw += dir_entry(sn, 0x10 if ch.is_dir else 0x20, ch.cluster if ch.cluster > 0 else 0,
                                 0 if ch.is_dir else len(ch.data))
            else:
                raw += e
        if is_root:
            if len(raw) > ROOT_ENTRIES * 32:
                sys.exit("root directory too big")
            off = (RESERVED + NFATS * fat_secs) * SECTOR
        else:
            off = cl_off(node.cluster)
        img[off:off + len(raw)] = raw
        for ch in node.order:
            if ch.is_dir:
                layout(ch, 0 if is_root else node.cluster, False)

    layout(root, 0, True)

    bs = bytearray(SECTOR)
    bs[0:3] = b"\xEB\x3C\x90"
    bs[3:11] = b"MSDOS5.0"
    struct.pack_into("<HBHBHHBHHHII", bs, 11, SECTOR, SPC, RESERVED, NFATS, ROOT_ENTRIES,
                     0 if total > 0xFFFF else total, 0xF8, fat_secs, 63, 255, 0, total if total > 0xFFFF else 0)
    struct.pack_into("<BBBI11s8s", bs, 36, 0x80, 0, 0x29, 0x13692010, b"T369       ", b"FAT16   ")
    bs[510:512] = b"\x55\xAA"
    img[0:SECTOR] = bs
    fatb = struct.pack(f"<{len(fat)}H", *fat)
    for i in range(NFATS):
        off = (RESERVED + i * fat_secs) * SECTOR
        img[off:off + len(fatb)] = fatb
    with open(out_path, "wb") as o:
        o.write(img)
    used_mb = (next_free[0] - 2) * CLUSTER / 1048576
    print(f"{out_path}: {total} sectors, {nclus} clusters, {len(files)} files, {len(dirs)} dirs, {used_mb:.1f} MB used")


if __name__ == "__main__":
    main(*sys.argv[1:5])
