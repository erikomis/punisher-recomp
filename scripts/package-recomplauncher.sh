#!/bin/bash
# Pack a release for RecompLauncher (and anyone else):
#
#   scripts/package-recomplauncher.sh [version]     (default: git describe)
#
# Writes out/punisher-recomp-<version>-macos-arm64.zip with punisher.sh and
# recomplauncher.json at the top, next to everything --prepare builds from:
# the files git tracks (game/, scripts/, patches/, the READMEs). Nothing
# from the disc and nothing generated goes in: no game_files/, no
# game/src/recomp/gen/, no build folders, no third_party/ (the setup step
# clones the toolkit itself).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
VERSION="${1:-$(git describe --tags --always 2>/dev/null || echo dev)}"
VERSION="${VERSION#v}"
NAME="punisher-recomp-$VERSION-macos-arm64"
OUT="$ROOT/out/$NAME.zip"
STAGE="$(mktemp -d)/$NAME"
trap 'rm -rf "$(dirname "$STAGE")"' EXIT

python3 -c 'import json,sys; json.load(open(sys.argv[1]))' recomplauncher.json

mkdir -p "$STAGE" "$ROOT/out"
# Tracked files only, as they are in the working tree, plus the two that
# make the release (in case they aren't committed yet). Android-only files
# stay out of the Mac zip.
{ git ls-files; echo punisher.sh; echo recomplauncher.json; echo scripts/package-recomplauncher.sh; } \
    | LC_ALL=C sort -u \
    | grep -v -E '^(android/|scripts/android/|docs/.*\.png$|Instalar The Punisher \(Windows\)\.)' \
    | grep -v -E '\.(iso|xiso|xbe)$' \
    | while IFS= read -r f; do
        [ -f "$f" ] || continue
        mkdir -p "$STAGE/$(dirname "$f")"
        cp -p "$f" "$STAGE/$f"
    done
chmod +x "$STAGE/punisher.sh" "$STAGE"/scripts/*.sh "$STAGE/installer/punisher_installer.py" "$STAGE/Instalar The Punisher (Mac).command" 2>/dev/null || true

# Nothing generated or from the disc may have slipped in.
if find "$STAGE" \( -path '*/recomp/gen/*' -o -name 'default.xbe' -o -name '*.iso' \) | grep -q .; then
    echo "refusing to pack: game data or generated code in the release"; exit 1
fi

rm -f "$OUT"
(cd "$STAGE" && zip -qry -X "$OUT" .)
echo "$OUT ($(du -h "$OUT" | cut -f1))"
