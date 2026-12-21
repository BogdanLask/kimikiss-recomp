# Building, Testing & Diagnostics

## Build Commands

First-time build directly from a clean Japanese *KimiKiss: EbiKore+* ISO (`SLPS-25850`), or double-click `KimiKissLauncher.bat`:

```powershell
# Full build (auto-detects VS 2022/2026 + CMake, extracts SLPS_258.50, recompiles EE, builds Release)
.\tools\build.ps1 -Config Release -Iso "C:\path\to\KimiKiss [ebKore+] [NTSC-J] [SLPS-25850].iso"

# Incremental runtime-only rebuild (reuses generated/ee/)
.\tools\build.ps1 -Config Release -Targets ps2EntryRunner -Jobs 6
```

Re-run the recompiler only when `game/kimikiss/kimikiss.toml` or `ps2xRecomp` changes:

```powershell
.\out\build\third_party\PS2Recomp\ps2xRecomp\Release\ps2_recomp.exe game\kimikiss\kimikiss.toml
```

Expected executable metrics (`SLPS_258.50`):

| Metric | Expected |
|---|---|
| ELF size | `1,839,732` bytes |
| Entry point | `0x00100134` |
| Recompiled functions | `3,140` `.cpp` units |
| Function-table entries | `67,256` |

## Running & Smoke Testing

Run directly in Release (Debug is significantly slower and not representative of runtime performance):

```powershell
$env:PS2X_ISO = "C:\path\to\KimiKiss.iso"   # or KimiKiss_EN.iso
.\out\build\third_party\PS2Recomp\ps2xRuntime\Release\ps2EntryRunner.exe `
  ".\.local\SLPS_258.50"
```

Expected startup stderr:

```text
[gs-vulkan] device: <GPU name> (max internal scale 8x)
[gs-vulkan] swapchain ready (960x720, 3 images, vsync=FIFO)
[gs-vulkan] Vulkan GS backend ready (target 1024x1024, 1x internal scale)
[ps2xIOP] [IOP] IOPRP 'cdrom0:\MODULES\IOPRP310.IMG;1' contains 16 modules
[ps2xIOP] [IOP] loaded IRX id=1 cdvd_ee_driver ...
```

For bounded automated runs that report the **real** Windows exit code (including crashes like `0xC00000FD`), use `tools/run_smoke.ps1` instead of `Start-Process -PassThru` with redirected output:

```powershell
$env:PS2X_ISO = "C:\path\to\KimiKiss.iso"
.\tools\run_smoke.ps1 -Exe '.\out\build\third_party\PS2Recomp\ps2xRuntime\Release\ps2EntryRunner.exe' `
  -Iso '.\.local\SLPS_258.50' -Seconds 30 -ShowTail
```

A healthy Release boot reaches `TitleLogo` in ~9–10 s and `MainMenu` (`makeMenu`) in ~13–14 s at locked 60 FPS with `activeThreads=9`, `0` `[abort-trace]` hits, `0` missing recompiled functions, and clean exit (`rc=0`).

## Vulkan Self-Test & CPU Fallback

Confirm the Vulkan pipeline, shaders, blending, texture sampling, and readback independently of game data:

```powershell
$env:PS2X_GS_TEST = '1'
.\out\build\third_party\PS2Recomp\ps2xRuntime\Release\ps2EntryRunner.exe ".\.local\SLPS_258.50"
$env:PS2X_GS_TEST = $null
```

This writes `gs_vulkan_test.bmp` (`640x448` or `640x224`) containing four reference shapes:
- Opaque red quad (top-left)
- Semi-transparent green quad overlapping it
- Interpolated RGB triangle (top-right)
- Yellow/cyan textured checker quad (far right)

Convert any BMP dump to PNG in PowerShell:

```powershell
Add-Type -AssemblyName System.Drawing
$b = [System.Drawing.Bitmap]::FromFile((Resolve-Path 'gs_vulkan_test.bmp'))
$b.Save((Join-Path (Get-Location) 'gs_vulkan_test.png'), [System.Drawing.Imaging.ImageFormat]::Png)
$b.Dispose()
```

Confirm the CPU + raylib fallback after GS front-end changes:

```powershell
$env:PS2X_GS = 'cpu'
.\out\build\third_party\PS2Recomp\ps2xRuntime\Release\ps2EntryRunner.exe ".\.local\SLPS_258.50"
$env:PS2X_GS = $null
```

## Offline `SCRIPT.IMG` Inspector

