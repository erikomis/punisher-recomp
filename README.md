# The Punisher — static recompilation (macOS, Android, Windows)

<a href="https://recomplauncher.com/game/punisher-recomp"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>

🌐 **English** · [Português (BR)](README.pt-BR.md)

A native port of **The Punisher** (original Xbox, 2005, THQ/Volition, USA,
Title ID `54510018`, XDK 5849) to **macOS/arm64**. It is built by static
recompilation: the game's x86 code is translated to C and compiled into a
native executable. It is not an emulator. Graphics run on Metal on macOS
and on Vulkan on Android/arm64 and Windows/x64, all through the same NV2A
front-end.

**The first mission is playable.** The game:

- boots and plays the intro movies;
- shows the menus and lets you create a profile;
- plays the in-engine interrogation cutscene;
- drops you into the first level (the New York crack-house alley) with the
  third-person player, enemies, the HUD, audio and input working.

It runs at a steady 60 fps at 1080p on an M4 Pro, and at 60 fps in
gameplay on an Android tablet. The text is in Brazilian Portuguese by
default, built from your own disc; English is one switch away.

What is done and what comes next is in [ROADMAP.md](ROADMAP.md).

> **No game data is included.** You need your own copy of the game, as an
> XISO image of the original disc. The build extracts the executable from
> that image, and at run time the game reads its data straight from it.

## Status

