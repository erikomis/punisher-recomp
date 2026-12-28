#!/usr/bin/env python3
"""Draw the game's icon and write it in every form the hosts need.

    python3 scripts/make_icon.py

An original design (a gun sight: a white ring and cross with a red dot, on a
dark rounded square), drawn here from shapes so it needs no image library and
nothing from the disc. Writes, all committed:

  game/assets/icon/icon-<n>.png   16 .. 1024, for the docs and RecompLauncher
  game/assets/icon/punisher.ico   the Windows .exe's icon (punisher.rc)
  game/assets/icon/punisher.icns  the Mac app bundles' icon (needs iconutil)
  game/src/punisher_icon.h        64x64 RGBA for SDL_SetWindowIcon (window,
                                  Dock, taskbar)
  android/res/mipmap-*/ic_launcher.png   the Android launcher icon

Each size is drawn at that size (edges are covered analytically), not scaled
down from the big one, so 16 and 32 stay sharp.
"""
import math
import os
import shutil
import struct
import subprocess
import tempfile
import zlib

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

RED = (214, 32, 42)
WHITE = (240, 240, 236)


def cover(d, px):
    """Coverage of a pixel whose centre is d (in pixels) inside an edge."""
    return min(1.0, max(0.0, 0.5 + d / px))


def sd_round_rect(x, y, half, r):
    qx, qy = abs(x) - half + r, abs(y) - half + r
    out = math.hypot(max(qx, 0.0), max(qy, 0.0))
    return out + min(max(qx, qy), 0.0) - r          # < 0 inside


def sd_box(x, y, hx, hy):
    qx, qy = abs(x) - hx, abs(y) - hy
    return math.hypot(max(qx, 0.0), max(qy, 0.0)) + min(max(qx, qy), 0.0)


def draw(n, full_bleed=False):
    """RGBA bytes of the icon at n x n. Coordinates run -1..1 across."""
    px = 2.0 / n
    # macOS and Windows icons keep a margin round the square; Android's
    # launcher masks the picture itself, so its square fills the canvas.
    half = 0.98 if full_bleed else 0.86
    radius = 0.22 if full_bleed else 0.19
    # Below 32 px the thin strokes would vanish: draw them thicker.
    k = 1.0 if n >= 48 else (1.35 if n >= 24 else 1.7)
    ring_r, ring_w = 0.50, 0.075 * k
    tick_w = 0.068 * k
    tick_in, tick_out = 0.24, 0.72
    dot_r = 0.115 * (1.0 if n >= 24 else 1.25)
    out = bytearray(n * n * 4)
    for j in range(n):
        y = -1.0 + (j + 0.5) * px
        for i in range(n):
            x = -1.0 + (i + 0.5) * px
            a_bg = cover(-sd_round_rect(x, y, half, radius), px)
            if a_bg <= 0.0:
                continue
            # Background: a dark vertical gradient, lighter at the top, with
            # a faint red glow behind the sight.
            t = (y + 1.0) / 2.0
            g = 46 - 30 * t
            glow = max(0.0, 1.0 - math.hypot(x, y) / 0.9) ** 2
            r_, g_, b_ = g + 40 * glow, g + 4 * glow, g + 6 * glow + 2
            # A thin lighter rim so the square reads on a dark Dock.
            rim = cover(-sd_round_rect(x, y, half, radius), px) - \
                cover(-sd_round_rect(x, y, half - 0.025, radius - 0.025), px)
            if not full_bleed and rim > 0.0:
                r_, g_, b_ = (r_ + (90 - r_) * rim, g_ + (90 - g_) * rim,
                              b_ + (96 - b_) * rim)
            d = math.hypot(x, y)
            ring = cover(ring_w / 2 - abs(d - ring_r), px)
            ticks = 0.0
            for bx, by, hx, hy in (
                    (0.0, -(tick_in + tick_out) / 2, tick_w / 2, (tick_out - tick_in) / 2),
                    (0.0, (tick_in + tick_out) / 2, tick_w / 2, (tick_out - tick_in) / 2),
                    (-(tick_in + tick_out) / 2, 0.0, (tick_out - tick_in) / 2, tick_w / 2),
                    ((tick_in + tick_out) / 2, 0.0, (tick_out - tick_in) / 2, tick_w / 2)):
                ticks = max(ticks, cover(-sd_box(x - bx, y - by, hx, hy), px))
            white = max(ring, ticks)
            r_ += (WHITE[0] - r_) * white
            g_ += (WHITE[1] - g_) * white
            b_ += (WHITE[2] - b_) * white
            dot = cover(dot_r - d, px)
            r_ += (RED[0] - r_) * dot
            g_ += (RED[1] - g_) * dot
            b_ += (RED[2] - b_) * dot
            o = (j * n + i) * 4
            out[o:o + 4] = bytes((int(r_ + 0.5), int(g_ + 0.5), int(b_ + 0.5),
                                  int(a_bg * 255 + 0.5)))
    return bytes(out)


