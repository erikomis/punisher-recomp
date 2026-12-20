# Vulkan Optimizations: Android vs. Windows (`vulkan-android-windows`)

Notes and platform-specific tunings implemented in this branch for the shared
Vulkan 1.3 backend (`game/src/nv2a_vulkan/nv2a_vulkan.c`), informed by
open-source Xbox static recompilations (`xenophobentx/takedawn`,
`JuMatt/JetSetRadioFuture-Unleashed`, `xboxrecomp` — MIT) and mobile TBDR vs.
desktop dGPU best practices.

## Shared Vulkan Improvements (Android + Windows)

- **`VK_KHR_push_descriptor` for texture bindings (Set 1):**
  Eliminates per-frame `vkAllocateDescriptorSets`, `vkUpdateDescriptorSets`, and
  `vkResetDescriptorPool` churn when drawing thousands of textured batches.
  Enabled automatically on Windows desktop GPUs (NVIDIA/AMD/Intel) and Qualcomm
  Adreno; disabled by default on Arm Mali (`vendorID == 0x13B5`) where older
  drivers emulate push descriptors slowly. Override with `RECOMP_VK_PUSH_DESC=0/1`.
- **Smart buffer memory placement (`buffer_new_ex`):**
  - GPU-read / CPU-write buffers (frame arenas, `g_kept` persistent vertex
    buffers, index buffers): prefer `DEVICE_LOCAL | HOST_VISIBLE | HOST_COHERENT`
    (ReBAR/SAM on Windows dGPUs, unified memory on Android SoCs), falling back to
    write-combined `HOST_VISIBLE | HOST_COHERENT` (faster over PCIe than
    `HOST_CACHED`).
  - CPU-readback staging (`g_rb`): prefers `HOST_CACHED` for fast CPU reads.
- **Reduced CPU & recording-thread overhead:**
  - Recording thread (`q_main`) yields briefly (64 iterations) and sleeps on its
    condvar (woken immediately by `q_flush`), removing the 25 kHz `nanosleep`
    polling loop.
  - Ring-buffer deduplication for `mt_state`, `mt_texture`, and `mt_prog_use`.
  - `memcmp` guard in `vk_uniform_f` / `vk_uniform_f_part` before dirtying the
    3 KB constant block.
  - Cached `vkCmdBindIndexBuffer` in encoder state `E`.
  - Selective `g_tsmap` invalidation in `vk_tex_free` instead of wiping the whole
    cache.
  - `VK_ATTACHMENT_LOAD_OP_DONT_CARE` on swapchain blit when the image fills
    the drawable without letterbox bars.
  - ARM64 NEON 8-lane hash in `nv2a_hash.h` (~2× faster vertex/texture hashing
    on Android arm64 and Apple Silicon; x86-64 Windows already uses SSE2/AVX2).

## Android-Specific Tunings (Thermal & Tile-Based GPU)

- **Default `VK_PRESENT_MODE_FIFO_KHR` (VSync):** prevents uncapped discarded
  frames in menus and light scenes from heating the SoC and triggering thermal
  throttling (`PUNISHER_VK_PRESENT=mailbox` or `RECOMP_VK_VSYNC=0` to override).
- **Default 1× MSAA (`host_android.c`):** changed default `PUNISHER_MSAA` from
  4× to 1× on mobile (`env.txt` can still request 2× or 4×). When MSAA is
  enabled on Android, `enc_begin()` sets `STORE_OP_DONT_CARE` on the
  multisampled color attachment so samples resolve in tile memory without
  spilling to DRAM.
- **Full-target clear -> `LOAD_OP_CLEAR`:** a full clear (`mask == 7`) during an
  active pass closes the pass and uses `VK_ATTACHMENT_LOAD_OP_CLEAR` on the next
  pass, enabling mobile fast-clear and LRZ/Hi-Z reset.
- **Reduced mid-frame submits (`g_submit_every = 1500`):** 5× fewer
  `vkQueueSubmit` calls per heavy frame than `300`, lowering kgsl/Mali driver
  overhead and tile flushes (`RECOMP_VK_SUBMIT_DRAWS` to override).

## Windows-Specific Tunings (Desktop Vulkan)

- **Native Windows Vulkan host (`game/src/host_window_win.c`) + CMake target
  (`game/CMakeLists.txt`):**
  - `SDL_WINDOW_VULKAN` window, `PUNISHER_RES=1080p` default, `PUNISHER_MSAA=2`
    default.
  - `timeBeginPeriod(1)` / `timeEndPeriod(1)` for 1 ms scheduler granularity so
    60 FPS frame pacing does not suffer 15.6 ms Win32 timer jitter.
  - Guest thread launched at `THREAD_PRIORITY_ABOVE_NORMAL` with a 64 MB stack.
- **Discrete GPU selection (`device_init`):** prefers
  `VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU` on multi-GPU systems (e.g., laptops
  with integrated Intel/AMD + discrete NVIDIA/AMD GPU).
- **Single-submit frames (`g_submit_every = 0`):** avoids unnecessary WDDM
  mid-frame queue submissions on desktop.
