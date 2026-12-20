# Game Internals (`SLPS_258.50`)

Verified technical reference for **KimiKiss: EbiKore+** (PS2, Japan, `SLPS-25850`, ISO SHA-1 `40a70c43ef4c57b8bcdfeab3814437c3eaf4821c`). All addresses are physical EE addresses in `SLPS_258.50` unless noted otherwise.

## Executable & Boot Facts

| Fact | Value |
|---|---|
| Entry point | `0x00100134` |
| ELF size | `1,839,732` bytes |
| `$gp` | `0x002C5570` |
| Recompiled functions | `3,140` `.cpp` units |
| Function-table entries | `67,256` |
| IOP image | `cdrom0:\MODULES\IOPRP310.IMG;1` (`16` embedded IRX modules) |
| IOP heap base | `0x000A0000` (modules extend to `~0x8247D`) |
| Steady-state EE threads | `9` |
| FMV / IPU / MPEG | None (`sceRpcGetFPacket` unused; Opening is scripted 2D) |

Observed IOP modules: `cdvd_ee_driver`, `SIO2MAN`, `MSIFRPC`, `PADMAN`, `CDVDSTM`, `MCMAN`, `MCSERV`, `LIBSD`, `SDRDRV`, `MODMIDI`, `MODHSYN`, `EZMIDI`, `CRI_ADXI`.

Observed IOP SIF RPC SIDs: `0x80000592/93/95/97/9A/9C` (CDVD / `cdvd_ee_driver` on `0x80000597`), `0x80000100/101` (`MCMAN`/`MCSERV`), `0x80000400` (`MCSERV` / `CDVDSTM`), `0x80000701` (`SDRDRV`), `0x90000200` (`CRI_ADXI`, base `0x75D00`, RPC handler `0x76420`).

Boot init chain on thread `0x1034F8`:

```text
0x112C44 -> 0x113E00 -> 0x1138EC -> 0x10BBB0 -> 0x10BD10 -> 0x10C218 (voice init)
-> 0x10C5D0 -> 0x10E1D8 -> 0x10F3D0 -> 0x110AB8 -> 0x112590 (K2_Script)
-> 0x114348 (class/selector pre-resolve) -> SCRIPT.IMG load/compile
-> 0x104BD8 (open GRAPH0/1/2.ARC & GRAPH0.PAC)
-> main loop: SleepThread -> 0x100BC8 (pad) -> 0x115E3C (VM) -> 0x10BA50 -> 0x108BD0 -> 0x17AE40 -> ObjA+0x20 -> queue+0x30 -> ObjB+0x0C
```

## EE Threads & Priorities

Thread IDs are runtime-assigned; entry addresses are stable identifiers. The main EE thread must start at priority `1` because KimiKiss samples its priority via `ReferThreadStatus` and reuses it for worker threads (priority `0` causes `CreateThread` to fail with `-403`).

| Entry | Priority | Role |
|---|---:|---|
| `0x100134` | `1` (then `24` via `ADXPS2`) | ELF entry / main thread |
| `0x1219B0` | `8` | `ADXPS2_Lock` busy-loop guard (`DAT_0027E578`, suspended unless lock held) |
| `0x121AA0` | `16` | `ADXPS2` VSync server (`DAT_0027E580`) |
| `0x121BA8` | `18` | `ADXPS2` server 2 (`DAT_0027E584`) |
| `0x121C98` | `25` | `ADXPS2` idle / FS worker (`DAT_0027E58C`) |
| `0x1034A8` | `30` | Stream queue consumer (`0x17A738`, waits on sema `18`) |
| `0x103480` | `32` | Object B single-worker job queue (`0x17BBC0`, waits on `obj+0x14`) |
| `0x1034D0` | `1` | Boot archive / memory-card state machine worker |
| `0x1034F8` | `1` | Game boot, VM scheduler, and per-frame update thread |

## Core Singletons, Stream Queue & Frame Loop

