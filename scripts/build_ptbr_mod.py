#!/usr/bin/env python3
"""
Build the PT-BR adaptive translation mod for The Punisher (Xbox, USA).

Reads /data/tables.vpp directly from the user's own ISO (never ships original
game files), applies adaptive Brazilian Portuguese translations from
mods/pt-br/*.json, and writes the overlay archive to mods/pt-br/data/tables.vpp.

Usage:
  python3 scripts/build_ptbr_mod.py --iso "/path/to/Punisher, The (USA).iso"

--iso also takes the folder of an extracted disc (the one with default.xbe).
"""
import argparse
import json
import os
import re
import struct
import sys
import zlib

VPP_MAGIC = 0x51890ACE

# Characters confirmed present in the retail Xbox VF2 fonts (Latin-1 subset used
# by En/Gr/Fr/Sp/It in strings.tbl). Any tilde/uppercase cedilla not in the
# original glyph atlas is safely folded so no missing-glyph boxes appear.
SAFE_FOLD = str.maketrans({
    "ã": "a", "Ã": "A",
    "õ": "o", "Õ": "O",
    "Ç": "C",
    "Â": "A",
    "Ô": "O",
})


def safe_name(name):
    """A disc entry name that can't leave its folder: no separators, NUL,
    "." or ".." (a damaged or crafted image could hold any of them)."""
    return bool(name) and name not in (".", "..") and not any(c in name for c in "/\\\0")


def contained(root, rel):
    """root/rel, refused unless it stays inside root."""
    root = os.path.realpath(root)
    path = os.path.realpath(os.path.join(root, rel))
    if os.path.commonpath([root, path]) != root:
        raise RuntimeError(f"refusing to write outside {root}: {rel!r}")
    return path


def _folder_files(root):
    """(disc path with a leading slash, real path) for every file of an
    extracted disc folder. Names compare without case, as on the disc."""
    for d, _, files in os.walk(root):
        for n in files:
            real = os.path.join(d, n)
            yield "/" + os.path.relpath(real, root).replace(os.sep, "/"), real


def extract_from_iso(iso_path, target_path):
    target_lower = target_path.lower()
    if os.path.isdir(iso_path):
        for disc, real in _folder_files(iso_path):
            if disc.lower() == target_lower:
                with open(real, "rb") as f:
                    return f.read()
        raise RuntimeError(f"{target_path} not found inside {iso_path}")
    with open(iso_path, "rb") as f:
        part_off = None
        for off in (0, 0x18300000, 0xFD90000, 0x2080000):
            f.seek(off + 32 * 2048)
            if f.read(20) == b"MICROSOFT*XBOX*MEDIA":
                part_off = off
                break
        if part_off is None:
            raise RuntimeError(f"XDVDFS partition not found in {iso_path}")
        f.seek(part_off + 32 * 2048 + 20)
        root_sec, root_sz = struct.unpack("<II", f.read(8))

        def walk_dir(sec, sz, prefix=""):
            f.seek(part_off + sec * 2048)
            data = f.read(sz)
            stack = [0]
            while stack:
                pos = stack.pop()
                if pos >= len(data):
                    continue
                l, r, esec, esz, attr, nlen = struct.unpack_from("<HHIIBB", data, pos)
                name = data[pos + 14 : pos + 14 + nlen].decode("latin1")
                if not safe_name(name):
                    raise RuntimeError(f"bad file name in the disc image: {name!r}")
                full = f"{prefix}/{name}"
                if r:
                    stack.append(r * 4)
                if l:
                    stack.append(l * 4)
                if attr & 0x10:
                    res = walk_dir(esec, esz, full)
                    if res is not None:
                        return res
                elif full.lower() == target_lower:
                    f.seek(part_off + esec * 2048)
                    return f.read(esz)
            return None

        blob = walk_dir(root_sec, root_sz)
        if blob is None:
            raise RuntimeError(f"{target_path} not found inside {iso_path}")
        return blob


