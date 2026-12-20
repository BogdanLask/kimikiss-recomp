# Vulkan GS Renderer

The GS front end (`GS`, `GSPrimitiveBatch`, GIF arbiter) decodes GIF packets, builds draw batches, and delegates rasterization to a `GSRasterBackend`. Vulkan is the sole GPU raster API.

- **VRAM & texture helper:** `GSCpuBackend` (`gs_cpu_backend.{h,cpp}`) owns the emulated 4 MiB VRAM, CLUT state, GIF transfers, and PS2 PSM/CLUT decoding (`DecodeTexture` / `DecodeTextureRect`). It also serves as the opt-in `PS2X_GS=cpu` software fallback.
- **GPU rasterizer & presenter:** `GSVulkanBackend` (`gs_vulkan_backend.{h,cpp}`) rasterizes batches into per-FBP Vulkan color targets and presents directly through GLFW (`GLFW_NO_API`) + `VkSwapchainKHR`.
- **Shaders:** `ps2xRuntime/shaders/gs2d.{vert,frag}` (2D GS primitives), `gs_present.{vert,frag}` (swapchain presentation), and `anime4k_{prep,cnn,d2s}.frag` (optional 2x Anime4K CNN upscaler).

## Data Flow

```text
GIF packets / GS register writes
        |
        v
GS front end (gs_frontend.cpp)
  - builds GSPrimitiveBatch (sprite / triangle + GSDrawState)
  - tracks transfers, CLUTs, and VRAM mutations
        |
        +--> GSCpuBackend (GSVulkanBackend::m_memory)
        |      - 4 MiB VRAM, CLUTs, GIF IMAGE / local-to-local / local-to-host
        |      - DecodeTexture / DecodeTextureRect -> RGBA8
        |
        +--> GSVulkanBackend::Submit (queues clears and draws)
                    |
                    v
             PresentSwapchain()
              - flushes pending draws targeting displayFbp into m_targets[FBP]
              - renders fullscreen triangle (gs_present.{vert,frag}) into VkSwapchainKHR
              - renders F1/F2 ImGui overlays inside the swapchain render pass
              - zero CPU readback on normal frames
```

`m_readbackBuffer` is allocated and used only for opt-in diagnostics (`PS2X_GS_TEST`, `PS2X_DUMP_FRAME`, `PS2X_DUMP_TARGET`). When internal scaling `S > 1` is active, readbacks downsample through a lazy `1024x1024` blit image (`m_readbackBlitImage`).

## Vulkan Resources & Per-FBP Targets

- **Device & swapchain:** One `VkInstance` (with GLFW surface extensions), discrete GPU preferred, one graphics queue, `VkSurfaceKHR`, and a 3-image `VK_FORMAT_B8G8R8A8_UNORM` swapchain (`VK_PRESENT_MODE_FIFO_KHR` when VSync is enabled; `IMMEDIATE`/`MAILBOX` when `PS2X_VSYNC=0`).
- **Per-FBP targets (`m_targets`):** Each active `ctx.frame.fbp` owns a `VK_FORMAT_R8G8B8A8_UNORM` target sized `(1024 * S) x (1024 * S)` with `COLOR_ATTACHMENT | SAMPLED | TRANSFER_SRC | TRANSFER_DST`, a `presentDescriptor`, and a `drawTextureDescriptor`.
- **Double-buffering:** `sceGsSetDefDBuff` matches KimiKiss's `0x152420` layout (`fbp0=0`, `fbp1=70`, `zbufAddr=140`). `sceGsSwapDBuff` emits `GS_REG_FINISH` before switching the display environment, and `PresentSwapchain` only flushes pending batches targeting `displayFbp` so half-drawn back buffers are never presented.
- **Buffers & descriptors:** Host-visible vertex buffer (131,072 vertices), dynamic uniform buffer (16,384 x 256-byte slots), persistent 16 MiB staging buffer, a dedicated static descriptor pool (`m_whiteTexture` / `m_testTexture`), and a `FREE_DESCRIPTOR_SET` pool for dynamic textures.
- **Render pass:** Single color attachment (`LOAD` + `STORE`, no depth/stencil) with dynamic viewport, scissor, and blend constants. `vkWaitForFences` and `vkAcquireNextImageKHR` execute without holding `m_mutex`.