| Address | Role |
|---|---|
| `0x2BFFA0` | Stream queue singleton (`vtable 0x2A79A0`, global ptr `0x2BD6B8`, init `0x1031A0` / `0x102548`) |
| `0x2BD638` / `0x2BD63C` | Queue head / tail pointers (sentinels `0x1EF0C0` / `0x1EF0C8`) |
| `0x2BD640` / `0x2BD644` | Semaphores `17` (init `1`, slot lock) and `18` (init `0`, work available) |
| `0x17A178`..`0x17A5E8` | Queue enqueue methods (`vtable +0x14..+0x2C`, each tail-kicks producer `+0x30`) |
| `0x17A6A8` / `0x17A738` | Queue producer (`+0x30`) and consumer (`+0x34`) |
| `0x2C03E0` | Object A — GS draw manager (`vtable 0x2A8388`, global ptr `0x2BD6B0`, ctor `0x17DE98`, 512 KB draw pool at `+0x240`, 3x `0x410` GIF chains at `+0x268/6C/70`) |
| `0x2C03C0` | Object B — job queue (`vtable 0x2A7E20`, global ptr `0x2BD6B4`) |
| `0x103440` | `sceGsSyncVCallback` handler: calls Object A `+0x1C` (`0x17E300`) and `0x122D58`, returns `-1` |
| `0x17E300` | VSync buffer swap (`sceGsSyncPath` / `sceGsSwapDBuff`, wakes frame thread) |
| `0x152420` | Double-buffer setup (`fbp0=0`, `fbp1=70`, `zbufAddr=140`, `640x224` `SMODE2=3`) |
| `0x3E6FC0` | `libsif` software-register shadow polled during `sceSifMInitRpc` |

## 2D Scene Manager & Character Compositor

| Address | Role |
|---|---|
| `0x2C06C0` | 2D scene manager (`0x60000`-byte pool, lazy builder `0x108BD0`) |
| `0x2C06EC` | Float time accumulator (`+= 1.0` per frame) |
| `0x2C06F2` | `u16` layer count (`24`) |
| `0x2C06F4` | Sprite-record pool (`513 x 0x1C` bytes, `0x381C`) |
| `0x2C06F8` | Layer slot array (`24 x 8` bytes, `vtable 0x2AD6A8`, record init `0x188B30`) |

Rendering specifics:
- **Title / BG draws:** Backgrounds upload as `640`-wide `PSMT8` at `dbp=0x1180` (`CLUT 0x1FCC`, `TEX1=0x60` bilinear); UI/text strips sample `tbp0=0` (`PSMT8H`, `CLUT 0x1FD8`, `TEX1=0` nearest).
- **Character sprite offscreen compositor:** Sprite layers (`tbp0=0x2000` `1024x1024 T8` with `REGION_CLAMP`, `lin=0`, and `tbp0=0x1A40` `512x512 T8`) composite into offscreen target **`FBP=0x110`** (`640x768 PSMCT32`) using `ALPHA=0x11` (UNDER blend) and `TEST=0x5B4003`, then blit `tbp0=0x2200` (`0x110 * 32`) onto the active display buffer (`FBP=0` or `70`) with `ALPHA=0x44`, `lin=1`.
- **Sprite packet builders:** `0x14BEC8`, `0x14C5C8`, and `0x14CC90` (default `TEX1=0` nearest unless `0x14CC90` sets linear).

## CDVD, Archives & File Stack

| Address | Role |
|---|---|
| `0x150B78` | `libcdvd` `sceCdSearchFile` wrapper (`sceSifCallRpc` at `0x150D68` -> `SID 0x80000597`, proc `0`) |
| `0x151AC0` | `sceCdRead` trampoline (stubbed to EE HLE) |
| `0x177230` | Blocking `CFile` read wrapper (`0x11FD60` -> `0x11F930` -> `0x11F478`, polls `*(adxf+1)`, `SleepThread` at `0x1772C4`) |
| `0x1014D8` / `0x101728` | Archive/file openers (`0x101728` allocates `strlen(path)` without `+1`, requiring `kGuestHeapInterBlockGuard = 8u`) |
| `0x2B18D0` | 4x 24-byte archive names: `GRAPH0.ARC`, `GRAPH0.PAC`, `GRAPH1.ARC`, `GRAPH2.ARC` |
| `0x29A100` | ADXF handle table (`16 x 0x34` B: `+0` used, `+1` status `2=in-flight`/`3=done`, `+0xC` size sectors, `+0x10` pos, `+0x20` buf) |
| `0x29A848` | cvFs diagnostic request ring (`16 x 0x10` B, write seq `0x29A968`, posted by `0x11D808`) |
| `0x120A78` / `0x130368` | ADXT file-server pump (from `0x13BB80`) and SRD exec server (`0x12FFA0` -> `sceCdRead` at `0x1300B8`) |

## `K2_Script` VM & `SCRIPT.IMG`

