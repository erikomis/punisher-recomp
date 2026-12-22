#!/bin/bash
# The Punisher for macOS: build it from your own disc once, then play.
#
#   ./punisher.sh --prepare --game <disc.iso | extracted folder>
#   ./punisher.sh --play    --game <disc.iso | extracted folder>
#
# This is the one program RecompLauncher runs (recomplauncher.json): the
# setup step is --prepare, Play is --play. It works the same by hand.
#
# --prepare checks the copy, installs what the build needs with Homebrew,
# then runs scripts/rebuild.sh (toolkit, venv, extract, analyse, lift,
# build) into this folder. It never opens a window and prints
# "progress <0..1> <text>" lines. When the game in this folder was already
# built from the same sources and the same default.xbe it prints
# "progress 1 Already built" and stops.
#
# --play runs game/build/punisher_recomp with:
#   - the disc: PUNISHER_ISO, or the extracted folder as PUNISHER_GAME_DIR;
#   - everything the game writes in one data folder: RECOMPLAUNCHER_DATA
#     when the launcher sets it, else ~/Library/Application Support/
#     punisher-recomp. Saves in hdd/ (PUNISHER_HDD_DIR), the shader cache in
#     cache/, the log in logs/;
#   - the options in <data>/settings.ini (key=value lines, the launcher's
#     Settings tab writes them). A variable already set in the environment
#     wins over the file;
#   - the language (settings.ini language=en|pt-br): Brazilian Portuguese is
#     an overlay built from the disc into <data>/cache/pt-br (menus, text
#     tables, subtitles and tutorials), laid under the mods;
#   - mods: every folder in <data>/mods is one mod, its files laid out like
#     the disc (a mod's media/foo.xbr replaces the disc's media/foo.xbr).
#     They are linked over the disc in <data>/cache/gamedir; when two mods
#     have the same file, the one whose folder name sorts last wins. A mod
#     folder whose name starts with "." or "_" is skipped (turned off).
#
# Exit codes (also in recomplauncher.json):
#   0 ok, 2 bad arguments, 40 wrong copy, 41 the Mac needs something first,
#   42 a download failed, 43 the build failed, 44 already running,
#   45 not built yet, 46 not enough disk space.
set -uo pipefail

ROOT="$(cd "$(dirname "$0")" && pwd)"
BIN="$ROOT/game/build/punisher_recomp"
STAMP="$ROOT/game/build/.punisher-build"
TITLE_ID="54510018"
NEED_KB=$((4 * 1024 * 1024))            # about 4 GB for the lift and the build

# GUI apps start with a bare PATH; the build tools live in Homebrew's.
export PATH="/opt/homebrew/bin:/usr/local/bin:$PATH"

MODE="" GAME=""
while [ $# -gt 0 ]; do
    case "$1" in
        --prepare) MODE=prepare ;;
        --play)    MODE=play ;;
        --game)    shift; GAME="${1:-}" ;;
        --game=*)  GAME="${1#--game=}" ;;
        -h|--help) sed -n '2,36p' "$0"; exit 0 ;;
        *) echo "unknown argument: $1 (see --help)"; exit 2 ;;
    esac
    shift
