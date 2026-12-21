# Local Patches to Vendored PS2Recomp

Upstream base: [ran-j/PS2Recomp](https://github.com/ran-j/PS2Recomp) commit `e5636981a1c9de368f6b71e819c3dc188dfedbf4` (recorded in `third_party/PS2Recomp/UPSTREAM_COMMIT`). The tree is vendored directly under `third_party/PS2Recomp/` (no `.git`, no submodule) and built via `add_subdirectory()`.

Conventions:
- Mark local runtime/recompiler patches with `[kimikiss-recomp]` and document them here (existing `[KimiKiss]` and `[gta-vcs]` markers remain as-is).
- When rebasing onto a newer upstream commit, audit every row below so no patch is silently dropped.

## Build & Project Integration

| File(s) | Change | Reason |
|---|---|---|
| `CMakeLists.txt`, `ps2x*/CMakeLists.txt` | Define and use `PS2X_ROOT_DIR` instead of `CMAKE_SOURCE_DIR` | Support `add_subdirectory(third_party/PS2Recomp)` from the game project |
| `ps2xRuntime/CMakeLists.txt` | `PS2X_RUNNER_SOURCE_DIR`, `PS2X_RUNNER_EXTRA_SOURCES`, `PS2X_RUNNER_MAIN` cache variables | Inject `generated/ee` and `src/kimikiss_overrides.cpp` |
| `ps2xRuntime/CMakeLists.txt` | `PS2X_ENABLE_VULKAN`, `find_package(Vulkan)`, `glslangValidator` SPIR-V rules (`gs2d.*`, `gs_present.*`, `anime4k_*.frag`), `imgui_impl_glfw` + `imgui_impl_vulkan`, `PS2HostAudio`, `PS2HostConfig` | Vulkan GS backend, swapchain presenter, optional Anime4K CNN, ImGui overlays, audio, config |
| `ps2xRuntime/CMakeLists.txt` | Default `PS2X_ENABLE_AGRESSIVE_LOGS` to `OFF`; link `ps2EntryRunner` with `/STACK:67108864` on MSVC | Prevent 90+ MB per-call log floods in Release; give recompiled EE frames 64 MB stack reserve |
| `ps2xIOP/CMakeLists.txt` | Build SPU2 core (`iop_spu2.cpp`, `iop_spu2_gauss.inc`) | Required for CRI ADX/AHX audio |

## Recompiler & R5900 ISA

| File(s) | Change | Reason |
|---|---|---|
| `ps2xRecomp/src/lib/fpu_translator.cpp` | `SQRT.S` reads source from `ft`, not `fs` | R5900 encoding; fixes Object A GIF pool block-count calculation |
| `ps2xRecomp/src/lib/special_translator.cpp` | Preserve R5900 3-operand `MULT rd, rs, rt` write to `rd` | Required by guest pool-size math |
| `ps2xRecomp/src/lib/mmi_translation_helpers.cpp`, `ps2xRuntime/include/ps2_runtime_macros.h` | Fix `PHMADH` (`_mm_madd_epi16`, no `HI`/`LO` clobber) and `PMFHL`/`PMTHL` 4-register `(hi, lo, hi1, lo1)` packing | Fixes CRI AHX voice decoding (`0x146BE8`) and `__muldf3`/`__muldi3` (`setSweat` freeze) |
| `ps2xRecomp/src/lib/elf_parser.cpp` | Clustered writable `.data` vtable leaf discovery in `ScanDataFunctionPointerTables` | Splits and registers 26 short `.data` vtable leaf methods (e.g. `CRawList` `0x179BE0`) while keeping `.rodata` jump tables excluded |

## EE Kernel, Scheduler & Runtime Core

| File(s) | Change | Reason |
|---|---|---|
| `ps2xRuntime/include/runtime/ee_scheduler.h`, `src/lib/Kernel/EeScheduler.cpp` | Main EE thread priority `1` (not `0`); guest-cycle-driven `processDueDeadlines` + monotonic `m_hostEpoch` idle pacing; VBlank reschedule from `max(deadline, now)`; bounded `SleepWake` (`PS2X_SLEEP_TIMEOUT_US`, default `16667` us) with cancel/sequence guard; batched EE timers (`4096`) and throttled `publishSnapshot()` | Fixes worker thread creation (`-403`), eliminates checkpoint and `SleepWake` storms, prevents boot ADXF `SleepThread` deadlock, and reaches 200+ MHz effective EE throughput |
| `ps2xRuntime/src/lib/Kernel/Syscalls/Thread.{h,cpp}`, `Dispatcher.cpp` | Authentic PS2 EE syscall return values: `ChangeThreadPriority`/`iChangeThreadPriority` return `oldPriority`; `Suspend`/`Resume`/`Wakeup`/`ReleaseWait` return `tid`; wire `-0x38`/`-0x3A` to `iSuspendThread`/`iResumeThread` | Required by CRI `ADXPS2_Lock`/`ADXPS2_Unlock` (`0x121768`/`0x1217F0`) and `0x122E10`/`0x121C98` |
| `ps2xRuntime/include/ps2_runtime.h`, `src/lib/ps2_runtime.cpp` | `submitIopSifCommand`, `addIopResetCallback`, batched IOP stepping (`16384` cycles + sync-point flush), `kGuestHeapInterBlockGuard = 8u`, missing-target resolution before EE checkpoint, single-lookup fast `dispatchGuestBranch` (`s_anyDispatchDebug`), clean IOP/audio/rumble teardown before exit | Real SIF/IOPRP bring-up, prevents `sub_00101728` 1-byte OOB NUL string fusion, avoids crashing on expected null vtables (`0x19A25C`), high Release speed |
| `ps2xRuntime/src/lib/Kernel/Stubs/SIF.cpp` | Contiguous EE RAM/scratchpad `memcpy` fast path + `thread_local` payload buffer | Removes byte-by-byte DMA copy and per-call allocation overhead |
| `ps2xRuntime/src/lib/Kernel/Stubs/MemoryCard.cpp` | `libmc.h` `sceMcGetInfo` generation semantics (`-1` on first call after init/reset, `0` thereafter) | Matches ps2sdk so KimiKiss's `0x10B488` card check settles on status `2`/`6` |
| `ps2xRuntime/src/lib/Kernel/Stubs/LibC.cpp`, `Helpers/Support.h` | `vfprintf` / guest stdout echo (`[ps2out]`); EE `readCdSectors()` / `isResolvableCdLbn()` bridged to active `mods/` virtual-LSN overlay | Preserves guest diagnostics in Release and serves loose mod files through EE `sceCdRead` |

## IOP, SIF, CDVD & SPU2

| File(s) | Change | Reason |
|---|---|---|
| `ps2xIOP/include/ps2x/iop/iop_host.h`, `iop_subsystem.{h,cpp}`, `src/iop_service.h` | `audioSamples` SPU2 sink, `HostPathKind::ModRoot`, `handleSifCommand`, `IopService::preferOverGuest()` | SPU2 host output, loose mod root, real SIF commands, native MCSERV precedence |
| `ps2xIOP/src/emulator/iop_emulator.{h,cpp}`, `core/iop_kernel.{h,cpp}`, `core/iop_memory.{h,cpp}`, `imports/iop_intrman.cpp` | Ported SPU2 + `yieldFromCall` + thmsgbx mailboxes + IOP heap base `0x000A0000`; `waitInternalEventFlag` (`NotBlockable` for nested RPCs); honor `CpuSuspendIntr()` (`interruptControl == 0`) in IRQ/DMA/timer/callback dispatch and timeslice thread pinning (`intrPinnedThreadId`) | Real MSIFRPC/SPU2/IOPRP execution; prevents `CRI_ADXI.IRX` `SJUNI` critical-section preemption and `0x200`-byte voice ring leaks |
| `ps2xIOP/src/emulator/services/iop_module_loader.{h,cpp}`, `iop_rpc.{h,cpp}`, `modules/mcserv.cpp` | `findEmbeddedModules` (`IOPRP310.IMG`), IOP SIF software registers & command handlers, native `McservService::preferOverGuest()` | Loads embedded IRX modules, real SIF/MRPC, host `mc0`/`mc1` saves |
| `ps2xIOP/src/emulator/imports/iop_cdvd.cpp` | Real ISO9660 LSN search (`sceCdLayerSearchFile`, `sceGetFsvRbuf`, `sceCdSC(-10)` FSV lock), direct `realIsoEntries` lookup, `mountModOverlay()` virtual-LSN loose-file overlay + shared sector reader | Authentic ISO9660 searches, pre-patched ISOs (`KimiKiss_EN.iso`), and loose `mods/` overlay |
| `ps2xRuntime/src/lib/ps2_iop_host.{h,cpp}` | Direct ISO9660 `cdrom0:` fallback (`__iso__:` URI), SPU2 -> `PS2HostAudio` wiring, `ModRoot` resolution | Boots IRX modules directly from `.iso` with no extracted disc folder |

## GS, Vulkan Renderer & Presentation

| File(s) | Change | Reason |
|---|---|---|
| `ps2xRuntime/include/runtime/gs/gs_{types,backend,frontend,cpu_backend,vulkan_backend}.h`, `src/lib/gs/*.cpp`, `shaders/gs2d.{vert,frag}`, `shaders/gs_present.{vert,frag}`, `shaders/anime4k_{prep,cnn,d2s}.frag` | Vulkan-only GPU GS rasterizer (`GSVulkanBackend`), per-FBP targets (`1x`–`8x` internal scale), offscreen target-as-texture sampling (`FBP=0x110`, `ALPHA=0x11` UNDER, `0x48`/`0x68`/`0x64`/`0x42`, PS2 `0x80=1.0` alpha, `0.46875 / S` pixel-center alignment, `ceil()` sprite snapping), per-draw CLUT-hashed dirty-rect texture cache + `1024x1024` transient sprite atlas, fast `UploadImage`/`DecodeTextureRect` paths, direct GLFW + `VkSwapchainKHR` presenter (`4:3 DAR`, `Integer`, `16:9 Crop`, `16:9 Stretch`, `Nearest`/`Bilinear`/`Sharp-Bilinear`/`Bicubic`, scanlines, 60 Hz pacing, opt-in readback), and lazy-allocated optional Anime4K `Upscale_CNN_x2_M` (`Off`/`Characters`/`FullFrame`) | Locked 60 FPS authentic rendering with zero normal-frame CPU readback and PC scaling/filter/upscaler enhancements |
| `ps2xRuntime/src/lib/Kernel/Stubs/GS.cpp` | Match ELF `0x152420` double-buffer layout (`fbp0=0`, `fbp1=70`, `zbuf=140`) and emit `GS_REG_FINISH` before `sceGsSwapDBuff` | Eliminates dialogue box flicker |

## Audio, Input, Config & Overlays

| File(s) | Change | Reason |
|---|---|---|
| `ps2xRuntime/include/runtime/ps2_host_audio.h`, `src/lib/ps2_host_audio.cpp` | Lock-free 48 kHz stereo SPSC ring + miniaudio stream, master volume, mute, mute-when-unfocused, optional WAV dump tap | Smooth non-blocking SPU2/ADX/AHX playback |
| `ps2xRuntime/include/runtime/ps2_pad.h`, `src/lib/ps2_pad.cpp`, `src/lib/Kernel/Stubs/Pad.cpp` | Big-endian `scePadRead` packing, GLFW keyboard (`I/J/K/L` Left Stick for `*_FEV`/`PLY_JEV`) + auto-detect gamepad polling, focus guard, `swap_ab`, `stick_to_dpad` + deadzone, analog `LT`/`RT` threshold, `scePadSetActAlign`/`scePadSetActDirect` -> XInput rumble, opt-in VN mouse | Full PC keyboard/controller/rumble/mouse support |
| `ps2xRuntime/include/runtime/ps2_host_config.h`, `src/lib/ps2_host_config.cpp` | Persistent `kimikiss.ini` (`PS2HostConfig`), dynamic `xinput1_4.dll` rumble bridge, Win32 foreground focus check, `WM_ENTERSIZEMOVE`/`WM_TIMER` live resize render hook | Persistent settings, focus safety, smooth window drag/resize |
| `ps2xRuntime/include/ps2_debug_panel.h`, `src/lib/ps2_debug_panel.cpp`, `src/lib/games_database.cpp`, `src/main.cpp` | `imgui_impl_glfw` + `imgui_impl_vulkan` overlays (`F2`/`Alt+O` PC Settings and `F1` debugger, retaining `rlImGui` on `PS2X_GS=cpu`), `SLPS-25850` game title entry, and `PS2Runtime::setWindowTitle` / `setWindowIconRgba` (`glfwSetWindowIcon` with premultiplied mip pyramid + raylib `SetWindowIcon`) | Live in-game settings/debugging, authentic game window title, and runtime-decoded window/taskbar icon |

## Added Files

- `ps2xIOP/include/ps2x/iop/iop_spu2.h`, `ps2xIOP/src/emulator/core/iop_spu2.{h,cpp}`, `iop_spu2_gauss.inc` (SPU2 core, GPL-3.0; see `THIRD_PARTY_NOTICES.md`)
- `ps2xRuntime/include/runtime/gs/gs_vulkan_backend.h`, `ps2xRuntime/src/lib/gs/gs_vulkan_backend.cpp`
- `ps2xRuntime/shaders/gs2d.{vert,frag}`, `ps2xRuntime/shaders/gs_present.{vert,frag}`, `ps2xRuntime/shaders/anime4k_{prep,cnn,d2s}.frag`
- `ps2xRuntime/include/runtime/ps2_host_audio.h`, `ps2xRuntime/src/lib/ps2_host_audio.cpp`
- `ps2xRuntime/include/runtime/ps2_host_config.h`, `ps2xRuntime/src/lib/ps2_host_config.cpp`
- `UPSTREAM_COMMIT`

## Opt-In Diagnostics

All bring-up and profiling traces (`PS2X_TRACE_*`, `PS2X_DUMP_*`, `PS2X_WATCH_*`, `PS2X_PROFILE_GS`, `PS2X_GS_TEST`, `PS2X_GS_FORCEOPAQUE`, `PS2X_GS_NOSCISSOR`, `PS2X_PAD_FILE`, `PS2X_PAD_AUTOSTART`) are env-gated and disabled by default; see [TESTING.md](TESTING.md) for the complete reference.