`tools/scf_dump.py` reads `SCRIPT.IMG` straight from an ISO (LSN `0x4B0`, 907 sectors), runs KimiKiss's LZSS decoder (`0x1127E0`), and disassembles SCF classes and methods to stdout:

```powershell
python tools\scf_dump.py --iso "C:\path\to\KimiKiss.iso" check
python tools\scf_dump.py --iso "C:\path\to\KimiKiss.iso" list
python tools\scf_dump.py --iso "C:\path\to\KimiKiss.iso" class MemoryCard
python tools\scf_dump.py --iso "C:\path\to\KimiKiss.iso" method GameMain scriptMain
```

On the clean JP ISO, `check` reports `size=0x402927 count=386 B0=0x1B8E`.

## Runtime Overlays & Environment Switches

- **`F2` / `Alt+O`:** PC Settings overlay (Display, Controller & Mouse, Audio, Paths & Mods). Set `PS2X_SETTINGS_UI_OPEN=1` to open automatically at startup.
- **`F1`:** Developer Runtime Debugger (memory, EE threads, CD/files, RPC history, GS presentation/stats, log). Set `PS2X_DEBUG_UI_OPEN=1` to open at startup.

### Configuration Overrides (override `kimikiss.ini`)

| Switch | Effect |
|---|---|
| `PS2X_ISO=<path>` | Override ISO path |
| `PS2X_SAVE_DIR=<dir>` | Override `mc0` save directory |
| `PS2X_MOD_DIR=<dir>` | Loose-file mod overlay directory |
| `PS2X_CONFIG=<path>` | Custom `kimikiss.ini` path |
| `PS2X_EN_COMPAT=auto\|on\|off` | Unofficial EN patch hooks (D-027, D-041, D-035) |
| `PS2X_MOD_SAVES=1` | Isolate modded saves in `mc0_mod` |
| `PS2X_RES=<W>x<H>` | Startup window size (e.g. `1920x1080`) |
| `PS2X_FULLSCREEN=borderless\|exclusive` | Startup fullscreen mode |
| `PS2X_GS_SCALE=1..8` | Internal GS target scale (`1024`..`8192`) |
| `PS2X_ASPECT=4:3\|integer\|16:9-crop\|16:9-stretch` | Presentation aspect ratio |
| `PS2X_CROP_BIAS=0.0..1.0` | Vertical crop bias for `16:9-crop` (default `0.85`) |
| `PS2X_FILTER=nearest\|bilinear\|sharp-bilinear\|bicubic` | Swapchain presentation filter |
| `PS2X_ANIME4K=off\|characters\|full-frame` | Optional Anime4K 2x CNN upscaler |
| `PS2X_SCANLINES=0.0..1.0` | CRT scanline intensity |
| `PS2X_VSYNC=0\|1` | Swapchain VSync (`FIFO` vs `IMMEDIATE`/`MAILBOX`) |
| `PS2X_MAX_FPS=<n>` | Host presentation cap (default `60`; `0` uncapped) |

### Opt-In Diagnostics (no effect when unset)

