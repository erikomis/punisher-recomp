# Android port: what to take from other Xbox recomps

Notes from a survey of original-Xbox recomps that run on Android. Use them
when building the Vulkan back end. Licences decide what can be copied into
this tree:

| Licence | Repositories | What we can do |
|---|---|---|
| MIT | JSRF-Unleashed, the xenophobentx/xboxrecomp `takedawn` branch (Burnout 3), Fatal-Project, Buffy | Copy freely |
| Exception inside the takedawn branch | 8 files lifted from xemu (`src/apu/apu_*`, `src/nv2a/nv2a_regs.h`) | These are LGPL: link them as a separate library or re-implement them, never paste them in |
| Public domain | Spartan | Copy freely |
| GPL-3 | ngbrecomp, soulcalibur2, hp4, halo2, cat-in-the-hat | Read for reference only, never copy |
| All rights reserved | Qilin | Ideas only |

Most valuable first:

1. **Guest registers in one thread-local block** (JSRF `src/kernel/recomp_regs.h`,
   `port/CMakeLists.txt`, commit b3184f9). In a shared library, every
   thread-local variable costs a TLS-descriptor call. In JSRF those calls were
   a fifth of the game's own work.
2. **Asynchronous NV2A kick** (JSRF `xbox_nv2a_async` in
   `src/kernel/xbox_memory_layout.c`). The game thread no longer waits for the
   draw thread:
   - GET advances as commands are drawn.
   - PUT is read with acquire semantics.
   - Fences are written with release semantics, and fence waits sleep.

   Result: 30 → 60 fps at about 1000 draws a frame.
3. **Vulkan back-end structure** (takedawn `src/d3d/nv2a_pb_vulkan.c`):
   - Two frames in flight on a timeline semaphore.
   - Dynamic rendering, with a separate upload command buffer.
   - A mid-frame submit every 300 draws on Android.
   - No CPU readback: the surface is copied to the swapchain on the GPU.

   Port these patterns into an Nv2aGfx Vulkan back end that mirrors
   `game/src/nv2a_metal/nv2a_metal.m`. Its interface is different, so do not
   copy the file wholesale.
4. **Caches**:
   - A VkPipelineCache on disk, one file per driver.
   - A list of pipeline keys used to pre-warm pipelines at start-up
     (`nv2a_pcache.c`).
   - A glslang → SPIR-V cache (`nv2a_vk_glsl.c`).
   - Our own `nv2a_shader_cache.c`.
5. **Texture formats.** Qualcomm's own driver usually lacks BCn (DXT)
   support. Options:
   - Bundle Mesa Turnip through libadrenotools (BSD-2), as takedawn does in
     `tools/android/fetch-deps.sh` and `build-apk.sh`.
   - Decode DXT on CPU threads, as JSRF does (commit 8c9dbdd).
6. **Frame pacing and big cores** (takedawn `src/video/android_vsync.c`,
   `src/video/android_perf.c`):
   - An AChoreographer callback drives the emulated vblank.
   - ADPF `APerformanceHint` sessions, one per hot thread.
   - `ANativeWindow_setFrameRate`.
   - The game and executor threads are pinned to big cores.
7. **Build:**
   - takedawn builds with the NDK and CMake, then d8 and apksigner, with no
     Gradle, minSdk 33, shipping SDL2 2.32.10 as `libSDL2.so`.
   - JSRF builds with Gradle.
   - Audio goes through SDL2's AAudio backend, with more buffering on phones.
8. **Guest memory.** Our fixed base 0x7000000000 fits in a 39-bit address
   space, but it sits close to where Android maps libraries. Reserve it with
   MAP_FIXED_NOREPLACE and fall back to a variable base, which the toolkit
   already supports.
9. **Smaller items.** A resolution scale setting, and a persistently mapped
   streaming ring for vertex and index data (the idea behind JSRF's
   `nv2a_gfx_gl.c`).

Test device: AYN Odin 3 (Adreno 830).
