# Sun shadows: the engine's cascades and shadow mask, the enhanced mask (M11 shadows)

> Note (2026-11-05): the settings `shadows.cascade_blend`, `shadows.fade`, `shadows.softness`, `shadows.split` named below were removed (removed 2026-11-05, now a constant in code or an always-on behaviour: see `docs/research/settings-audit.md`); read them as the history / the values the code now fixes, not as switches to set.

Status: the enhanced mask pass and the cascade overrides are built and verified in game (`src/enh/shadows.*`, `src/engine/shadow_maps.*`,
`shaders/shadows/shadow_mask.*`); settings category Shadows (`shadows.*`; player default on since 2026-10-23 with filter low + 2048 maps, off = the game's shadows in the test baseline: overlay.md 2.3).
[C] = confirmed (decompiled and/or measured in the running game), [I] = inferred.

## 1. The complaint, and its cause

Walking inland from the opening beach towards the big cliff, the cliff's shadow fades in sharply a few metres ahead. The
D3D9 renderer shows exactly the same behaviour as the Vulkan one (user, 2026-10-22): it is the engine's design, not a
translation bug.

The cause [C]: on High, the sun cascades reach only **7,500 units (75 m)**, and the shadow mask lifts the cascade shadow
to fully lit between **0.8 x and 1.0 x of that range** (60-75 m, `FadOut`). Beyond it only the coarse terrain variance map
(1024², ~59 units per texel, light-bleeding cut 0.7) shadows the ground. A shadow cast by geometry that is not in the
terrain map, or that the variance map washes out, appears over 15 m of walking at 60-75 m from the camera. Within the
cascades the edges are 8 point-sampled, dither-rotated taps (noisy), and the cascades switch hard at each split (stencil).

## 2. The shadow mask (`eCImageFilterShadowMask::OnUpdateOutput` 0x668560, `post_SSM.fx`) [C]

`eCIlluminationAdmin::UpdateShadowMask` (0x5748d0) only updates the mask filter (`illum+0x448`, or the "Blur" filter
`+0x458` when SoftShadows is on) and stores the result at `eCShaderMaterialAdmin+0x298`: the `smpShadowMask` (s0) of every
material pixel shader. Mask = A8R8G8B8 at the scene size: **alpha = sun shadow** (1 lit), **red = SSAO**.

The pass, as logged with `-LogFrame` (opening beach, 1600x900; HAL logs now print each effect pass's constants and the
targets' formats):

1. R32F 400x225 (depth downscale); SSAO into A8R8G8B8 800x450; BlurSSAO twice.
2. The mask target 1600x900 A8R8G8B8 with the scene's D24S8: UpscaleSSAO (RGBA, z ALWAYS).
3. **One quad per cascade, near to far**, technique **SSM** (terrain map present; `DSSM` without one, `SSM_Low` without
   SoftShadows): z GREATER against the quad depth (VS `c2.x` = the cascade's far end as hardware depth: 0.9757 /
   0.9892 / 0.9971), stencil EQUAL 0 with PASS = FAIL = INCR, colour mask A. A pixel takes the first cascade whose far
   plane is behind it: planar selection by view z, hard edges.
4. **VSSM** quad at z = 1: the terrain variance map alone where no cascade drew; its stencil ops ZERO reset the stencil.
5. **Blur** (SoftShadows): 9-tap depth-aware bilateral blur of the whole mask into a second 1600x900 target = the s0 mask.

Per cascade constants (PS):

| reg | name | value (High, beach) |
|---|---|---|
| c0..c3 | DepthToShadowMatrix | `split+0xa0` (light view x ortho x bias) x the depth-map reconstruction (below) |
| c4..c6 | DepthToVarianceShadowMatrix | the terrain map's, same chain |
| c7 | DizzerKernelSize | 2.5 / map size |
| c8 | FadOut | (camFar / (0.2 Max), -4) = (40, -4): `fade = saturate(d c8.x + c8.y)` |
| c9, c10 | MinVariance, MinLightBleeding | 1e-5, 0.7 |
| c11 | (preshader) | 1 / (1 - 0.7) |

Reconstruction: `d` = depth-map value (view z / engine far, c11.w = 60,000 on High); the quad's texcoord `t` = D3D9 pixel
/ size; `p = (d (2 t.x - 1), d (1 - 2 t.y), d, 1)`; the cascade texcoord = `(dot(c0, p), dot(c1, p), dot(c2, p),
dot(c3, p))` (w = 1, orthographic). SSM's pixel: `max(mean of 8 compares, fade) * terrain`, compare `lit = z < stored`
(no hardware compare, no slope bias); terrain = `max(z <= mean, saturate((var / (var + (z - mean)^2) - 0.7) / 0.3))`.

## 3. The cascades (`eCCascadeShadowMap`) [C]

### 3.1 Object, splits, fit

`eCCascadeShadowMap` (0x40 bytes): `+0x10` light direction, `+0x1c` MaxDistance, `+0x20` LogSplitFactor, `+0x24` map size,
`+0x28` split count, `+0x30` splits array (elements 0x168 bytes: `+0x0c` size, `+0x18` image, `+0xa0` texture matrix,
`+0xf8` depth bias, `+0x160` split start).

* Rendered **every frame** by `eCCascadeShadowMap::RenderShadowMaps` (0x59f200), called from a pre-pass op of the main
  view's frustum database (`eCDirectionalLight_PS::UpdateShadowMaps` 0x591fb0); the depth maps are DF24 (sampled D32F).
* Split starts: `t = i / N`, `lin = (Max - 1) t + 1`, `log = Max^t`, `start = (lin - log) * factor + log`. High (7500,
  3, 0.4): **1 / 1012 / 2230 / 7500** (rvk.log: "splits 1012, 2230, 7500"); Medium (5000, 3, 0.65): 1 / 1090 / 2269 / 5000.
* Fit: a bounding sphere of the slice frustum, light-space box = centre +- radius, z minimum forced to -100,000 (casters up
  to 1 km towards the sun). Snapped to whole texels (`eCShadowMapDirectionalLight2::UpdateCamera` 0x5a13e0): no shimmer.
* Texture matrix: `view * ortho * bias`, bias = 0.5 / -0.5 scale + (0.5 + 0.5 / size) (D3D9's half texel), z - (1e-4 +
  3e-5 i) (about 10 + 3 i world units; no slope bias).
* Measured texel sizes (High, 1024²): 3.6 / 7.9 / 26.7 units (cm).

### 3.2 Configuration and override

`eCIlluminationAdmin::ApplyConfiguration` (0x577a50) reads `/Engine/Render/Shadows/<Quality>/{EnableTerrainShadows,
TerrainShadowMapSize, EnableDetailShadows, DetailShadowMapSize, DetailShadowMapCount, DetailShadowMapViewRange,
DetailShadowMapSplitFactor, ScreenSpaceAmbientOcclison, SoftShadows}` (`data\ini\ConfigDefault.xml`), writes the size,
calls `SetSplitCount` (0x59f650), then writes MaxDistance and the factor. The size has no power-of-two or maximum check.

Our override (`engine/shadow_maps.*`): a pre-hook of `RenderShadowMaps` writes MaxDistance / LogSplitFactor (read every
frame) and, for a new size, calls `SetShadowMapSize` (0x59f600, frees the splits) + `SetSplitCount` - what
ApplyConfiguration does. The game's values are tracked (a value the game writes after ours becomes the new game value), so
"game" restores them and a changed Shadow Quality is followed.

### 3.3 Terrain map, casters

`eCShadowMapDirectionalLight2VS`: G32R32F 1024² variance map (z, z² + 7-tap blur), fitted to camera +- camera far,
re-aimed only after the camera moved > 32 texels (~1,900 units) or the sun turned > 0.5° (the occasional ~200-draw Shadow
view). Casters by `ShadowCasterType` (`eCIlluminated_PS+0x38`) [I: terrain + buildings in the terrain map, buildings +
objects in the cascades]. Per cascade caster culling: no size cutoff; each entity casts only within its own view distance
(`entity+0xcc * db+0x15b4`, fading over the last 10 %), so a longer range cannot show casters the player cannot see anyway.

## 4. The enhanced mask (`enh/shadows.*`, `shaders/shadows/shadow_mask.*`)

A `d3d9::DrawReplacer` for the main view's ShadowMask pass (the device now holds several replacers, each with
`handles()`):

* Cascade draws (a PS with `DepthToShadowMatrix`, `ShadowSampler`, `DepthSampler`: SSM, DSSM, SSM_Low; found by CTAB names,
  new `d3d9::Semantic`s) are skipped; their matrix, the quad depth (VS c2.x) and the cascade map are kept.
* At the frame's last cascade (as many as the scene hooks counted DF24/DF16 cascade maps this frame,
  `Device::countShadowDepthMap`) one procedural triangle at z = 1 draws the whole mask on that draw's own states (z GREATER =
  every non-sky pixel, stencil EQUAL 0 INCR, alpha only); the engine's VSSM then finds the stencil set and draws nothing but
  its stencil reset, and the engine's Blur runs unchanged. If the VSSM comes first (fewer cascade draws than maps), the mask
  is drawn there.
* Shader: the engine's reconstruction and matrices; splits from the quads' hardware depth through the main camera's
  projection (`viewDepthOfHardwareZ`); per cascade an N x N grid of bilinear PCF taps (one `textureGather` + 4 compares
  each; N = 2 / 3 / 4) with a receiver-plane depth bias + a constant bias. The receiver plane comes from the depth map's
  neighbours, on each axis the one with the smaller depth step (one-sided difference), clamped to 3 x the depth of a 45°
  texel: screen derivatives (`dFdx`) of the reconstructed position jump across every stone and leaf edge, and the wrong
  plane shadowed the surface itself (a soft dark patch over the shell pile of `shadow_inland_b` that D3D9 and the engine's
  own mask leave lit, section 5); the cascades blended over the last `cascade_blend` of each
  cascade's depth range (when the next map covers the pixel); the last cascade faded over its last `fade` (0.35); times the
  engine's terrain term, exactly as SSM.
* Filter cost (S-8, frame-ownership.md 14.11): the 3x3 / 4x4 grids are one separable weighted pass over the touched texels by 2x2 gathers (4 / 4-9 gathers instead of 9 / 16; the receiver plane at the texel), the 2x2 Low filter keeps the per-tap form; the depth cross is 2 gathers; only the reachable cascades are computed; terrain fetch skipped at shadow 0; the RT term skips the cascades where it covers the pixel. RGA gfx1035 77 -> 67 VGPRs; no GPU change on the XTX (0.05 ms at 1600x900), picture unchanged.
* Filter width: `softness` texels between taps in the nearest cascade; the coarser cascades take fewer texels
  (`texelWorld[0] / texelWorld[i]`, at least half a texel), so their edges do not grow into metre-wide blobs.