done
[ -n "$MODE" ] || { echo "usage: $0 --prepare|--play --game <disc.iso | folder>"; exit 2; }
# A full path, since the setup changes folder before it reads the copy again.
case "$GAME" in
    ""|/*) ;;
    *) [ -e "$GAME" ] && GAME="$(cd "$(dirname "$GAME")" && pwd)/$(basename "$GAME")" ;;
esac

DATA="${RECOMPLAUNCHER_DATA:-$HOME/Library/Application Support/punisher-recomp}"
mkdir -p "$DATA/logs" "$DATA/hdd" "$DATA/cache" "$DATA/mods"

LAST=0
progress() {    # progress <0..1> <text>; never goes back
    if LC_ALL=C awk -v a="$1" -v b="$LAST" 'BEGIN { exit !(a + 0 >= b + 0) }'; then LAST="$1"; fi
    echo "progress $LAST ${*:2}"
}
fail() {        # fail <code> <line for the player>
    local code="$1"; shift
    echo "$*"
    exit "$code"
}
wrong_copy() {
    echo "wrong-input game $*"
    fail 40 "$*"
}

# ── The copy ─────────────────────────────────────────────────────────────
# Sets KIND (iso|folder). An Xbox disc image has the XDVDFS volume
# descriptor 0x10000 into its game partition: at 0 in a trimmed XISO, further
# in on a full disc dump (XGD1 0x18300000, XGD2 0xFD90000 or 0x89D80000,
# XGD3 0x2080000: the offsets extract_xbe.py and the toolkit's xiso_vfs.c
# try).
XDVD_OFF=""
check_copy() {
    [ -n "$GAME" ] || wrong_copy "No copy of the game was given. Pick your disc image (.iso) of The Punisher (USA)."
    if [ -d "$GAME" ]; then
        KIND=folder
        [ -f "$GAME/default.xbe" ] || wrong_copy "That folder has no default.xbe. Pick your disc image (.iso), or the folder with the disc's files in it."
        return
    fi
    [ -f "$GAME" ] || wrong_copy "Your copy can no longer be found ($GAME). Pick it again."
    KIND=iso
    for part in 0 405798912 265879552 2312634368 34078720; do
        off=$((part + 65536))
        if [ "$(dd if="$GAME" bs=1 skip="$off" count=20 2>/dev/null)" = "MICROSOFT*XBOX*MEDIA" ]; then
            XDVD_OFF=$off; return
        fi
    done
    wrong_copy "That file isn't an original Xbox disc image. Pick your disc image (.iso) of The Punisher (USA)."
}

# The title ID in an XBE's certificate: base address at 0x104, certificate
# address at 0x118, title ID 8 bytes into the certificate.
u32() { od -An -tu4 -j "$2" -N4 "$1" 2>/dev/null | tr -d ' '; }
xbe_title_id() {
    local base cert
    base=$(u32 "$1" 260); cert=$(u32 "$1" 280)
    [ -n "$base" ] && [ -n "$cert" ] && [ "$cert" -gt "$base" ] || return 1
    printf '%08X' "$(u32 "$1" $((cert - base + 8)))"
}

# ── The data folder's settings → the game's environment ─────────────────
setenv_default() {    # setenv_default NAME value: only when not already set
    if [ -z "${!1+x}" ] && [ -n "$2" ]; then export "$1=$2"; fi
}
apply_settings() {
    local f="$DATA/settings.ini" line k v
    [ -f "$f" ] || return 0
    while IFS= read -r line || [ -n "$line" ]; do
        line="${line%%#*}"; line="${line%%;*}"
        case "$line" in *=*) ;; *) continue ;; esac
        k="$(echo "${line%%=*}" | tr -d '[:space:]')"
        v="$(echo "${line#*=}" | sed -e 's/^[[:space:]]*//' -e 's/[[:space:]]*$//' -e 's/^"\(.*\)"$/\1/')"
        case "$k" in
            resolution) case "$v" in 480p|720p|1080p|1440p|4k|4K|x[1-8]) setenv_default PUNISHER_RES "$v" ;; esac ;;
            fullscreen) case "$v" in 0|1) setenv_default RECOMP_FULLSCREEN "$v" ;; esac ;;
            window_scale) case "$v" in [1-8]) setenv_default PUNISHER_WINDOW_SCALE "$v" ;; esac ;;
            vsync) case "$v" in 0|1) setenv_default RECOMP_PRESENT_VSYNC "$v" ;; esac ;;
            msaa) case "$v" in 1|2|4|8) setenv_default PUNISHER_MSAA "$v" ;; esac ;;
            smaa) case "$v" in 0|1) setenv_default PUNISHER_SMAA "$v" ;; esac ;;
            aniso) case "$v" in 1|2|4|8|16) setenv_default RECOMP_GL_ANISO "$v" ;; esac ;;
            widescreen) case "$v" in 0|1) setenv_default RECOMP_WIDESCREEN "$v" ;; esac ;;
            mute) case "$v" in 0|1) setenv_default RECOMP_MUTE "$v" ;; esac ;;
            language) case "$v" in en|EN) setenv_default PUNISHER_LANG en ;;
                                   pt-br|pt-BR|ptbr|pt) setenv_default PUNISHER_LANG pt-br ;; esac ;;
        esac
    done < "$f"
    # Big Picture mode starts full screen unless the player chose otherwise.
    if [ "${RECOMPLAUNCHER_MODE:-}" = "bigpicture" ]; then setenv_default RECOMP_FULLSCREEN 1; fi
}