def png(n, rgba):
    rows = b"".join(b"\0" + rgba[j * n * 4:(j + 1) * n * 4] for j in range(n))

    def chunk(kind, data):
        c = kind + data
        return struct.pack(">I", len(data)) + c + struct.pack(">I", zlib.crc32(c))
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", n, n, 8, 6, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(rows, 9)) + chunk(b"IEND", b""))


def ico(images):
    """images: [(n, png bytes)]. PNG entries, which Windows Vista on reads."""
    head = struct.pack("<HHH", 0, 1, len(images))
    offset = 6 + 16 * len(images)
    dirs, blobs = b"", b""
    for n, data in images:
        dirs += struct.pack("<BBBBHHII", n % 256, n % 256, 0, 0, 1, 32, len(data), offset)
        blobs += data
        offset += len(data)
    return head + dirs + blobs


def write(path, data):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as f:
        f.write(data)
    print("wrote", os.path.relpath(path, ROOT))


def main():
    assets = os.path.join(ROOT, "game", "assets", "icon")
    cache = {}

    def get(n):
        if n not in cache:
            cache[n] = png(n, draw(n))
        return cache[n]

    for n in (16, 32, 48, 64, 128, 256, 512, 1024):
        write(os.path.join(assets, "icon-%d.png" % n), get(n))
    write(os.path.join(assets, "punisher.ico"),
          ico([(n, get(n)) for n in (16, 24, 32, 48, 64, 128, 256)]))

    if shutil.which("iconutil"):
        with tempfile.TemporaryDirectory() as tmp:
            iconset = os.path.join(tmp, "punisher.iconset")
            os.makedirs(iconset)
            for base in (16, 32, 128, 256, 512):
                for scale in (1, 2):
                    name = "icon_%dx%d%s.png" % (base, base, "@2x" if scale == 2 else "")
                    with open(os.path.join(iconset, name), "wb") as f:
                        f.write(get(base * scale))
            subprocess.check_call(["iconutil", "-c", "icns", iconset, "-o",
                                   os.path.join(assets, "punisher.icns")])
            print("wrote game/assets/icon/punisher.icns")
    else:
        print("no iconutil (not a Mac): punisher.icns left as it is")

    n = 64
    rgba = draw(n)
    lines = ["/* The window icon, 64x64 RGBA, row by row from the top. Generated by",
             " * scripts/make_icon.py: edit that, not this. */",
             "#define PUNISHER_ICON_SIZE 64",
             "static const unsigned char punisher_icon_rgba[64 * 64 * 4] = {"]
    for o in range(0, len(rgba), 16):
        lines.append("    " + ",".join("0x%02x" % b for b in rgba[o:o + 16]) + ",")
    lines.append("};")
    write(os.path.join(ROOT, "game", "src", "punisher_icon.h"), ("\n".join(lines) + "\n").encode())

    for density, n in (("mdpi", 48), ("hdpi", 72), ("xhdpi", 96), ("xxhdpi", 144), ("xxxhdpi", 192)):
        write(os.path.join(ROOT, "android", "res", "mipmap-" + density, "ic_launcher.png"),
              png(n, draw(n, full_bleed=True)))


if __name__ == "__main__":
    main()