* Engine side ("auto" with the enhanced mask): 4096² maps, 100 m range, split factor 0.4 -> splits 1 / 1347 / 2945 /
  10000, texels 1.2 / 2.6 / 8.9 units (the game: 3.6 / 7.9 / 26.7). User feedback that led there: at the game's 75 m with
  0.4 - 0.45 the enhanced shadows were "crisp close by, less detailed further, blobs at the far" (the far cascade's 27 cm
  texels under a fixed 4-texel filter).

Settings: `shadows.enabled`, `shadows.filter` (low / medium / high), `shadows.softness`, `shadows.cascade_blend`,
`shadows.fade`, `shadows.bias`, `shadows.map_size` (auto / game / 1024 / 2048 / 4096), `shadows.range` (m, 0 = auto),
`shadows.split`, `shadows.debug` (cascades: the mask shows 25 / 50 / 75 % per cascade; cascade_term / terrain_term: one
term alone).
Tooling: `scripts/shadow-compare.ps1` (engine vs enhanced at rvkcompare spots; the explicit spots `shadow_inland_*` walk from
the beach towards the cliff), rvk.log `enh: shadows: ...`, `engine: shadow cascades: ...`.

**Regression and fix (2026-10-28 / 29, docs/research/engine-frame/shadow-bug.md):** from d120038 (reversed depth) the mask
triangle's vertex shader read `pc.draw.posFix.zw` from the `ShadowBlock` (a replaced draw's block, not a DrawBlock), the triangle was
clipped and the mask drew nothing = no enhanced sun shadows. Fixed by a `depthRemap` field in `ShadowBlock` (shared GLSL declaration
`shaders/shadows/shadow_block.glsl`; rvk_tests `shadows_block_glsl_matches_cpp`). A replacer's own block must carry everything its
shaders read from `pc.draw`.

## 5. Results (2026-10-22, 1600x900, AMD test machine)

* Splits and texels as computed (rvk.log `enh: shadows: mask pass ...`): game 1012 / 2230 / 7500, 3.6 / 7.9 / 26.7;
  auto 1347 / 2945 / 10000 at 4096², 1.2 / 2.6 / 8.9. `engine: shadow cascades: ...` logs the game's values and ours.
* D3D9 (passthrough) vs the Vulkan engine mask vs enhanced at `shadow_inland_b` (the clearing inland of the beach): after
  the receiver-plane fix all three agree on what is lit; the enhanced edges are smooth instead of dithered.
  `shadow_inland_high` (30 m up): palm-frond shadows on the path keep their shape (the engine: blobs); bushes 80 - 110 m
  away get their canopy / cliff shadows (the engine: lit, beyond its 75 m).
* Debug views `shadows.debug=cascade_term` / `terrain_term` separate the two terms (how the false self-shadow was found).
* GPU (`-PerfFrame`, beach, `rvk_shadows`): frame 1.94 -> 2.63 ms; cascades 0.16 -> 0.69 ms (4096²), the mask's draws
  ~0.19 -> 0.27 ms. Validation layer clean.
* Not yet reproduced: the walk to the starting area's cliff itself (its place is not known to the spots; the explicit
  spots `shadow_inland_a` / `_b` / `_top` / `_high` / `_far` look inland from the beach).

## 6. Open

* Ray-traced sun shadows (RT tier) as a later source of the same mask alpha: the mask pass is the seam.
* The terrain variance map's size / light bleeding beyond the cascades.
* PCSS-style contact hardening.

## 7. Lamp shadows (clustered lights, 2026-11-05)

Point lights (candles, torches, lamps) get ray-traced shadows of their own, `lighting.light_shadows` (gpu-scene.md 9.10, rtgi.md 28): the engine's own point-light shadows (3 lights, atlas) stay for lights with a shadow channel; every other light of the table is traced by the `light.shadow` pass and scales the light's colour in the material variants. Debug view `lighting.debug=shadows`. Verified: the hero's and palm leaves' (cut-out) shadows from a spawned light (`rvk_pointshadow cast=false`), Vulkan = D3D12. Engine-owned register lights get their table twin's visibility since 2026-11-05 (rtgi.md 28; not yet seen at a walked-in lamp).

## 8. Sun shadow quality roadmap: SDSM fit, multiview cascades, PCSS + temporal denoise (Stage 0 design note, 2026-11-14)

Status: DESIGN ONLY (no code yet). [E] = estimate from a model (not measured in the game), [C] = from the engine notes (docs/research/engine-frame/E-shadows-lights-sky.md, README.md "The shadow views' setup", B-frustum-db.md), [I] = inferred. The per-pass in-game cost table (beach / jungle / harbour_docks / shadow_inland, Full + Wrapper, `RVK_PERF_FRAMES=24`) is still to be measured; section 5's old figures (cascades 0.16 -> 0.69 ms at 4096², mask draws ~0.27 ms, XTX) are the only numbers so far.

### 8.1 What GD3D11 does (E:\git\github\GD3D11, D3D11ShadowMap.cpp)

Same family as the engine, no SDSM, no multiview: per cascade the frustum slice's *minimal* bounding sphere (centre slid along the view axis until near / far radii are equal), radius rounded up to 1/16, light-space centre snapped to `floor(c / texelSize) * texelSize` on a world-origin grid; cascades rendered one DSV after the other (texture array or atlas); PCSS exists as a light-size setting in the shader (`SQ_LightSize`); no temporal filter. Reusable: the minimal-sphere fit and the grid snap.

### 8.2 The engine's fit (the seam) [C]

