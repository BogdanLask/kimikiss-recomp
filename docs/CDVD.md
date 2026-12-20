# CDVD, Disc I/O & Mod Overlay

KimiKiss reads all disc assets through IOP RPC searches and EE `sceCdRead` sector transfers; it performs no EE `fioOpen`/`fioRead` disc I/O. The runtime supports booting directly from an `.iso` (with no extracted disc folder required) and transparently overlaying loose mod files on top of the base ISO.

## Disc Access Paths

1. **Guest `libcdvd` + IOP `cdvd_ee_driver` RPC (metadata/search):**
   - After every IOP reset, `src/kimikiss_overrides.cpp` installs `cdvd_ee_driver` from `cdrom0:\MODULES\IOPRP310.IMG;1` (16 embedded IRX modules).
   - The game sends a 300-byte search request to `SID 0x80000597` (procedure `0`) and receives a 4-byte status word (`1`), while the driver writes the 32-byte `sceCdlFILE` record (`lsn`, `size`, `name[16]`, `date[8]`) back into the EE send buffer.
   - Inside the IOP, `cdvd_ee_driver` calls `cdvdman` imports `47` (`sceGetFsvRbuf`), `50` (`sceCdSC`), and `84` (`sceCdLayerSearchFile`).
2. **EE HLE `sceCdRead` (sector reads):**
   - Recompiled EE code calls the runtime stub at `0x151AC0` (`ps2_stubs::sceCdRead`), which reads sectors from the active ISO (or mod overlay) synchronously into EE RAM using the real ISO9660 LSNs returned by the search path.
3. **Direct ISO9660 `cdrom0:` host fallback (`ps2_iop_host.cpp`):**
   - When no extracted disc folder exists next to the ELF, `PS2IopHostAdapter` resolves `cdrom0:` paths (such as `IOPRP310.IMG`, `MSIFRPC.IRX`, and `CRI_ADXI.IRX`) directly from the configured `.iso` via `__iso__:` URIs and `g_isoFileBaseOffsets`.

## FSV Lock & Event-Flag Semantics

- **`sceCdSC(-10)` (`0xFFFFFFF6`):** Implemented in `iop_cdvd.cpp` with `ps2sdk` `cdvdman.c` semantics using a lazily created internal event flag (`g_fio_fsv_evfid`, bit `1` initialized set = unlocked). A nonzero `*param` acquires with `WEF_AND | WEF_CLEAR`; zero releases by setting bit `1`.
- **Nested RPC handling:** Because `cdvd_ee_driver` calls `sceCdSC(-10)` inside a nested SIF RPC handler on a temporary CPU, `IopKernel::waitInternalEventFlag` returns `NotBlockable` rather than parking the outer IOP thread, and the synchronous search treats the lock as acquired and releases it immediately.
- **Interrupt event flag (event `1`):** Normal command completion uses ready mask `0x29`. The IOP driver thread (`0x10394`) waiting on bit `0x4` is a power-off/ATAPI watcher and must not be woken on normal reads.

## Guest File Stack & Runtime Invariants

Archive and script reads pass through KimiKiss's `CFile` / `ADXF` / `ADXT` / `SRD` stack:

```text
0x177230  CFile read + wait
  -> 0x11FD60 (ADXF prepare) -> 0x11F930 -> 0x11F728 -> 0x11F478 (adxf_ReadNw, status=2)
  -> polls *(adxf+1) == 2 -> SleepThread at 0x1772C4
Periodic CRI file-server pump (0x13BB80 -> 0x120CA8 -> 0x120A50 -> 0x120A78)
  -> 0x130368 (SRD exec server) -> 0x12FFA0 -> 0x1300B8 (sceCdRead)
  -> 0x11FCD8 -> 0x11FD00 -> 0x11FBF0 (ADXF status 2 -> 3)
  -> 0x11F288 (completion callback -> reader vtable 0x138D40) -> 0x11F328 (close)
```

Two runtime invariants keep this stack healthy:

