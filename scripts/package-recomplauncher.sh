#!/bin/bash
# Pack a release for RecompLauncher (and anyone else):
#
#   scripts/package-recomplauncher.sh [version]     (default: git describe)
#
# Writes one zip per system, the names RecompLauncher picks a release asset
# by (the system and the processor in the name):
#   out/punisher-recomp-<version>-macos-arm64.zip    punisher.sh runs it
#   out/punisher-recomp-<version>-windows-x64.zip    punisher.cmd runs it
# with recomplauncher.json at the top of each, next to its program and
# everything --prepare builds from: the files git tracks (game/, scripts/,
# patches/, the READMEs). No folder around them: the launcher looks for
# recomplauncher.json at the top of the zip. Nothing from the disc and
# nothing generated goes in: no game_files/, no game/src/recomp/gen/, no
# build folders, no third_party/ (the setup step clones the toolkit itself).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
VERSION="${1:-$(git describe --tags --always 2>/dev/null || echo dev)}"
VERSION="${VERSION#v}"
PY="$(command -v python3 || command -v python)"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
mkdir -p "$ROOT/out"

"$PY" -c 'import json,sys; json.load(open(sys.argv[1]))' recomplauncher.json

# pack <zip name> <regex of paths to leave out>
pack() {
    local name="$1" skip="$2" stage="$TMP/$1" out="$ROOT/out/$1.zip" f
    mkdir -p "$stage"
    # Tracked files only, as they are in the working tree, plus the ones that
    # make the release (in case they aren't committed yet).
    { git ls-files; printf '%s\n' punisher.sh punisher.cmd recomplauncher.json \
        scripts/package-recomplauncher.sh scripts/windows/punisher.ps1 scripts/windows/msys.sh; } \
        | LC_ALL=C sort -u \
        | grep -v -E "$skip" \
        | grep -v -E '\.(iso|xiso|xbe)$' \
        | while IFS= read -r f; do
            [ -f "$f" ] || continue
            mkdir -p "$stage/$(dirname "$f")"
            cp -p "$f" "$stage/$f"
        done
    # bash reads its scripts with LF line endings only, whatever the checkout
    # did to them (core.autocrlf on Windows).
    find "$stage" -type f \( -name '*.sh' -o -name '*.py' -o -name '*.patch' -o -name '*.command' \) \
        -print0 | while IFS= read -r -d '' f; do
            tr -d '\r' < "$f" > "$f.lf" && cat "$f.lf" > "$f" && rm -f "$f.lf"
        done
    chmod +x "$stage"/punisher.sh "$stage"/scripts/*.sh "$stage"/scripts/windows/*.sh \
        "$stage/installer/punisher_installer.py" "$stage/Instalar The Punisher (Mac).command" 2>/dev/null || true

    # Nothing generated or from the disc may have slipped in.
    if find "$stage" \( -path '*/recomp/gen/*' -o -name 'default.xbe' -o -name '*.iso' \) | grep -q .; then
        echo "refusing to pack: game data or generated code in the release"; exit 1
    fi
    [ -f "$stage/recomplauncher.json" ] || { echo "no recomplauncher.json in $name"; exit 1; }

    rm -f "$out"
    if command -v zip >/dev/null 2>&1; then
        (cd "$stage" && zip -qry -X "$out" .)
    else
        # Git Bash on Windows has no zip. Unix modes kept, so punisher.sh
        # stays executable when the zip is unpacked on a Mac.
        "$PY" - "$stage" "$out" <<'EOF'
import os, sys, zipfile
src, out = sys.argv[1], sys.argv[2]
with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED) as z:
    for d, dirs, files in os.walk(src):
        dirs.sort()
        for n in sorted(files):
            p = os.path.join(d, n)
            rel = os.path.relpath(p, src).replace(os.sep, "/")
            info = zipfile.ZipInfo.from_file(p, rel)
            exe = n.endswith(".sh") or n.endswith(".command")
            info.external_attr = (0o100755 if exe else 0o100644) << 16
            info.compress_type = zipfile.ZIP_DEFLATED
            with open(p, "rb") as f:
                z.writestr(info, f.read())
EOF
    fi
    echo "$out ($(du -h "$out" | cut -f1))"
}

# The Mac: no Android or Windows files.
pack "punisher-recomp-$VERSION-macos-arm64" \
    '^(android/|scripts/android/|scripts/windows/|docs/.*\.png$|punisher\.cmd$|Instalar The Punisher \(Windows\)\.)'
# Windows: no Android or Mac files.
pack "punisher-recomp-$VERSION-windows-x64" \
    '^(android/|scripts/android/|docs/.*\.png$|Instalar The Punisher \(Mac\)\.)'
