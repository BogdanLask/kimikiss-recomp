# PC Enhancements & Mod Support

> **Design rule:** Authentic PS2 behavior (`960x720` / `4:3` DAR, `1x` internal scale, Japanese `○` = Confirm / `×` = Cancel, original Japanese assets) is the default baseline. Every PC enhancement is opt-in and configurable via `KimiKissLauncher.bat`, the in-game **`F2` / `Alt+O`** PC Settings overlay, `kimikiss.ini`, or `PS2X_*` environment variables.

## 1. Display, Internal Resolution & Filters

- **Output resolution & fullscreen:** Windowed presets (`960x720`, `1280x720`, `1920x1080`, `2560x1440`, `3840x2160`, centered on the active monitor workarea) plus **Borderless** and **Exclusive** fullscreen (`F11` / `Alt+Enter`, `PS2X_RES`, `PS2X_FULLSCREEN`).
- **Internal GS scale (`1x`–`8x`, `PS2X_GS_SCALE`):** Scales per-FBP Vulkan render targets from `1024x1024` up to `8192x8192` (clamped to GPU limits) with seam-free `FBP=0x110` sprite compositing and live target migration while leaving 4 MiB CPU VRAM at `1x`.
- **Aspect ratio modes (`F10` / `PS2X_ASPECT`):**
  - `4:3 DAR` (default): Corrects PS2's `640x448` (`10:7` PAR) to authentic `4:3` framing.
  - `Integer`: Pixel-sharp integer scaling.
  - `16:9 Crop`: Uniform zoom-to-fill with configurable vertical crop bias (`PS2X_CROP_BIAS`, default `0.85`) to keep dialogue boxes and bottom prompts visible.
  - `16:9 Stretch`: Direct full-frame stretch to `16:9`.
- **Scaling filters (`F9` / `PS2X_FILTER`) & scanlines:** `Nearest`, `Bilinear` (default), `Sharp-Bilinear`, and `Bicubic` (16-tap Mitchell-Netravali), plus optional CRT scanlines (`PS2X_SCANLINES=0.0..1.0`).
- **Anime4K 2x CNN Upscaler (`PS2X_ANIME4K` / `F2 -> Display` / Launcher):** Opt-in Vulkan GLSL 450 port of `bloc97/Anime4K`'s `Anime4K_Upscale_CNN_x2_M` (MIT License) with three player choices: `Off` (authentic default), `Characters` (2x CNN on `FBP=0x110` character sprites only, keeping dialogue text and backgrounds untouched), or `Full Frame` (2x CNN across the whole `640x448` frame -> `1280x896`).
- **Live window move/resize rendering:** Win32 `WM_ENTERSIZEMOVE`/`WM_TIMER` subclass hook keeps Vulkan frames presenting smoothly while dragging or resizing the window.

## 2. Controller Support, XInput Rumble & VN Mouse

### Button Mapping

| PS2 Button | KimiKiss Mask (`0x19AA90`) | Default JP Layout (Xbox) | With `Swap A/B` (Xbox) |
|---|---|---|---|
| D-Pad | `Up=0x1000`, `Right=0x2000`, `Down=0x4000`, `Left=0x8000` | D-Pad *(+ Left Stick if enabled)* | D-Pad *(+ Left Stick if enabled)* |
| `○` (Confirm) | `0x0020` | `B` | `A` |
| `×` (Cancel) | `0x0040` | `A` | `B` |
| `□` / `△` | `0x0080` / `0x0010` | `X` / `Y` | `X` / `Y` |
| `L1` / `R1` | `0x0004` / `0x0008` | `LB` / `RB` | `LB` / `RB` |
| `L2` / `R2` | `0x0001` / `0x0002` | `LT` / `RT` (analog threshold) | `LT` / `RT` (analog threshold) |
| `Start` / `Select` | `0x0800` / `0x0100` | `Menu` / `View` | `Menu` / `View` |
| `L3` / `R3` | `0x0200` / `0x0400` | `LS` / `RS` | `LS` / `RS` |

### Features

- **Auto-detect & slot selection:** Automatically binds the first connected GLFW gamepad (`gamepad_index = -1`), or lets the user pin a specific slot (`0..15`).
- **Focus guard (`ignore_unfocused = true`):** Ignores keyboard, gamepad, and mouse input and zeros active rumble whenever the window is unfocused or minimized.
- **Ergonomics:** Optional `Swap A/B`, opt-in `Left Stick -> D-Pad` menu navigation with configurable deadzone (while preserving real analog stick axes for the 7 `*_FEV`/`PLY_JEV` scripts, plus dedicated `I/J/K/L` Left Stick keys for keyboard-only players), and configurable `LT`/`RT` trigger threshold.
- **Windows XInput rumble:** Maps KimiKiss's `scePadSetActAlign` / `scePadSetActDirect` small and large motor commands (~27+ scenes and in-game Settings) to dynamic `xinput1_4.dll` `XInputSetState`, with configurable strength, a 500 ms Test Rumble action in `F2`, and automatic motor shutoff on unfocus/exit.
- **Optional VN mouse controls (`mouse.enabled = false` default):** Left-click = `○`, Right-click = `×`, Scroll wheel = D-Pad Up/Down (suppressed whenever `F1`/`F2` ImGui overlays capture input).

## 3. Configuration, Audio QoL & Windows Launcher

