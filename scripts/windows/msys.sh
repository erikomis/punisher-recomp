#!/bin/bash
# The steps scripts/windows/punisher.ps1 runs inside MSYS2 (UCRT64), one per
# call, its output going to setup.log:
#
#   check        0 when this MSYS2 has everything the build needs
#   first        after MSYS2's first start: stop the gpg agents it leaves
#   update-core  pacman -Syuu, first round (it may end this shell itself)
#   update       pacman -Syuu again, which finishes the update
#   install      the packages below
#
# pacman is tried again after 30 s and 90 s: MSYS2's mirrors answer a burst of
# downloads with "429 Too Many Requests". A lock an interrupted pacman left
# behind is removed when no pacman is running.
set -uo pipefail

U=mingw-w64-ucrt-x86_64
PKGS=("$U-gcc" "$U-cmake" "$U-ninja" "$U-pkgconf" "$U-sdl2-compat" "$U-glslang"
      "$U-vulkan-headers" "$U-vulkan-loader" "$U-openssl" "$U-python" "$U-python-capstone"
      git diffutils)
PACMAN_OPTS=(--noconfirm --disable-download-timeout)

unlock() {
    local lock=/var/lib/pacman/db.lck
    [ -e "$lock" ] || return 0
    if ! tasklist //FI "IMAGENAME eq pacman.exe" //FO CSV //NH 2>/dev/null | grep -qi '"pacman.exe"'; then
        rm -f "$lock" && echo "removed the lock an interrupted pacman left: $lock"
    fi
}
kill_agents() {
    gpgconf --homedir /etc/pacman.d/gnupg --kill all >/dev/null 2>&1 || true
}
pacman_retry() {
    local wait
    for wait in 30 90 0; do
        unlock
        pacman "$@" && return 0
        [ "$wait" = 0 ] && break
        echo "pacman failed (the servers may be busy): trying again in $wait s"
        sleep "$wait"
    done
    kill_agents
    return 1
}

case "${1:-}" in
    check)
        missing="$(pacman -T "${PKGS[@]}")"
        [ -z "$missing" ] || { echo "missing: $missing"; exit 1; }
        for t in gcc cmake ninja glslang git cmp python3 cygpath; do
            command -v "$t" >/dev/null || { echo "missing: $t"; exit 1; }
        done
        python3 -c 'import capstone, sys; print("python", sys.version.split()[0], "capstone", capstone.__version__)' \
            || { echo "python3 can't import capstone"; exit 1; }
        echo "MSYS2 ready: $(cygpath -w /)"
        ;;
    first)
        kill_agents
        ;;
    update-core)
        unlock
        pacman -Syuu "${PACMAN_OPTS[@]}"
        rc=$?
        kill_agents
        exit $rc
        ;;
    update)
        pacman_retry -Syuu "${PACMAN_OPTS[@]}" || exit 1
        kill_agents
        ;;
    install)
        pacman_retry -S --needed "${PACMAN_OPTS[@]}" "${PKGS[@]}" || exit 1
        kill_agents
        ;;
    *)
        echo "usage: $0 check|first|update-core|update|install"; exit 2 ;;
esac
