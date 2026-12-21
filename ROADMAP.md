# Roadmap

🌐 **English** · [Português (BR)](ROADMAP.pt-BR.md)

Status of the native The Punisher (original Xbox, USA, `54510018`) port and
what comes next. `[x]` = done and verified; `[ ]` = to do.

## Status at a glance (2026-12-21)

- **Runs:** boot, intro movies, menus, profiles, the in-engine interrogation
  cutscene and the whole first mission (the crack-house alley) with the
  player, enemies, HUD, audio and input, on macOS, Android and Windows.
- **Speed:**
  - Mac (Metal): a steady 60 fps at 1080p on an M4 Pro.
  - Android (Vulkan): 60 fps locked in gameplay, including the heaviest
    frame of the first level (6,459 draws), at 720p class (1280×960) with
    MSAA 4x. In-engine cutscenes are at 45–57 fps.
  - Windows (Vulkan): 58–60 fps in menus and cutscenes, 60 in the first
    mission once its shaders are built.
- **Stability:** the Start/rumble hang is fixed. No hang in six long Mac
  runs or in about 6 minutes of 60 fps gameplay on the tablet.
- **Language:** a full Brazilian Portuguese translation (menus, tables,
  subtitles and tutorials), built from your own disc. It is the default;
  English stays one switch away.
- **Releases:** v0.1.0 for macOS on GitHub and RecompLauncher
  (2026-12-19). No Android or Windows release yet.
- **Not yet:** 60 fps in Android cutscenes, a steady tablet temperature,
  an APK built from your own disc, later levels, real controllers.

---

## Done

### Port and stability

- [x] Static recompilation with xboxrecomp v0.19.0: about 11,000 functions
      lifted to C, a toolkit patch kept in [`patches/`](patches/) and on the
      [erikomis/xboxrecomp](https://github.com/erikomis/xboxrecomp) fork.
- [x] Disc files read straight from the ISO (no extraction on macOS and
      Android).
- [x] Contiguous memory reuse, recorded pushbuffers, fences without a kick,
      D3D's busy event, the DMA walk, the semaphore through the D3D device
      (details in the [README](README.md#what-it-took-to-make-it-playable)).
- [x] Fixed-function vertex blending: characters render in cutscenes and in
      the level.
- [x] **The Start/rumble hang.** XAPI's rumble call raises to DISPATCH as its
      only lock against its USB DPC; with threads running in parallel the
      DPC ran alongside it and the completion was lost (and, on Android, the
      OHCI transfer list was corrupted). The toolkit's one-CPU DISPATCH gate
      is now on by default (`RECOMP_DISPATCH_GATE=1`), and the OHCI status
      registers are updated atomically. Clean in 3×400 s pausing non-stop
      and 3×11 min of play.
- [x] D3D's fence wait sleeps on a condition variable instead of spinning
      (`PUNISHER_HOST_FENCE_WAIT`).

### Graphics

- [x] Metal back end on macOS, Vulkan back end on Android and Windows, both
      behind the same NV2A front-end.
- [x] Internal resolution from 480p to 4K, MSAA 4x by default, optional
      SMAA, 16x anisotropic filtering.
- [x] Experimental widescreen (`PUNISHER_WIDESCREEN=1`) on every host.

### Performance

- [x] Android heaviest frame (6,459 draws): 31–33 fps → **60.0 locked**.
  - Vulkan recording on its own thread, kept vertex buffers, uniforms sent
    only when they change.
  - Transform constants uploaded as runs instead of word by word.
  - **Repeated draws:** three draws in four bring nothing but their own
    geometry, so their program, uniforms, textures and render state are not
    sent again (52 → 60 fps on that frame; identical frames on the Mac with
    it on and off).
  - Geometry methods (indices, begin/end, array addresses) answered in a
    small entry function, and every other method sent straight to its case
    once it has been there (cutscenes 42–44 → 45–57 fps).
  - APU register traps on Android answered ahead of ART's signal chain,
    which took about a fifth of the game thread in cutscenes.
  - `D3DXMatrixMultiply` made native.
  - NEON hashing, push descriptors, a shader cache for fixed-function
    programs ([docs/VULKAN_ANDROID_WINDOWS.md](docs/VULKAN_ANDROID_WINDOWS.md)).
- [x] Mac CPU: the NV2A ack thread naps when idle (94 % of a core → 37–89 %);
      Metal keeps vertex buffers and skips unchanged uniforms.
- [x] Busy threads kept on the big cores and an ADPF performance-hint
      session on Android.

### Platforms and installing

- [x] macOS: RecompLauncher entry that builds the game from your own disc,
      with settings, save backups and mods ([README](README.md#play-from-recomplauncher)).
- [x] macOS and Windows: a graphical installer
      (`Instalar The Punisher (Mac).command`, `Instalar The Punisher
      (Windows).bat`) that picks the ISO, the language, the resolution, MSAA
      and widescreen, builds the game and puts a shortcut on the Desktop.
- [x] Android: APK with on-screen touch controls, Start + Back held for two
      seconds quits.
- [x] Windows: MinGW-w64 build with the Vulkan back end
      ([docs/WINDOWS_NOTES.md](docs/WINDOWS_NOTES.md)).

### Translation

- [x] Brazilian Portuguese: 1,356 strings in the seven text tables and
      2,183 subtitles and tutorials in 97 level archives, with accents the
      game's fonts can show. The archives are rebuilt from your own disc by
      [`scripts/build_ptbr_mod.py`](scripts/build_ptbr_mod.py); only the
      translated text is in the repository.
- [x] `PUNISHER_LANG=pt-br` (default) or `en` on macOS, Windows and Android.

---

## Next

### Android: 60 fps everywhere

- [ ] **Cutscenes at 60.** There the title waits on the GPU 100–200 times a
      second (several fences a frame) and no thread is saturated, so the
      cost is the round trip title → pushbuffer walk → fence → title.
  - [ ] Measure the executor change that stops tracking geometry for the
        software rasteriser while the GPU front-end draws (written, checked
        on the Mac, not yet on the tablet).
  - [ ] Measure the walker without its idle nap (`RECOMP_ACK_IDLE_US=0`) to
        see whether its reaction time to a kick is part of the wait.
  - [ ] Wake the walker from D3D's kick instead of polling, if it is.
- [ ] **A steady temperature.** The tablet reaches 78–85 °C after a few
      minutes. Try the display at 60 Hz instead of 120
      (`PUNISHER_DISPLAY_HZ=60`) in a long session, and keep cutting work.
- [ ] A 30-minute soak at 60 fps with the temperature logged.

### Releases

- [ ] Android: build the APK from the player's own disc (the launcher
      approach of the Resistance ports), then an Android release.
- [ ] Windows release, after the ISO can be read without extracting (the
      toolkit's ISO reader is POSIX-only).

### Game

- [ ] Play the later levels.
- [ ] Test real controllers (Xbox, PlayStation, Switch Pro, 8BitDo).
- [ ] The intro movie's loud moments clip briefly.
- [ ] Widescreen: objects at the edges are culled for 4:3.

### Mac

- [ ] Lower CPU use further: carry over what the Vulkan side does. The
      repeated-draw path is front-end code but only on by default for
      Vulkan; measure it on Metal (`RECOMP_GL_REPEAT_DRAWS=1`, identical
      frames already checked) and turn it on there if it helps.