| Area | State |
|---|---|
| Boot, intro movies, menus, profiles | ✅ |
| In-engine cutscenes | ✅ characters render (fixed-function skinning) |
| First level: movement, camera, shooting, HUD | ✅ |
| Audio (music, effects, voices) | ✅ clean in menus and gameplay. Some loud moments of the intro movie clip briefly |
| Mouse and keyboard (Mac, Windows) | ✅ mouse aim (turns the camera directly), the PC version's key layout, key prompts, on by default, beside a controller |
| Controllers (Xbox, PlayStation, Switch Pro, 8BitDo, MFi) | ⚠️ supported through SDL2, but not yet tested on real hardware |
| Stability | ✅ the Start/rumble hang is fixed (the USB completion raced the title; the toolkit's DISPATCH gate is on). Six long runs on the Mac, 3×400 s pausing non-stop and 3×11 min of play, all clean |
| Later levels | ❓ not played yet |
| Android (Vulkan) | 🚧 plays: **60 fps locked in gameplay**, including the heaviest frame of the first level (6,459 draws), at 720p class (1280×960) with MSAA 4x and on-screen controls. In-engine cutscenes run at 45–57 fps and the tablet warms up to about 80 °C; both are being worked on. Built here only for now: an APK built from your own disc comes next |
| Windows (Vulkan) | ✅ plays: title, profiles, apartment menu, War Zone mission (loading, cutscenes, first-mission gameplay and movement) verified at 720p with keyboard input. 58-60 fps in menus and cutscenes; the first seconds of a mission hitch (40-55 fps) while shaders and textures are built/loaded and settle at 60. MinGW-w64 build, same Vulkan back end as Android; disc files must be extracted (the toolkit's ISO VFS is POSIX-only). See [docs/WINDOWS_NOTES.md](docs/WINDOWS_NOTES.md) |

| Brazilian Portuguese | ✅ menus, the seven text tables (1,356 strings) and 2,183 subtitles and tutorials in 97 level archives. Rebuilt from your own disc by [`scripts/build_ptbr_mod.py`](scripts/build_ptbr_mod.py); `PUNISHER_LANG=en` plays the original English. On RecompLauncher it is the Language setting (English by default) |
| Installer (macOS, Windows) | ✅ double-click `Instalar The Punisher (Mac).command` or `Instalar The Punisher (Windows).bat`: pick the ISO, language, resolution, MSAA and widescreen; it builds the game and puts a shortcut on the Desktop |
| Releases | v0.1.0 for macOS (2026-12-19). Android and Windows not yet |

Graphics options:

- internal resolution from 480p up to 4K;
- MSAA (4x by default);
- optional SMAA;
- 16x anisotropic filtering.

## Play from RecompLauncher

[RecompLauncher](https://recomplauncher.com/game/punisher-recomp) installs
the port, builds it from your own disc and starts it:

1. Install The Punisher from RecompLauncher.
2. Pick your disc image (`.iso`: an XISO or a full dump of the USA disc) or a
   folder with the disc's files. The launcher checks it and, for the known
   USA XISO, shows it as verified.
3. Setup builds the game on your computer, once: 10 to 30 minutes and about
   4 GB. On a Mac, macOS may ask to install Apple's Command Line Tools; CMake,
   SDL2, OpenSSL and Python 3.12 are installed with Homebrew. On Windows the
   compiler, CMake, SDL2, Vulkan and Python come from MSYS2: setup downloads
   its own copy the first time into `C:\punisher-recomp-tools` (about
   1.5 GB, an MSYS2 you already have is never changed) and copies the
   disc's files next to the game (about 3 GB).
4. Press Play. Language (English or Brazilian Portuguese), resolution,
   window, V-Sync, MSAA, SMAA, texture filtering and sound are on the game's
   Settings tab. Portuguese is built from your disc the first time you play
   with it, in a few seconds, into the data folder's `cache/pt-br`. Saves are backed up after every
   session, and mods from [GameBanana](https://gamebanana.com/games/14461)
   install from its Mods tab.

The launcher only runs [`punisher.sh`](punisher.sh) on a Mac and
[`punisher.cmd`](punisher.cmd) on Windows, as described in
[`recomplauncher.json`](recomplauncher.json). `punisher.cmd` finds or
installs MSYS2 ([`scripts/windows/punisher.ps1`](scripts/windows/punisher.ps1))
and runs the same `punisher.sh` in it. They work the same by hand:

```sh
./punisher.sh --prepare --game "/path/to/Punisher, The (USA).iso"   # build once
./punisher.sh --play    --game "/path/to/Punisher, The (USA).iso"   # play
```

```bat
punisher.cmd --prepare --game "D:\Games\Punisher, The (USA).iso"
punisher.cmd --play    --game "D:\Games\Punisher, The (USA).iso"
```

`--prepare` checks the disc (an original Xbox image, title ID `54510018`),
then runs the `scripts/rebuild.sh` steps below. When the game was already
built from the same sources and the same `default.xbe`, it stops at once.

`--play` keeps everything the game writes in one data folder: the
launcher's (`RECOMPLAUNCHER_DATA`), or `~/Library/Application
Support/punisher-recomp` (`%APPDATA%\punisher-recomp` on Windows) by hand.

| In the data folder | What it is |
|---|---|
| `settings.ini` | The options, one `key=value` a line: `resolution` (`480p` … `4k`), `fullscreen` (0/1), `window_scale` (1–4), `vsync`, `msaa` (1/2/4/8), `smaa`, `aniso` (1–16), `widescreen` (0: 4:3, 1: 16:9), `mute`. An environment variable from the table under Playing wins over the file. |
| `hdd/` | The Xbox hard disk: saves in `hdd/UDATA` (`PUNISHER_HDD_DIR`). |
| `mods/` | One folder per mod, its files laid out like the disc's (`mods/<mod>/data/movies/intro.bik` replaces the disc's `data/movies/intro.bik`). When two mods have the same file, the folder whose name sorts last wins. A folder starting with `_` is turned off. |
| `cache/` | The shader cache, and the disc-plus-mods folder the game reads. |
| `logs/` | `game.log` (the last session), `game.1.log` and `setup.log`. |

`scripts/package-recomplauncher.sh <version>` makes the release zips,
`out/punisher-recomp-<version>-macos-arm64.zip` and
`out/punisher-recomp-<version>-windows-x64.zip`, with `recomplauncher.json`
and the system's program at the top and no game data.

## Requirements

- A Mac with Apple silicon.
- Xcode Command Line Tools.
- CMake 3.20 or newer.
- Homebrew `sdl2` and `openssl@3`.
- Python 3.12. `scripts/rebuild.sh` creates `.venv` and installs `capstone`
  into it.
- About 3 GB of free disk space for the generated C and the build.

Windows (MSYS2 **MINGW64** shell), using Vulkan:

- MSYS2 packages from `scripts/windows/setup_deps.sh`: MinGW-w64 GCC, CMake,
  Ninja, `SDL2`, `glslang` and `vulkan-devel`.
- A Vulkan 1.3 GPU and driver.
- Python 3.12 on `PATH`; the venv is created under `.venv\Scripts`.
- The disc extracted into `game_files\` (see the note in
  [docs/WINDOWS_NOTES.md](docs/WINDOWS_NOTES.md)).

## Building

```sh
ISO="/path/to/Punisher, The (USA).iso" scripts/rebuild.sh
```

On Windows, from the MSYS2 MINGW64 shell, after `scripts/windows/setup_deps.sh`:

```sh
ISO="E:/games/Punisher, The (USA).iso" scripts/rebuild.sh
# -> game/build/punisher_recomp.exe
```

`scripts/rebuild.sh` runs the steps below in order. You can run any of them
on its own by name, for example `scripts/rebuild.sh lift build`.

| Step | What it does |
|---|---|
| `toolkit` | [`scripts/setup_toolkit.sh`](scripts/setup_toolkit.sh) clones [xboxrecomp](https://github.com/sp00nznet/xboxrecomp) v0.19.0 into `third_party/xboxrecomp` and applies [`patches/xboxrecomp-v0.19.0-punisher.patch`](patches/). With `TOOLKIT_FORK=1` it clones the [erikomis/xboxrecomp](https://github.com/erikomis/xboxrecomp) fork instead (branch `punisher`), which holds the same changes as commits. |
| `venv` | Creates the Python 3.12 virtualenv with capstone. |
| `extract` | [`scripts/extract_xbe.py`](scripts/extract_xbe.py) copies `default.xbe` and the disc's file list out of the ISO into `game_files/`. |
| `analyse` | Runs the toolkit's analysis passes: XBE parser, disassembly, function identification and ABI analysis. |
| `lift` | Translates the game's x86 code to C in `game/src/recomp/gen/`: about 11,000 functions, 250 per file. |
| `build` | Runs CMake and produces `game/build/punisher_recomp`. |

## Playing

```sh
PUNISHER_ISO="/path/to/Punisher, The (USA).iso" scripts/run_mac.sh
```

On Windows, from the same MSYS2 shell: `scripts/run_windows.sh`. Settings,
saves, logs and shader caches go under `%APPDATA%\punisher-recomp`; see
[docs/WINDOWS_NOTES.md](docs/WINDOWS_NOTES.md).

**Mouse and keyboard** (Mac and Windows). The mouse aims as soon as the
game's window has the focus, and the pointer stays hidden, in a window or
in full screen. It turns the camera directly, by the same angle for the
same movement however fast you move it, inside the game's own up/down
limits; in fine aim the view zooms in and the mouse turns less with it, so
it moves the picture as far as before. Switching to another app (Cmd-Tab,
Alt-Tab) or minimising gives the pointer back; coming back takes it again.
A controller keeps working alongside, and moving the mouse in a menu does
nothing. The button prompts follow the device you used last: with the
keyboard and mouse the game shows the keys (`[E]`, `SPC`, `LMB` ...) where
it would show A, B or X, and the Xbox buttons again as soon as you touch a
controller. Keys go by their position, so on an AZERTY keyboard W A S D is
Z Q S D (the prompts name the keys of your layout).

The layout follows the PC version's own defaults (2005) wherever the Xbox
game has the action:

| Action | Key | Xbox pad |
|---|---|---|
| Move | W A S D | left stick |
| Look / aim | mouse | right stick |
| Fire | left mouse button or left Ctrl | right trigger |
| Alternate fire / throw | right mouse button or Z | left trigger |
| Dodge | Space | B |
| Grab, use, reload | E or R | A |
| Quick kill, interrogate | Q | X |
| Slaughter Mode, release, help | Tab (also N, F1) | Y |
| Swap weapons, pick up | G or X | Black / White |
| Crouch | C | left stick click |
| Fine aim | F or middle mouse button | right stick click |
| Pistol / next weapon | 1 / 3, wheel up / down, arrows | d-pad up / down |
| Rifle | 2 or 4, arrows | d-pad left / right |
| Pause | Esc or Enter | Start |
| Back | Backspace | Back |

In menus the left mouse button chooses (A) and the right button or Esc goes
back (B); the arrow keys, E, Space and Enter work there too. Which of the two
a key means is fixed when you press it, so the Esc that opens the pause menu
does not also close it. Interrogations and the crane use the stick up and
down: W and S.

`PUNISHER_KEYS=pad` puts back the keyboard as an emulator-style pad (the
mouse still aims): W A S D left stick, I J K L right stick, Z X C V = A B X Y,
1 / 3 left / right trigger, E / Q Black / White, Enter / Backspace Start /
Back, arrows d-pad, Shift / Ctrl the stick clicks.

On a controller, buttons map by position, so a PlayStation Cross is A.
Black and White are LB and RB. On DualShock 4 and DualSense pads the light
bar turns red.

**Quitting.** Hold **Start + Back** for two seconds: on a controller, on the
keyboard (Enter + Backspace) or on the Android touch buttons. It works on
macOS, Windows and Android, in full screen too. The system's own ways still
work: closing the window, Cmd+Q on the Mac, Alt+F4 on Windows. On Android the
game also leaves the recents list.

**Settings** (environment variables):

| Variable | Default | Meaning |
|---|---|---|
| `PUNISHER_RES` | `1080p` | Internal resolution: `480p`, `720p`, `1080p`, `1440p`, `4k`, or a multiplier such as `x3`. The game draws 640×480 and the GPU renders it at a whole multiple of that. |
| `PUNISHER_MSAA` | `4` | MSAA sample count: 1, 2, 4 or 8. |
| `PUNISHER_SMAA` | `0` | `1` turns SMAA on. |
| `PUNISHER_LANG` | `pt-br` | `pt-br` plays the Brazilian Portuguese translation (built from the disc on first run), `en` the original English. |
| `PUNISHER_WIDESCREEN` | `0` | `1` widens the picture to 16:9, with no black bars at the sides: the camera opens up to show more at the sides and the HUD moves to the edges; menus and subtitles stay centred (`PUNISHER_WIDE_CAMERA=0` and `PUNISHER_WIDE_HUD=0` turn those two off). |
| `PUNISHER_MOUSE` | `1` | `0` turns mouse aiming off (Mac and Windows). |
| `PUNISHER_MOUSE_SENS` | `1` | Mouse sensitivity, 0.01 to 20: at 1 a count turns the camera 0.05°, so 360° is about 23 cm at 800 dpi. |
| `PUNISHER_MOUSE_INVERT` | `0` | `1`: moving the mouse forward looks down. |
| `PUNISHER_MOUSE_SENS_Y` | `1` | Up/down sensitivity, a multiple of `PUNISHER_MOUSE_SENS`. |
| `PUNISHER_MOUSE_ZOOM_SENS` | `1` | Fine aim: `1` moves the picture as far per movement as without zoom; `0.5` half that. |
| `PUNISHER_KEYS` | `pc` | `pc` is the layout above; `pad` the keyboard as an emulator-style pad. |
| `RECOMP_GL_ANISO` | `16` | Anisotropic filtering level. |
| `PUNISHER_WINDOW_SCALE` | | Window size as a multiple of 640×480. |
| `PUNISHER_CONTROLLER_DB` | | Extra SDL controller mappings (gamecontrollerdb.txt format). |
| `PUNISHER_ISO` | | The disc image. Its files are served without being extracted. |
| `PUNISHER_GAME_DIR` | `game_files` | Folder with `default.xbe`. Files placed here override files on the disc. |
| `PUNISHER_HDD_DIR` | the toolkit's | Where saves go. |

## How it works

The game links Direct3D 8 statically (D3D8LTCG), so it never calls a D3D
API that could be replaced. Instead it writes NV2A GPU command buffers
(pushbuffers) itself. The toolkit runs the lifted code against an emulated
Xbox kernel. Its pushbuffer executor walks those command buffers and hands
every graphics method to the renderer.

The renderer has two halves:

- the NV2A front-end from [Jet Set Radio Future Unleashed](https://github.com/JuMatt/JetSetRadioFuture-Unleashed)
  (`game/src/nv2a_gl`), which translates vertex programs, register combiners,
  textures and surfaces into shaders and state;
- a Metal back end (`game/src/nv2a_metal`).

Audio is the toolkit's emulated MCPX APU, played through SDL2.

### What it took to make it playable

Each item is a real difference between this game and the toolkit's
assumptions. The details are in comments at the code.

- **Contiguous memory reuse** (`RECOMP_HEAP_RECLAIM=1`, `game/src/main.c`).
  The toolkit kept every freed contiguous block forever. The 64 MB window ran
  out while a mission loaded, the level's 2.4 MB frame buffers were refused,
  and D3D drew the level at physical address 0, so the screen stayed black.
- **Fixed-function vertex blending**
  (`game/src/nv2a_gl/nv2a_vsh.c`, `nv2a_gl.c`). Every character in this game
  is drawn with D3D's hardware skinning: up to four model-view matrices mixed
  by per-vertex weights. The front-end kept only matrix 0, so characters
  landed at the camera. The player vanished, and close-ups smeared into
  full-width bands.
- **Recorded pushbuffers** (`nv2a_pb_software_method` in `main.c`). D3D
  replays pre-recorded command buffers and patches their closing JUMP through
  its GPU interrupt handler (software methods 12, 13 and 14). Without that
  patch the walk replayed stale commands, and the level's frame never reached
  the screen.
- **Fences without a kick** (the kick watchdog in `main.c`). D3D inserts some
  fences without kicking the GPU. On the console something else kicks soon
  after; here the game waited forever starting a mission.
- **D3D's busy event** (software method 5, plus `xbox_KeSetGuestEvent` in the
  toolkit). This wakes D3D when it sleeps waiting for the GPU.
- **DMA walk by default** (`RECOMP_PB_WALK=dma`). The segment scan stopped at
  the first jump out of the ring and dropped the fences after it.
- **Fence latch under the segment scan, and the semaphore found through the
  D3D device** (toolkit patch, `nv2a_pb_exec.c`).
- **Contiguous memory kept off the image's physical pages**
  (`RECOMP_CONTIG_AVOID_IMAGE=1`). DirectSound points voices into the 14 MB
  image's `.data`. A frame buffer at the same physical address made the APU
  play the frame buffer: full-scale noise over every movie.
- **Disc files from the ISO** (toolkit `xiso_vfs.c`). No extraction is
  needed.
- **Renderer fixes for this game.** Hooks into the executor's fast paths,
  palettized 8-bit textures, the composite matrix mirrored into constants 0–3,
  the clip rectangle used as the scissor, and choosing which surface to
  present.

### Debug switches

These are useful when something looks wrong:

| Variable | What it does |
|---|---|
| `RECOMP_GL_DUMP_FB=<prefix>` | Writes frame dumps as BMP files. Combine with `RECOMP_GL_DUMP_SECS`, `_EVERY` and `_MAX`. |
| `RECOMP_GL_DRAW_LOG=<n>` | Logs one line per draw for a frame that has at least n draws. Combine with `RECOMP_GL_DRAW_LOG_SEC`. |
| `RECOMP_GL_FF_NOSKIN=1` | Disables fixed-function skinning, for A/B comparison. |
| `RECOMP_GL_PRESENT_LOG=1` | Reports which surface is presented. |
| `PUNISHER_MOUSE_TEST=<script>` | Synthetic mouse and key input on a timeline (`<ms>:m=dx,dy`, `b=l+`, `w=1`, `k=Space+`, `pad=<hex>`, `waitplay`, `log=<ms>` ...; see `game/src/host_mouse.c`), for tests. The real mouse is never captured while it is set. |
| `RECOMP_PAD_LIVE=<file>` | Drives the pad from a file: append button names such as `a`, `start` or `lup:1000` while the game runs. |
| `RECOMP_AUDIO_WAV=<file>` | Records the audio output. |
| `RECOMP_MUTE=1` | Silences the output device. |

## Repository layout

| Path | Contents |
|---|---|
| [`game/`](game/) | The port: `main.c` (boot, environment, D3D hooks), the renderer (`src/nv2a_gl`, `src/nv2a_metal`, `src/nv2a_vulkan`), the window hosts (`src/host_window_mac.m`, `src/host_android.c`, `src/host_window_win.c`) and `CMakeLists.txt` |
| [`patches/`](patches/) | The toolkit patch over xboxrecomp v0.19.0 |
| [`punisher.sh`](punisher.sh), [`punisher.cmd`](punisher.cmd), [`recomplauncher.json`](recomplauncher.json) | What RecompLauncher runs (`--prepare` builds, `--play` plays; `punisher.cmd` runs `punisher.sh` in MSYS2 on Windows) and the file that tells it how |
| [`scripts/`](scripts/) | `rebuild.sh`, `setup_toolkit.sh`, `extract_xbe.py`, `run_mac.sh`, `package-recomplauncher.sh` |
| [`installer/`](installer/) | The graphical installer for macOS and Windows (`punisher_installer.py`), opened by the `Instalar The Punisher` files at the top |
| [`mods/pt-br/`](mods/pt-br/) | The Brazilian Portuguese translation, as text only; the game archives are built from your disc |
| [`ROADMAP.md`](ROADMAP.md) | What is done and what comes next |
| [`docs/`](docs/) | Notes, including the Android research and [Windows build notes](docs/WINDOWS_NOTES.md) |

## Credits and licence

See [CREDITS.md](CREDITS.md). The project is MIT-licensed; see
[LICENSE](LICENSE). *The Punisher* is a trademark of Marvel; the game belongs
to its publishers. This project contains none of their code or assets.
