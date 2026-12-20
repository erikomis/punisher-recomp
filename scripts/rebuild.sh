#!/bin/bash
# Build The Punisher from your own disc image.
#
#   ISO="/path/to/Punisher, The (USA).iso" scripts/rebuild.sh [steps...]
#
# On Windows run this from the MSYS2 MINGW64 shell (see docs/WINDOWS_NOTES.md);
# the same steps apply, and the build uses Ninja with the MinGW-w64 toolchain.
#
# Steps (default: all, in this order):
#   toolkit  clone xboxrecomp v0.19.0 + apply patches/ (scripts/setup_toolkit.sh)
#   venv     Python 3.12 virtualenv with capstone (.venv)
#   extract  default.xbe + disc file list out of the ISO (game_files/)
#   analyse  XBE parse, disassembly, function identification, ABI analysis
#   lift     x86 -> C into game/src/recomp/gen (about 250 functions a file)
#   build    CMake -> game/build/punisher_recomp(.exe)
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
TK="$ROOT/third_party/xboxrecomp"
G="$ROOT/game_files"
case "$(uname -s 2>/dev/null || echo unknown)" in
  MINGW*|MSYS*|CYGWIN*)
    WINDOWS=1
    PY="${PY:-$ROOT/.venv/Scripts/python.exe}"
    JOBS="${JOBS:-$(nproc 2>/dev/null || echo 4)}"
    ;;
  *)
    WINDOWS=0
    PY="${PY:-$ROOT/.venv/bin/python}"
    JOBS="${JOBS:-$(sysctl -n hw.ncpu 2>/dev/null || nproc)}"
    ;;
esac
ISO="${ISO:-${PUNISHER_ISO:-}}"
# The analysis tools are Windows Pythons: give them Windows paths, not /e/... .
if [ "$WINDOWS" = 1 ] && command -v cygpath >/dev/null 2>&1; then
  G="$(cygpath -w "$G")"
  ROOT_WIN="$(cygpath -w "$ROOT")"
else
  ROOT_WIN="$ROOT"
fi
STEPS=("$@"); [ ${#STEPS[@]} -eq 0 ] && STEPS=(toolkit venv extract analyse lift build)

for s in "${STEPS[@]}"; do
  echo "== $s"
  case "$s" in
    toolkit) scripts/setup_toolkit.sh ;;
    venv)    if [ ! -x "$PY" ]; then
               if [ -n "${PY_BOOT:-}" ]; then PYBOOT="$PY_BOOT"
               else PYBOOT="$(command -v python3.12 || true)"; fi
               if [ -z "$PYBOOT" ] && [ "$WINDOWS" = 1 ]; then
                 for _p in /c/Users/*/AppData/Local/Programs/Python/Python312/python.exe; do
                   [ -x "$_p" ] && { PYBOOT="$_p"; break; }
                 done
               fi
               [ -n "$PYBOOT" ] || PYBOOT="$(command -v python || true)"
               [ -n "$PYBOOT" ] || { echo "need Python 3.12 (python3.12, or PY_BOOT=/path/to/python)"; exit 1; }
               "$PYBOOT" -m venv .venv && "$PY" -m pip -q install capstone pytest
             fi ;;
    extract) [ -n "$ISO" ] || { echo "set ISO=/path/to/disc.iso"; exit 1; }
             if [ "$WINDOWS" = 1 ]; then
               # No xiso_vfs on Windows: the game reads the disc's files, so
               # extract all of them (the launcher builds on POSIX skip this).
               "$PY" scripts/extract_xbe.py "$ISO" "$G" --extract-all
             else
               "$PY" scripts/extract_xbe.py "$ISO" "$G"
             fi ;;
    analyse)
             # Runtime-discovered functions (ICALL failures, thread contexts)
             # go in game/seed_functions.json; pass them to the disassembler
             # so they get boundaries, ABI entries and lifted bodies.
             SEED_ARGS=()
             if [ -f "$ROOT/game/seed_functions.json" ]; then
               SEED_ARGS=(--seed-functions "$ROOT_WIN/game/seed_functions.json")
             fi
             (cd "$TK" && "$PY" -m tools.xbe_parser "$G/default.xbe" --json "$G/default_analysis.json" &&
                        "$PY" -m tools.disasm "$G/default.xbe" "${SEED_ARGS[@]}" &&
                        "$PY" -m tools.func_id "$G/default.xbe" &&
                        "$PY" -m tools.abi_analysis "$G/default.xbe") ;;
    lift)    (cd "$TK" && "$PY" -m tools.recomp "$G/default.xbe" --all --split 250 \
                        --game-name "The Punisher" --gen-dir "$ROOT_WIN/game/src/recomp/gen" \
                        --exclude-manual "$ROOT_WIN/game/src/recomp_manual.c" \
                        > "$G/recomp_log.txt" 2>&1); tail -5 "$G/recomp_log.txt" ;;
    build)   if [ "$WINDOWS" = 1 ]; then
               cmake -S game -B game/build -G "${CMAKE_GENERATOR:-Ninja}" -DCMAKE_BUILD_TYPE=Release
             else
               cmake -S game -B game/build -DCMAKE_BUILD_TYPE=Release
             fi
             cmake --build game/build -j"$JOBS" ;;
    *) echo "unknown step $s"; exit 1 ;;
  esac
done