- **Bounded indefinite `SleepThread` (`EeScheduler`):** Because the CRI pump runs on another EE thread and no guest code calls `iWakeupThread` for `0x1772C4`, `EeScheduler::sleepCurrent()` schedules a one-frame `SleepWake` (`PS2X_SLEEP_TIMEOUT_US`, default `16667` us; values like `1000`/`2000` starve the producer and must not be used).
- **Guest heap inter-block guard (`kGuestHeapInterBlockGuard = 8u`):** `sub_00101728` allocates `strlen(path)` bytes (`16`) without `+1` for `GRAPH\GRAPH1.ARC` / `GRAPH\GRAPH2.ARC` and `strcpy` writes the NUL 1 byte out of bounds. Reserving 8 bytes after every `allocateGuestBlockLocked` / `guestRealloc` allocation matches PS2 dlmalloc inter-chunk padding and prevents adjacent path strings from fusing.

## Loose-File `mods/` Virtual-LSN Overlay & Pre-Patched ISOs

The CDVD layer supports both loose community mod files and pre-patched ISOs (such as `KimiKiss_EN.iso`) without repacking or modifying the base ISO:

- **Mod root discovery:** Resolved from `PS2X_MOD_DIR`, `kimikiss.ini` `[mods] mod_dir`, or `<exe_dir>/mods` when present (`HostPathKind::ModRoot`).
- **Virtual-LSN mounting (`IopCdvd::mountModOverlay()`):** Recursively maps loose files under the mod root (e.g. `SCRIPT.IMG`, `GRAPH/GRAPH0.ARC`, `GRAPH/GRAPH0.PAC`, `SLPS_258.50`) into a disjoint virtual LSN window strictly past `realIsoEndSector`.
- **Search precedence (`IopCdvd::searchFile()`):**
  1. `modOverlayEntries` (loose files in `mods/`)
  2. `realIsoEntries` (direct ISO9660 table lookup, supporting grown/relocated files inside pre-patched ISOs)
  3. Synthetic fallback tree
- **Shared EE/IOP reads:** `ps2x::iop::isActiveModOverlayLsn()` and `readActiveModOverlaySectors()` are bridged into EE `Support.h` (`readCdSectors()` / `isResolvableCdLbn()`), so both IOP and EE `sceCdRead` serve overlaid sectors identically.

## Boot Disc Files & Constants

Boot searches and reads:
- `\FCACHE.TXT;1` (LSN `0x0012C`, 90 B — CRLF list of `GRAPH0/1/2.ARC`, `MUSIC.ARC`, `VOICE.AFS`)
- `\GRAPH\GRAPH0.ARC;1`, `\GRAPH\GRAPH1.ARC;1`, `\GRAPH\GRAPH2.ARC;1`
- `\SOUND\MUSIC.ARC;1`, `\SOUND\VOICE.AFS;1`, `\SOUND\VOICE.IDX;1`
- `\SCRIPT.IMG;1` (LSN `0x004B0`, 1,855,749 B, 907 sectors — opened separately during `K2_Script` init)

| Symbol / Constant | Value | Role |
|---|---|---|
| `SID 0x80000597` | CDVD EE driver | Procedure `0` = file/search command |
| `cdvdman:47` | `sceGetFsvRbuf` | 42,128-byte FSV receive buffer |
| `cdvdman:50` | `sceCdSC` | Subcodes including `-10` (`0xFFFFFFF6`) FSV lock |
| `cdvdman:84` | `sceCdLayerSearchFile` | ISO9660 layer-0 file lookup |
| `0x29A100` | ADXF handle table | 16 x `0x34` B (`+1`: `2` in flight, `3` complete) |
| `0x29A848` | cvFs trace ring | 16 x `0x10` B diagnostic ring (write seq `0x29A968`) |
| `0x11F478` | `adxf_ReadNw` | Arms ADXF transfer |
| `0x120A78` | ADXT file-server pump | Driven from periodic callback `0x13BB80` |
| `0x130368` | SRD exec server | State machine `0x12FFA0` -> `sceCdRead` (`0x1300B8`) |

## Diagnostics

- `PS2X_TRACE_CDVD=1`: Logs `cdvdman` imports, FSV event-flag creation, and `NotBlockable` waits.
- `PS2X_TRACE_EVENTS=1`: Logs IOP event-flag create/set/clear/wait operations.
- `PS2X_TRACE_CVFS=1`: Periodic dump of SRD (`0x287A58`), all 16 ADXF handles (`0x29A100`), thread states, and VM counters.