- **Persistent `kimikiss.ini` (`PS2HostConfig`):** Stored next to the executable (or at `PS2X_CONFIG=<path>`), covering `[display]`, `[audio]`, `[controller]`, `[mouse]`, `[paths]`, and `[mods]`. Precedence: explicit `PS2X_*` environment variables > `kimikiss.ini` > authentic PS2 defaults. Only written when explicitly saved or changed via UI/hotkeys.
- **End-user PC Settings overlay (`F2` / `Alt+O`):** Four-tab ImGui window (**Display**, **Controller & Mouse**, **Audio**, **Paths & Mods**) with a confirmed **Exit Game** button for fullscreen/keyboard play, separate from the **`F1`** developer debugger.
- **Audio QoL (`PS2HostAudio`):** Lock-free master volume (`0–100%`), mute toggle, and mute-when-unfocused (without affecting raw `PS2X_DUMP_AUDIO` WAV captures).
- **Portable ISO & save discovery:** Auto-discovers ISO paths via `PS2X_ISO` -> `kimikiss.ini` `iso_path` -> config/cwd/ELF directories, and supports configurable save paths (`PS2X_SAVE_DIR` / `save_dir`).
- **Windows WPF Launcher (`KimiKissLauncher.bat` / `tools/launcher.ps1`):** Zero-dependency setup, build, settings, optional on-demand English xdelta patch helper, dynamic window/header icon extracted from the selected ISO's PS2 save icon (`GRAPH/GRAPH0.ARC` → `mc_icon/kimikiss.ico`, cached in gitignored `out/launcher_cache/kimikiss_icon.png`, with an original vector fallback before ISO selection), and launch UI.
- **Game window title & icon:** Displays `KimiKiss: EbiKore+` in the title bar and decodes the 128×128 PS2 Memory Card save icon (`mc_icon/kimikiss.ico`) directly from the user's ISO at boot for the window/taskbar icon (zero copyrighted assets committed to the repo).

## 4. Unofficial English Translation & Loose-File Mods

Native, opt-in support for [BrokenMesh/KimiKiss_AI_Translation](https://github.com/BrokenMesh/KimiKiss_AI_Translation) and general community asset mods (no translation text, scripts, or patched binaries are ever shipped in this repository):

- **Loose-file `mods/` overlay:** Files placed in `<exe_dir>/mods/` (or configured via `PS2X_MOD_DIR` / `kimikiss.ini` `[mods] mod_dir`) transparently override disc files (`SCRIPT.IMG`, `GRAPH/GRAPH0.ARC`, `GRAPH/GRAPH0.PAC`, `SLPS_258.50`, etc.) via a virtual-LSN window in `IopCdvd` bridged to EE `sceCdRead`.
- **Pre-patched ISO support (`KimiKiss_EN.iso`):** Direct ISO9660 `realIsoEntries` lookup supports grown and relocated files inside patched ISOs without repacking or rebuilding `generated/ee/`.
- **Automatic patched-ELF compatibility hooks (`src/kimikiss_overrides.cpp`):** Inspects `mods/SLPS_258.50` or the active ISO's `SLPS_258.50` at boot and enables:
  - **D-027 (`string_from_cstr`, `0x00116030`):** Cooperative-preemption-safe wrapper counting logical characters (1 byte `<0x80`, 2 bytes `>=0x80`) instead of `strlen()` bytes so English `SCRIPT.IMG` fits comfortably in the `0x940000`-byte SCF VM heap.
  - **D-041 (draw packet pool overflow guard, `0x001003C0`):** Catches `v0 == 0` overflows from the five draw-manager allocators (`0x17E468`..`0x17EA08`), recycles the tracking node to its free list, and routes `<=0x1000`-byte requests to an unlinked scratch sink.
  - **D-035 (`.data` sprite table `0x001DF1F0` & icon title `0x002B26C8`):** Syncs resized 152x36-byte UI sprite records and the 40-byte save title string directly into guest RDRAM.
  - Controlled via `[mods] en_compat = auto|on|off` (`PS2X_EN_COMPAT`).
- **Save isolation:** Uses `mc0/BISLPS-25850/` for vanilla JP and redirects modded/English play to `mc0_mod` by default (`[mods] separate_mod_saves = true`, `PS2X_MOD_SAVES=0|1`) so JP System Data (such as Japanese default Topic Bag names) does not bleed into English playthroughs.

## 5. Deferred Stretch Goals & Verification Notes

- **Optional future stretch goals:**
  - True `16:9` / ultrawide scene-layer hooks in the `0x2C06C0` scene manager (anchoring UI inside a `4:3` safe area while expanding background layers).
  - Native HD texture, font, and Xbox/PlayStation button-prompt replacement hooks.
- **Playthrough & late-game verification:** All 18 native `K2_Script` primitive classes (108/108 game primitives) are statically verified in `generated/ee/register_functions.cpp`. Runtime verification covers Boot, Opening, Title/Main Menu, Name Entry, Prologue, Day 1 → Day 2+ core loop (`RoomMenu`, `SelectMap`, `kounai`, `DeckEdit`/`TopicIcon`, `houkago`, `gekou`), Settings, `SaveMenu`/`LoadMenu` round-trips, `Succession` (Carry Over), late-game Kiss/Confession/FEV/JEV/Kisekae/Tobibako events (`MAO_KOK_A`, `MIT_KOK_B`, `PLY_KOK_A`, `ASU_FEV`, `PLY_JEV`, `MAO_KIS_A`), and full route endings (`Ending` + `StaffRoll` + `EndingPicture` + `setClear` + `EPILOGUE`). (`MemoryCard` in `SCRIPT.IMG` has no in-game delete primitive; only save/load/format/old-data succession exist.)
