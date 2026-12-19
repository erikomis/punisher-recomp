#!/bin/bash
# Clone xboxrecomp v0.19.0 into third_party/xboxrecomp and apply our patch.
#
#   scripts/setup_toolkit.sh            upstream sp00nznet/xboxrecomp + patch
#   TOOLKIT_FORK=1 scripts/setup_toolkit.sh
#                                       the erikomis/xboxrecomp fork, branch
#                                       "punisher" (the same changes, as commits)
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DIR="$ROOT/third_party/xboxrecomp"
UPSTREAM=https://github.com/sp00nznet/xboxrecomp.git
FORK=https://github.com/erikomis/xboxrecomp.git
BASE=e71693bb389e604cefd2f39dc35cc18b1a8ff5c2     # v0.19.0 "Out of Turn"
PATCH="$ROOT/patches/xboxrecomp-v0.19.0-punisher.patch"

if [ -d "$DIR/.git" ]; then
    echo "toolkit already at $DIR (delete it to start over)"; exit 0
fi
mkdir -p "$ROOT/third_party"
if [ "${TOOLKIT_FORK:-0}" = "1" ]; then
    git clone --branch punisher "$FORK" "$DIR"
else
    git clone "$UPSTREAM" "$DIR"
    git -C "$DIR" checkout -q "$BASE"
    git -C "$DIR" apply --index "$PATCH"
    echo "applied $(basename "$PATCH")"
fi