`RenderShadowMaps` 0x59f200 computes per split: the slice frustum (NDC box inverse-projected, planes 0 / 1 set to the split's start / end), a bCSphere by **incremental Merge of the 8 corners (not minimal)**, box = centre +- radius in light space (z min -100,000), stored at `split+0xe0` (box), `+0x60` (light view), `+0x100` (world slice frustum = the caster-cull beam), `+0x160` (start). Then `split vtbl+0x170` = `eCShadowMapBase::RenderShadowMap` 0x5a1070 -> `UpdateCamera` 0x5a13e0 (view = inv(L), ortho from the box, texel snap by `fmodf` of the projected translation, texture matrix `split+0xa0` = bias x P x V) -> `RenderShadowScene` -> `eCRenderSystemAdmin::RenderShadowMap` 0x66ce00 (`ExtractShadowMap` incl. `UpdateFrustumFilter` 0x5a1870 reads the beam at `+0x100`, origin `+0x80`; then the draws). The mask (and our RT shadows) read `split+0xa0` afterwards. Consequence: **a post-hook of `UpdateCamera` can rewrite camera view / projection (`split+0x58` camera `+0x10` / `+0x50`), the texture matrix `+0xa0`, and must also rewrite the beam `+0x100` (+ `+0x80`) so the caster cull matches** (otherwise casters outside the engine's box but inside ours are culled: shadows missing at the cascade edge). Open: the exact plane layout `UpdateFrustumFilter` reads (decompile 0x5a1870 first; these facts come from earlier sessions' Engine.dll notes and were not re-decompiled now); Full's owned cascade records (F3-1) read the same per-split view block, so the same hook feeds them.

### 8.3 Does SDSM pay? Texel density model [E]

Model script (flat ground, eye 1.7 m, fovY 50 / 65°, 16:9, pitch -6 / -25°, sun 35 / 60°, camera yaw 0 / 90 / 180° to the sun, splits 1 / 1347 / 2945 / 10000 as in "auto"): side length of the square map footprint
* min bounding sphere (GD3D11 fit): 26 / 57 / 192 m (fovY 50), 35 / 77 / 262 m (fovY 65);
* tight light-space box of the slice frustum: 0.86 - 1.0 x the sphere;
* tight box of the *visible ground pixels* in each slice (the SDSM idea, ground only; casters are z-side, not receiver x/y): 1.2 - 1.8 x smaller than the sphere for cascade 0, 1.3 - 2.8 x for cascade 1, 1.6 - 4.1 x for cascade 2 (the far slice sees the ground only in a narrow band below the horizon).

The measured engine texels (1.2 / 2.6 / 8.9 cm at 4096²) are ~1.9 x coarser than the min-sphere model's 0.6 / 1.4 / 4.7 cm: **the engine's incremental sphere merge is looser than a minimal sphere** (to be confirmed by logging the engine's box side). Stages by gain per risk:
1. min-sphere fit + grid snap instead of the merge sphere (free, rotation invariant, no shimmer risk): ~1.9 x linear density (3.6 x texels) at the same map size, or the same density at 2048² (cascade cost / 4);
2. SDSM bounds on top (visible min / max depth + light-space x / y bounds per slice): a further 1.2 - 2.8 x linear on flat ground (more in forests / interiors), but the footprint follows the view direction: it needs the quantisation below.

### 8.4 Plan A (SDSM fit)

* Where: an `UpdateCamera` post-hook in `engine/shadow_maps.*` (setting `shadows.fit = engine | sphere | sdsm`, Shadows page, `Spec::needs` shadows.enabled; `engine` = no hook work).
* A1 `sphere`: minimal sphere of the slice (GD3D11's formula, radius ceil to 1/16), centre snapped on a world grid of `texelSize`; rewrite view / projection / `+0xa0` / beam. No GPU work.
* A2 `sdsm`: compute reduction over the previous frame's scene depth (quarter resolution: min / max view depth + light-space x / y bounds per slice, workgroup reduction + atomics, ~0.03 ms [E]) into a small readback buffer (never the write-combined frame ring), consumed by the next frame's hook (one frame of lag), widened by a margin proportional to the camera's per-frame translation / rotation, reset to the sphere fit on a camera cut / loading, and quantised: extent rounded up in 1/16 steps with hysteresis (shrink only after ~30 stable frames), centre snapped to whole texels of that extent, so a rotating camera moves the box in whole-texel steps. A GPU-side fit is impossible for the engine's draws (CPU constants) and the owned cascades read the same CPU view block: one frame of lag + margin is the design.
* Verification: slow-rotation scenario, crops of one shadow edge over 8+ frames, camera cut / quick-load; log line `enh: shadows: fit ...` (side and cm per texel per cascade).
* Risks: caster-cull consistency (8.2), FSR jitter in the reduced depth (margin), flicker when the margin is too tight.

### 8.5 Plan B (multiview cascades): expected NOT to pay [I]

Full's owned cascade draws are persistent records flushed as a few indirect draws per view (14.29.1: cascades 42 -> 4 commands, 0.21 - 0.30 ms GPU on the XTX at 4096²): what is left is vertex work + rasterisation of each cascade's own casters, which multiview does not reduce (and a draw visible in one cascade would run its VS for all views unless a per-view cull in the VS / view masks is built). Multiview saves command recording / draw setup, which the indirect flush already collapsed. Seams if built: `Device::ownedFlush` per view slot (`owned_persist.cpp`, shared file), dynamic rendering `viewMask` (core 1.1), a depth array target (the mask reads three separate maps through bindless slots), D3D12 view instancing tier or `SV_RenderTargetArrayIndex` from the VS (`VPAndRTArrayIndexFromAnyShaderFeedingRasterizer` cap; fallback = today's path). Wrapper mode records the cascades through the engine's own sequential passes: no multiview there. The point-light atlas has no cubes (one 2D atlas, a pass per cell). Decision: not before A1 / A2 are measured; revisit only if the owned cascades cost > 0.3 ms CPU or VS-bound GPU at the player defaults.

### 8.6 Plan C (PCSS + temporal denoise) [I]

Seam: `shadow_mask.frag.hlsl` `cascadeShadow`. PCSS = blocker search (8 Vogel taps over a light-size kernel) -> penumbra -> 4-8 Vogel taps rotated per pixel (interleaved gradient noise + per frame); denoise: `rt_shadow_temporal` / `rt_shadow_spatial` (reprojection + clamp) extended to take the cascade term. **Motion vectors exist only with a G-buffer motion target (FSR / FG / native AA)**; with upscaling off the cheap source is camera-only reprojection from depth (static scene exact, actors ghost; tight neighbourhood clamp) with a spatial-only fallback (the engine's Blur follows our mask anyway). Today's 3x3 / 4x4 gather grid is 4 gathers (0.05 ms at 1600x900 on the XTX), so C is a *quality* option (`shadows.soft = off | pcss`, default off), not a cost win, unless it replaces the grid on the integrated-GPU preset. A small default light size keeps the game's look; judge on `shadow_inland_*` with `shadow-compare.ps1`.

### 8.7 Order and gates

A1 -> measure density + picture -> A2 -> measure -> C -> B only if justified. Per stage: rvk_tests, `dxil-check embedded`, `rvk_vktest --passes`, `rvk_rhitest --validation` (+ `--d3d12`), `rvk_d3d9test --validation`, `shadow-compare`, refcompare Full at the shadow spots, picture_check, perf-ab (`-Key shadows.fit -A engine -B sphere`) at beach / jungle / harbour_docks / hold. Shared-file edits expected: `engine/shadow_maps.*`, `enh/shadows.*`, `core/settings.cpp`; none in owned_persist / static_ops for A and C.

### 8.8 Stage A1 result (2026-11-14): `shadows.fit = engine | sphere` (default sphere)

Decompile of `UpdateFrustumFilter` 0x5a1870 (headless Ghidra, Engine.dll): it is one call, `eCBeamTree::Init(db+0x118, split+0x100, split+0x80)`: the caster-cull beam is the camera's **slice frustum** (`+0x100`, set by `RenderShadowMaps`) with `+0x80` as the sweep direction, NOT the light box. A tighter box therefore needs no beam rewrite (the slice frustum is a superset of what any fit inside it can see); the shadow camera's own frustum (rebuilt from the new projection x view) still culls casters outside the box. `RenderShadowMaps` 0x59f200 confirmed: light view L = LookAt(light dir) with the main camera's position as translation, sphere = 8x `bCSphere::Merge` of the view-space slice corners, centre -> world (inv view) -> light (inv L), box = centre +- radius (z min -100,000); `UpdateCamera` 0x5a13e0 then builds V = inv(L), ortho from the box, the texel snap (`fmodf` of the projected V translation by 2 / size: origin-anchored grid, stable while the box size is constant) and the texture matrix.

Built (`engine/shadow_maps.*`): a pre-hook of `UpdateCamera` (verified at install: the Dir2Ex vtable slot +0x160 must be 0x5a13e0; acts only on cascade splits) overwrites the split's box (+0xe0..0xf4) with GD3D11's minimal sphere of the slice (`minimalSphere`, pure, unit-tested; radius rounded up to 1/16 cm so projection noise never rescales the map) before the engine builds camera, projection, snap and texture matrix from it: cascade draws, the owned cascades (Full), the mask and RT shadows all read the same result. `native/effect_ops_setup` (group 2048) compares the engine's camera with one composed from the engine's own fit: while the override is active it skips that compare (`fitOverridden()`; the composed camera draws nothing). rvk.log `enh: shadows: fit sphere: cascade i a .. b: box side ... (engine ...) cm, ... cm per texel`.

**Measured (rvk.log, 1600x900 test window, 4096^2, auto splits 1 / 1347 / 2945 / 10000):** engine box side 4920 / 10721 / 36403 cm -> sphere 4215 / 9220 / 31303 cm = **x1.17 / x1.16 / x1.16 linear** (cm per texel 1.20 / 2.62 / 8.89 -> 1.03 / 2.25 / 7.64; at the spot with a narrower view 0.92 -> 0.77, x1.19), i.e. ~1.35 x texel area for free (no GPU pass, one hook call per cascade and frame). **The 1.9 x claim of 8.3 was wrong:** the model's fov was narrower than the game's; the engine's merged sphere is only ~16 % looser than the minimal one. Pictures (`out/shadows/20261114-211011/sbs_*.png`, left engine fit, right sphere, shadow_inland_a / _b, beach_sun, _far): the same shadows, no missing casters at the cascade edges, no new artefacts (differences: water and foliage animation only; I read inland_a and inland_b). The remaining gain of section 8.3 (1.2 - 2.8 x on visible ground) is SDSM's (A2).


### 8.9 Stage A2 result (2026-11-14): `shadows.fit = sdsm` (opt-in, "Adaptive"; default stays sphere)

**Built.** `enh/sdsm.*` + `shaders/shadows/sdsm_reduce.comp.hlsl` (pass `shadows.sdsm` at AfterDepthPrepass: the hardware depth is complete there, in Wrapper and in Full): every 2nd pixel in x / y of the main view's depth, non-sky pixels binned by log view depth (128 bins, zMin 10 cm .. the player's shadow range), per bin the light-space x / y min / max (level 1: 16x16 group, groupshared atomics; level 2: `rvkRwAtomicMax` of the non-empty words into a 2 KiB buffer, cleared with `fillBuffer` first; order-preserving uint encoding, 0 = empty, so max of x, -x, y, -y). The result is copied into a Readback buffer (4 slots, like depth_z compare) and decoded at the top of the next cascade updates once `completedFrame()` passed it (never waits, never touches the frame ring). Off = the pass, the pipeline and the buffers do not exist. The light space is the engine's (the inverse of `split+0x60`, camera position as translation); the reduction stores the matrix it used, the pose and the projection. DXIL parity, ABI `BLOCK(SdsmPush)`, `rvk_vktest --passes` pass.

**Fit** (`engine/shadow_maps.cpp`, the pure part `sdsm::fit` / `merge` / `step` / `snap` / `margin`, unit-tested): the UpdateCamera pre-hook computes the sphere box as in 8.8 and then, per cascade, merges the bins overlapping the slice [n, f] (conservative: whole bins, 5 %), shifts them into this frame's light space (difference of the inverse light matrices' translation), widens by `margin = translation + angle * f + 30 cm + 1 % of f (+ the throttle's drift allowance)` where translation / angle are the REAL pose difference between the reduction's camera and this frame's (so the margin follows the measured latency, not an assumed frame), keeps the sides within 2:1 (the mask's filter is sized from the x axis), rounds each side up on a 2^(k/16) grid (grow at once, shrink after 90 calm updates to the grid value above the window's peak), snaps the centre to whole texels (the engine's own origin-anchored snap then keeps the grid world-stable while the extent is constant), caps at the sphere's side. z is the sphere's (casters toward the sun are still culled by the slice beam, 8.8). Shadow range: the last cascade's end follows the visible depth x1.6 (min 1500, max the player's range, same step / hysteresis), so interiors split a shorter range (everything visible stays before the fade zone of the last cascade). Fallback to the sphere box per cascade (counters in the 5 s log line `enh: shadows: sdsm (5 s)`): no data, data older than 3 updates / 0.25 s, sun turned (light axes changed > 2e-4: ~every 0.5 degree during a sun sweep) or field of view changed, motion since the reduction > 4 m or 20 degrees, empty slice; a camera cut (jump > 10 m, fov change, gap > 0.3 s = loading / menu) drops the data and the extents until a reduction that ran after the cut arrives. The throttle (cascades redrawn every 2nd frame while the camera drifts less than a limit) uses tighter limits under sdsm (60 cm / 0.006).

**Latency (measured, rvk.log `reduction age`).** The reduction of frame N is read when the GPU completed frame N: at the cascade update of frame N+1 it is almost never complete; the use is at N+2 (age histogram over a run at 1600x900 Full: 0 / ~25 % at 1 update / ~75 % at 2 updates, never 0 or more than 2; mean 1.7 - 2.0). The margin therefore covers two frames of camera motion; averaged it is 5.5 % of the slice's far end in the quick-load / walk runs (30 cm + 1 % of f fixed, the rest motion + throttle drift). **Density that survives margin + hysteresis (Full, 4096^2, rvk.log, linear cm per texel vs the sphere):** harbour_docks cascade 0 / 1 / 2: sphere 1.03 / 2.25 / 7.64 -> sdsm 0.44 x 0.74 / 0.68 x 1.35 / 2.38 x 3.36 (x2.1 / x2.7 / x3.1 linear on the larger axis vs the ENGINE, i.e. x1.8 / x2.3 / x2.7 vs the sphere); shadow_inland (stands in the forest, sun behind) sphere 0.77 / 1.69 / 5.75 -> 0.37 x 0.62 / 0.71 x 1.30 / 2.18 x 3.2 (x1.2 - 2.1 vs the sphere on the longer axis, x2 - 2.7 on the shorter). In a walk and a turn the extents stay at their window peak (90 updates), the boxes are 1.3 - 2 x smaller than the sphere's per axis in cascade 0 / 1, 1.6 - 2.5 x in cascade 2: most of the model's gain survives. The same ratios hold at the shipped 2048^2: sdsm at 2048 is about as sharp as the sphere at 4096 (area-equal), the cascade pass costing the same as a 2048 map.

**Cost (perf-ab `-Key shadows.fit -A sphere -B sdsm -Mode full -PlayerDefaults -Pairs 4`, 2048^2 cascades, RisenTest.exe, shared copy):** the reduction pass is below the list's 0.01 ms floor (not among the top passes in any scene); GPU frame +0.21 ms (hold, sd 0.6 / 1.1: noise), +0.10 ms (jungle, z 6), +0.03 ms (beach_sun), +0.06 ms (harbour_docks), +0.07 ms (shadow_inland_b); the cascade pass itself +0.08 ms in jungle (0.246 -> 0.330), +0.077 ms in shadow_inland_b (0.125 -> 0.202), +0.038 hold, 0 beach_sun, -0.006 harbour_docks: a tighter box rasterises the casters' triangles larger (more texels per caster), the same effect a bigger map has; CPU per frame unchanged (+-0.05 ms, z < 0.6).

**Pictures** (Full, sphere vs sdsm, side by side + x4 difference, read: shadow_inland_b, harbour_docks, monastery_hall; the other spots' sheets are in the scratch dir): the same shadows; the differences are foliage / water animation and candle flicker. Rotation walk (12 pictures every 5 frames, sdsm and sphere), a sun sweep (10 pictures) and a quick-load (14 pictures, the first 2.5 s after the world is ready): no garbage frame after the cut, no popping where the extents step, no missing shadow at the screen edge at the 1:1 pictures I looked at. NOT covered: a really fast mouse turn (the test harness has keyboard turns only: the 'fast' walk run is a straight walk with a turn parameter the mod does not honour); the margin is sized from the actual pose delta and a fallback to the sphere above 20 degrees of turn in two frames, but the picture was not checked. picture_check (Full test baseline + `shadows.enabled=true`): FAILED cycles are the same with sphere and sdsm (94 vs 91 over the 7-spot run, 56 vs 55 of them the jungle box [0,418..1599,662] named in the task; the others whole-frame boxes in both arms), owned shadows DIFFERING 0 / MISS 0 in both. GPU-AV first run (harbour_docks + shadow_inland_b): 0 VUID, 0 errors. D3D12 backend run (harbour_docks + shadow_inland_b, 450 fits): works, age 2.00 every update (min = median = max), 0 errors. Run-time recreation: `shadows.map_size` 4096 -> 2048 -> 1024 (-> 4096) at run time (SetShadowMapSize + SetSplitCount, the ApplyConfiguration path; the Shadow Quality menu itself was not driven) plus a quick-load, sdsm and sphere, with validation: 0 VUID, no crash.

**Decision.** sdsm is clearly sharper (x1.2 - 2.7 linear vs the sphere at the same map size, free of CPU cost, +0.03 - 0.1 ms GPU, mostly in the cascade pass) but it keeps a sphere fallback during sun sweeps (every 0.5 degree: a texel-size change for a frame) and the fast-turn case is not verified with a mouse: **default stays `sphere`, `sdsm` is the opt-in "Adaptive"**; flip it after a fast-mouse-turn check and a look at the sun-sweep fallback rate (a refinement: carry the reduction across a small sun turn by rotating the bounds instead of falling back).

**Port to a same-frame GPU fit (follow-up, if the number above says the margin eats the gain).** `sdsm::fit` is one pure function over plain inputs (`FitIn`: the reduction, slice, current light inverse, camera, sphere box, drift; `FitOut`: box x / y; state: two extents per cascade) with no engine access, so it ports 1:1 to a compute shader (depth prepass -> reduction -> fit writing the cascade view / ortho / texture matrices to a buffer; the margin then needs no motion term and the latency is 0). The consumers that read the engine's CPU matrices today and would need the GPU matrices: the owned cascades' view slots (F3-1 `Device::ownedFlush` view blocks), the enhanced mask (`enh/shadows.cpp` `drawMask` captures the mask draw's psConstants = split +0xa0 rows), the RT shadows (cascade view of the character captures, rt-shadows.md 7), F3-2's cascade cluster-cull planes (derived from the box), and the composed check path (`native/effect_ops_setup` compares the engine's camera with one composed from the engine's own fit; `fitOverridden()` stands it down today). The engine's own cascade draws (Wrapper) read CPU constants and cannot follow a GPU fit: Full-only.

**Run-time safety (review of 8.8).** The UpdateCamera pre-hook reads `self` first (vtable) and every field of the cascade object through `safeRead` (the object may be gone after a Shadow Quality change / world change: it is refreshed only by RenderShadowMaps); `g_lastFit` is mutex-guarded, the log memory is reset by the render thread (a flag from `setOverrides`).

### 8.10 Stage A3 (2026-11-15): fast turns, sun sweeps, camera cuts under `shadows.fit = sdsm`: default decision

**Method.** Scenario `mods/rvk_sdsmtest` (this repo): hero + NPCs hidden, HUD off, weather / clock pinned like the rvkcompare spots (`shadow_inland_b`, `harbour_docks`), then `risen.camera.set` (instant, position fixed, direction rotated) **once per rendered frame** by a fixed step: `mode=turn,dps=180|360|720` (3 / 6 / 12 degrees per frame, frame-locked at 60 fps so the pose delta per frame is identical in the sphere and the sdsm run: the burst frames pair 1:1), `mode=sun,rate=60|240` (game minutes per second, the clock released), `mode=cut` (the hero + camera jump between the two spots, a 30-frame burst starts on the jump frame). Bursts: `risen.debug.screenshot(name, {burst=30, interval=1})` in Full (and one Wrapper pair); sphere vs sdsm side by side + |difference| x4 (water, sky and foam differ between runs, so mean-difference tables are noise-dominated: two sphere runs of the same scene differ by 3.7 mean, sdsm vs sphere by 2.4; the judgement is by reading the pictures). The renderer logs one `enh: shadows: sdsm update N cK: <sdsm|reason> box X x Y cm (sun S rad)` line per cascade update at debug level (`-RvkLogLevel debug`; the 5 s counters of 8.9 stay); a scratch script parsed them per burst window.

**Findings (before the changes below).**
- *Turn 180 / 360 dps (3 / 6 degrees per frame):* 0 fallbacks over 120 updates in both spots (the 20-degree-in-2-updates limit is not reached); the boxes grow to the sphere cap in cascades 0 / 1 inland within ~1 s (the whole slice becomes visible while turning), at the harbour they stay tight. Pictures (shadow_inland_b 360, frames 4 / 14 / 24 / 29; harbour 180 / 360): the same shadows as sphere, no shadow missing at the screen edge that enters the view, no popping; lit patches on the forest floor, cliff and rock shadows, the pier shadow identical; the only differences are water, sky, foam.
- *Turn 720 dps (12 degrees per frame, a flick):* 24 degrees over 2 updates > 20: the motion fallback fired on 58 of 119 updates and **toggled sdsm <-> sphere on every other update** (up to 17 linear-size jumps of x1.1 - 1.8 per cascade in 2 s). Pictures (harbour 720, frames 10 / 12 / 14 / 16): no missing shadow, no visible step (the picture changes by a large part per frame; the rope shadow is the only difference: sdsm is sharper), but a still camera after a flick would see the toggling as flicker.
- *Sun sweep:* the engine's light direction does not move every frame but in steps of 0.01 - 0.02 rad (every ~0.5 s at rate 60); the old 2e-4 threshold dropped to the sphere on 45 % of the updates at rate 60 (harbour; 35 % inland) and on 100 % at rate 240, each time a x1.2 - 2.5 texel-size step. Sun <-> moon switches are single jumps of 1.4 - 1.8 rad.
- *Camera cuts:* the hero jumped between the spots 3 times per run (a different clock and weather too): 1 fallback per cut (cut / sun-fov), the first frame after the cut shows the shadows of the new place (character, pier, trees, leaves) in sdsm like sphere, no garbage frame in the 30 frames after each cut (harbour -> forest -> harbour; cut 4 was refused by the screenshot writer: the previous burst was still being written).
- *Quick-load + walk* (`rvk_rtwalk`, pristine QuickSave, Full, validation layer): the load is a cut (`cuts 3`, 2 motion fallbacks), the 32 burst pictures of the walk show the character, tree and ground shadows, 0 VUID, reduction age 1 / 2 updates as in 8.9.

**Changes** (`engine/shadow_maps.*`, test `sdsm_fit_whole_cascade`):
1. *Sun turn absorbed:* the reduction's bounds are in its own light axes; a turn up to `kMaxSunAngle` (0.05 rad, ~3 degrees; the largest row difference of the light basis between the reduction and this update) now adds `turn * 1.5 * f` to the margin (a point at distance r from the camera moves by at most turn * r across the box; 1.5 = the slice corner) instead of the sphere fallback; above it (sun <-> moon, a clock jump) the sphere as before. Sun sweep rate 60: 1 fallback in 332 updates (the sun <-> moon jump) instead of 151; rate 240: 18 of 420 (the sun / moon jumps and ~4 degree steps) instead of 419.
2. *Motion hold:* after a motion fallback the cascade keeps the sphere for 20 updates (`kSdsmMotionHold`, ~1/3 s): a flick toggled every other update, now one transition in and one out (720 dps: 2 - 5 linear-size jumps per cascade over 120 updates instead of 8 - 17).
3. *Debug line* per update (reason + box + sun turn), see Method.

**Decision.** With the two changes `sdsm` is fit to be the player default: no missing shadow, popping, shimmer or garbage frame was found at 180 / 360 / 720 degrees per second, in sun sweeps, at cuts and after a quick-load, in Full and Wrapper, with the validation layer (0 VUID; `rvk_d3d9test --validation` 0). Residual, known: (a) a turn that exceeds 20 degrees in two cascade updates (720 dps at 60 fps, or 360 dps at 30 fps: the limit is per update, not per second) shows the sphere's density for ~1/3 s after the motion (a texel-size step once in, once out); (b) a sun <-> moon switch and every cut step the texel size once; (c) "empty" fallbacks (a cascade whose slice has no visible pixel, e.g. cascade 0 against the sky) are harmless. Flipping the default is `shadows.fit` in `core/settings.cpp` (sphere -> sdsm) + the README line; not done on this branch.

### 8.11 Stage C result (2026-11-15): `shadows.soft = off | pcss` (+ `shadows.soft_size`), default off

**Built** (`enh/shadows.*`, `shaders/shadows/shadow_cascade.hlsli` (the cascade term shared with the mask pass), `shadow_soft_trace / temporal / spatial.comp.hlsl`). At the mask draw (`Shadows::drawMask`, through `Device::runPassNow`: the cascade matrices are the draw's own, the cascade maps are rendered by then) three compute passes run before the draw: (1) **trace**: per pixel the whole cascade term (blend band + last-cascade fade included) with PCSS: a blocker search (the pixel's own gather + N Vogel-disk gathers over a search radius derived from the sun's cone and the cascade's texel size, 3..14 texels) -> average blocker depth -> penumbra = 2 tan(half angle) * dz / texel depth (texels; the receiver-plane bias as today) -> N bilinear PCF taps on a Vogel disk of that radius, kernel rotated per pixel (interleaved gradient noise) and frame; N = 2 / 3 / 4 from `shadows.filter`; raw R = visibility, G = filter radius; (2) **temporal**: reprojection with the camera (depth from the depth map + `prevViewProj`, depth-checked bilinear history, `rtsHistory`), history clamped to the raw 3x3 min / max, the history length follows the penumbra (a pixel whose filter radius is under ~0.75 texel takes no history and no kernel rotation: the engine's crispness, no flicker, no blur of hard edges under camera motion; wide penumbrae accumulate up to 10 frames); (3) **spatial**: depth-plane bilateral blur only where variance / short history AND a wide penumbra. The mask draw then fetches the result (`ShadowBlock.rt.y`) instead of evaluating the grid; terrain (VSM) term and the RT term unchanged; the engine's own Blur still follows. Not built: motion vectors (the G-buffer motion exists only from the solid pass on, after the mask: reprojection is camera-only; actors rely on the depth check + clamp), half-size history for low bandwidth. Off = no pipelines, passes, images (built on first use, `shadows.soft` images released on off). Fallback to the PCF grid for frames without pipelines / size mismatch / debug views.

**Cost** (perf-ab `-Key shadows.soft -A off -B pcss -Pairs 4 -PlayerDefaults`, RisenTest.exe, shared copy, XTX, soft_size 0.15; the mask draw gets cheaper because it only fetches): Full (after merging main, sdsm default): GPU frame +0.034 ms (+1.3 %, shadow_inland_b), +0.074 (+2.3 %, jungle), +0.033 (+1.4 %, harbour_docks); trace 0.042 - 0.063 ms, spatial 0.028 ms (jungle), mask pass -0.030 .. -0.047 ms; CPU +0.03 - 0.04 ms (z < 1). Wrapper: +0.045 (jungle), +0.040 (harbour_docks), shadow_inland_b -0.12 (noise, sd 0.3). 680M extrapolation (x10 - 15 for compute with gathers, frame-ownership.md 14.3 model): ~ +0.5 - 0.8 ms at 1600x900, ~2 % of a frame. A quality option, not free; stays off in the presets.

**Pictures** (wrapper, 8 spots engine / PCF / PCSS; crops read): PCSS keeps the shadows' places and edges. The sun size is the whole look: the real sun's 0.27 degree half angle already blurs a palm frond 6 m up over ~6 cm and the fronds' crisp shadow detail on the ground goes soft (the game's identity: crisp); 0.6 degrees (first guess) is a smudge. **At 0.1 degrees (frond pattern kept, slightly softer) to 0.15 the picture stays natural**; default `shadows.soft_size` 0.15 (range 0.1 - 2). Contact hardening: the fallen log's shadow stays defined at its base and widens along its length. No visible noise or banding in the penumbra.

**Motion** (rvk_rtwalk walk + camera turn, 20-frame bursts at interval 1; rvkcompare freeze + burst 20 interval 1 at shadow_inland_b / hero_idle / pub_idle with upscale off / native_aa / quality, PCF vs PCSS at 0.25): static scenes: temporal luminance std 0.24 / 0.35 / 0.38 (PCF) vs 0.24 / 0.30 / 0.37 (PCSS): no boiling; the animated hero (hero_idle) std 2.0 / 1.7 / 1.7 vs 1.9 / 1.8 / 1.5: no extra smear; the walking hero's shadow (bursts, crops read): clean, no trail. Not covered: a fast mouse turn; a turn burst that faced the shadows (the turn pictures looked at the sea).

**Gates**: rvk_tests 363 ok (`shadows_soft_params`, ABI block checks), `dxil-check embedded` 0 failures (190), `rvk_vktest --passes`, `rvk_rhitest --validation` (Vulkan + D3D12), `rvk_d3d9test --validation`, GPU-assisted validation game run clean. Settings: `shadows.soft`, `shadows.soft_size` (Advanced).

**Also run**: Full + shadows + `native.picture_check` (jungle, shadow_inland_b): FAILED lines 21 with PCSS and 21 with PCF (the known jungle cycles, unchanged by pcss); D3D12 (wrapper, shadow_inland_b, 0.25): same picture, no errors; Vulkan GPU-assisted validation run clean.

## 9. Cascades every frame in Full (latency item 1, 2026-11-30)

`debug.shadow_stride` (the engine's cascade update throttle, performance.md 15) is now `0 = auto` by default: stride 1 in **Full**, 2 in **Wrapper** (the
engine's own behaviour stays faithful); 1..4 forces a stride in either mode (A/B). The rule lives in `HalDevice` (device.cpp: `renderMode() == Full`, re-applied
on `renderer.mode` changes, so `set renderer.mode full` at run time takes effect at once), the same pattern as `debug.ubershader`. At stride 1 the pre-hook's
throttle path is not entered (the same code path `debug.rt_shadow_sync` already used: `Throttle` invalid, no `creditShadowDepthMaps`, sdsm's drift allowance 0),
so no cascade input (moving characters, swaying trees, the RT scene's cascade-only casters) is a frame old. `debug.rt_shadow_sync` stays as the Wrapper-side
force while RT shadows are on. Proof: rvk.log `engine: shadow cascades (5 s): N calls, R redrawn (x per call), S skipped, stride k` = 1.00 per call stride 1 in Full,
0.50 per call stride 2 (forced / Wrapper). Jungle `jungle_back_270`, Full, `shadows.rt=near`: characters refitted from this frame's pose 355 / 356 (rt-shadows.md 7 reported
~74 %); `BLAS refits from this frame's capture` 11612 vs previous frame's 59814 over the interval (the tree refits are the previous frame's by design: wind
animation, not cascade capture); `rt: scene: cascade trees` 8.4-8.8 k captured per interval. Picture: before / after (forced 2 vs auto) differ by the same amount as two
runs of the same setting (wind phase; mean abs 3.7 vs 3.8 on 0-255), `native.picture_check` reports NO DATA / UNRELIABLE (scene moves) in both arms. Perf (not gated, one outdoor
spot, Full, RisenTest.exe, noisy between runs): frame p50 10.2 -> 8.1 ms in this pair (run-to-run noise dominates; the cascades are drawn twice as often, expect a small cost).


## 10. Same-frame cascade fit: the plan, and S1 (parked cascade scopes, latency item 2, 2026-11-30)

**The latency.** `shadows.fit = sdsm` fits each cascade's box from a depth reduction (8.9) that is read back late: the reduction of frame N is used at the cascade update of N+2 (age 1.7 - 2.0), so the margin
(`sdsm::fit`) pays two frames of camera motion and the fit has motion / sun fallbacks (8.10). The cascades are drawn BEFORE the main view's z pre-pass (engine order: `RenderShadowMaps` / the cascade scopes, then
`Execute`: BeginZPass .. EndZPass), so the depth they would be fitted to does not exist yet. Plan (Full only, Wrapper unchanged; four stages):

- **S1 (built, this section): park Full's cascade scopes.** Record the cascade draws at the engine's time as today, but EXECUTE them on the GPU after the main z pre-pass, at AfterDepthPrepass before `rt.scene`
  (TLAS build). No fit change, the picture is identical.
- **S2:** a GPU port of `sdsm::fit` (+ the engine's `UpdateCamera` matrix build) at AfterDepthPrepass right after `shadows.sdsm` (pure function over plain inputs, 8.9) -> a GPU cascade block + a second GPU-written
  view table for the cascade slots (4..7 / 8..11); a compare mode against the CPU fit.
- **S3:** the owned cascade packets read the GPU table (`sp.views` per packet), the enhanced mask / soft passes read the GPU block; the CPU keeps writing the sphere box to the engine (a superset: the engine's
  caster cull uses it), the GPU box is clamped inside it; a cascade with any composed draw in the frame stays on the CPU matrices.
- **S4:** the same-frame margin (minimum: no motion term), drop the motion / sun fallbacks, rerun `mods/rvk_sdsmtest` turn / sun / cut.
- **Known residual:** the shadow range (`sdsmRange`: sets the splits before the z pre-pass for the engine's CPU cull) stays on the read-back.

### 10.1 S1 design

**What is parked.** A rendering scope that is depth-only (no colour attachment) into a depth image whose role is `ShadowMap` (`ExecuteShadowMap` tags the DF24 / DF16 cascade maps; the terrain map and the point-light
atlas have colour targets, so they are NOT parked: they are drawn where they were, by choice, they are not read by anything that needs the z pre-pass). `Device::parkScope()` (`d3d9/record.cpp`); from the second frame
the cascade's clear scope is the same scope (the role persists), before that an ordinary one.

**API** (`rhi/rhi.h`, `rhi/game_device.h`): `RenderingInfo::parked` (needs `secondary`); `GameDevice::parkedScopes()` / `replayParked()`. A parked `beginScope` stores the info and records NOTHING into the frame list
(no transitions, clears, begin-rendering; D3D12: only the CPU RTV / DSV descriptors, the chunks record against them at once); `scopeChunk` / `scopeLabel` fill the scope's ordered item list, the chunks come from their own pool
(the ordinary pool restarts at every scope end) and are recorded by the worker threads as before (`endScope` of a parked scope only helps record); `replayParked` emits the held scopes in order, each as the ordinary secondary scope
it would have been (Vulkan `GameRecord::replayParked`: transition + `vkCmdBeginRendering` + `vkCmdExecuteCommands` + end; D3D12: `beginScopeAt` with the park-time descriptors: transitions, clears, capture pool states, bind,
then close the main segment, append the chunk lists, reopen). Host-side layout / resource state (image layouts, D3D12 resource states, the capture pool state) therefore changes at REPLAY time. Parked scopes are always
chunk scopes: `wantSecondaryScope()` is true for them with `debug.record_threads` off or fewer than 4 cores (the workers start for them).

**Replay points** (`Device::flushParked(reason)`, counted per reason): the pass `shadows.cascade_park` at AfterDepthPrepass, order -150 (after `native.depth_z` -200, before `rt.scene` -100); fallbacks: any other inject point
(the RT scene at AfterOpaque without a z pre-pass builds on the captures), `submitFrame` (menus, loading, a frame without a z pre-pass, mid-frame read-back flushes, screenshots), a read of a ShadowMap-role image (`parkGuard`:
`prepareTextures`, `readable`, replacement `sampled` lists, `sampleSlot2D`, `StretchRect` source: the cascade map's host layout is the LAST frame's until replay, so a missing guard would read silently stale data), the release of
such an image, switching the park off. `flushParked` ends the open scope first. Debug regions inside a parked scope stay in the frame list (their labels would otherwise be emitted at replay out of order with the begin /
end calls around them: a validation error in the first version); the GPU timestamp mark of a parked scope is written at replay ("N parked cascade scopes"). Switch: Full only (`renderer.mode`, re-applied at run time);
`RVK_CASCADE_PARK=0` = the immediate path (A/B), `=2` = park without the replay pass (debug: every frame takes the fallback flush at the mask's read of the maps). rvk.log every 5 s: `gpu: cascade park (5 s): N scopes
parked, replayed at AfterDepthPrepass M (P passes); fallback flushes: ...`.

**Hazards considered.** (a) Producers of what the cascade draws read (compaction dispatches in the upload list, ring args, view tables) are recorded earlier and are frame-persistent per packet: later execution is safe. (b)
The vertex-capture writes of the cascade draws (characters `cap5`, trees, `dotCaptures`) must be complete before the TLAS build: the replay precedes `rt.scene`, other inject points flush. (c) The only readers of the cascade
maps are the mask, the soft passes and the engine's post_SSM: all after AfterDepthPrepass or guarded. (d) Barriers other code records between the cascades and the z pre-pass go to the frame list at CPU time, i.e. BEFORE the
parked scopes: they only prepare other (material) textures, never the cascade maps. (e) `rhi::Texture` pointers in the held `RenderingInfo`: the image's release flushes first.

### 10.2 S1 result
Measured 2026-11-30, private copy `risen-test-vk-lat2` (instance 15), Full, `shadows.enabled=true`, 1600x900:

- **Counters.** Every frame parks the 3 cascade scopes and replays them in the one `shadows.cascade_park` pass: `gpu: cascade park (5 s)` e.g. `1200 scopes parked, replayed at AfterDepthPrepass 1200 (400 passes)`, all
  fallback counters 0 over the 4 spots x 3 runs (no menu / loading frame parks anything: a frame without cascade scopes holds nothing). Park on vs `RVK_CASCADE_PARK=0` (shadow_inland_a / _b, harbour_docks): `native: owned
  shadows` 100 % of the cascade ops owned both ways, DIFFERING 0, MISS 0, 0 `[error]`, `picture_check` no FAILED.
- **Fallbacks exercised in the game** (`RVK_CASCADE_PARK=2`, no replay pass, `-Validation` + GPU-assisted): 1043 - 1167 scopes per 5 s all replayed by the `texture read` fallback (the mask's `readable()` of the maps,
  375 flushes), 0 VUID, 0 errors. The unit test `rvk_d3d9test` case "parked cascade scopes (lat 2)" (both backends, `--validation`) covers the read fallback, the submit fallback and the switch-off flush; the other
  reasons (inject point, release) are two-line guards, covered by reading, not by a run.
- **Validation.** Vulkan GPU-assisted validation, spots beach_sun / jungle / harbour_night / pub_interior with `shadows.rt=near`, `gi.enabled=true`: 0 VUID, 0 errors (the first version had one: a
  `vkCmdEndDebugUtilsLabelEXT` without its begin, from regions that straddled a parked scope; fixed, see above). Synchronization validation (`-SyncValidation`, beach_sun / pub_interior, `shadows.rt=near`): 0 hazards.
  D3D12 (`-Api d3d12 -Validation`, `RVK_NO_GBV=1`, the 4 spots): 0 errors, no DRED, the debug layer's 14 messages are the same `CreateGraphicsPipelineState: DSV format ... depth test disabled` warnings as with
  `RVK_CASCADE_PARK=0`; with GPU-based validation the D3D12 run is too slow for the scenario (~0.1 fps with the RT scene, the game exited before the result).
- **Picture** (shadow_inland_a / _b, harbour_docks; median of 3-frame bursts, 2 runs per arm; mean abs difference on 0-255 / share of pixels differing by more than 24): park vs no park 8.6 / 12 %, 2.2 / 1.1 %, 0.47 /
  0.02 %; the same arm against itself 10.3 / 16 % (park), 14.6 / 18 % (no park), 2.1 / 1.0 %, 2.5 / 2.0 %, 0.73 / 0.02 %, 0.25 / 0.01 %: park is inside the run-to-run noise (water, foliage).
- **Captures** (jungle + beach_sun, `shadows.rt=near`, `gi.enabled=true`): `BLAS refits from this frame's capture` 67546 vs the previous frame's 509 with park (99.3 %), 69632 / 612 without (99.1 %);
  characters from this frame's pose 3352 vs 2800 per interval, `cascade trees` 14274 vs 13151 captured of ~71 k draws seen: unchanged.
- **Perf (recorded, not gated)**: 2 runs per arm, jungle + harbour_docks, `RisenTest.exe`, vsync off, private copy: frame interval p50 mean over the last 4 windows 7.36 / 6.96 ms with park vs 7.21 / 7.21 without
  (noise, the scenario's windows span the spots' loads). The cascades' GPU work moves behind the z pre-pass; no new passes or barriers beyond one per replay.
- **Gates**: `rvk_tests` 371 ok, `rvk_d3d9test --validation` (Vulkan and `--backend d3d12`) 0 failures / 0 validation errors, `rvk_rhitest --validation` (Vulkan, `--d3d12`) pass.

**Open / not done.** The terrain shadow map and the point-light atlas stay immediate (S2 / S3 only need the sun cascades). Edge frames that were not driven in a game run: a quick-load (no savegame in the test
copies) and a menu open / close: the menu and loading frames hold no cascade scopes and the generic fallbacks are the ones above. `shadows.sdsm` still reads the previous frames' reduction: S2 changes that.

### 10.3 S2: the same-frame fit on the GPU, compare mode only (2026-11-30)

**Built (Full + `shadows.fit = sdsm` + the enhanced mask + the cascade park; `RVK_SDSM_GPU=0` = off, nothing exists).** `HalDevice::applySdsmGpu` turns it on (re-applied on `renderer.mode`). At AfterDepthPrepass: `shadows.sdsm` (the reduction, `enh/sdsm`, moved from order 0 to **-170**, it keeps its read-back for the CPU path and `sdsmRange`), then `shadows.sdsm_fit` (**-160**, `enh/sdsm_gpu.*`, `shaders/shadows/sdsm_fit.comp.hlsl`), then the parked cascade replay (-150). The shader is a 1:1 port of `sdsm::fit / merge / step / snap / margin` plus the engine's `UpdateCamera` build for each of up to 4 cascades (thread c fits cascade c; 64 threads copy the table): box from the bins (reduction of THIS frame, so the pose delta is 0 and the margin is the fixed 30 cm + 1 % of f; the sun / fov / motion checks cannot fire), clamp inside the sphere box, then V (the engine's own `bCMatrix::Invert` of split +0x60, taken in the pre-hook), P = ortho from the box (`shadowProjection`), `fmodf` snap (an exact integer-arithmetic fmodf: HLSL `fmod` is not exact), `vp = V x P`, `tex = V x P x bias` (the engine's `tex = bias; tex *= P; tex *= V` multiplies from the left: V applies first; depth bias split +0xf8). The matrix chain is `precise` (no FMA). Extent state (`Axis` x 2 per cascade) lives in a 128-byte GPU state buffer, reset on the cut flag. `quantUp` now uses 2^floor(k/16) x a 16-entry fraction table on the CPU AND the GPU (GPU exp2 is not correctly rounded; extents land on the same grid bit for bit; CPU behaviour changes by <= 1 ulp).
**Outputs** (nothing reads them yet): `Out` (352 bytes per cascade: info [fitted, fail code, margin, sun], box lo / hi, dp / angle / snap, view, proj, vp, tex rows, extent state; `enh/sdsm_fit.h`) and a SECOND view table copy (8 blocks of 640 bytes: slots 4..7 meshes, 8..11 trees) = the CPU table's block with c0..c3 replaced by the columns of V x P; the CPU table is not touched. Inputs: `engine::shadowmaps::GpuFit` (collected by the UpdateCamera pre-hook, `takeGpuFit`), uploaded as a `Job` (816 bytes, frame ring). Registered in `abi_blocks.cpp`: `SdsmFitPush` (Push), `RvkSdsmFitJob` / `RvkSdsmFitOut` (Raw; the shader reads them at constant offsets, the C++ side is `offsetof`-checked by the probe).
**Compare mode** (`RVK_SDSM_GPU_CHECK=1`, GetEnvironmentVariableA): a second dispatch of the same shader on the CPU path's exact inputs (its read-back reduction re-encoded, its pose, drift and extent state before the fit) is read back a few frames later (Readback buffers) and compared with `sdsm::fit`'s result and with the engine's camera view / projection / texture matrix read after `UpdateCamera`; log `enh: shadows: sdsm gpu check (5 s)`. Plus `rvk_rhitest` case "sdsm same-frame fit" (three runs: fresh state, carried state buffer, state from the job; the second table; Vulkan vs D3D12) against `enh::sdsmfit::cpuFit`, and rvk_tests (words, CPU reference vs `sdsm::fit`, the matrix semantics).
**Tolerances / results** (private copy, Full, `shadows.fit=sdsm`, 1600x900; harbour_docks turn 180 / 360 dps and shadow_inland_b hold / turn 180, Vulkan + D3D12 + GPU-assisted validation): per 5 s ~1100-1800 cascades compared: status (fitted / fail code) 0 mismatches; margin 0 beyond 1e-3 (max 1.9e-4 earlier: `acos` of a float dot near 1 is quantised to ~3e-4 rad on the CPU itself; the dot is `precise` now, 3.4e-6 .. 4e-5 typical); extent: the grid value `cur` identical (1e-5), the window's `peak` (a continuous need) 1e-3, `calm` exact: 0 mismatches; **box max |d| 0 cm in most windows; 0.7 - 1.7 cm (= exactly one texel, the centre snapped to the neighbouring texel) in 1 - 3 of ~360 fits per 5 s (counted as snap flips, not mismatches: a GPU division / log rounds differently at the .5 of the grid)**; matrices against the engine's (same box): view 0 (bit identical), projection 5e-7 .. 4.9e-6 relative, texture matrix 1e-7 .. 2e-5, vp 1e-7 .. 2e-5; 90-95 % of elements bit-identical; elements beyond 1e-5 relative: 0 except the whole-texel snap flip of `proj[12 / 13]` (2 / size = 4.9e-4) when the world origin's NDC lies within a rounding of a texel boundary (fmod wraps the other way): 0.2 % of cascades on Vulkan, up to 1.9 % on D3D12 (counted separately). So the engine's matrix build IS reproduced exactly from the hooked inputs (view, ortho, snap, texture matrix, bias).
**Validation**: rvk_tests 373 ok; `dxil-check embedded` 192 / 192; `rvk_rhitest --validation` Vulkan + D3D12 PASS (abi probe 66 blocks incl. the three new); `rvk_vktest --passes` 0 bad; game runs GPU-assisted (inland hold, harbour turn): 0 VUID, 0 `[error]`; `-SyncValidation` (harbour turn 360 dps): 0 hazards; D3D12 (`-Api d3d12 -Validation`, `RVK_NO_GBV=1`): 0 errors; `RVK_SDSM_GPU=0`: no `sdsm_fit` pass, no log lines, the reduction stays at order 0. The scenario's own `placed: cam_cinema` check fails in ~half of the runs (a pre-existing camera-placement flake, unrelated). Not run: the `jungle` spot (rvk_sdsmtest has inland / harbour only), the 720 dps flick, the cut mode.
**Perf (recorded, not gated; -PerfFrame, 24 frames, inland hold, check off)**: `shadows.sdsm_fit` 0.039 - 0.045 ms GPU (one 64-thread group: fit of 3 cascades + the 8-block table copy), CPU 0.003 ms per frame; the moved reduction stays 0.031 - 0.034 ms (CPU 0.005 ms). With the check on, a second dispatch + read-backs (debug only).
**Findings / open items for S3**
- The **CPU view table's cascade blocks at AfterDepthPrepass are not always this frame's** engine view x projection: in compare mode 3 - 20 % of the blocks (more during a turn; max rel 8e-2) differ from the engine's V x P of this frame's UpdateCamera, of which ~60 % equal the PREVIOUS update's matrix (a slot content one frame old) and the rest are unexplained (not investigated: the c0..c3 of `view_.vp` come from camera +0xe0 at the cascade view's begin, whose recompute timing is not verified). The GPU copy's c0..c3 are right by the comparison with the engine's own matrices; the non-vs0 words are copied from that (possibly stale) table content. S3 must establish when the cascade slots are final before the GPU copy is consumed (hazard 4), and decide c4..c7 (dbvp) / c8..c11 (inv view) / vs1 (inv projection), which depend on the box too and are NOT regenerated (c4..c11 / vs1 stay the CPU's).
- The shadow range (`sdsmRange`) is still the read-back's; the CPU keeps writing its own (late) box to the engine; consumers (owned cascades, mask, RT, cluster-cull planes) still read CPU matrices.
- The snap flip (one texel, 0.2 - 2 % of cascades) is a GPU-vs-CPU division rounding; it is harmless for S3 (the GPU matrices and box are self-consistent) but the GPU box can differ by one texel from the CPU's: S3's consumers must read the GPU box together with its matrices, never mix.

### 10.4 Step 0 finding + S3: the owned cascades and the mask consume the same-frame GPU fit (2026-12-01)

**Step 0: no lag.** The "3 - 20 % stale CPU table blocks" of 10.3 are slots that were NOT written this frame (`ViewTable::setThisFrame`): the shadow keeps the last write, nothing draws from such a slot (tree slots 8..11 without tree ops in that cascade, cascades of check / warm-up frames). The table is uploaded at the present into the head list of the same frame's submission, after this frame's `set`s. Measured (harbour turn 180 dps, compare mode): blocks written this frame 1366 - 1920 per 5 s, max rel diff 1.2e-7 against the engine's V x P, 0 mismatches; 330 - 476 unwritten blocks excluded. No fix needed (the compare now counts only written blocks).

**S3 design (Full + `shadows.fit=sdsm` + the mask + the park; `RVK_SDSM_GPU_USE=0` = S2 compute-only; the check mode implies compute-only).**
- *In place, no consumer switch.* `sdsm_fit.comp` writes c0..c3 of slots 4+c (meshes) and 8+c (trees) of the REAL view table (`pc.misc.yz` = its read-write pair; job flag bits 8..11 per cascade), after a ShaderWrite barrier and before the parked replay (-150). `ViewTable::setCascadeOverlay` re-marks slots 4..11 every flush, so the next frame's head (caster compaction planes, the upload, the 240-frame verify read-back) sees the CPU content again. sp.views / windows / env hashes are untouched. The other registers: the cascade VS reads c0..c3, c8..c10 (inverse view), c11 (camera) and c12+; c8..c11 depend on the view (bit-identical) only; c4..c7 (inverse projection) are read by no material VS (`ge_default.vert.hlsl`: only RVK_VSC 0-3, 8-11, 12+), so they keep the CPU's value.
- *Engine box.* With a GPU fit in use the UpdateCamera pre-hook does not run the CPU fit: the engine gets the sphere box (a superset: its caster cull; the compaction planes = the CPU table = sphere). The pre-hook asks `SdsmGpu` (gate: `StaticOps::cascadeViewsLeanNext()`: owned shadows on and the frame is not a check / warm-up frame, predicted from the frame serial) once per update. Check / warm-up frames keep the CPU's late box.
- *Per frame, per cascade decision at the fit pass* (CPU, all cascade scopes are recorded by then): GPU fit only if the engine got the sphere box, every parked scope is still held (`Device::parkedFrame()`: pending == scopes) and the cascade's scope got no plain draw (`submitPacket` without a scene pipe = composed, counted per parked scope). Else the cascade stays on the CPU matrices (= the engine's sphere matrices, what composed draws use), no in-place write, and the mask uses the CPU rows for it. A frame whose fit pass does not run leaves everything on the CPU matrices consistently.
- *Mask.* `shadow_finalize.comp` (one group, recorded in `drawMask` before the soft passes): rows' = delta^T x rows with delta = TEX_e^-1 x TEX_gpu (TEX_e = the engine's texture matrix after UpdateCamera, now read in every collect mode; inverted in double on the CPU), texel scalars / softR recomputed from the new rows exactly as the CPU does; result in a device `MaskGpu` block, `ShadowBlock::fit` (xy pointer, z flag); `shadow_cascade.hlsli` reads rows / texel / softR through `shadowRow / shadowTexel / shadowSoftR`. The box and its matrices always come from one Out block. The finalize does not need the engine's depth-to-world part D. abi_blocks: `ShadowBlock.fit`, `ShadowGpu`, `ShadowFinalizePush`, `RvkShadowFinalizeIn` (abi probe 69 / 69 on both backends).
- Log per 5 s: `enh: shadows: sdsm gpu use (5 s)`: cascades on the GPU fit / on CPU matrices by reason, finalize passes.

**Results** (private copy, Full, `shadows.enabled`, `shadows.fit=sdsm`, 1600x900). Player-like frames (`native.owned_check=0`): 1197 - 1200 of 1200 cascades per 5 s on the GPU fit, composed-draw fallbacks 0 - 3, finalize 399 / 400 passes, nothing replayed early. Test baseline (check every 10): 80 % of cascade-frames on the GPU fit, 20 % check / warm-up frames on the CPU box, composed 1 - 13 per 5 s (warm-up). GPU-assisted validation (harbour turn 180): 0 VUID, 0 `[error]`, 0 DIFFERING, owned not turned off; picture_check no FAILED. Pictures (shadow_inland_a / b, harbour_docks, beach_sun, jungle; GPU fit vs `RVK_SDSM_GPU_USE=0`): same shadows by eye, mean abs diff 0.7 - 4.8, share > 24: 0.02 - 3.1 % (water / foliage noise level of 10.2). D3D12 (shadow_inland_b, harbour_docks): 0 errors, 3575 cascades on the GPU fit per 5 s. rvk_tests 374 (new: `sdsm_finalize_rows_follow_the_gpu_texture_matrix`), `dxil-check embedded` 193 / 193, `rvk_rhitest --validation` Vulkan + D3D12 pass, `rvk_vktest --passes` 0 bad, `rvk_d3d9test --validation` 0.
**Hardening + verification (follow-up, 2026-12-01).**
- *No frame mixes GPU-fitted maps with CPU rows.* Everything the finalize needs is claimed in the fit pass BEFORE any cascade is overwritten: the finalize pipeline, the `MaskGpu` buffer, the FinalizeIn block in the frame ring (reserved there, filled by `drawMask`), a valid main camera; missing anything = all cascades on the CPU matrices that frame (counter `finalize not claimable`). Paths enumerated: (a) mask drawn before the fit pass / at a fallback flush: the cascade maps are read first, so the parked scopes replay before the fit pass and `pending != scopes` keeps every cascade on the CPU; (b) a frame without a fit pass: nothing is overwritten, CPU rows and CPU table agree; (c) a frame without `drawMask` after an overwrite (the engine's own mask because `skipFrame_` fired, no cascade map, a Skip): cannot be predicted before the replay, so it is counted: `frames whose mask never finalized` in the 5 s line (must stay 0; 0 in every run below); (d) a second main view: the fit pass records for main view 1 only, `maskState` is matched to the frame number; (e) ring exhaustion at the finalize: it was claimed before, a failed dispatch is counted as `skipped`.
- *Bursts* (`mods/rvk_sdsmtest`, Full, `native.owned_check=0`, GPU fit vs `RVK_SDSM_GPU_USE=0`, 12-frame bursts): turn 180 dps (harbour_docks), turn 720 dps (shadow_inland_b), sun sweep 240 min/s, cut: mean temporal frame difference GPU fit 7.26 / 25.6 / 0.561 vs CPU path 7.47 / 25.4 / 0.562 (no extra shimmer; 180 dps slightly less), use-vs-cpu difference per frame 2.0-2.4 / 9-14 (the arms are not pose-locked at 720 dps: the whole picture differs) / 1.4-1.6. I viewed the turn 180 and 720 side-by-sides: same shadow shapes everywhere, differences only in water / foliage. 0 `[error]`, 0 VUID in all bursts; mask finalize ran on every frame with a GPU cascade, 0 mask frames without finalize; composed-draw fallbacks 0-42 per 5 s (scene changes during the first seconds). `shadows.debug=cascades` did not tint in my runs, so the cascade boundaries were not located: the crops below are of whole shadowed regions in the middle distance, not of the boundaries themselves.
- *Spot crops* (GPU fit top, CPU path bottom): shadow_inland_b and jungle viewed: identical shadow shapes and edges; shadow_inland_a, harbour_docks (turn burst) viewed earlier; beach_sun, harbour_docks stills: numeric difference 0.02-2.4 % only (not viewed).
- *Sync validation* (`-SyncValidation`, harbour turn 360 dps, `shadows.rt=near`, check frames on): 0 SYNC / VUID / `[error]`; with `shadows.rt=near` the composed-draw fallbacks rise (94 of 924 cascade-frames per 5 s: the RT observers compose trees), the cascades then stay on the CPU matrices consistently.
- *Check frames + picture_check* (`native.owned_check=10`, `native.picture_check=true`, hold at shadow_inland_b, 40 s): `owned shadows records ... DIFFERING 0, 0 DISAGREEMENTS`, check frames 120 / warm-up 120 per 5 s on the CPU box, 960 cascades on the GPU fit, no `FAILED`; the window verdict is `UNRELIABLE (the scene moves)` (water) with and without the GPU fit (`RVK_SDSM_GPU_USE=0` gives the same), so no settled FAILED / OK verdict exists for this scene.
- *rhitest*: new case `shadow finalize` (fixed block rows / texel / fit texture matrices, cascades 0 and 2 on the fit, 1 on the CPU's rows, against `finalizeMask`, Vulkan + D3D12, backends against each other): PASS on both, worst relative difference 0 (bit-identical to the CPU reference).
- *Perf* (`-PerfFrame 2500`, hold, RisenTest.exe, recorded not gated): GPU `shadows.sdsm_fit` 0.026 ms, `shadows.finalize` 0.003 ms, `shadows.sdsm` 0.017 ms; CPU per frame `sdsm_fit` 0.004 ms (0.003 without use), `finalize` 0.004 ms.
**Still open:** a rhitest case for the in-place table write (covered by game runs only); cascade-boundary crops (debug tint not shown); an A/B with pose-locked frames at 720 dps; S4 (same-frame margin, drop motion / sun fallbacks); the unpredictable case (c) above is counted, not prevented.

### 10.5 S4: tighten the same-frame fit, close the open items, summary of item 2 (2026-12-01)

**Verification of the S3 premise** (`RVK_SDSM_GPU_CHECK=2` = read back the same-frame result only, the fit stays in use; `enh: shadows: sdsm gpu (5 s)` per cascade: fits, fallbacks by reason, box, cm per texel, margin, max sun turn, extent steps; `-RvkLogLevel debug` one `sdsm gpu update N cK` line per cascade update). Over turn 180 / 360 / 720 dps, a sun sweep of 240 min/s and cuts the sun term is 3e-8 .. 8e-8 rad, the only fallback is `empty` (c0's near slice sees no pixel: 1 - 4 of ~650 fits per 5 s), 0 sun / fov / motion: the pose delta is 0, so the motion / sun / fov terms of `sdsm::fit` cannot fire on the same-frame path.

**1. Margin.** What the old constant 30 cm + 1 % of f protected on the late path was 1 - 2 frames of motion; here it protected nothing but the reduction itself. Kept (`enh/sdsm_fit.h`: `kJobMargin`, `sameRelative`): (a) the reduction's sampling: every 2nd pixel, at the unjittered pixel centre: up to stride - 1 pixels beyond the last sample + the sample's half pixel + FSR's half pixel = (stride + 1) = 3 depth-pixel footprints at the slice's far end (`SdsmFrame::pixelTan` x f: 0.34 % of f at 1600 px; with FSR the footprint is the render resolution's); (b) the mask filter's reach beyond the receivers: 4 texels of the sphere box (taps 4x4 at <= 1 texel + the gather: 3 - 4 texels); (c) 2 cm for the depth reconstruction. Not needed: bins (`merge` takes whole bins, up to 5.4 % deeper than f, so a slice's bounds are never short), the snap (the extent slack 1 + 3 / size covers 1.5 texels), motion, sun, fov. Grazing views: the pixel step along the ground can be metres at the far end, but an unsampled pixel between two samples lies inside their light-space box, and a receiver that falls outside its cascade's box is shaded by the next cascade (`inside()` in the mask), so a bigger margin buys nothing. Result: margin 10.3 / 20.1 / 63.5 cm (c0 / c1 / c2) instead of 43.6 / 59.7 / 130.7; box side -2.4 / -2.1 / -2.3 % linear (harbour turn 720: 0.637 / 1.380 / 3.583 cm per texel against 0.653 / 1.410 / 3.667 with `RVK_SDSM_MARGIN=0`); pictures against the legacy margin: mean abs difference 0.53 (the noise floor of two runs of one arm is 0.58), 0.08 % of pixels > 24. The CPU path (Wrapper, late fit) keeps 30 cm + 1 %. rhitest `sdsm same-frame fit` has a 4th run with the job margin (Vulkan = D3D12 = CPU reference, box difference 0), rvk_tests `sdsm_same_frame_margin_is_sampling_stride_plus_filter_reach`.
**Extent hysteresis** (grows at once, shrinks after 90 fits, grid 2^(k/16)): kept. Its counting is per fit pass = per frame (a frame without the pass, a menu / loading frame, counts nothing; check / lean-off frames still step, the state is GPU-only; a cut resets). A time-based window (1.5 s, `RVK_SDSM_CALM_SECONDS=1.5`) was measured at shadow_inland_b turn 720: 0.676 / 1.384 / 3.46 cm per texel against 0.524 / 1.106 / 2.403 with 90 fits, extent steps (> 3 %) 1 / 0 / 1 vs 3 / 1 / 3 per ~1060 updates: 25 - 30 % looser boxes for 2 fewer steps, so the 90 fits stay.
**2. CPU motion hold / sun margin** no longer touch Full's GPU-fit frames: a frame on the GPU fit does not run `sdsmFit` and clears the cascade's `motionHold`, so a check / composed-fallback frame later starts from a clean CPU state; the hold stays for Wrapper and CPU-fallback cascades.
**3. Composed cascade draws.** Root cause (measured): 240 - 370 SpeedTree draws per 5 s in the cascade scopes stayed composed while the RT scene wanted animated trees (`shadows.rt=near`) and the camera turned. A cascade-only tree (the main view does not draw it) got a vertex CAPTURE request from `RtScene::observeTree`; a draw with a capture is not retained in the packet cache ("not retained"), so its tree op never got an owned record (`composed late: no record`), and the next frame composed it again and captured again (new counter `gpu: cascade park (5 s): plain (composed) draws ... by kind (with a vertex capture: N)`: nearly every composed cascade draw carried a capture). Fix (`enh/rt_scene.cpp`): with the wind compute on (Full, `native.tree_wind=1`) a cascade's tree draw, composed or owned, takes a compute job instead of a capture (it needs the vertex buffer, the instance row and c14..c29, all held by the cascade's draw); owned cascade runs take jobs too (before, cascade-only trees of owned runs got no this-frame pose at all). c14..c22 (the wind) are the main view's; c23..c25 (the leaf cards' facing matrix) hold the LIGHT's orientation in a cascade = the pose the capture variant wrote before (cards that face the light); counters in `rt: tree wind pre-pass (5 s)` ("sun cascades: N jobs"). Result (harbour turn 360 dps, RT near): composed draws in the scopes 240 - 370 per 5 s -> 0 in the turn windows, composed cascade-frames 291 of 1560 -> 0. What remains composed: the first sightings of a tree op after a load / placement (records are learned from the engine's own draw): 75 - 184 cascade-frames in the first ~10 s of a scene, 0 afterwards (default run `g_plain`: 0 in the last windows).
**4. Frame without drawMask after an overwrite.** Concrete conditions (`Shadows::replace` / `drawMask`): (a) the enhanced mask is off, (b) no valid perspective main camera at the first cascade draw, (c) fewer cascade draws than cascade maps and no variance draw to trigger `drawMask`, (d) the first cascade map / the mask's depth texture is null, (e) the engine does not run the mask filter at all. (a) - (c) are known at the fit pass: `Shadows::maskPlanned` gates the fit (no cascade is overwritten otherwise; counter `enhanced mask not planned`). (d) cannot be known before the engine's mask pass: counted with its reason (`mask replace skipped the frame: no camera / no cascade or depth map`); (e) never happened. All 0 in every run below. The engine's own mask cannot be made consistent from the GPU (its constants are CPU-set), so (d) / (e) stay counted (`frames whose mask never finalized`, must be 0): prevented where predictable, counted where not.
**5. `shadows.debug=cascades`** did tint, but as the sun term x 0.25 / 0.5 / 0.75, which a textured scene hides. Now the mask's sun term alternates per cascade: c0 dark, c1 lit, c2 dark, lit beyond the range, the blend bands are gradients. The c0 / c1 edge across the path of shadow_inland_b is readable.
**6. Verification** (Full, `native.owned_check=0`, `mods/rvk_sdsmtest` frame-locked, 12-frame bursts; arms: same-frame GPU fit (default), `RVK_SDSM_GPU_USE=0` (S2: GPU computes, the CPU's late box is used), `RVK_SDSM_GPU=0` (the old CPU fit); texel density = box side / 4096 per cascade averaged over the turn window):

| scenario | arm | c0 / c1 / c2 cm per texel | sphere fallback |
|---|---|---|---|
| harbour turn 720 | same-frame | 0.637 / 1.380 / 3.583 | 0 % |
| | old CPU fit (= USE=0) | 0.707 / 1.547 / 4.953 | 65 % |
| harbour turn 180 | same-frame | 0.617 / 1.376 / 3.633 | 0 % |
| | USE=0 | 0.705 / 1.568 / 3.924 | 4 - 6 % |
| inland turn 720 | same-frame | 0.524 / 1.106 / 2.403 | 0 % |
| | old CPU fit | 0.549 / 1.154 / 3.011 | 28 % |
| inland turn 360 | same-frame (1.5 s calm run) | 0.660 / 1.470 / 3.457 | 0 % |
| | old CPU fit | 0.744 / 1.609 / 4.207 | 0.6 % |
| sun 240 min/s | same-frame | 0.348 / 1.446 / 3.595, extent steps 2 / 1 / 4 | 0 % |
| | old CPU fit | 0.397 / 1.475 / 3.844, extent steps 33 / 32 / 36 | 2.8 % |

At 720 dps the CPU fit holds the sphere for about two thirds of the flick; the same-frame fit keeps its tight box through it (harbour: -10 / -11 / -28 % linear texel size on average), and a sun sweep makes 2 extent steps instead of 33. Cuts: 0 fallbacks vs 0.5 %. Pictures viewed (all under `B:\DevDrive\rvk-work\scratch\lat2s4`): pose-locked harbour pairs (`sbs_h720_b3.png`), inland (`sbs_i720_b6.png`, `sbs_i360_b6.png`), cascade-boundary stripes GPU fit over CPU fit (`sbs_casc_i180_b8.png`, `sbs_casc_h180_b8.png`): the same shadow shapes everywhere, no lost casters at the c0 / c1 and c1 / c2 boundaries, no popping. Mean abs difference GPU vs CPU arm: harbour 0.63 (noise floor 0.58), sun 0.75, inland 8 - 9 (foliage wind: two runs of one arm differ the same).
**7. Gates**: rvk_tests 375, `dxil-check embedded` 193 / 193, `rvk_rhitest --validation` Vulkan and `--d3d12` PASS (abi probe 69 / 69), `rvk_d3d9test --validation` 0 failures / 0 validation errors; game runs with `shadows.rt=near`, harbour turn 360: GPU-assisted validation (+ GI) 0 VUID / 0 `[error]`, `-SyncValidation` 0 hazards, D3D12 `-Validation` (`RVK_NO_GBV=1`) 0 errors, a default run 0 DIFFERING and owned not turned off; `frames whose mask never finalized` 0 everywhere. Perf: not measured separately (no new pass; the optional stats read-back costs one 1.4 KB copy per frame only when `RVK_SDSM_GPU_CHECK=2`).

**Item 2 summary.** Same-frame now (Full + `shadows.fit=sdsm` + the enhanced mask): the cascade scopes execute after the z pre-pass, the box is fitted on the GPU from this frame's depth with the margin the reduction itself needs, the owned cascades and the mask rows use it, no cascade is overwritten unless the mask is certain to draw, and cascade-only RT trees no longer force composed draws. Remaining by design: the shadow RANGE (`sdsmRange`: it sets the splits before the z pre-pass for the engine's CPU caster cull) stays on the read-back (1 - 2 frames old, calm-quantised); the engine still receives the sphere box for its caster cull; check / warm-up frames and cascades with a composed draw stay on the CPU matrices; Wrapper keeps the late CPU fit.
