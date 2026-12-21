# KimiKiss: EbiKore+ — Native PC Port (PS2Recomp)

A native x86-64 PC port of **KimiKiss: EbiKore+** (*eb!Kore+ KimiKiss*, PlayStation 2, Japan, serial **SLPS-25850**), statically recompiled with a vendored and patched copy of [PS2Recomp](https://github.com/ran-j/PS2Recomp).

> **Status: Playable on Windows x64.** Full 60 FPS Vulkan rendering, 48 kHz SPU2/ADX/AHX music & voice acting, saves/loads (`mc0`), Xbox/DualShock/keyboard/mouse controls with XInput vibration, an in-game `F2` PC Settings overlay, a Windows Setup & Play Launcher, and built-in support for the unofficial English translation patch.
>
> **Platform support:** Windows 10/11 x64 (tested & supported). Linux native builds are **experimental / untested** (the C++ runtime and Vulkan backend are cross-platform, while the WPF launcher and XInput rumble are Windows-only).

## Legal Notice

This repository contains **no copyrighted game data**. It ships no ISO, no `SLPS_258.50` executable, no extracted assets, no generated recompiled C++, and no translation text or patch files. **You must supply your own legally obtained dump** of *KimiKiss: EbiKore+* (`SLPS-25850`, SHA-1 `40a70c43ef4c57b8bcdfeab3814437c3eaf4821c`) to build and play.

---

## Features

- **Direct Vulkan GS Renderer & Presenter:** Native GLFW + `VkSwapchainKHR` presentation at locked 60 FPS with `1x`–`8x` internal resolution scaling (up to `8192x8192`), seam-free offscreen character sprite compositing, and live window drag/resize rendering.
- **Display & Aspect Ratio Modes:** Windowed (`960x720` up to `4K`), Borderless & Exclusive fullscreen (`F11` / `Alt+Enter`), `4:3 DAR`, `Integer`, `16:9 Crop` (with vertical bias), and `16:9 Stretch` (`F10`), plus `Nearest`, `Bilinear`, `Sharp-Bilinear`, and `Bicubic` scaling filters (`F9`), an optional **Anime4K 2x CNN** upscaler (`Off` / `Characters` / `Full Frame`), and optional scanlines.
- **Full Audio & Voice Acting:** 48 kHz SPU2/CRI ADX/AHX output with master volume, mute, and mute-when-unfocused.
- **Modern PC Input & Vibration:** Keyboard, Xbox/PlayStation controllers (auto-detected, focus-guarded, optional A/B swap, optional Left Stick → D-Pad menu navigation, configurable deadzone/triggers, Windows XInput rumble), and optional VN mouse controls.
- **Persistent Settings & In-Game UI:** `kimikiss.ini` persistence synced between the Windows Launcher and the in-game **`F2` / `Alt+O`** PC Settings overlay (separate from the **`F1`** developer debugger).
- **Unofficial English Translation & Mod Support:** Loose-file `mods/` overlay on top of the clean JP ISO, direct support for pre-patched `KimiKiss_EN.iso`, automatic native hooks for [BrokenMesh/KimiKiss_AI_Translation](https://github.com/BrokenMesh/KimiKiss_AI_Translation) (D-027, D-041, D-035), and optional separate modded saves (`mc0_mod`).

---

## Quick Start (Recommended — Windows Launcher)

You only need two free developer tools installed once so your PC can compile the port from your own ISO:

1. **Visual Studio 2022 or 2026** (or [Visual Studio Build Tools](https://visualstudio.microsoft.com/visual-cpp-build-tools/)) with the **"Desktop development with C++"** workload checked (includes MSVC and CMake).
2. **[LunarG Vulkan SDK 1.4.x](https://vulkan.lunarg.com/sdk/home#windows)** for Windows.

Then:

1. Download or clone this repository (`git clone https://github.com/BogdanLask/kimikiss-recomp` or GitHub *Code → Download ZIP*).
2. Double-click **`KimiKissLauncher.bat`** in the project root (no extra software needed to open the launcher).
3. On the **Home & Setup** tab:
   - Confirm **C++ Build Tools + CMake** and **Vulkan SDK** show `OK` (if either is missing, use the built-in download buttons and click **Refresh Checks** once installed).
   - Click **Select ISO...** and pick your clean Japanese *KimiKiss: EbiKore+* ISO (`SLPS-25850`).
   - Click **Build Game** — the launcher automatically extracts `SLPS_258.50`, runs `ps2_recomp`, downloads open-source dependencies (raylib, ImGui, FFmpeg), and compiles `ps2EntryRunner.exe` in Release mode (~5–10 minutes on the first build; requires internet access).
4. *(Optional)* Click **Apply English Patch to Selected JP ISO** to create a patched `KimiKiss_EN.iso` alongside your original ISO (details below).
5. Adjust any display, controller, audio, or save settings on the **Settings** tab, then click **Play KimiKiss**!

---

## Playing with the Unofficial English Translation

This port natively supports the unofficial English translation project [**BrokenMesh/KimiKiss_AI_Translation**](https://github.com/BrokenMesh/KimiKiss_AI_Translation) (MIT License) without needing to recompile the game binary.

Three ways to use it (after completing the initial build with your clean Japanese ISO):

1. **1-Click via Launcher:** Select your clean Japanese ISO in `KimiKissLauncher.bat` and click **Apply English Patch to Selected JP ISO**. The launcher verifies your ISO's SHA-1, downloads `KimiKiss_EN.xdelta` (MIT) and `xdelta3` v3.1.0 (Apache-2.0) on demand, creates `KimiKiss_EN.iso` next to your original ISO (never modifying the original), and selects it automatically.
2. **Pre-Patched ISO (`KimiKiss_EN.iso`):** If you already patched your ISO yourself, select `KimiKiss_EN.iso` in the Launcher (or in-game under **`F2` → Paths & Mods → Custom ISO Path**).
3. **Loose Mod Files (`mods/`):** Drop modified disc files (`SCRIPT.IMG`, `SLPS_258.50`, `GRAPH/GRAPH0.ARC`, `GRAPH/GRAPH0.PAC`, etc.) into a `mods\` folder next to `ps2EntryRunner.exe` (or set **Mod Directory** in the Launcher / `F2`).

> **Note on saves:** Saves (`mc0/BISLPS-25850/`) are kept outside the build tree when using the Launcher (`.local\mc0` by default, or any custom folder you choose). **Separate Save Folder (`mc0_mod`)** is enabled by default so Japanese and English/modded saves stay isolated; if you disable it and reuse a save folder where the Japanese version created System Data first, some data stored inside System Data (such as default Topic Bag names) will remain in Japanese even when starting a New Game in English.

---

## Controls & Hotkeys

| Action | Keyboard | Xbox / PlayStation Controller |
|---|---|---|
| D-Pad / Menus | Arrow Keys or `WASD` | D-Pad *(+ Left Stick if enabled in `F2`)* |
| Confirm (`○`) | `Z` or `Enter` | `B` / `○` *(or `A` / `×` with Swap A/B)* |
| Cancel / Hide UI (`×`) | `X`, `Esc`, or `Backspace` | `A` / `×` *(or `B` / `○` with Swap A/B)* |
| Square / Triangle | `C` / `V` | `X` / `Y` (`□` / `△`) |
| L1 / R1 | `Q` / `E` | `LB` / `RB` |
| L2 / R2 | `1` / `3` | `LT` / `RT` |
| Start / Select | `Space` / `Tab` | `Menu` / `View` (`Start` / `Select`) |
| L3 / R3 | `Left Ctrl` / `Right Ctrl` | `LS` / `RS` |
| Left Stick (`*_FEV` / Omake camera) | `I` / `J` / `K` / `L` | Left Stick |
| VN Mouse *(opt-in)* | Left-Click = `○`, Right-Click = `×`, Scroll = Up/Down | — |

| Hotkey | Function |
|---|---|
| **`F2`** or **`Alt+O`** | Open / close **PC Settings** overlay |
| **`F9`** | Cycle scaling filter (`Nearest` / `Bilinear` / `Sharp-Bilinear` / `Bicubic`) |
| **`F10`** | Cycle aspect ratio (`4:3 DAR` / `Integer` / `16:9 Crop` / `16:9 Stretch`) |
| **`F11`** or **`Alt+Enter`** | Toggle fullscreen |
| **`Alt+F4`** or **`F2` → Exit Game** | Cleanly exit the game (auto-saves `kimikiss.ini`) |
| **`F1`** | Open / close developer **Runtime Debugger** |

---

## Manual Build Guide (CLI / Developers)

If you prefer PowerShell without the GUI launcher:

```powershell
# 1. One-command build directly from your clean Japanese ISO (auto-detects VS 2022/2026 & CMake)
.\tools\build.ps1 -Config Release -Iso "C:\path\to\KimiKiss [ebKore+] [NTSC-J] [SLPS-25850].iso"

# 2. Subsequent runtime-only rebuilds (reuses existing generated/ee/)
.\tools\build.ps1 -Config Release -Targets ps2EntryRunner -Jobs 6
```

To run manually from `cmd` or PowerShell:

```powershell
$env:PS2X_ISO = "C:\path\to\KimiKiss.iso"   # or KimiKiss_EN.iso
.\out\build\third_party\PS2Recomp\ps2xRuntime\Release\ps2EntryRunner.exe `
  ".\out\launcher_cache\SLPS_258.50"
```

Useful environment variables (all override `kimikiss.ini` when set):
- `PS2X_ISO=<path>`, `PS2X_SAVE_DIR=<dir>`, `PS2X_MOD_DIR=<dir>`, `PS2X_CONFIG=<path>`
- `PS2X_EN_COMPAT=auto|on|off`, `PS2X_MOD_SAVES=1`
- `PS2X_RES=1920x1080`, `PS2X_FULLSCREEN=borderless|exclusive`, `PS2X_GS_SCALE=1..8`, `PS2X_ASPECT=4:3|integer|16:9-crop|16:9-stretch`, `PS2X_FILTER=nearest|bilinear|sharp-bilinear|bicubic`, `PS2X_ANIME4K=off|characters|full-frame`
- `PS2X_GS=cpu` (CPU rasterizer fallback for debugging), `PS2X_GS_TEST=1` (Vulkan self-test)

---

## Documentation & Project Layout

```text
KimiKissLauncher.bat         Zero-dependency Windows Setup & Play Launcher
tools/launcher.ps1           WPF GUI launcher (setup, settings, EN patch helper, play)
tools/build.ps1              Portable CLI build script (auto-detects VS + CMake)
CMakeLists.txt               Top-level CMake project
game/kimikiss/kimikiss.toml  PS2Recomp configuration (stubs, function entries)
src/kimikiss_overrides.cpp   KimiKiss runtime overrides (SIF, MC, ISO/mod & EN hooks)
third_party/PS2Recomp/       Vendored & patched PS2Recomp toolchain + Vulkan GS runtime
generated/ee/                Generated recompiled C++ (gitignored build artifact)
docs/                        Renderer, CDVD, game internals, PC patches, toolchain patches, testing
```

| Doc | Contents |
|---|---|
| [docs/PC_PATCHES.md](docs/PC_PATCHES.md) | PC enhancements (resolution, scaling, controller, config, EN mods) |
| [docs/RENDERER.md](docs/RENDERER.md) | Vulkan GS renderer architecture, shaders, blend rules |
| [docs/CDVD.md](docs/CDVD.md) | CDVD, ISO9660/IOPRP loading, and loose-file `mods/` overlay |
| [docs/GAME_INTERNALS.md](docs/GAME_INTERNALS.md) | Verified KimiKiss EE/IOP/CRI/SCF addresses and structures |
| [docs/PS2RECOMP_PATCHES.md](docs/PS2RECOMP_PATCHES.md) | Local patches to the vendored PS2Recomp |
| [docs/TESTING.md](docs/TESTING.md) | Build/verification checklist and diagnostic switches |
| [AGENTS.md](AGENTS.md) | Contributor / agent contract |

---

## Credits & Licenses

This repository is distributed under the **GNU General Public License v3.0** (see [LICENSE](LICENSE) and [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)).

- [**PS2Recomp**](https://github.com/ran-j/PS2Recomp) — Static PS2 EE recompiler & runtime foundation (**GPL-3.0**, vendored under `third_party/PS2Recomp/`).
- [**gothamor/gta-vcs-recomp**](https://github.com/gothamor/gta-vcs-recomp) — SPU2 audio core and IOP scheduler improvements (**GPL-3.0**).
- [**BrokenMesh/KimiKiss_AI_Translation**](https://github.com/BrokenMesh/KimiKiss_AI_Translation) — Unofficial English translation patch & technical documentation (**MIT License**). All translation work belongs to the KimiKiss English translation project contributors; no patch binaries or translated text are bundled here.
- [**xdelta3**](https://github.com/jmacd/xdelta-gpl) — Downloaded on demand by the launcher only if the user invokes the optional English patch helper (**Apache-2.0**).
- [**Anime4K**](https://github.com/bloc97/Anime4K) — Optional Vulkan GLSL port of `Anime4K_Upscale_CNN_x2_M` for 2x character/full-frame anime upscaling (**MIT License**, Copyright © 2019–2021 bloc97).
- [**psx-spx**](https://psx-spx.consoledev.net/) & **PCSX2** documentation — Hardware behavior references.
- *KimiKiss* / *KimiKiss: EbiKore+* and all original game assets are © Enterbrain / Kadokawa. This is an unofficial fan preservation project with no affiliation to the rights holders.
