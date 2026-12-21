#!/bin/bash
# Run the recompiled Punisher on Windows with Vulkan.
# Run from the MSYS2 MINGW64 shell. Extra env vars pass through.
#   scripts/run_windows.sh
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
GAME_DIR="$ROOT/game_files"
if [ "${PUNISHER_LANG:-pt-br}" = "pt-br" ] && [ ! -f "$GAME_DIR/data/tables.vpp" ] \
   && [ -f "$ROOT/mods/pt-br/strings_ptbr.json" ]; then
  ISO_SRC="${PUNISHER_ISO:-$GAME_DIR/punisher.iso}"
  if [ -f "$ISO_SRC" ] && command -v python3 >/dev/null 2>&1; then
    python3 "$ROOT/scripts/build_ptbr_mod.py" --iso "$ISO_SRC" --install-dir "$GAME_DIR" || true
  fi
fi
if command -v cygpath >/dev/null 2>&1; then
  GAME_DIR="$(cygpath -w "$GAME_DIR")"   # the exe wants E:\..., not /e/...
fi
export PUNISHER_GAME_DIR="${PUNISHER_GAME_DIR:-$GAME_DIR}"
exec game/build/punisher_recomp.exe "$@"