## Vertex Format & Coordinates

`GSVulkanBackend::Vertex` is 28 bytes:

| Field | Type | Meaning |
|---|---|---|
| `x, y` | `float` | GS framebuffer pixels minus `XYOFFSET` |
| `u, v` | `float` | Normalized texture coordinates |
| `r, g, b, a` | `u8` | Vertex color (`UNORM`) |
| `fog` | `float` | Interpolated fog factor (`0..1`) |
| `pad` | `float` | Alignment padding |

- `gs2d.vert` adds a pixel-center alignment shift (`vertexShift = 0.46875 / S`) so PS2 GS integer pixel centers (`ceil(x)`) align with Vulkan's `(px + 0.5, py + 0.5)` without tie-breaking seams.
- Sprites expand into two triangles with screen-side-paired UVs (swapping left/right or top/bottom when `v0.x > v1.x` or `v0.y > v1.y` so mirrored sprites render correctly).
- Flat shading copies the provoking vertex color across all vertices when `IIP` is disabled. `FST` UVs map `U/16 / texWidth`; non-`FST` UVs use affine `S/Q, T/Q` (`w = 1`).

## Shader Texture, Filtering & Blend Rules

### Texture Functions (`TFX`)

When `TME` is off, the vertex color is used directly. When `TME` is on, the fragment shader applies `TEXA` (baked during CPU decode) and combines texel and vertex color using PS2's `0x80 = 1.0` convention (`* 2`):

| `TFX` | RGB | Alpha |
|---|---|---|
| `0` `MODULATE` | `min(tex.rgb * vcol.rgb * 2, 1)` | `tcc ? min(tex.a * vcol.a * 2, 1) : vcol.a` |
| `1` `DECAL` | `tex.rgb` | `tcc ? tex.a : vcol.a` |
| `2` `HIGHLIGHT` | `min(tex.rgb * vcol.rgb * 2 + vcol.a, 1)` | `tcc ? min(tex.a + vcol.a, 1) : vcol.a` |
| `3` `HIGHLIGHT2` | Same RGB as `HIGHLIGHT` | `tcc ? tex.a : vcol.a` |

### Wrapping & Filtering

Texel coordinates wrap in `gs2d.frag` according to `CLAMP`:

| Mode | Behavior |
|---|---|
| `0` `REPEAT` | `coord & (size - 1)` |
| `1` `CLAMP` | `clamp(coord, 0, size - 1)` |
| `2` `REGION_CLAMP` | `clamp(coord, min, max)` |
| `3` `REGION_REPEAT` | `(coord & min) \| max` |

`TEX1` (`MMAG || MMIN == 1 || (MMIN & 4)`) enables 4-tap wrapped bilinear filtering in `gs2d.frag` (matching `GSCpuBackend::SampleTexture`); sprite batches with `TEX1 = 0` use nearest sampling. `TEST.ATE` / `TEST.ATST` discard failing fragments, and `fge` blends toward `FOGCOL`.

### Blending & PS2 Alpha Scaling

PS2 blending computes `(A - B) * C + D` from `{Cs, Cd, 0, FIX}` with `0x80` representing full alpha (`1.0`). After `alphaTestPasses`, `gs2d.frag` applies `alphaBlendScale = 255.0 / 128.0` and `FIX` constants scale by `min(alphaFix / 128.0, 1.0)` (`csel == 2`). Supported pipelines:

| Condition / `ALPHA` | Pipeline | Blend Factors |
|---|---|---|
| `!ABE` or `PABE` MSB clear | Opaque | Disabled |
| `ALPHA = 0x11` (UNDER) | `m_pipelineUnder` | `DST_ALPHA`, `ONE_MINUS_DST_ALPHA` |
| `ALPHA = 0x48` (`A=Cs, B=0, C=As, D=Cd`) | Additive | `SRC_ALPHA`, `ONE` |
| `ALPHA = 0x68` (`A=Cs, B=0, C=FIX, D=Cd`) | Additive-const | `CONSTANT_ALPHA`, `ONE` |
| `ALPHA = 0x64` (`A=Cs, B=Cd, C=FIX, D=Cd`) | Constant alpha | `CONSTANT_ALPHA`, `ONE_MINUS_CONSTANT_ALPHA` |
| `ALPHA = 0x42` (`A=Cd, B=Cs, C=As, D=0`) | Subtractive | Reverse subtract |
| Default `ABE` (`0x44`) | Standard alpha | `SRC_ALPHA`, `ONE_MINUS_SRC_ALPHA` |

## Offscreen Render-Target Sampling (`FBP=0x110`)

KimiKiss composites character sprites into offscreen target `FBP=0x110` (`640x768 PSMCT32`) using `ALPHA=0x11` (UNDER) and then blits `tbp0=0x2200` (`0x110 * 32`) onto the active display buffer (`FBP=0` or `70`).

When `TEX0.TBP0` matches an active GPU render target with rendered content (`findGpuTargetForTextureLocked`), `GSVulkanBackend`:
1. Flushes the offscreen pass and inserts a `COLOR_ATTACHMENT_WRITE -> SHADER_READ` barrier.
2. Samples the target's `drawTextureDescriptor` directly with `texAlphaScale = 128.0 / 255.0`.
3. Scales sampled target dimensions and `REGION_CLAMP` bounds by the active internal scale factor `S`.

## Texture Cache, Dirty Rects & Transient Atlas

- **Draw-before-VRAM ordering:** `BeginTransfer`, `UploadImage`, `WriteVram`, `ClearFramebuffer`, and `Flush` flush pending draws or resolve overlapping scratch regions before mutating CPU VRAM. Mid-frame flushes defer `vkWaitForFences` until the next submission, resource mutation, or readback.
- **Per-draw CLUT hashing:** Dynamic textures are keyed by `(TEX0, dimensions, TEXA, ExtractClutHash, vramEpoch)` and reload their own CLUT from VRAM on decode, avoiding palette collisions between simultaneously used CLUTs (e.g. `0x1FD8` vs `0x1FCC`).
- **Dirty-rect & page tracking:** Non-exact VRAM overlaps mark per-texture `dirtyPages` clipped to the batch's sampled UV rect (`computeBatchSampleRect`, supporting `CLAMP` and `REGION_CLAMP`) and upload only changed regions via `DecodeTextureRect` (`T8`/`T8H`/`T4`/`T4HL`/`T4HH`/`CT32` fast paths).
- **Transient sprite atlas (`m_atlasTexture`):** Small overwritten `FST=1` sprites and dialogue glyphs (`rw * rh <= 512 * 512`) are snapshotted into a persistent `1024x1024` per-frame atlas with `REGION_CLAMP` and uploaded once per frame, keeping heavy UI and CG transitions at ~1 flush/frame.

## Internal Scaling & Swapchain Presentation

