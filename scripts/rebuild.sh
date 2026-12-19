#!/bin/bash
# Build The Punisher from your own disc image.
#
#   ISO="/path/to/Punisher, The (USA).iso" scripts/rebuild.sh [steps...]
#
# Steps (default: all, in this order):
#   toolkit  clone xboxrecomp v0.19.0 + apply patches/ (scripts/setup_toolkit.sh)
#   venv     Python 3.12 virtualenv with capstone (.venv)
#   extract  default.xbe + disc file list out of the ISO (game_files/)
#   analyse  XBE parse, disassembly, function identification, ABI analysis
#   lift     x86 -> C into game/src/recomp/gen (about 250 functions a file)
#   build    CMake -> game/build/punisher_recomp
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
TK="$ROOT/third_party/xboxrecomp"
G="$ROOT/game_files"
PY="${PY:-$ROOT/.venv/bin/python}"
ISO="${ISO:-${PUNISHER_ISO:-}}"
JOBS="${JOBS:-$(sysctl -n hw.ncpu 2>/dev/null || nproc)}"
STEPS=("$@"); [ ${#STEPS[@]} -eq 0 ] && STEPS=(toolkit venv extract analyse lift build)

for s in "${STEPS[@]}"; do
  echo "== $s"
  case "$s" in
    toolkit) scripts/setup_toolkit.sh ;;
    venv)    [ -x "$PY" ] || { python3.12 -m venv .venv && .venv/bin/pip -q install capstone pytest; } ;;
    extract) [ -n "$ISO" ] || { echo "set ISO=/path/to/disc.iso"; exit 1; }
             "$PY" scripts/extract_xbe.py "$ISO" "$G" ;;
    analyse) (cd "$TK" && "$PY" -m tools.xbe_parser "$G/default.xbe" --json "$G/default_analysis.json" &&
                        "$PY" -m tools.disasm "$G/default.xbe" &&
                        "$PY" -m tools.func_id "$G/default.xbe" &&
                        "$PY" -m tools.abi_analysis "$G/default.xbe") ;;
    lift)    (cd "$TK" && "$PY" -m tools.recomp "$G/default.xbe" --all --split 250 \
                        --game-name "The Punisher" --gen-dir "$ROOT/game/src/recomp/gen" \
                        --exclude-manual "$ROOT/game/src/recomp_manual.c" \
                        > "$G/recomp_log.txt" 2>&1); tail -5 "$G/recomp_log.txt" ;;
    build)   cmake -S game -B game/build -DCMAKE_BUILD_TYPE=Release
             cmake --build game/build -j"$JOBS" ;;
    *) echo "unknown step $s"; exit 1 ;;
  esac
done
