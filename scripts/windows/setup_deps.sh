#!/bin/bash
# Install the Windows build dependencies in one shot.
#
# Run this from an MSYS2 MINGW64 or UCRT64 shell, not from PowerShell or CMD:
#   scripts/windows/setup_deps.sh
#
# The Windows port uses the same GCC flags as the other hosts, so it builds
# with MinGW-w64 rather than MSVC. MSYS2 supplies matching SDL2, glslang and
# Vulkan packages, which keeps find_package(SDL2/glslang/Vulkan) simple. The
# MSYS2 environment (MSYSTEM) picks the matching package prefix: UCRT64 or
# MINGW64.
set -euo pipefail

case "${MSYSTEM:-}" in
  UCRT64)   PREFIX=mingw-w64-ucrt-x86_64 ;;
  MINGW64)  PREFIX=mingw-w64-x86_64 ;;
  *) echo "Run this from an MSYS2 UCRT64 or MINGW64 shell (not Git Bash or PowerShell)" >&2; exit 1 ;;
esac

pacman -S --needed --noconfirm \
  "${PREFIX}-toolchain" \
  "${PREFIX}-cmake" \
  "${PREFIX}-ninja" \
  "${PREFIX}-SDL2" \
  "${PREFIX}-glslang" \
  "${PREFIX}-vulkan-devel" \
  "${PREFIX}-python" \
  "${PREFIX}-python-pip"

echo "Dependencies ready (MSYSTEM=$MSYSTEM). Next:"
echo "  ISO='/path/to/Punisher, The (USA).iso' scripts/rebuild.sh"
echo "  scripts/run_windows.sh"