# ── Mods: <data>/mods/<mod>/<disc path> over the disc ───────────────────
mod_list() {
    local d
    for d in "$DATA/mods"/*/; do
        [ -d "$d" ] || continue
        case "$(basename "$d")" in .*|_*) continue ;; esac
        echo "${d%/}"
    done | LC_ALL=C sort
}
# Mods are other people's files, so only real folders and real files are
# taken from them: a symlink inside a mod could point anywhere on the Mac,
# and following one -- or a folder a symlink stands in for -- would have the
# overlay link or create things outside $DATA/cache/gamedir. Names are read
# NUL-separated, so no file name can split into two paths.
inside_overlay() {    # inside_overlay <path>: no part of it below <into> is a symlink
    local into="$1" rel="$2" part=""
    local IFS=/
    for seg in $rel; do
        [ -z "$seg" ] || [ "$seg" = . ] && continue
        [ "$seg" = .. ] && return 1
        part="$part/$seg"
        [ -L "$into$part" ] && return 1
    done
    return 0
}
link_tree() {         # link_tree <from> <into>: mirror folders, link files
    local from="$1" into="$2" rel
    (cd "$from" && find . -type d -print0) | while IFS= read -r -d '' rel; do
        rel="${rel#./}"
        inside_overlay "$into" "$rel" || { echo "[MODS] skipped $from/$rel (a link in the way)" >&2; continue; }
        mkdir -p "$into/$rel"
    done
    (cd "$from" && find . -type f ! -name '.DS_Store' -print0) | while IFS= read -r -d '' rel; do
        rel="${rel#./}"
        case "$(printf '%s' "$rel" | tr '[:upper:]' '[:lower:]')" in default.xbe) continue ;; esac
        inside_overlay "$into" "$(dirname "$rel")" || { echo "[MODS] skipped $from/$rel (a link in the way)" >&2; continue; }
        [ -d "$into/$rel" ] && [ ! -L "$into/$rel" ] && { echo "[MODS] skipped $from/$rel (a folder there)" >&2; continue; }
        ln -sfn "$from/$rel" "$into/$rel"
    done
}
# ── Brazilian Portuguese: built from the player's own disc ──────────────
# scripts/build_ptbr_mod.py reads the text tables and the level archives
# from the disc, puts the translations in mods/pt-br/*.json into them and
# writes the changed files to <data>/cache/pt-br, laid out like the disc.
# Built again when the translations, the builder or the copy change.
PTBR="$DATA/cache/pt-br"
ptbr_want() {
    { cat "$ROOT/scripts/build_ptbr_mod.py" "$ROOT"/mods/pt-br/*.json 2>/dev/null
      echo "$GAME"; ls -lnd "$GAME" 2>/dev/null | awk '{ print $5 }'; } | shasum | cut -c1-40
}
ptbr_build() {      # ptbr_build: 0 when the overlay is there and current
    local want; want="$(ptbr_want)"
    [ "$(cat "$PTBR/.punisher-ptbr" 2>/dev/null)" = "$want" ] && [ -f "$PTBR/data/tables.vpp" ] && return 0
    command -v python3 >/dev/null 2>&1 || return 1
    rm -rf "$PTBR" "$PTBR.new"
    if python3 "$ROOT/scripts/build_ptbr_mod.py" --iso "$GAME" --mod-dir "$ROOT/mods/pt-br" \
            --out "$PTBR.new/data/tables.vpp" >> "$DATA/logs/pt-br.log" 2>&1 \
       && [ -f "$PTBR.new/data/tables.vpp" ]; then
        mv "$PTBR.new" "$PTBR" && echo "$want" > "$PTBR/.punisher-ptbr"
        return 0
    fi
    rm -rf "$PTBR.new"
    return 1
}
lang_overlay() {    # the language overlay to lay under the mods, if any
    [ "${PUNISHER_LANG:-en}" = pt-br ] || return 0
    if ptbr_build; then
        echo "$PTBR"
    else
        echo "[LANG] couldn't build the Portuguese text (logs/pt-br.log says why): playing in English" >&2
    fi
}

game_dir_with_mods() {    # game_dir_with_mods <base dir> <copy whole base?>
    local base="$1" whole="$2" mods over="$DATA/cache/gamedir" m n=0
    # The language first, so that a mod with the same file wins over it.
    mods="$({ lang_overlay; mod_list; } | sed '/^$/d')"
    if [ -z "$mods" ]; then rm -rf "$over"; echo "$base"; return; fi
    rm -rf "$over"; mkdir -p "$over"
    if [ "$whole" = 1 ]; then
        link_tree "$base" "$over"
    elif [ -f "$base/gamecontrollerdb.txt" ]; then
        ln -sfn "$base/gamecontrollerdb.txt" "$over/gamecontrollerdb.txt"
    fi
    ln -sfn "$base/default.xbe" "$over/default.xbe"
    while IFS= read -r m; do
        link_tree "$m" "$over"; n=$((n + 1))
        echo "[MODS] $(basename "$m")" >&2
    done <<< "$mods"
    echo "[MODS] $n mod(s) over the disc in $over" >&2
    echo "$over"
}

# ── Play ─────────────────────────────────────────────────────────────────
play() {
    [ -x "$BIN" ] || fail 45 "The game isn't built yet. Set it up again on the game's page (the first build takes 10 to 30 minutes)."
    if pgrep -f -- "$(printf '%s' "$BIN" | sed 's/[][\.*^$(){}+?|]/\\&/g')" >/dev/null 2>&1; then
        fail 44 "The Punisher is already running. Close it, then try again."
    fi
    if [ -d "$DATA/.prepare.lock" ]; then
        fail 44 "The Punisher is being set up. Wait for the setup to finish, then try again."
    fi
    check_copy
    apply_settings          # before the overlay: it says the language
    local dir
    if [ "$KIND" = folder ]; then
        dir="$(game_dir_with_mods "$(cd "$GAME" && pwd)" 1)"
        unset PUNISHER_ISO
    else
        [ -f "$ROOT/game_files/default.xbe" ] || fail 45 "The game isn't built yet. Set it up again on the game's page."
        dir="$(game_dir_with_mods "$ROOT/game_files" 0)"
        export PUNISHER_ISO="$GAME"
    fi
    export PUNISHER_GAME_DIR="$dir"
    export PUNISHER_HDD_DIR="$DATA/hdd"
    export JSRF_SAVE_DIR="$DATA/cache"         # the shader cache: <this>/shaders
    [ -f "$DATA/gamecontrollerdb.txt" ] && setenv_default PUNISHER_CONTROLLER_DB "$DATA/gamecontrollerdb.txt"
    # The same defaults as scripts/run_mac.sh.
    setenv_default RECOMP_AC97_READY 1
    setenv_default RECOMP_VBLANK paced
    setenv_default RECOMP_TITLE_KEVENTS 1
    setenv_default RECOMP_GUEST_LOCK 1

    # The last two sessions' logs: game.log and game.1.log.
    [ -f "$DATA/logs/game.log" ] && mv -f "$DATA/logs/game.log" "$DATA/logs/game.1.log"
    cd "$ROOT" || exit 1
    exec "$BIN" > "$DATA/logs/game.log" 2>&1
}

# ── Prepare ──────────────────────────────────────────────────────────────
LOCK="$DATA/.prepare.lock"
take_lock() {
    if ! mkdir "$LOCK" 2>/dev/null; then
        local pid; pid="$(cat "$LOCK/pid" 2>/dev/null)"
        if [ -n "$pid" ] && kill -0 "$pid" 2>/dev/null; then
            fail 44 "Another setup of The Punisher is running. Wait for it to finish, then try again."
        fi
        rm -rf "$LOCK"; mkdir "$LOCK" || fail 44 "Couldn't lock the setup ($LOCK)."
    fi
    echo $$ > "$LOCK/pid"
    trap 'rm -rf "$LOCK"' EXIT
}

source_hash() {     # what the build is made from, besides the disc
    (cd "$ROOT" && find game/CMakeLists.txt game/src scripts patches -type f \
        ! -path 'game/src/recomp/gen/*' ! -name '.DS_Store' 2>/dev/null \
        | LC_ALL=C sort | xargs shasum 2>/dev/null | shasum | cut -c1-40)
}

# run_step <from> <to> <text> <cmd...>: output to setup.log; progress for
# CMake's "[ NN%]" lines, and a heartbeat at least every minute.
run_step() {
    local from="$1" to="$2" text="$3"; shift 3
    progress "$from" "$text"
    echo "== $text: $*" >> "$SETUP_LOG"
    local start; start="$(wc -l < "$SETUP_LOG" | tr -d ' ')"
    "$@" >> "$SETUP_LOG" 2>&1 &
    local pid=$! n=0 pct
    while kill -0 "$pid" 2>/dev/null; do
        sleep 5; n=$((n + 1))
        pct="$(tail -n +$((start + 1)) "$SETUP_LOG" 2>/dev/null | grep -oE '^\[ *[0-9]+%\]' | tail -1 | tr -dc '0-9')"
        if [ -n "$pct" ]; then
            progress "$(LC_ALL=C awk -v a="$from" -v b="$to" -v p="$pct" 'BEGIN { printf "%.3f", a + (b - a) * p / 100 }')" "$text ($pct%)"
        elif [ $((n % 12)) -eq 0 ]; then
            progress "$LAST" "$text (still working, $((n / 12)) min)"
        fi
    done
    wait "$pid"
}

need_clt() {
    if ! xcode-select -p >/dev/null 2>&1; then
        xcode-select --install >/dev/null 2>&1 || true
        fail 41 "Apple's Command Line Tools are needed to build the game. Their installer has opened: finish it, then set the game up again."
    fi
}
need_tools() {
    need_clt
    local brew=""
    for b in /opt/homebrew/bin/brew /usr/local/bin/brew; do [ -x "$b" ] && { brew="$b"; break; }; done
    local missing="" f
    for f in cmake sdl2 openssl@3 python@3.12; do
        if [ -n "$brew" ]; then
            "$brew" list --versions "$f" >/dev/null 2>&1 || missing="$missing $f"
        else
            missing="$missing $f"
        fi
    done
    [ -z "$missing" ] && return 0
    [ -n "$brew" ] || fail 41 "The build needs CMake, SDL2, OpenSSL 3 and Python 3.12 from Homebrew. Install Homebrew (https://brew.sh), then set the game up again."
    progress 0.06 "Installing the build tools with Homebrew:$missing"
    # shellcheck disable=SC2086
    HOMEBREW_NO_AUTO_UPDATE=1 "$brew" install $missing >> "$SETUP_LOG" 2>&1 \
        || fail 42 "Homebrew couldn't install$missing. Check the internet connection and set the game up again; setup.log in the logs folder says why."
}

prepare() {
    SETUP_LOG="$DATA/logs/setup.log"
    : > "$SETUP_LOG"
    take_lock
    progress 0 "Checking your copy"
    check_copy

    # default.xbe and its title ID, before anything is installed.
    # A fresh private folder (0700, random name, refused if it exists), so
    # nothing planted under a guessable name in /tmp is written through.
    tmp=""
    tmp="$(mktemp -d "${TMPDIR:-/tmp}/punisher-prepare.XXXXXX")" \
        || fail 46 "Couldn't make a temporary folder. Check the free space and try again."
    trap 'rm -rf "$LOCK" "$tmp"' EXIT
    local xbe="$tmp/default.xbe"
    if [ "$KIND" = folder ]; then
        cp "$GAME/default.xbe" "$xbe"
    else
        need_clt            # extract_xbe.py needs Python, which comes with them
        python3 "$ROOT/scripts/extract_xbe.py" "$GAME" "$tmp" >> "$SETUP_LOG" 2>&1 \
            || wrong_copy "Couldn't read default.xbe from that disc image. Pick your own dump of The Punisher (USA) again."
    fi
    local tid; tid="$(xbe_title_id "$xbe")" || tid="?"
    [ "$tid" = "$TITLE_ID" ] || wrong_copy "That's not The Punisher (USA): its title ID is $tid, this port needs $TITLE_ID. Pick your own disc image of The Punisher (USA)."

    local want; want="$(source_hash) $(shasum "$xbe" | cut -c1-40)"
    if [ -x "$BIN" ] && [ "$(cat "$STAMP" 2>/dev/null)" = "$want" ]; then
        rm -rf "$tmp"
        progress 1 "Already built"
        exit 0
    fi

    need_tools
    local avail; avail="$(df -k "$ROOT" | awk 'NR == 2 { print $4 }')"
    if [ -n "$avail" ] && [ "$avail" -lt "$NEED_KB" ] && [ ! -d "$ROOT/game/src/recomp/gen" ]; then
        fail 46 "There isn't enough free disk space: the build needs about 4 GB. Free some up, then set the game up again."
    fi
    rm -f "$STAMP"
    cd "$ROOT" || exit 1
    chmod +x scripts/*.sh 2>/dev/null

    # The toolkit: cloned once, again when the patch changes.
    local tk="$ROOT/third_party/xboxrecomp" patch_sha
    patch_sha="$(cat patches/*.patch | shasum | cut -c1-40)"
    if [ -d "$tk" ] && [ "$(cat "$ROOT/third_party/.punisher-patch" 2>/dev/null)" != "$patch_sha" ]; then
        rm -rf "$tk" "$ROOT/game/src/recomp/gen" "$ROOT/game/build"
    fi
    if [ ! -d "$tk/.git" ]; then
        run_step 0.10 0.15 "Downloading the xboxrecomp toolkit" bash scripts/setup_toolkit.sh \
            || fail 42 "Couldn't download the xboxrecomp toolkit from GitHub. Check the internet connection and set the game up again."
        echo "$patch_sha" > "$ROOT/third_party/.punisher-patch"
    fi
    if [ ! -x "$ROOT/.venv/bin/python" ]; then
        run_step 0.15 0.20 "Setting up Python (capstone)" bash scripts/rebuild.sh venv \
            || { rm -rf "$ROOT/.venv"; fail 42 "Couldn't set up Python 3.12 with capstone. Check the internet connection and set the game up again; setup.log in the logs folder says why."; }
    fi

    # default.xbe into game_files/. A different one means lifting again.
    mkdir -p "$ROOT/game_files"
    if ! cmp -s "$xbe" "$ROOT/game_files/default.xbe"; then
        rm -rf "$ROOT/game/src/recomp/gen"
    fi
    if [ "$KIND" = folder ]; then
        cp "$xbe" "$ROOT/game_files/default.xbe"
    else
        export ISO="$GAME"
        run_step 0.20 0.22 "Reading your disc" bash scripts/rebuild.sh extract \
            || fail 43 "Couldn't read the disc image. setup.log in the logs folder says why."
    fi
    rm -rf "$tmp"

    local lift_want lift_stamp="$ROOT/game/src/recomp/gen/.punisher-lift"
    lift_want="$(cat "$ROOT/game_files/default.xbe" game/src/recomp_manual.c patches/*.patch | shasum | cut -c1-40)"
    if [ "$(cat "$lift_stamp" 2>/dev/null)" != "$lift_want" ]; then
        rm -rf "$ROOT/game/src/recomp/gen"
        run_step 0.22 0.35 "Analysing the game's code" bash scripts/rebuild.sh analyse \
            || fail 43 "Analysing the game's code failed. Set the game up again; setup.log in the logs folder says why."
        run_step 0.35 0.55 "Translating the game's code to C (about 11,000 functions)" bash scripts/rebuild.sh lift \
            || fail 43 "Translating the game's code failed. Set the game up again; setup.log in the logs folder says why."
        ls "$ROOT/game/src/recomp/gen/"*.c >/dev/null 2>&1 \
            || fail 43 "Translating the game's code made no files. game_files/recomp_log.txt says why."
        echo "$lift_want" > "$lift_stamp"
    fi

    # The Portuguese text, now, so switching the language later is instant.
    # Not needed to play in English, so a failure here stops nothing.
    progress 0.55 "Building the Portuguese text from your disc"
    ptbr_build || echo "== the Portuguese text couldn't be built; logs/pt-br.log says why" >> "$SETUP_LOG"

    export JOBS="${JOBS:-$(sysctl -n hw.ncpu 2>/dev/null || echo 4)}"
    run_step 0.55 0.99 "Building the game for your Mac" bash scripts/rebuild.sh build \
        || fail 43 "Building the game failed. Set it up again: it continues where it stopped. setup.log in the logs folder says why."
    [ -x "$BIN" ] || fail 43 "The build finished without making the game. setup.log in the logs folder says why."
    echo "$want" > "$STAMP"
    progress 1 "Ready to play"
}

case "$MODE" in
    prepare) prepare ;;
    play)    play ;;
esac