`K2_Script` is a tagged-pointer, image-based, Smalltalk-style bytecode VM. Immediates use `(n << 1) | 1` (`false = 2`, `true = 4`); heap objects are `{ +0 tag, +4 class, +8 slotBlock, +0xC slotBlock }` (`0x300`/`0x301` instance, `0x600`/`0x601` String).

### `SCRIPT.IMG` Container & LZSS (`0x1127E0`)

- Disc location (JP ISO): LSN `0x4B0` (`1200`), `1,855,749` bytes (`907` sectors).
- Format: `u32` little-endian uncompressed size (`0x00402927` = `4,204,839` B), followed by one LZSS stream.
- LZSS parameters (`0x1127E0`): `2048`-byte ring (`& 0x7FF`) pre-filled with `0x7DE` zero bytes; flag byte consumed LSB-first (`1` = literal, `0` = match); match offset `b0 | ((b1 & 0xE0) << 3)`, length `(b1 & 0x1F) + 3` (`3..34` bytes).
- Decompressed SCF image (`0x11B954`, relocated in place):
  - `+0x0000`: `u32` image size
  - `+0x0004`: `u32` entry count (`386` classes, `5,058` methods, `1,696,703` B bytecode)
  - `+0x0008`: `386 x u32` relative offsets to NUL-terminated global names
  - `+0x0610`: `386 x u32` relative offsets to `SCF\x1A` class blobs (starting at `0x1B8E`)
- Each `SCF\x1A` blob contains `u16` version (`0x0400`/`0x0408`), length-prefixed name & superclass, ivars, class vars, instance/class methods, and literals (`0=nil`, `1=int32`, `2=false`, `3=float32`, `4=true`, `5=Shift-JIS`, `6=ASCII`, `7=symbol`, `8=array`).

### VM Addresses & Bytecode

| Address | Role |
|---|---|
| `0x1125B8`–`0x1145FC` | Allocator, GC, symbol interning (`0x113F38`), class registry |
| `0x115458` | Bytecode interpreter (jump table `0x2B2C2C`; returns `2` yield, `3` terminate) |
| `0x115E3C` | VM process scheduler (process table **`0x27AE68`**, status array `0x27B268`, count `0x2BF98C`) |
| `0x114B54` / `0x115050` | Method lookup (128-entry cache `0x3CCA88..0x3CD010`) and send by name |
| `0x114F4C` / `0x114FE8` | Bytecode send helpers; `0x115304` native primitive `jalr` dispatch |
| `0x3CC848` | 16 special selectors (`0x10..0x1F`: `+ - * / % & \| ^ = > < >= <= <> -U ~U`) |
| `0x2BF8B8` / `0x2BF968` | Class registry dictionary (`+4` count) and 4096-bucket symbol table |
| `0x2C0848` / `0x3CC448` | 256 frame bodies (`0x10BC` B each) and frame pool (`0x2BFFE0` free count) |
| `0x11B954` / `0x11B750` / `0x11B338` | SCF image linker, class compiler, and literal loader |
| `0x11D638` | Save-file section registry (`ControlPad`, `MemoryCard`, `BG_Picture`, `K2_Script`, etc.) |
| `0x160980` | `memalign(alignment, size)` — must be stubbed to HLE `memalign` (guest dlmalloc prefix-free corrupts the flat runtime heap) |

Key bytecode opcodes (`0x115458`): `0x02`/`0x03` return/yield, `0x05` drop, `0x06`/`0x07`/`0x0C`/`0x0D` `<>`/`=`/`and:`/`or:`, `0x10..0x1F` special send, `0x20`/`0x21` ivar get/set, `0x22`/`0x23` arg get/set, `0x24` small int, `0x25`/`0x26`/`0x28`/`0x29` nil/self/true/false, `0x30`..`0x33` send/super (8/16-bit lit), `0x34` primitive, `0x40`/`0x41` jump (PC-relative to opcode), `0x44`/`0x45` branch-if-false/nil (PC-relative to opcode), `0x50`/`0x51` push literal, `0x6C` push `n` nils, `0x6D` set saved pc.

## Memory Card

