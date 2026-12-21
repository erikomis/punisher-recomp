#!/usr/bin/env python3
"""Pull default.xbe and the file list out of an original-Xbox disc image (XISO).

Usage: extract_xbe.py <disc.iso | disc folder> <out_dir>
                      [--expect-title <hex title id>] [--extract-all]

Writes <out_dir>/default.xbe (the executable the recompiler lifts) and
<out_dir>/disc_filelist.txt (size and path of every file on the disc). The
game's data is NOT extracted by default: at run time the game reads it straight
from the ISO through the toolkit's xiso_vfs (PUNISHER_ISO).

--extract-all also copies every file on the disc into <out_dir>, in its
directory layout. Windows needs this: the toolkit's xiso_vfs is POSIX-only, so
the game reads the disc data from these files instead of the ISO.

An XDVDFS image keeps its volume descriptor at 0x10000 of the game
partition; each directory is a binary tree of entries (left, right, start
sector, size, attributes, name), with offsets counted in 4-byte units inside
the directory's sectors. A trimmed XISO has the partition at offset 0; a full
disc dump (Redump) has it further in, at one of the offsets toolkit's
xiso_vfs.c also tries.

A folder holding the extracted disc (default.xbe at its top) works too.

With --expect-title, the XBE certificate's title ID must match (exit 3
otherwise), so a wrong disc is refused before anything is built.
"""
import os
import struct
import sys

SECTOR = 2048
MAGIC = b"MICROSOFT*XBOX*MEDIA"
# Game partition offsets: XISO, XGD1, XGD2, XGD2 (alternate), XGD3.
PARTITIONS = (0, 0x18300000, 0xFD90000, 0x89D80000, 0x2080000)


def walk(f, base, sector, size, path, out):
    f.seek(base + sector * SECTOR)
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
                walk(f, base, start, length, full, out)
        else:
            out.append((full, start, length))


def xbe_title_id(path):
    """The title ID in an XBE's certificate, or None if it isn't an XBE."""
    with open(path, "rb") as x:
        head = x.read(0x1000)
        if len(head) < 0x120 or head[:4] != b"XBEH":
            return None
        base, = struct.unpack_from("<I", head, 0x104)
        cert, = struct.unpack_from("<I", head, 0x118)
        x.seek(cert - base + 8)
        raw = x.read(4)
    return struct.unpack("<I", raw)[0] if len(raw) == 4 else None


def find_partition(f):
    for base in PARTITIONS:
        f.seek(base + 0x10000)
        hdr = f.read(0x20)
        if hdr[:20] == MAGIC:
            return base, hdr
    return None, None


def from_folder(folder, outdir):
    """The same two files from an extracted disc folder."""
    files, xbe = [], None
    for dirpath, dirnames, filenames in os.walk(folder):
        dirnames.sort()
        for name in filenames:
            full = os.path.join(dirpath, name)
            rel = "/" + os.path.relpath(full, folder).replace(os.sep, "/")
            files.append((rel, os.path.getsize(full)))
            if rel.lower() == "/default.xbe":
                xbe = full
    if xbe is None:
        sys.exit("default.xbe not found in the folder")
    files.sort()
    with open(os.path.join(outdir, "disc_filelist.txt"), "w") as lst:
        for p, n in files:
            lst.write(f"{n:12d} {p}\n")
    with open(xbe, "rb") as i, open(os.path.join(outdir, "default.xbe"), "wb") as o:
        o.write(i.read())
    return len(files), os.path.getsize(xbe)


def main():
    args = sys.argv[1:]
    expect = None
    extract_all = False
    pos = []
    i = 0
    while i < len(args):
        if args[i] == "--expect-title":
            if i + 1 >= len(args):
                sys.exit("--expect-title needs a hex title id")
            expect = int(args[i + 1], 16)
            i += 2
        elif args[i] == "--extract-all":
            extract_all = True
            i += 1
        else:
            pos.append(args[i])
            i += 1
    if len(pos) != 2:
        sys.exit(__doc__)
    iso, outdir = pos
    os.makedirs(outdir, exist_ok=True)
    if os.path.isdir(iso):
        count, length = from_folder(iso, outdir)
        print(f"{count} files in the folder; copied default.xbe ({length} bytes)")
    else:
        extract_image(iso, outdir, extract_all)
    if expect is not None:
        tid = xbe_title_id(os.path.join(outdir, "default.xbe"))
        if tid != expect:
            found = f"{tid:08X}" if tid is not None else "no valid XBE"
            print(f"title ID {found}, expected {expect:08X}", file=sys.stderr)
            sys.exit(3)


def extract_image(iso, outdir, extract_all=False):
    with open(iso, "rb") as f:
        base, hdr = find_partition(f)
        if hdr is None:
            sys.exit("not an Xbox disc image (no XDVDFS volume descriptor)")
        root_sector, root_size = struct.unpack("<II", hdr[20:28])
        files = []
        walk(f, base, root_sector, root_size, "", files)
        files.sort()
        with open(os.path.join(outdir, "disc_filelist.txt"), "w") as lst:
            for p, _, n in files:
                lst.write(f"{n:12d} {p}\n")
        xbe = [x for x in files if x[0].lower() == "/default.xbe"]
        if not xbe:
            sys.exit("default.xbe not found on the disc")
        _, start, length = xbe[0]
        f.seek(base + start * SECTOR)
        with open(os.path.join(outdir, "default.xbe"), "wb") as o:
            o.write(f.read(length))
        if extract_all:
            root = os.path.realpath(outdir)
            for p, start, length in files:
                dest = os.path.join(outdir, *p.lstrip("/").split("/"))
                if os.path.commonpath([root, os.path.realpath(dest)]) != root:
                    sys.exit(f"refusing path outside {outdir}: {p}")
                parent = os.path.dirname(dest)
                if parent:
                    os.makedirs(parent, exist_ok=True)
                f.seek(base + start * SECTOR)
                left = length
                with open(dest, "wb") as o:
                    while left:
                        chunk = f.read(min(left, 1 << 20))
                        if not chunk:
                            sys.exit(f"unexpected end of image in {p}")
                        o.write(chunk)
                        left -= len(chunk)
    extra = "; extracted all files" if extract_all else ""
    print(f"{len(files)} files on the disc; wrote default.xbe ({length} bytes){extra}")


if __name__ == "__main__":
    main()
