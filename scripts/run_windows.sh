#!/bin/bash
# Run the recompiled Punisher on Windows with Vulkan.
# Run from the MSYS2 MINGW64 shell. Extra env vars pass through.
#   scripts/run_windows.sh
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
GAME_DIR="$ROOT/game_files"
if command -v cygpath >/dev/null 2>&1; then
  GAME_DIR="$(cygpath -w "$GAME_DIR")"   # the exe wants E:\..., not /e/...
fi
export PUNISHER_GAME_DIR="${PUNISHER_GAME_DIR:-$GAME_DIR}"
exec game/build/punisher_recomp.exe "$@"