| Address | Role |
|---|---|
| `0x10A870` / `0x10B488` | 16-frame MC ticker and poll (`GetInfo` -> `Sync` -> `GetDir` -> updates `0x2BF610`) |
| `0x1543B0` / `0x154290` | Game's `sceMcGetInfo` (overridden natively) and `sceMcSync` wrappers (`0x3D3680` reply, `0x2A3010` pending, `0x2A3018` sema) |
| `0x2BF610` / `0x2BF624` | Script-visible MC status (`1/4/5` error, `2` save exists, `6` formatted empty, `3` transient) and one-shot changed flag |
| `0x10BD38` / `0x10BD70` | `MemoryCard>>isChanged` (`0x10A540`) and `MemoryCard>>status` (`0x10A508`) primitives |

`sceMcGetInfo` follows `ps2sdk` `libmc.h` generation semantics: first call after init/reset returns `-1` (formatted card inserted) so `0x10B488` runs its directory check and settles status on `2` or `6`, and subsequent calls return `0` (same card). Save data lives in `mc0/BISLPS-25850/` (or `mc0_mod/BISLPS-25850/` when save isolation is enabled).

## Input, Menus & Name Entry

- **Pad polling (`0x100BC8` -> `0x100A48`):** Reads `scePadRead` **big-endian** (`held = ~((data[2] << 8) | data[3])`) into struct `0x19AA88`: `0x19AA90` held, `0x19AA92` trig (pure edge), `0x19AA94` rapid (fires immediately, then after 31 held polls every 4 polls), `0x19AA9A..9D` analog `rx/ry/lx/ly`, `0x19AAAA`/`0x19AAAB` small/large rumble motors (`scePadSetActDirect` `0x14FD78` with alignment `{0,1,0xFF,0xFF,0xFF,0xFF}`).
- **`ControlPad` primitive table (`0x1E2F00`):** `[0]=0x10BBD8` held, `[1]=0x10BBF8` trig, `[2]=0x10BC18` analog axes (used in 7 `*_FEV`/`PLY_JEV` scripts), `[3]=0x10BC50` pressure, `[4]=0x10BC88` rumble actuators (~27+ scenes + Settings), `[5]=0x10BCD0` rapid, `[6]=0x10BCF0` `resetRapid`.
- **`TitleLogo` & `MainMenu`:** `TitleLogo` gates on fresh `Start` (`trig & 0x0800`) edges. `MainMenu` rows are `[0=New, 1=Continue, 2=Carry Over, (3=Album), (4=Clear), 5=Settings]`; when `BISLPS-25850` exists, cursor defaults to row `1`. Navigation uses `rapid & 0x1000`/`0x4000` (`Up`/`Down`), confirm uses `trig & 0x0020` (`Circle`).
- **`NameEntry`:** `Circle` (`0x20`) selects kana, `Square` (`0x80`) deletes, `Cross` (`0x40`) cancels, `Start` (`0x800`) confirms, `Up`/`Down`/`Left`/`Right` navigate the grid.

## Audio Stack (`CRI ADX` / `AHX` / `PS2RNA` / `CRI_ADXI.IRX`)

- **Voice chain:** `startVoicePrim` (`0x10C430`) -> `0x19A090` (`K2R_CVoice`, `vtable 0x2AE2DC`, 16 slots at `0x1E2EC0`) -> `0x178010` (`K2R_CWaveADX`) -> `0x179018` (`CObjeCache<K2R_IWave>` `0x1DEB68`, pops free node via `CRawList` `vtable 0x2A7780 +0x20` = `0x179BE0`) -> `0x12AD20` (`ADXT_StartAfs`). Note: `0x0019A25C` legitimately dispatches a null vtable slot.
- **`ADXT` table (`0x27D848`, 16 slots, stride `200`):** `+0` used, `+1` stat (`0=STOP`, `1=DECINFO`, `2=PREP`, `3=PLAYING`, `4=DECEND`, `5=PLAYEND`, `6=ERROR`), `+4` `adxd`, `+8` `adxf`, `+0xC` `adxo`, `+0x18` EE `SJ`.
- **`PS2RNA Ver 1.35` (`0x291DA0`, 16 x `0x64` B):** CRI ADX's EE->IOP SIF audio channel table (`ADXO` -> `0x137838` -> `0x137678` waits for `iopSj` free `== 0x4000` -> `SJX` DMA `0x142E00` -> `0x136260` emits RNA diff commands into `0x292400`: cmd `2` start/stop, `3` nch, `4` sfreq, `5` vol, `8` flush, `9` pan). AHX voice audio is mixed by `CRI_ADXI.IRX` (`base 0x75D00`) into **SPU2 AutoDMA**, not hardware SPU2 ADPCM voices.
- **Locking & concurrency invariants:**
  - EE `ADXPS2_Lock` (`0x121768`) / `ADXPS2_Unlock` (`0x1217F0`) rely on `ChangeThreadPriority` returning `oldPriority`, and `0x122E10`/`0x121C98` require `WakeupThread`/`ResumeThread` returning `tid`.
  - Inside `CRI_ADXI.IRX`, `PSM` (`0x3188`) and `DTX`/`SJRMT`/`SJUNI` (`0x69A8`) guard shared rings with `CpuSuspendIntr()`/`CpuResumeIntr()`. The IOP emulator must defer IRQs/timers/callbacks and pin the active thread across timeslices while `interruptControl == 0` to prevent `0x200`-byte `iopSj` ring leaks.

