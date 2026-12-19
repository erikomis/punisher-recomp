#!/usr/bin/env python3
"""Pull default.xbe and the file list out of an original-Xbox disc image (XISO).

Usage: extract_xbe.py <disc.iso> <out_dir>

Writes <out_dir>/default.xbe (the executable the recompiler lifts) and
<out_dir>/disc_filelist.txt (size and path of every file on the disc). The
game's data is NOT extracted: at run time the game reads it straight from the
ISO through the toolkit's xiso_vfs (PUNISHER_ISO).

An XDVDFS image keeps its volume descriptor at 0x10000; each directory is a
binary tree of entries (left, right, start sector, size, attributes, name),
with offsets counted in 4-byte units inside the directory's sectors.
"""
import os
import struct
import sys

SECTOR = 2048
MAGIC = b"MICROSOFT*XBOX*MEDIA"


def walk(f, sector, size, path, out):
    f.seek(sector * SECTOR)
    data = f.read(size)
    stack, seen = [0], set()
    while stack:
        off = stack.pop()
        if off in seen or off * 4 + 14 > len(data):
            continue
        seen.add(off)
        left, right, start, length, attr, nlen = struct.unpack(
            "<HHIIBB", data[off * 4:off * 4 + 14])
        if left == 0xFFFF:          # padding to the end of a sector
            continue
        name = data[off * 4 + 14:off * 4 + 14 + nlen].decode("latin1")
        if left:
            stack.append(left)
        if right:
            stack.append(right)
        full = path + "/" + name
        if attr & 0x10:             # directory
            if length:
                walk(f, start, length, full, out)
        else:
            out.append((full, start, length))


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    iso, outdir = sys.argv[1], sys.argv[2]
    os.makedirs(outdir, exist_ok=True)
    with open(iso, "rb") as f:
        f.seek(0x10000)
        hdr = f.read(0x20)
        if hdr[:20] != MAGIC:
            sys.exit("not an Xbox disc image (no XDVDFS volume descriptor)")
        root_sector, root_size = struct.unpack("<II", hdr[20:28])
        files = []
        walk(f, root_sector, root_size, "", files)
        files.sort()
        with open(os.path.join(outdir, "disc_filelist.txt"), "w") as lst:
            for p, _, n in files:
                lst.write(f"{n:12d} {p}\n")
        xbe = [x for x in files if x[0].lower() == "/default.xbe"]
        if not xbe:
            sys.exit("default.xbe not found on the disc")
        _, start, length = xbe[0]
        f.seek(start * SECTOR)
        with open(os.path.join(outdir, "default.xbe"), "wb") as o:
            o.write(f.read(length))
    print(f"{len(files)} files on the disc; wrote default.xbe ({length} bytes)")


if __name__ == "__main__":
    main()
