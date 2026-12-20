# Third-party notices

This repository is distributed under the GNU General Public License v3.0; see
[LICENSE](LICENSE).

## PS2Recomp

The `third_party/PS2Recomp` tree is a vendored copy of PS2Recomp, licensed under
the GNU General Public License v3.0. Its base commit is recorded in
`third_party/PS2Recomp/UPSTREAM_COMMIT` (`e5636981a1c9de368f6b71e819c3dc188dfedbf4`).

## gothamor/gta-vcs-recomp

The SPU2 core and the IOP scheduler / call-context fixes under
`third_party/PS2Recomp/ps2xIOP` were adapted from
[`gothamor/gta-vcs-recomp`](https://github.com/gothamor/gta-vcs-recomp)
(GPL-3.0), which is itself built on PS2Recomp. The imported pieces are:

- `ps2xIOP/include/ps2x/iop/iop_spu2.h`
- `ps2xIOP/src/emulator/core/iop_spu2.h`
- `ps2xIOP/src/emulator/core/iop_spu2.cpp`
- `ps2xIOP/src/emulator/core/iop_spu2_gauss.inc`
- the SPU2 register/DMA hook in `ps2xIOP/src/emulator/core/iop_memory.*`
- the call-context wait / yield additions in
  `ps2xIOP/src/emulator/core/iop_kernel.*` and
  `ps2xIOP/src/emulator/iop_emulator.cpp`
- the optional `IopHost::audioSamples` output hook

These files remain under the GNU General Public License v3.0.

## psx-spx

The SPU2 register map, ADPCM decoding, ADSR envelope, Gaussian interpolation and
reverb behavior implemented by the SPU2 core follow the public documentation at
[`psx-spx`](https://psx-spx.consoledev.net/) (PS1 SPU / PS2 SPU2 sections).
`psx-spx` is a documentation reference, not imported source code.

## Other references

The SPU2 implementation also references behavior documented in PCSX2's SPU2
notes. No PCSX2 source code is included here.

## BrokenMesh/KimiKiss_AI_Translation (optional English patch support)

Support for the unofficial English translation patch references the technical
documentation and patch specifications of
[`BrokenMesh/KimiKiss_AI_Translation`](https://github.com/BrokenMesh/KimiKiss_AI_Translation)
(MIT License, Copyright (c) 2026 the KimiKiss English translation project
contributors) — specifically ELF compatibility specs D-027 (`string_from_cstr`),
D-041 (draw packet pool overflow guard), and D-035 (`.data` sprite canvas
dimensions). No translation text, patch binaries, or modified textures are
bundled in this repository; users apply or download `KimiKiss_EN.xdelta`
themselves (or via the launcher's optional on-demand patch helper).

## xdelta3 (optional on-demand patch helper)

The Windows launcher's optional "Apply English Patch" action downloads the
official Windows release of [`xdelta3`](https://github.com/jmacd/xdelta-gpl)
v3.1.0 (Apache License 2.0) on demand into a local untracked folder (`out/`)
when requested by the user. `xdelta3` is not bundled in this repository.

## Anime4K (optional Vulkan CNN upscaler)

The optional `Anime4K` 2x CNN upscaling shaders
(`third_party/PS2Recomp/ps2xRuntime/shaders/anime4k_cnn.frag` and
`anime4k_d2s.frag`) port the `Anime4K_Upscale_CNN_x2_M` network from
[`bloc97/Anime4K`](https://github.com/bloc97/Anime4K) (MIT License, Copyright
(c) 2019–2021 bloc97) to Vulkan GLSL 450. All original MIT license terms and
notices are preserved.