## C++ Runtime & Exception Map

- `.eh_frame` (`0x2AE678..0x2B148C`, 275 FDEs) covers `K2_Script` (`0x112920..0x11D804`) and libgcc/libstdc++ (`0x155F28..0x15FE08`). Game code has no FDEs.
- `std::terminate` (`0x156918`) -> `__terminate` (`0x1568F0`) -> `abort` (`0x160368`) -> `raise(6)` (`0x161D28` -> `_getpid_r 0x161E08` -> `_kill_r 0x161DB0` -> `kill 0x169878` -> `ExecOSD 0x172EE8`).
- `__pure_virtual` (`0x156B80`) is referenced by 20 base vtables (`0x2A7484..0x2AE31C`). Single game `__assert` (`0x160380`) caller is `0x102784` (`source/K2R_Midi.cc:461`).

## Unofficial EN Translation Hook Addresses

Used by `src/kimikiss_overrides.cpp` for [BrokenMesh/KimiKiss_AI_Translation](https://github.com/BrokenMesh/KimiKiss_AI_Translation):

- **D-027 (`0x00116030`, `string_from_cstr`):** Called by `0x0011B338`. Original `0x0011604C` calls `strlen` (`0x00162324`, `0x0C0588C9`) instead of counting logical characters (1 B `<0x80`, 2 B `>=0x80`); native hook executes `0x116030..0x116048` and enters `0x00116054` with `$v0 = charCount`.
- **D-041 (`0x001003C0`, draw pool allocator):** Called by five draw-manager methods using free lists `0x003EE080` (`0x14` B) and `0x003EE0A8` (`0x1C` B):
  - `0x0017E468` (`ra=0x17E500`, `node=$s2`, `freeList=0x3EE080`, `epilogue=0x17E570`, `<=0x1000` check)
  - `0x0017E5A0` (`ra=0x17E630`, `node=$s2`, `freeList=0x3EE080`, `epilogue=0x17E69C`)
  - `0x0017E6C8` (`ra=0x17E758`, `node=$s1`, `freeList=0x3EE0A8`, `epilogue=0x17E840`)
  - `0x0017E868` (`ra=0x17E8F8`, `node=$s1`, `freeList=0x3EE0A8`, `epilogue=0x17E9E0`)
  - `0x0017EA08` (`ra=0x17EA98`, `node=$s2`, `freeList=0x3EE080`, `epilogue=0x17EB04`, `<=0x1000` check)
  - Patched ELF detection marker: `0x0017DFD4` (`0x24050410` -> `0x24051410`).
- **D-035 (`0x001DF1F0`):** 152 x 36-byte (`5,472` B) `.data` UI sprite canvas table (`+0x10`/`+0x14` width/height floats).
- **Save icon title (`0x002B26C8`):** 40-byte Shift-JIS `icon.sys` title string (the only player-facing text inside `SLPS_258.50`).

## R5900 ISA Quirks Exercised by KimiKiss

- **`SQRT.S`:** Source operand is `ft`, not `fs` (`0x46140504` = `sqrt.s f20, f20`). Required for Object A's draw-pool size calculation.
- **`MULT rd, rs, rt`:** 3-operand R5900 form writes `rd` in addition to `HI`/`LO`.
- **`PHMADH`:** Must use `_mm_madd_epi16` across 4x32-bit lanes without clobbering `HI`/`LO` (used by CRI AHX voice filterbank `0x146BE8`).
- **`PMFHL` / `PMTHL`:** Must preserve all four 32-bit registers `(hi, lo, hi1, lo1)` (used by `__muldf3` `0x15B6A8` and `__muldi3` `0x15A148` during `setSweat` in Opening and Prologue).
