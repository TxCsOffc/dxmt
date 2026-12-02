# DXMT fork: Direct3D 12 with ray tracing, DLSS → MetalFX, frame generation and HDR

Fork of [3Shain/dxmt](https://github.com/3Shain/dxmt) focused on its Direct3D 12 frontend. Tested with
Forza Horizon 6 on an Apple M5 Max (Wine 11.18 arm64 + FEX, Highball).

## What it adds

- **DXR ray tracing (tier 1.1):** state objects and DispatchRays (also through ExecuteIndirect), inline RayQuery,
  acceleration structures on Metal hardware ray tracing. The shaders are DXIL libraries converted to AIR by airconv;
  the traversal runs in Metal intersection queries.
- **DLSS / DLAA → MetalFX temporal upscaler** and **DLSS Ray Reconstruction → MetalFX temporal denoised scaler**
  (`nvngx.dll`, `nvapi64.dll`).
- **DLSS frame generation (Streamline DLSS-G) → MetalFX frame interpolation**, with HUD-less colour plus UI, and a
  disocclusion fix for the player car (`fg_fix`).
- **HDR** swap chains.
- Correctness fixes found in Forza Horizon 6: bindless ranges mixing depth and colour textures (red/pink water and
  foliage), DLSS jitter sign, depth bias, array lengths, and more.

## Performance work (same GPU, dxmtbench, 1728x1117)

| | before | after | vkd3d-proton + KosmicKrisp |
|---|---|---|---|
| frame | 6.43 ms | 4.50 ms | 6.65 ms |
| GI rays (any hit alpha test) | 4.65 ms | 2.98 ms | 4.97 ms |
| shadow cascades | 0.94 ms | 0.80 ms | 0.86 ms |
| gbuffer (4 MRT) | 0.51 ms | 0.40 ms | 0.44 ms |

- **Exact-width varyings:** the vertex shader writes only the components the pixel shader reads (airconv
  `SM50_SHADER_VARYING_LINK`); falls back to 4-component varyings if Metal does not link the pair.
- **Lossless texture compression:** `PixelFormatView` only where a view of another format can happen.
- **Ray tracing:** ray generation shaders linked privately into a per-pipeline launcher kernel; any hit shaders
  called directly; per-candidate hit record cache; 750 → 370 bytes of stack per ray thread.
- **Clears folded into the next render pass** (load action clear), pooled indirect command buffers, no redundant
  pipeline state sets, encoder labels only while profiling.

## Later work (2026-11-29)

Measured on an Apple M5 Max. The in-game figures come from Instruments traces of Forza Horizon 6 at 1920x1200;
the others from synthetic test programs that are not part of this repository.

- **Submission thread and early commits:** command lists are encoded off the application's thread and committed
  while the frame is still being encoded. In the game the GPU was busy 51% of the time before both changes and
  87% with them (different scenes, so not a frame rate comparison).
- **Ray tracing shaders:** 1040 of the game's 1299 any hit shaders have no effect and the other 259 have 81
  different bodies. The former are left out and identical hit shaders share one function. Synthetic scene with
  600 hit groups: shadow rays about 1.25x faster, closest hit rays 1.16x, pipeline creation 1.26x. The picture
  of the sharing test is bit identical with the optimisation off and on. A higher frame rate was seen in the
  game; it has not been measured there.
- **Fixes:** a single infinite pixel blacking out the DLSS output, the Steam overlay drawn twice on a Present,
  copies of RGB9E5 / RG11B10 textures changing.
- **Frame generation:** a second interpolator after MetalFX. A small improvement on captured frames
  (28.06 -> 28.32 dB against held-out frames); thin doubled edges remain.

## Later work (2026-12-02)

- **Merged upstream main (f0f9000).** Upstream's airconv fixes and its ExecuteIndirect prepass are in: indirect command
  buffers are filled by a compute pass before the render pass instead of by a vertex function inside it. Indirect draws
  with geometry or tessellation pipelines now update root arguments and buffers per command. Where both sides had
  implemented the same thing, the fork keeps its own: occlusion queries and predication, `ID3D12Device5` and later,
  command list events.
- **Acceleration structures that outgrow their allocation** are switched to the new allocation in GPU order. Before,
  work recorded earlier but not yet executed could trace the new, unbuilt structure.
- **NVAPI:** driver settings (DRS) are a real in-process store, which Streamline reads for DLSS-G;
  `NvAPI_InitializeEx` and the call reporting functions exist; flip metering reports not supported.
- The ring allocator for copies reuses oversized blocks instead of allocating them again every time.

## Switches (environment variables)

| variable | effect |
|---|---|
| `DXMT_EXACT_VARYINGS=0` | 4-component varyings everywhere |
| `DXMT_TEX_COMPRESS=0` | `PixelFormatView` on every texture |
| `DXMT_RT_DIRECT_RAYGEN=0` | ray generation through the function table |
| `DXMT_RT_DIRECT_CALLS=0` / `all` | no direct shader calls / every non-recursive shader called directly |
| `DXMT_MERGE_CLEARS=0` | every clear in a render pass of its own |
| `DXMT_PASS_LABELS=1` | Metal encoder labels (application PIX events, shader hashes) |
| `DXMT_AIR_DUMP=C:\dir\` | save the AIR of every compiled shader |

Live settings are read from `C:\highball\live.txt`, one `name value` per line:

| name | default | effect |
|---|---|---|
| `async_submit` | 1 | encode on the submission thread (also `DXMT_ASYNC_SUBMIT=0`) |
| `commit_ms` | 0.05 | commit encoded work this often while encoding; 0 = only at the end |
| `rt_tlas_refit` | 0 | refit top level acceleration structures on an update instead of rebuilding them |
| `rt_optimize` | 1 | leave out any hit shaders without effect, share identical hit shaders (read when the pipeline is created) |
| `fg_mode` | 1 | 0 = MetalFX frame interpolation alone |
| `fg_fix` | 4 | disocclusion fix of the frame generation |
| `dlss_sanitize` | 1 | replace non-finite colour before the temporal upscaler |
| `dlss_jitter_x`, `dlss_jitter_y` | -1 | DLSS jitter sign |
| `label_passes` | 0 | name Metal passes after their shaders for profiling |

## Building

The D3D12 headers in the `include/native/directx` submodule need a regenerated `d3d12.h`:

```
git -C include/native/directx apply ../../../patches/mingw-directx-headers-d3d12.patch
```

Then build as upstream DXMT (meson, cross file for arm64ec).

## Known issues

- Forza Horizon 6: ray traced reflections and indirect light still flicker in places (seen on polished floors). Under
  investigation.
- Frame generation shows artifacts when the base frame rate is low (e.g. 4K with DLSS Balanced): MetalFX struggles
  with very large motion between frames. It looks much cleaner at about 40+ rendered frames per second.
- Experimental: tested mostly with one game.