- **Internal GS scale (`1x`–`8x`, `PS2X_GS_SCALE`):** Scales per-FBP GPU targets (`1024x1024` up to `8192x8192`, clamped to `VkPhysicalDeviceLimits`) while keeping 4 MiB CPU VRAM and GIF transfers at `1x`. At `S > 1`, nearest `GS_PRIM_SPRITE` draws snap to PS2 `ceil()` pixel boundaries with half-texel-edge UV alignment to prevent sub-pixel seams on `FBP=0x110` sprites. Live scale changes migrate existing targets via `vkCmdBlitImage`.
- **Display decoding:** Reads `PMODE`, `DISPFB1/2.DBX/DBY`, and `DISPLAY1/2` dimensions. Half-height `640x224` (`SMODE2=3`) frames present cleanly at 4:3 DAR (`640x448` logical aspect).
- **Aspect ratio modes (`F10` / `PS2X_ASPECT`):** `4:3 DAR` (default), `Integer`, `16:9 Crop` (uniform zoom-to-fill with `PS2X_CROP_BIAS`, default `0.85` to protect bottom dialogue boxes), and `16:9 Stretch`.
- **Scaling filters (`F9` / `PS2X_FILTER`) & scanlines:** `Nearest`, `Bilinear` (default), `Sharp-Bilinear` (`fwidth` anti-aliased transition band), `Bicubic` (16-tap Mitchell-Netravali `B=C=1/3`), plus optional CRT scanlines (`PS2X_SCANLINES=0.0..1.0`).
- **Optional Anime4K 2x CNN (`PS2X_ANIME4K=off|characters|full-frame`):** Lazily allocates a shared `1024x1024` `RGBA16F` scratch pyramid and runs a Vulkan GLSL 450 port of `bloc97/Anime4K`'s `Anime4K_Upscale_CNN_x2_M` (8 specialized pipelines + depth-to-space):
  - `Characters`: Resamples `FBP=0x110` onto its exact `1x` logical grid with 5x5 alpha-edge RGB bleeding (preventing dark fringes), upscales 2x into `m_anime4kCharOut` (`2048x2048` RGBA8, re-run only when `FBP=0x110` changes), and binds it when Stage 2 blits `tbp0=0x2200` onto the display buffer without affecting text or backgrounds.
  - `Full Frame`: Resamples the active display region onto `640x448` and upscales 2x into `m_anime4kFullOut` (`1280x896` RGBA8) before `gs_present.frag` applies aspect ratio, scaling filter, scanlines, and overlays.
- **Frame pacing & live resize:** A 60 Hz host pacer (`PS2X_MAX_FPS`, default `60`, `0` uncapped) prevents non-blocking windowed FIFO drivers from spinning. On Windows, a `WM_ENTERSIZEMOVE`/`WM_TIMER` hook keeps swapchain frames presenting smoothly while dragging or resizing the window.

## Known Limits

- **No depth buffer:** Only `ZTEST=NEVER` is honored (draw skipped); other depth tests render without Z comparison.
- **Unmodeled GS features:** Destination alpha test (`DATE`), `AFail` modes other than discard, dithering, framebuffer write masks (`FBMSK`), `FBA`, and mipmap uploads are not modeled.
- **No general GPU-to-CPU VRAM readback:** Offscreen target sampling handles matching GPU targets (`FBP=0x110`), but arbitrary sub-page or format-aliased GPU-to-VRAM feedback is not emulated.

## Key Files

| File | Role |
|---|---|
| `third_party/PS2Recomp/ps2xRuntime/src/lib/gs/gs_frontend.cpp` | GS state, batch builder, backend selection, swapchain/readback dispatch |
| `third_party/PS2Recomp/ps2xRuntime/src/lib/gs/gs_cpu_backend.cpp` | 4 MiB VRAM, CLUTs, GIF transfers, texture decode, CPU fallback |
| `third_party/PS2Recomp/ps2xRuntime/src/lib/gs/gs_vulkan_backend.{h,cpp}` | Vulkan device, per-FBP targets, pipelines, texture cache/atlas, swapchain presenter |
| `third_party/PS2Recomp/ps2xRuntime/shaders/gs2d.{vert,frag}` | GS 2D primitive shaders |
| `third_party/PS2Recomp/ps2xRuntime/shaders/gs_present.{vert,frag}` | Swapchain fullscreen-triangle presentation shaders |
| `third_party/PS2Recomp/ps2xRuntime/shaders/anime4k_{prep,cnn,d2s}.frag` | Optional Anime4K `Upscale_CNN_x2_M` (MIT, `bloc97/Anime4K`) Vulkan shaders |
| `third_party/PS2Recomp/ps2xRuntime/src/lib/ps2_debug_panel.cpp` | `F1` debugger & `F2` PC Settings ImGui Vulkan overlays |
| `third_party/PS2Recomp/ps2xRuntime/CMakeLists.txt` | `Vulkan` package lookup, `glslangValidator` SPIR-V rules, ImGui GLFW/Vulkan backends |
