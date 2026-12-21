# Windows port (Vulkan)

The Windows host reuses the Android Vulkan back end unchanged apart from the
surface extension name. The front-end (`src/nv2a_gl`) and the recompiled game
core are the same files on all three hosts.

## Toolchain

Build with **MinGW-w64** from MSYS2, not with MSVC: the CMake files and the
toolkit use GCC options (`-fno-omit-frame-pointer`, weak symbols, the linker's
whole-archive group). From the MSYS2 **MINGW64** shell:

```sh
scripts/windows/setup_deps.sh
```

That installs GCC, CMake, Ninja, SDL2, glslang and the Vulkan 1.3 headers and
loader. The GPU needs Vulkan 1.3 (dynamic rendering and extended dynamic
state); Vulkan 1.2 or older is refused at start-up.

## Build and run

You need your own copy of the game. On Windows the toolkit's `xiso_vfs` (files
straight from an `.iso`) is not available -- it is POSIX-only -- so extract the
disc into `game_files\` first. `scripts/extract_xbe.py` takes the XBE and the
file list out of an XISO/full dump:

```sh
ISO='E:/games/Punisher, The (USA).iso' scripts/rebuild.sh toolkit venv extract analyse lift build
scripts/run_windows.sh
```

`rebuild.sh` detects the MSYS2 shell and creates `.venv/Scripts/python.exe`,
uses `nproc` for the job count and configures CMake with Ninja. Remove
`game/build` first if it was configured on another host or with another
generator. A first build takes as long as on the other hosts (the C output is
a few GB).

The executable is `game/build/punisher_recomp.exe`. `SDL2.dll` is copied next
to it at build time. Everything else the program needs at run time lives in
`%APPDATA%\punisher-recomp`:

| Path | Contents |
|---|---|
| `game_files\` | the extracted disc (`default.xbe` and its data) |
| `hdd\` | Xbox saves |
| `shaders\` | shader/SPIR-V and pipeline caches |
| `env.txt` | optional `NAME=value` lines, applied before the defaults |
| `punisher.log` | this run's output (stdout and stderr are redirected here) |

`scripts/run_windows.sh` sets `PUNISHER_GAME_DIR` to the repository's
`game_files\` folder, where `rebuild.sh` extracted the disc. If you launch
`punisher_recomp.exe` directly, copy that folder into the data folder or set
`PUNISHER_GAME_DIR` yourself. Override any of the paths with
`PUNISHER_GAME_DIR`, `PUNISHER_HDD_DIR`, `JSRF_SAVE_DIR` or the environment
before launching. `PUNISHER_RES`,
`PUNISHER_MSAA`, `PUNISHER_SMAA`, `PUNISHER_WIDESCREEN`,
`PUNISHER_WINDOW_SCALE`, `RECOMP_FULLSCREEN` and `RECOMP_MUTE` behave as on
the other hosts. Alt+Enter toggles fullscreen. To quit, hold Start + Back
(Enter + Backspace on the keyboard) for two seconds, press Alt+F4 or close
the window; any of them ends the process (lifted code cannot be stopped
mid-flight).

## What changed from Android

- `game/src/host_window_win.c` replaces `host_android.c`: an SDL window with
  `SDL_WINDOW_VULKAN`, the event loop, a 64 MB guest thread, UTF-8 paths under
  `%APPDATA%`, and the weak `nv_window_*` hooks the renderer looks up.
- `src/nv2a_vulkan/nv2a_vulkan.c` enables `VK_USE_PLATFORM_WIN32_KHR` and adds
  `VK_KHR_win32_surface` where Android adds `VK_KHR_android_surface`. SDL
  creates the surface, so no Win32 surface structure is used directly.
- `src/main.c` keeps the POSIX crash reporter only on POSIX, substitutes
  `Sleep` for `usleep`, and starts the Windows host before the window is made.
- `game/CMakeLists.txt` builds the same NV2A front-end plus Vulkan sources on
  Windows, links `Vulkan::Vulkan`, glslang and `SDL2::SDL2`, and uses the
  whole-archive group so the weak front-end entry points are kept. It defines
  `SDL_MAIN_HANDLED` so plain `main()` stays the entry point.

## Known limits

- No direct ISO mounting on Windows; extraction is required.
- The touch host (`host_touch.c`) and Android performance hints
  (`host_android_perf.c`) are not built. Gamepads go through the shared SDL
  controller layer, and the keyboard works as before.
- glslang compiles the front-end's GLSL on first use, so the first minute of
  play is slower; the results are cached under `shaders\`.
- If no Vulkan 1.3 device is available the renderer logs `[VK] ...` and the
  window stays blank. Check `punisher.log` in that case.
