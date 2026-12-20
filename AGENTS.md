# AGENTS.md — KimiKiss: EbiKore+ Native PC Port

Working contract for anyone (human or AI agent) changing this repository.
Technical references live in `docs/`:

| Doc | Contents |
|---|---|
| [docs/RENDERER.md](docs/RENDERER.md) | Vulkan GS renderer, shaders, blend/alpha rules, internal scaling, swapchain presenter |
| [docs/CDVD.md](docs/CDVD.md) | CDVD/ISO9660/IOPRP architecture, FSV lock, `mods/` virtual-LSN overlay |
| [docs/GAME_INTERNALS.md](docs/GAME_INTERNALS.md) | Verified `SLPS_258.50` addresses, threads, `K2_Script` VM, audio/MC/pad/EN hook maps |
| [docs/PC_PATCHES.md](docs/PC_PATCHES.md) | PC enhancements (display, scaling, controller/rumble, config, EN mods, stretch goals) |
| [docs/PS2RECOMP_PATCHES.md](docs/PS2RECOMP_PATCHES.md) | Local modifications to the vendored `third_party/PS2Recomp` |
| [docs/TESTING.md](docs/TESTING.md) | Build, smoke test, Vulkan self-test, SCF inspector, opt-in diagnostics |

**Keep documentation present-tense and concise.** Update the relevant reference
doc in the same change when behavior or verified facts change — do not turn
docs into dated changelogs or session diaries.

## Project Overview

A native x86-64 PC port of **KimiKiss: EbiKore+** (PS2, Japan, **SLPS-25850**).
The game's EE executable is statically recompiled to C++ via vendored PS2Recomp;
the runtime provides the EE/IOP/GS/SPU2 environment, direct GLFW + Vulkan
swapchain presentation, audio/voice, controller/rumble/mouse input, saves,
loose-file mod/EN translation hooks, and a Windows WPF launcher.

The repository contains **no game code or game data**. It ships no ISO, no
`SLPS_258.50` ELF, no extracted assets, and no generated recompiled C++.

## Hard Rules

- **Never commit game data.** No ISO, ELF, extracted disc tree, textures,
  audio, disassembly listings, or `generated/` output (see `.gitignore`).
- **`third_party/PS2Recomp` is the authoritative toolchain.** It is vendored as
  plain tracked files (no `.git`, no submodule) and built directly via
  `add_subdirectory(third_party/PS2Recomp)`.
- **Vulkan is the only GS raster API.** Do not add D3D11/OpenGL GS backends.
  `GSCpuBackend` is the 4 MiB VRAM/CLUT/transfer helper and opt-in
  `PS2X_GS=cpu` fallback.
- **No game-side init bypasses.** Fix runtime/IOP/recompiler behavior instead.
- **Mark local PS2Recomp patches with `[kimikiss-recomp]`** and list them in
  `docs/PS2RECOMP_PATCHES.md`. Leave existing `[KimiKiss]` and `[gta-vcs]`
  markers intact.
- **Keep guest-visible behavior authentic by default.** PC enhancements and
  debug switches must be opt-in and must not alter the default JP PS2 path.

## Repository Layout

| Path | Role |
|---|---|
| `KimiKissLauncher.bat` | Zero-dependency Windows WPF Setup & Play Launcher |
| `CMakeLists.txt` | Top-level CMake project wiring `generated/ee` and `third_party/PS2Recomp` |
| `game/kimikiss/kimikiss.toml` | PS2Recomp config (stubs, function entries) |
| `generated/ee/` | Recompiled EE C++ (gitignored build artifact) |
| `src/kimikiss_overrides.cpp` | Game overrides: ISO/mod discovery, EN hooks (D-027/D-041/D-035), IOPRP/SIF/MC bridges |
| `third_party/PS2Recomp/` | Vendored & patched PS2Recomp (base commit in `UPSTREAM_COMMIT`) |
| `tools/build.ps1` | Portable CLI build script (auto-detects VS 2022/2026 + CMake, optional `-Iso`) |
| `tools/launcher.ps1` | Windows WPF Setup & Play Launcher implementation |
| `tools/run_smoke.ps1` | Bounded smoke runner capturing real Windows exit codes |
| `tools/scf_dump.py` | Offline `SCRIPT.IMG` LZSS decoder & SCF bytecode disassembler |
| `tools/ghidra/` | Ghidra R5900 setup guide and symbol/reference helper scripts |
| `docs/` | Technical reference documentation |

## Build & Run

Double-click `KimiKissLauncher.bat`, or use PowerShell:

```powershell
# First-time build directly from a clean Japanese ISO (requires Vulkan SDK 1.4.x + network for FetchContent)
.\tools\build.ps1 -Config Release -Iso "C:\path\to\KimiKiss [ebKore+] [NTSC-J] [SLPS-25850].iso"

# Incremental runtime-only rebuild (Release)
.\tools\build.ps1 -Config Release -Targets ps2EntryRunner -Jobs 6

# Run directly
$env:PS2X_ISO = "C:\path\to\KimiKiss.iso"   # or KimiKiss_EN.iso
.\out\build\third_party\PS2Recomp\ps2xRuntime\Release\ps2EntryRunner.exe ".\.local\SLPS_258.50"
```

Press **F2** (or **Alt+O**) for PC Settings and **F1** for the runtime debugger.
See [docs/TESTING.md](docs/TESTING.md) for all environment switches and
diagnostic tools.

## Before Calling a Change Done

1. Build `ps2EntryRunner` cleanly in Release.
2. Run for at least 20 seconds; verify frames keep presenting at 60 FPS with
   `activeThreads=9`, `0` aborts, `0` missing functions, and a clean exit.
3. If rendering changed, run `PS2X_GS_TEST=1` (confirm the four reference
   shapes) and verify `PS2X_GS=cpu` still boots; update `docs/RENDERER.md`.
4. If CDVD/IOP/SIF changed, verify ISO-only boot (`0` IRX failures) and update
   `docs/CDVD.md` / `docs/GAME_INTERNALS.md`.
5. If `third_party/PS2Recomp` changed, update `docs/PS2RECOMP_PATCHES.md`.