| Switch | Output / Behavior |
|---|---|
| `PS2X_GS=cpu` | Force CPU + raylib fallback backend |
| `PS2X_GS_TEST=1` | Render Vulkan self-test pattern and write `gs_vulkan_test.bmp` |
| `PS2X_PROFILE_GS=1` | 1 Hz Vulkan flush/fence/texture cache profiler |
| `PS2X_DUMP_FRAME=<prefix>` | Periodic presented-region BMP captures |
| `PS2X_DUMP_TARGET=<prefix>` | Periodic full `1024x1024` GS target BMP captures |
| `PS2X_DUMP_PRESENT=<prefix>` | Swapchain presentation screenshot capture |
| `PS2X_GS_FORCEOPAQUE=1` | Render all batches as opaque magenta (visibility debug) |
| `PS2X_GS_NOSCISSOR=1` | Disable GS scissor clipping (geometry debug) |
| `PS2X_TRACE_GIF=1` | GIF PATH, tag, DMA `CHCR`/`MADR`/`TADR`, and chain traces |
| `PS2X_TRACE_CDVD=1` | `cdvdman` imports, FSV lock, and search calls |
| `PS2X_TRACE_EVENTS=1` | IOP event-flag operations |
| `PS2X_TRACE_IOP_RPC=1` | IOP RPC SID registrations |
| `PS2X_TRACE_IOP_HEAP=1` | IOP heap allocations/frees |
| `PS2X_TRACE_SIF_CMD=1` | EE SIF command-handler registration and dispatch |
| `PS2X_TRACE_FILE=1` | EE `fioOpen`/`fioRead`/`fioClose` trace |
| `PS2X_TRACE_CVFS=1` | Periodic SRD, ADXF (`0x29A100`), thread, and VM counters |
| `PS2X_TRACE_ADXT=1` | 1-frame state transitions for `ADXT` voice slots `#1..#7` |
| `PS2X_TRACE_AUDIO=1` | 1 Hz SPSC audio ring stats + final shutdown summary |
| `PS2X_DUMP_AUDIO=<path.wav>` | Tap mixed 48 kHz 16-bit stereo PCM to WAV |
| `PS2X_TRACE_ABORT=1` | Log guest `abort`/`std::terminate`/`__pure_virtual`/`__throw` calls |
| `PS2X_TRACE_MISSING=1` | Log unresolved guest branch targets (capped at 400) |
| `PS2X_TRACE_EE_THREADS=1` | Include `[ee-thread]` snapshot lines in `[run:tick]` |
| `PS2X_TRACE_THREADS=1` | Thread create/start/suspend/resume with caller `ra` |
| `PS2X_TRACE_VSYNC=1` | VBlank registration, dispatch, and `sceGsSyncPath` busy masks |
| `PS2X_TRACE_EC=1` | EE checkpoint counts by reason (`pend`, `event`, `slice`, `renew`) |
| `PS2X_TRACE_SCHED=1` | Per-slice EE scheduler run/wake timeline |
| `PS2X_TRACE_SLEEP=<tid>` | First 64 `SleepThread` calls for one EE thread |
| `PS2X_SLEEP_TIMEOUT_US=<us>` | Bounded indefinite `SleepThread` period (default `16667`; `0` unbounded; avoid `1000`/`2000`) |
| `PS2X_TRACE_CALLS=0xADDR[,...]` | Inter-function transfers dispatched via `dispatchGuestBranch` |
| `PS2X_TRACE_CALLTIME=1` | Per-call-site wall time for the boot/main loop |
| `PS2X_TRACE_VM_SYMBOLS=1` | `K2_Script` interning, class compilation, `SCRIPT.IMG` dumps |
| `PS2X_TRACE_VM_SEND=1` | Bytecode selector sends and native primitive dispatches |
| `PS2X_TRACE_SEND_COUNT="a,b"` | Count matching VM selector dispatches |
| `PS2X_TRACE_VMEXEC=1` | Per-invocation `0x115458` bytecode interpreter trace |
| `PS2X_DUMP_SCENE=1` | Dump 2D scene manager (`0x2C06C0`) and MC status globals |
| `PS2X_TRACE_GUEST_HEAP=1` | Guest heap allocations/frees (verbose during VM GC) |
| `PS2X_WATCH_ADDR=<hex>`, `PS2X_WATCH_SIZE=<hex>` | Guest memory write watchpoint |
| `PS2X_TRACE_HOST_EXIT=<file>` | Write host lifecycle checkpoints to a file |
| `PS2X_PAD_FILE=<path>` | File-driven hex pad mask (`mask [lx ly rx ry]`) for automated tests |
| `PS2X_PAD_AUTOSTART=1` | Hold Start/Circle/Cross for automated boot tests |
| `PS2X_SMOKE_EVENT=c,t,s` | Redirect the first `K2_Script>>execEvent` call to `(char,type,sub)` (e.g., `6,24,1` for `MIT_KOK_B` Ending) |
| `PS2X_SMOKE_TRACE=1` | Log high-level `K2_Script` scene/day/ending milestones (`[smoke]`) |

## Regression Checklist

1. Release `ps2EntryRunner` builds cleanly.
2. 20+ second run boots cleanly (`activeThreads=9`, `DVCI: Total 5 files.`, frames presenting at 60 FPS, `0` aborts, `0` missing functions, clean exit `rc=0`).
3. If rendering changed: `PS2X_GS_TEST=1` produces all four reference shapes, and `PS2X_GS=cpu` still boots.
4. If CDVD/IOP/SIF changed: `PS2X_TRACE_CDVD=1` shows `created fsv event flag` and `sceCdSC(-10)`/search pairs; ISO-only boot has zero IRX load failures.

## Benign Log Messages

- `Warning cdvdfsv.irx: Unload function can't be used.` — expected IOP module warning.
- `[missing] source=0x0019A25C target=0x00000000` (with `PS2X_TRACE_MISSING=1`) — expected null vtable slot in `K2R_CVoice`.
- Periodic `[MC] GetInfo` / `[MC] Sync` activity — normal 16-frame memory-card polling by the game.
