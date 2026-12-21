#!/bin/bash
# Run the recompiled Punisher on macOS. Extra env vars pass through.
# Usage: scripts/run_mac.sh [seconds-limit]   (0 = no limit)
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
export PUNISHER_GAME_DIR="${PUNISHER_GAME_DIR:-$ROOT/game_files}"
export PUNISHER_ISO="${PUNISHER_ISO:-$HOME/Downloads/Punisher, The (USA)/Punisher, The (USA).iso}"
LANG_CHOICE="${PUNISHER_LANG:-pt-br}"
if [ "$LANG_CHOICE" = "en" ] || [ "$LANG_CHOICE" = "EN" ]; then
  if [ -f "$PUNISHER_GAME_DIR/data/tables.vpp" ] && [ ! -e "$PUNISHER_GAME_DIR/data.ptbr_off" ]; then
    mv "$PUNISHER_GAME_DIR/data" "$PUNISHER_GAME_DIR/data.ptbr_off"
  fi
else
  if [ -f "$PUNISHER_GAME_DIR/data.ptbr_off/tables.vpp" ]; then
    rmdir "$PUNISHER_GAME_DIR/data" 2>/dev/null || true
    mv "$PUNISHER_GAME_DIR/data.ptbr_off" "$PUNISHER_GAME_DIR/data"
  elif [ ! -f "$PUNISHER_GAME_DIR/data/tables.vpp" ] \
     && [ -f "$ROOT/mods/pt-br/strings_ptbr.json" ] && [ -f "$PUNISHER_ISO" ] \
     && command -v python3 >/dev/null 2>&1; then
    python3 "$ROOT/scripts/build_ptbr_mod.py" --iso "$PUNISHER_ISO" --install-dir "$PUNISHER_GAME_DIR" || true
  fi
fi
export RECOMP_AC97_READY="${RECOMP_AC97_READY:-1}"
export RECOMP_VBLANK="${RECOMP_VBLANK:-paced}"
export RECOMP_TITLE_KEVENTS="${RECOMP_TITLE_KEVENTS:-1}"
export RECOMP_GUEST_LOCK="${RECOMP_GUEST_LOCK:-1}"
LIMIT="${1:-0}"
if [ "$LIMIT" = "0" ]; then exec game/build/punisher_recomp; fi
game/build/punisher_recomp & pid=$!
for _ in $(seq 1 "$LIMIT"); do sleep 1; kill -0 $pid 2>/dev/null || break; done
kill -9 $pid 2>/dev/null; wait $pid 2>/dev/null; echo "EXIT $?"