def unpack_vpp_v3(blob):
    magic, ver, nfiles, total_sz, align = struct.unpack_from("<5I", blob, 0)
    if magic != VPP_MAGIC or ver != 3:
        raise RuntimeError(f"Unsupported VPP header: magic=0x{magic:08X} ver={ver}")
    header = bytearray(blob[:0x800])
    dir_end = 0x800 + nfiles * 32
    data_off = ((dir_end + align - 1) // align) * align
    entries = []
    for i in range(nfiles):
        e = blob[0x800 + i * 32 : 0x800 + (i + 1) * 32]
        name_raw = e[:24]
        name = name_raw.split(b"\x00", 1)[0].decode("latin1")
        sz, sz2 = struct.unpack_from("<II", e, 24)
        payload = blob[data_off : data_off + sz]
        entries.append([name_raw, name, payload])
        data_off = ((data_off + sz + align - 1) // align) * align
    return header, align, entries


def pack_vpp_v3(header, align, entries):
    nfiles = len(entries)
    dir_buf = bytearray()
    data_buf = bytearray()
    for name_raw, _name, payload in entries:
        sz = len(payload)
        dir_buf += name_raw[:24].ljust(24, b"\x00")
        dir_buf += struct.pack("<II", sz, sz)
        data_buf += payload
        pad = (-len(data_buf)) % align
        if pad:
            data_buf += b"\x00" * pad

    dir_pad = (-(0x800 + len(dir_buf))) % align
    if dir_pad:
        dir_buf += b"\x00" * dir_pad

    total_sz = 0x800 + len(dir_buf) + len(data_buf)
    struct.pack_into("<5I", header, 0, VPP_MAGIC, 3, nfiles, total_sz, align)
    return bytes(header) + bytes(dir_buf) + bytes(data_buf)


def apply_strings_tbl(raw_bytes, translations, fold_unsupported=False):
    """Replace only En: lines of every translated #N block in strings.tbl."""
    text = raw_bytes.decode("latin1")
    lines = text.splitlines(keepends=True)
    out = []
    cur_tr = None
    replaced = 0
    id_re = re.compile(r'^#(\d+)\s*$')
    en_re = re.compile(r'^(En:\s*")(.*)(".*)$', re.S)

    for line in lines:
        m = id_re.match(line)
        if m:
            cur_id = m.group(1)
            if cur_id in translations:
                val = translations[cur_id]
                if fold_unsupported:
                    val = val.translate(SAFE_FOLD)
                cur_tr = val
            else:
                cur_tr = None
            out.append(line)
            continue
        if cur_tr is not None:
            em = en_re.match(line)
            if em:
                q_idx = line.rfind('"')
                tail = line[q_idx:]
                out.append(f'{em.group(1)}{cur_tr}{tail}')
                replaced += 1
                cur_tr = None
                continue
        out.append(line)
    return "".join(out).encode("latin1", errors="replace"), replaced


def apply_en_map_tbl(raw_bytes, translations, fold_unsupported=False):
    """Replace only En: "..." lines whose English string matches translations."""
    text = raw_bytes.decode("latin1")
    lines = text.splitlines(keepends=True)
    out = []
    replaced = 0
    en_re = re.compile(r'^(.*?\bEn:\s*")([^"]*)(".*)$', re.S)

    for line in lines:
        em = en_re.match(line)
        if em and em.group(2) in translations:
            val = translations[em.group(2)]
            if fold_unsupported:
                val = val.translate(SAFE_FOLD)
            replaced += 1
            out.append(f'{em.group(1)}{val}{em.group(3)}')
            continue
        out.append(line)
    return "".join(out).encode("latin1", errors="replace"), replaced


def apply_level_text_tbl(raw_bytes, translations, fold_unsupported=False):
    """Replace Text: "..." lines in level *_text.tbl files."""
    text = raw_bytes.decode("latin1")
    lines = text.splitlines(keepends=True)
    out = []
    replaced = 0
    text_re = re.compile(r'^(Text:\s*")([^"]*)(".*)$', re.S)

    for line in lines:
        tm = text_re.match(line)
        if tm and tm.group(2) in translations:
            val = translations[tm.group(2)]
            if fold_unsupported:
                val = val.translate(SAFE_FOLD)
            replaced += 1
            out.append(f'{tm.group(1)}{val}{tm.group(3)}')
            continue
        out.append(line)
    return "".join(out).encode("latin1", errors="replace"), replaced


def patch_compressed_vpp_v3(blob, text_tr, obj_tr, fold_unsupported=False):
    """Patch *_text.tbl and *_obj.tbl inside a compressed level VPP v3 archive."""
    magic, ver, nfiles, _total_sz, align = struct.unpack_from("<5I", blob, 0)
    if magic != VPP_MAGIC or ver != 3:
        return blob, 0
    header = bytearray(blob[:0x800])
    dir_end = 0x800 + nfiles * 32
    data_off = ((dir_end + align - 1) // align) * align

    dir_buf = bytearray()
    data_buf = bytearray()
    replaced_total = 0

    for i in range(nfiles):
        e = blob[0x800 + i * 32 : 0x800 + (i + 1) * 32]
        name_raw = e[:24]
        name = name_raw.split(b"\x00", 1)[0].decode("latin1")
        sz, sz2 = struct.unpack_from("<II", e, 24)
        stored_sz = sz2 if sz2 else sz
        payload = blob[data_off : data_off + stored_sz]
        data_off = ((data_off + stored_sz + align - 1) // align) * align

        low = name.lower()
        if sz > 0 and (low.endswith("_text.tbl") or low.endswith("_obj.tbl")):
            compressed = (sz != sz2)
            raw = zlib.decompress(payload) if compressed else payload
            if low.endswith("_text.tbl") and text_tr:
                new_raw, n = apply_level_text_tbl(raw, text_tr, fold_unsupported)
            elif low.endswith("_obj.tbl") and obj_tr:
                new_raw, n = apply_en_map_tbl(raw, obj_tr, fold_unsupported)
            else:
                new_raw, n = raw, 0
            if n > 0:
                replaced_total += n
                sz = len(new_raw)
                if compressed:
                    payload = zlib.compress(new_raw, 9)
                    sz2 = len(payload)
                else:
                    payload = new_raw
                    sz2 = sz

        dir_buf += name_raw[:24].ljust(24, b"\x00")
        dir_buf += struct.pack("<II", sz, sz2)
        data_buf += payload
        pad = (-len(data_buf)) % align
        if pad:
            data_buf += b"\x00" * pad

    if replaced_total == 0:
        return blob, 0

    dir_pad = (-(0x800 + len(dir_buf))) % align
    if dir_pad:
        dir_buf += b"\x00" * dir_pad
    total_sz = 0x800 + len(dir_buf) + len(data_buf)
    struct.pack_into("<5I", header, 0, VPP_MAGIC, 3, nfiles, total_sz, align)
    return bytes(header) + bytes(dir_buf) + bytes(data_buf), replaced_total


def iter_iso_shipping_vpps(iso_path):
    """Yield (rel_path_no_leading_slash, bytes) for all /data/shipping/**/*.vpp in ISO."""
    if os.path.isdir(iso_path):
        for disc, real in sorted(_folder_files(iso_path)):
            low = disc.lower()
            if low.startswith("/data/shipping/") and low.endswith(".vpp"):
                with open(real, "rb") as f:
                    yield disc.lstrip("/"), f.read()
        return
    with open(iso_path, "rb") as f:
        part_off = None
        for off in (0, 0x18300000, 0xFD90000, 0x2080000):
            f.seek(off + 32 * 2048)
            if f.read(20) == b"MICROSOFT*XBOX*MEDIA":
                part_off = off
                break
        if part_off is None:
            raise RuntimeError(f"XDVDFS partition not found in {iso_path}")
        f.seek(part_off + 32 * 2048 + 20)
        root_sec, root_sz = struct.unpack("<II", f.read(8))
        found = []

        def walk_dir(sec, sz, prefix=""):
            f.seek(part_off + sec * 2048)
            data = f.read(sz)
            stack = [0]
            while stack:
                pos = stack.pop()
                if pos >= len(data):
                    continue
                l, r, esec, esz, attr, nlen = struct.unpack_from("<HHIIBB", data, pos)
                name = data[pos + 14 : pos + 14 + nlen].decode("latin1")
                if not safe_name(name):
                    raise RuntimeError(f"bad file name in the disc image: {name!r}")
                full = f"{prefix}/{name}"
                if r:
                    stack.append(r * 4)
                if l:
                    stack.append(l * 4)
                if attr & 0x10:
                    walk_dir(esec, esz, full)
                elif full.lower().startswith("/data/shipping/") and full.lower().endswith(".vpp"):
                    found.append((full.lstrip("/"), esec, esz))

        walk_dir(root_sec, root_sz)
        for rel, esec, esz in sorted(found):
            f.seek(part_off + esec * 2048)
            yield rel, f.read(esz)


def main():
    ap = argparse.ArgumentParser(description="Build PT-BR translation mod (tables.vpp + level subtitles)")
    ap.add_argument("--iso", required=True, help="Path to The Punisher (USA) Xbox ISO, or the extracted disc folder")
    ap.add_argument("--mod-dir", default="mods/pt-br")
    ap.add_argument("--out", default="mods/pt-br/data/tables.vpp")
    ap.add_argument("--install-dir", default=None,
                    help="Also install to <dir>/data/ (e.g. game_files)")
    ap.add_argument("--no-levels", action="store_true",
                    help="Skip patching level VPPs (/data/shipping/**/*.vpp)")
    ap.add_argument("--push-android", action="store_true",
                    help="Push built PT-BR data/ overlay to a connected Android device via adb")
    ap.add_argument("--fold-tildes", action="store_true",
                    help="Fold ã/õ/Ç/Â/Ô to ASCII (not needed for retail Xbox VF2 fonts)")
    args = ap.parse_args()

    vpp_bytes = extract_from_iso(args.iso, "/data/tables.vpp")
    header, align, entries = unpack_vpp_v3(vpp_bytes)

    en_tables = {
        "crime_punishment.tbl": "crime_punishment_ptbr.json",
        "hints.tbl": "hints_ptbr.json",
        "levels.tbl": "levels_ptbr.json",
        "env_kills.tbl": "env_kills_ptbr.json",
        "extras.tbl": "extras_ptbr.json",
        "inter_voice.tbl": "inter_voice_ptbr.json",
    }

    total_replaced = 0
    for item in entries:
        low = item[1].lower()
        if low == "strings.tbl":
            p = os.path.join(args.mod_dir, "strings_ptbr.json")
            if os.path.exists(p):
                with open(p, "r", encoding="utf-8") as f:
                    tr = json.load(f)
                item[2], n = apply_strings_tbl(item[2], tr, args.fold_tildes)
                total_replaced += n
                print(f"  [PT-BR] {item[1]:24s}: {n:4d} strings")
        elif low in en_tables:
            p = os.path.join(args.mod_dir, en_tables[low])
            if os.path.exists(p):
                with open(p, "r", encoding="utf-8") as f:
                    tr = json.load(f)
                item[2], n = apply_en_map_tbl(item[2], tr, args.fold_tildes)
                total_replaced += n
                print(f"  [PT-BR] {item[1]:24s}: {n:4d} strings")
        if low == "strings.tbl" or low in en_tables:
            for ln, line in enumerate(item[2].decode("latin1").splitlines(), 1):
                if len(line) > 250:
                    print(f"  [WARN] {item[1]}:{ln} is {len(line)} bytes (>250; may overflow Xbox parser)",
                          file=sys.stderr)

    out_bytes = pack_vpp_v3(header, align, entries)
    os.makedirs(os.path.dirname(args.out), exist_ok=True)
    with open(args.out, "wb") as f:
        f.write(out_bytes)
    print(f"[PT-BR] Wrote {args.out} ({len(out_bytes)} bytes, {total_replaced} strings in tables.vpp)")

    if args.install_dir:
        dst = os.path.join(args.install_dir, "data", "tables.vpp")
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        with open(dst, "wb") as f:
            f.write(out_bytes)
        print(f"[PT-BR] Installed {dst}")

    level_text_p = os.path.join(args.mod_dir, "level_text_ptbr.json")
    level_obj_p = os.path.join(args.mod_dir, "level_obj_ptbr.json")
    patched_levels = []
    if not args.no_levels and os.path.exists(level_text_p):
        with open(level_text_p, "r", encoding="utf-8") as f:
            text_tr = json.load(f)
        obj_tr = {}
        if os.path.exists(level_obj_p):
            with open(level_obj_p, "r", encoding="utf-8") as f:
                obj_tr = json.load(f)
        out_root = os.path.dirname(os.path.dirname(args.out))  # mods/pt-br
        lvl_str_total = 0
        for rel, blob in iter_iso_shipping_vpps(args.iso):
            new_blob, n = patch_compressed_vpp_v3(blob, text_tr, obj_tr, args.fold_tildes)
            if n > 0:
                lvl_str_total += n
                out_p = contained(out_root, rel)
                os.makedirs(os.path.dirname(out_p), exist_ok=True)
                with open(out_p, "wb") as f:
                    f.write(new_blob)
                patched_levels.append((rel, out_p))
                if args.install_dir:
                    dst_p = contained(args.install_dir, rel)
                    os.makedirs(os.path.dirname(dst_p), exist_ok=True)
                    with open(dst_p, "wb") as f:
                        f.write(new_blob)
        print(f"[PT-BR] Patched {len(patched_levels)} level VPPs ({lvl_str_total} subtitle/tutorial/objective strings)")

    if args.push_android:
        import subprocess
        remote_base = "/sdcard/Android/data/io.github.erikomis.punisher/files"
        remote_data = f"{remote_base}/data"
        subprocess.run(["adb", "shell", f"mkdir -p {remote_data} && chmod 777 {remote_data}"], check=True)
        subprocess.run(["adb", "push", args.out, f"{remote_data}/tables.vpp"], check=True)
        if patched_levels:
            ship_src = os.path.join(os.path.dirname(args.out), "shipping")
            subprocess.run(["adb", "push", ship_src, f"{remote_data}/"], check=True)
        subprocess.run(["adb", "shell", f"chmod -R a+rwX {remote_data}"], check=True)
        print(f"[PT-BR] Pushed full PT-BR overlay to Android: {remote_data}")


if __name__ == "__main__":
    main()
