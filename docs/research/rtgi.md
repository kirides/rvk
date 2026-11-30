# Ray-traced global illumination (RTGI): research and plan (M10)

> Note (2026-11-05): the settings `ao.radius`, `gi.bleed`, `gi.characters`, `gi.cutouts`, `gi.directional`, `gi.emissive`, `gi.light_count`, `gi.lights`, `gi.shadow_fill` named below were removed (removed 2026-11-05, now a constant in code or an always-on behaviour: see `docs/research/settings-audit.md`); read them as the history / the values the code now fixes, not as switches to set.

Research of 2026-10-23, three strands: our renderer's RT groundwork (code / docs), how Risen lights a surface (Engine.dll RE +
the shipped material HLSL + the shader corpus; dumps `B:\DevDrive\risen-ghidra\gi\`), and a technique survey. [C] = read in
code / measured, [I] = inferred, [P] = published figure, [est] = estimate. Supersedes enhancements-roadmap.md 3.6 in detail.

## 1. How Risen lights a pixel [C]

Ground truth: the material HLSL shipped loose in `data\compiled\effects\shadermaterial\` (`ge_default_ps.fx`,
`ge_default_phong.fx`, `ge_common.fxh`, `ge_default_leafs.fx`, `ge_default_vs.fx`), matched line by line against corpus
bytecode (`ps30_b20d1a1354a09194`, `ps30_00ed2ad09cb6faae`). One shader family (`eCShaderDefault`) for every class:

```
acc = 0
ambient  : acc += lerp(c14, AmbSH(N), AO_v)                         // AO_v = vertex COLOR1.a (TEXCOORD4.w)
lightmap : acc += 4 * lerp(LM2.rgb, LM1.rgb, sat(dot(Nts, LMdir)))  // s4 / s5, uv TEXCOORD7 (vertex TC6)
sun      : acc += c22.rgb * sat(N.L) * sat(4 Ngeo.L) * shadowMask.a  // L = c24 (towards the sun)
points   : acc += col_i * sat(N.L_i) * sat(4 Ngeo.L_i) * (1 - sat(d^2 / R^2)) * (1 - dot(sel_i, shadowMask))   (<= 3 / pass)
rgb = diffuse * pow(acc, 0.45) * shadowMask.r + specular * specMask + selfIllum      // shadowMask.r = engine SSAO
fog : rgb = lerp(rgb, c3.rgb, sat(min(dist * c4.y + c4.x, c4.z)))
```

* **The scene target holds gamma-encoded values** (`pow(acc, 0.45)`), the tonemapper (`post_hdr.fx`: eye adaptation clamped to
  avgLum 0.4-0.8, scalar Reinhard with white point 10, blue shift for darks, colour matrix) works on them directly.
* **Ambient** = `lerp(c14 g_IndoorAmbientColor, SH9(N), AO_v)`. `c15..c21 g_AmbientLight[7]` are real 9-coefficient SH with the
  constants folded in ("stupid SH tricks" layout, world Y up): c15-17 = (L1x, L1y, L1z, L0 - C7) per channel, c18-20 = (C6, C5,
  3 C7, C4) for (xy, yz, zz, zx), c21.rgb = C8 for (x^2 - y^2) (`CalcAmbientLightComplex`; Medium and below: L0 / L1 only).
  Per draw: `SH = hemisphere SH * f + staticSH`, `L0 += (1 - f) * indoor` (`FUN_1806b5bb0`); the hemisphere light
  (`eCHemisphere_PS`: GeneralAmbient, BackLight, GroundLight, SunLight fill, IndoorAmbientColor) is driven every frame by
  `eCWeatherAdmin::Process` 0x710730 from the weather states; `f` = the object's outdoor factor from its portal room's openings
  (`eCIlluminated_PS::UpdateIllumination` 0x595300, eased over 0.3 s; 1 outside rooms); `staticSH` = the static lights
  (`FindWightedStaticLights` 0x5765a0) that did not become per-pixel point lights. Ambient is applied in a draw's **first pass**
  only (later passes add point lights).
* **Lightmaps** (576 of 2330 PS; static level meshes with a TC6 stream): baked from **static artificial lights + radiosity
  bounces, not the sun or sky** [I, strongly supported: no sun / sky pass in the bake]; DXT5 pairs `<name>_1 / _2.dds`, s3 never
  used. Outdoor lightmapped surfaces get sky from the SH and the sun dynamically.
* **Sun** `c22` diffuse x intensity (midday ~ (3.9, 3.3, 1.9)), `c23` specular, `c24` towards the sun; shadow = `shadowMask.a`
  (cascade PCF x terrain variance map). **Point lights** `c25 + 4 i`: pos + 1/R^2, colour, specular, shadow selector; <= 2
  static (strongest weighted) + <= 2 dynamic (`eCLightSet`) per object, 2 passes. No spot lights. **Self-illumination** is added
  after the pow, unlit; there is no emissive term that lights anything.
* **SSAO** exists (`eCImageFilterShadowMask`, `post_SSM.fx` SSAO / blur / upscale) and multiplies the whole lit result
  (direct light included) through `shadowMask.r`.
* Units: a sunlit white surface at noon reaches acc ~ SH + 4; typical albedo 0.3 -> ~0.6 in the target. GI irradiance belongs
  **inside acc, before the pow, in the units of `c22 * N.L`**; the pow makes it sub-linear exactly like the engine's ambient.

## 2. What GI replaces and keeps

* **Replace** the indirect diffuse: the whole ambient term `lerp(c14, SH9(N), AO_v)` (not c14 or the SH alone: the indoor lerp
  and the outdoor factor both act on it); optionally the lightmap term ("replace ambient + lightmaps" mode, judged per scene:
  lightmaps are the only indoor bounce source today); the engine SSAO factor when GI supplies occlusion (it also darkens direct
  light: replacing it shifts the sun's look slightly).
* **Keep** sun, point lights, specular, self-illumination, fog.

## 3. What our renderer has [C]

* **TLAS** of StaticMesh / InstancedMesh / SpeedTree branches + fronds / terrain (enh/rt_scene), rebuilt every frame at
  **AfterOpaque** (after the Solid pass: the material shaders cannot trace it in the same frame -> GI data is one frame late,
  fine for probes with hysteresis). Missing: skinned characters, grass, leaf cards, billboards, decals, water, glass. Interiors
  have **no sun cascades**, so geometry behind the camera is only there through the 20 s registry persistence.
  Limits: 16384 TLAS instances, 30000-unit radius, 48 BLAS builds / frame.
* **Hits** (`rvkRtHitSurface`): albedo (ray-cone mip), world position, interpolated + geometric normal, uv, lightmap uv,
  instance id. Not at hits: emissive, normal maps, specular, lightmap textures, vertex AO. `water_rt.comp` already shades hits
  with the engine's formula (SH9 + c14 + sun with a shadow ray, fog), from constants copied off the water draw (one frame late).
* **No global light data** in the FrameBlock; no G-buffer, no normal buffer, no motion vectors (`prevVsConsts` = 0); the depth
  map holds the z pre-pass subset; the sky cube is A8R8G8B8 128^2 (LDR).
* **Hooks**: `GlslOptions::constOverrides` (register -> GLSL expression, direct and relative reads), `epilogue`,
  `inputOverrides`, per-shader variants through `Device::variantModule` (cached `<hash>_<tag>.spv`, built on first use);
  injection points AfterDepthPrepass / AfterOpaque / AfterRefractionCopy / AfterMainView / BeforeGui; persistent transient images
  for atlases / history.
* **Costs** (RX 7900 XTX): TLAS build 0.12-0.15 ms; a primary ray per pixel at 1600x900 0.7 ms (cut-outs solid) - 1.26 ms
  (alpha-tested foliage doubles it); water RT medium 1.3 ms at 1080p. **GPU frame uncontended ~1 ms at 1600x900** (the
  3.5 ms figures were with another game on the GPU); the game is CPU-bound uncapped, so GPU work up to ~2-4 ms is nearly free.

## 4. Technique choice (survey)

| technique | fit here | why |
|---|---|---|
| **DDGI** probe volumes (Majercik 2019 / 2021) | **tier 1** | world-space cache the material shader samples with its own normal: no G-buffer, motion vectors or screen denoiser; [P] ~1 ms on a 2080 Ti at 1080p incl. BVH update, GIBS 2024: 6k probes x 16+ rays in 0.7 ms (Series X); UE 5.8's "Lumen Lite" is the same idea |
| screen-space AO (visibility bitmask / XeGTAO, MIT) after the z pre-pass | tier 0 + complement | contact AO DDGI lacks; covers characters missing from the TLAS; the non-RT fallback |
| GI-1.0-style screen probes (Boisse 2023, Capsaicin MIT) + hash-grid cache | **ultra** | [P] RX 6900 XT 1080p 1.9-3.1 ms total, tracing only 0.24-0.68 ms; adapt: probes after the z pre-pass, interpolated in the material PS, terminate into DDGI |
| SHaRC | ultra's far-field cache at most | path-termination cache, NVIDIA licence: reimplement the idea (GI-1.0's hash grid is MIT) |
| ReSTIR GI / PT | no | [P] 8.9 ms at 1080p on a 3090, needs G-buffer + strong denoiser |
| Brixelizer GI (MIT, SDF) | no (maybe a no-RT ray backend) | screen composite + G-buffer; Vulkan only in FidelityFX SDK 1.1 |
| surfel GI (GIBS), radiance cascades, Lumen clone | no | complexity / 3D cost |

Licences: RTXGI-DDGI, SHaRC and NRD are under the NVIDIA RTX SDKs licence (no open-source use): implement from the papers;
MIT references: Wicked Engine (DDGI, surfel GI), Capsaicin (GI-1.0), Kajiya (archived), XeGTAO, FidelityFX Denoiser (shadows /
reflections only).

## 5. Design (tier 1)

**Key idea: probes store L2 SH (the engine's ambient format), and GI enters through `constOverrides` of c14..c21.** The
material PS keeps its own maths: per pixel, the 8 surrounding probes' SH are blended (trilinear x DDGI Chebyshev visibility x
backface weight) into one SH9 in the c15..c21 layout, c14 is set to its L0 (so the indoor lerp becomes a no-op; AO_v then only
blends between identical values), and the engine's `CalcAmbientLightComplex` evaluates it with the normal-mapped normal, inside
acc, before the pow. No shader rewrite beyond a variant that replaces those constant reads with a function call (an include
with the probe lookup + the world position from `gl_FragCoord` + depth / the interpolated position); first-pass variants only.

* **Volumes**: camera-centred clipmap cascades (e.g. 32x16x32 probes at 1.5 / 3 / 6 m, scrolling) + later interior volumes
  (portal-room bounds: `eCPortalRoom_PS`, open). Per probe: SH9 irradiance (RGB, 27 floats; or octahedral 8x8 if SH rings),
  octahedral 16x16 mean / mean^2 depth for visibility, state (offset, class: relocation inside geometry by backface ratio,
  sleeping / vigilant), all in persistent transients.
* **Trace** (AfterOpaque, after rt.scene): a budgeted subset of probes per frame (new / near / vigilant first), N spherical-
  Fibonacci rays with a per-frame rotation, ray query with cut-outs solid (foliage: cheap coverage accept, no texture loop).
* **Hit shading in acc units**: outgoing `L = albedo_mean * acc_hit` with `acc_hit` = sun (c22 * N.L * shadow: cascade lookup in
  range, shadow ray beyond) + the frame's point-light list (from the draws' c25+, deduplicated) + the previous frame's GI SH at
  the hit (multi-bounce) [+ the hit's lightmap later]; misses = the **engine's hemisphere SH evaluated in the ray direction**
  (the engine's own sky ambient, HDR-consistent; the LDR sky cube only for detail if ever).
* **Blend**: project rays to SH / depth moments with hysteresis 0.95-0.98 (adaptive on change), lightning flashes excluded.
* **Modes** (settings): replace (pure GI), ratio (`engine ambient x GI / unoccluded GI`: keeps the engine's art direction
  outdoors, the safe default), strength; lightmaps keep | replace; engine SSAO keep | ours.
* **Budget** [est, RX 7900 XTX 1440p]: trace 0.3-1.0 ms (128k-512k rays), blend 0.1-0.3, PS lookup 0.2-0.5, SSAO 0.3-0.6:
  ~1-2.5 ms.

## 6. Phases (order decided 2026-10-23)

**Stage A: DDGI and working ray-traced lighting, characters included.**

* **P0 global light capture**: sun (c22-24), the hemisphere SH (c15-21 of an outdoor draw with f = 1 / or read
  `eCHemisphere_PS` directly), indoor colour, fog (c3 / c4), per-frame point-light list (c25+ deduplicated) into the FrameBlock;
  water_rt switches to it (removes its one-frame lag). Debug view of the captured values.
* **P1 DDGI core**: one camera cascade, trace / blend passes, hit shading, `rt.debug=gi_probes` (probe spheres with their SH),
  `gi.debug=irradiance` (the lookup as the pixel's ambient); costs in `-PerfFrame`.
* **P2 material integration**: the c14..c21 override variant (built in the background like `registerReplacement`), the modes,
  a first-pass-only rule; refcompare at strength 0 (parity) and in-game A/B at the pub / monastery / caves / jungle.
* **P3 characters in the RT scene**: skinned draws (hero, NPCs, monsters) as per-frame BLASes from GPU-skinned vertices
  (a compute pass running the draw's skinning with its bone constants, or a VS-capture variant writing positions), refit /
  rebuild budget per frame; so characters occlude and bounce GI (and appear in the water's RT reflections).
* **P4**: DDGI cascades, interior volumes from portal rooms, lightmap / SSAO policies.

**Stage B: frame data (also needed for FSR 3 / 4 upscaling and GTAO).**

* **P5 thin G-buffer**: extra outputs of the existing translated material PS (the reserved `kSpecNormalOutput` specialisation
  hook): octahedral world normal (RG16 / RGB10A2) + material / dynamic id; never a separate geometry pass (the game is
  CPU-bound). Depth: the hardware depth of the main view, not only the z pre-pass map.
* **P6 motion vectors**: camera reprojection from depth for the static world; per-object motion for characters and moving
  objects through VS variants (previous vs current clip position: `prevVsConsts`, a per-draw history of the vertex constants;
  injection.md 4). Consumers: FSR 3 / 4, TAA, GTAO / SSAO temporal accumulation, GI temporal reuse.
* **P7 GTAO / screen-space AO** on the G-buffer (XeGTAO or visibility bitmask, MIT), applied to the ambient / GI term only.

**Stage C: advanced GI on top of Stage B.**

* **P8 screen probes** (GI-1.0 style): probes per 8x8 tile after the z pre-pass, short screen march then ray query,
  terminating into DDGI; probe-space filtering; interpolated in the material PS.
* **Later / optional**: a denoiser of our own (SVGF / A-SVGF style), ReSTIR GI with a world radiance cache, materials at hits
  through RT pipelines (section 7), path tracing as an experiment.

## 7. Beyond ray queries: what RT pipelines and other techniques would add (2026-10-23)

The ray API is not the bottleneck: what limits the options is the frame data (G-buffer, motion vectors, a denoiser) and
complete geometry. Ray query was chosen as the floor; this GPU / driver also offer `VK_KHR_ray_tracing_pipeline` (caps report:
"exists, information only").

* **RT pipelines add**: per-material hit shaders, i.e. the real material at a hit (normal map, lightmap, self-illumination,
  alpha) instead of the mean albedo, by turning translated engine shaders into closest-hit / any-hit shaders; ray reordering
  (large wins on NVIDIA, about none on RDNA3); recursion / callables for multi-bounce paths.

| option | needs | cost / fit |
|---|---|---|
| GI-1.0 screen probes + hash-grid world cache (AMD, MIT) | depth, normals, camera motion | [P] 2-3 ms at 1080p on RDNA2; ray query is enough; Stage C |
| ReSTIR GI + world cache + denoiser ("RTXGI 2" style) | full G-buffer, per-object motion vectors, strong denoiser | [P] 8+ ms at 1080p on a 3090 for ReSTIR GI: too heavy on RDNA3 now |
| full path tracing (ReSTIR PT) | the above + materials at hits + emissives | 15-30+ ms; needs upscaling + a neural denoiser (DLSS Ray Reconstruction is NVIDIA-only; AMD's counterpart is not available in Vulkan) |
| surfel GI (EA GIBS) | G-buffer normals, surfel grid | [P] 2.5-3 ms on consoles; very complex |
| Lumen-style (screen -> world trace -> surface cache) | mesh cards / SDFs, surface cache | [P] 4 ms at 1080p on consoles; too big |
| neural radiance cache (NVIDIA NRC) | cooperative matrix (`VK_KHR_cooperative_matrix`, RDNA3 has it) | research grade |
| no RT hardware: Brixelizer GI (MIT, SDF), voxel cone tracing, radiance cascades (screen space only in practice) | | Brixelizer ~2 ms on a 7900 XTX: a fallback for GPUs without RT |

Prerequisites for anything beyond DDGI / screen probes, in the order of Stage A-C: characters in the RT scene (P3), the thin
G-buffer (P5), motion vectors (P6), a denoiser of our own (NRD's licence does not fit an MIT project), materials at hits (RT
pipelines). Path tracing proper is a multi-milestone project whose GPU cost is several times today's frame.

## 8. Risks / open questions

* Light leaks: single-sided walls / roofs in the harbour town, coplanar duplicates, interiors with geometry missing behind the
  camera (no cascades indoors) -> interior volumes used exclusively by indoor pixels (`f < 1`), backface classification.
* Missing occluders: characters, grass and leaf cards (porous canopies over-light forest floors; the ratio mode bounds it).
* Lightmap double counting / flat interiors without lightmaps at hits; static lights may already be both baked and dynamic
  (open, materials RE 8.1).
* Variant build cost (~2300 PS) and register pressure of the lookup (`--shader-stats`); the draw batching groups by pipeline,
  so variants change the groups.
* Eye adaptation (avgLum clamped 0.4-0.8) reacts to brighter interiors; darks are compressed by the tonemap: judge GI in the
  final image, not the target.
* Open RE: indoor zone / `eCLightSet` assignment, the weather -> ambient mapping, whether the exposure semantic reaches the
  tonemap, terrain lightmaps, lightmap sRGB.

## 9. Stage A first light: built (2026-10-23)

([C] = measured / read in code.)

**Code** [C]: `src/enh/gi.{h,cpp}` (a `d3d9::DrawObserver` + a pass `gi` at AfterOpaque, order 10, after `rt.scene`),
`shaders/gi/gi_trace.comp`, `gi_blend.comp`, `gi_common.glsl`, `shaders/include/rvk_gi.glsl` (self-contained; embedded as text via
`rvk_glslc text` and pasted into the GI variants with `GlslOptions::prelude`; mirrors `enh::GiVolumeHeader`, 304 bytes).

**P0, light from the main view's solid draws** [C]: outdoor ambient = the most frequent `g_AmbientLight` set of the frame (kept
from earlier frames when it covers < 30 % of the ambient draws), indoor colour c14, sun = the most frequent non-zero `g_DirLight`,
up to 32 deduplicated point lights (`g_PointLights`, nearest the camera). Measured: noon beach sky L0 (0.85, 0.83, 0.75), sun
(3.93, 3.27, 1.94).

**P1, probes** [C]: 3 cascades of 32 x 16 x 32 probes, 150 / 300 / 600 units apart, toroidal scrolling; each probe stores its
absolute cell as a key, lookups skip probes whose key differs. Per frame a budget (`gi.quality` low 1024 / medium 2048 / high 4096
probes; shares 50 / 30 / 20 % per cascade): scrolled-in cells first, then round robin. 64 spherical-Fibonacci rays per probe,
randomly rotated per frame, cut-outs solid. Hits: albedo^2.2 x (sun x N.L x shadow ray + one point light picked by its unshadowed
light with a shadow ray + the probes' own lookup at the hit = multi-bounce); misses = the engine's outdoor ambient as radiance
(L1 x 3/2, L2 x 4: an all-sky probe returns the engine's ambient). Back faces (interpolated vertex normal facing away; not for
alpha-tested / SpeedTree / characters) store 0 and -0.2 t; > 25 % back faces = probe inside, never used. Blend: SH projection
4 pi / 64, band factors 1, 2/3, 1/4 (acc units = irradiance / pi), stored directly in the engine's 7-register layout (c15..c21),
hysteresis 0.97 (depth 0.95) with a 1/(n+1) ramp; depth moments 8 x 8 octahedral (fp32, distances in cells capped at 4, cosine^10
lobe). Memory 34 MiB.

**P2, material variants** [C]: the material pixel shaders' GI variant (`d3d9::VariantSlot::Gi`, tag `gi3`): `constOverrides` of
`g_AmbientLight` + `g_IndoorAmbientColor` -> `rvk_gi[]` filled in a prologue (world position from `gl_FragCoord` + FrameBlock
`invViewProj`, geometric normal from derivatives, DDGI weights: trilinear x backface x Chebyshev, normal bias 0.1 / view bias 0.3
cells, 2-cell cascade blend band); c14 := the GI average. Only main-view Solid / Alpha / AlphaLate draws with colour output,
non-water, the engine's ambient non-zero and not ONE/ONE blending (`Device::giEligible`). Variants translate + compile on 3
background threads (SPIR-V cache), pipelines through `PipelineCache::prewarmOnce`; the draw uses the engine's shaders until both
exist. `gi.lightmaps = keep` (default): the draw's own ambient beyond the outdoor sky stays on top: engine = f x sky + static with
static >= 0, f bounded by min over channels of L0(draw) / L0(sky), remainder = draw - f x sky (0 for outdoor draws); `replace`:
lightmap samplers read black and no remainder. The first version without the remainder made the pub nearly black (static lights
are not point lights the probes know).

**P3, characters in the RT scene** [C]: skinned main-view solid draws: the vertex shader's capture variant
(`VariantSlot::Capture`, needs `vertexPipelineStoresAndAtomics`) writes world position + TEXCOORD0 (32 bytes per index-buffer
value, 16-byte header with the slot count) into the frame's ring; `RtScene` builds / refits one BLAS per character draw
(PREFER_FAST_BUILD | ALLOW_UPDATE, full rebuild every 30 refits), identity transform, instance mask `kRtMaskDynamic` (rays can
skip them: `RVK_RT_TRACE_NO_DYNAMIC`; `gi.characters` off = GI rays skip them), records without normals, the draw's material.
Measured: 9 characters in the TLAS at `hero_closeup`, ~120 builds + ~3400 refits per 5 s.

**Debug** [C]: `gi.debug=irradiance` (the lookup on a white surface, geometric normal), `cascades` (red / green / blue, dark red =
no probes). rvk.log `enh: gi:` lines every 5 s (probes per frame, pending cells, GI draws/s, light), `rt: scene: characters ...`.
Offline check: `rvk_shadertool corpus corpus --gi` (2246 PS pass) / `--capture` (149 VS pass).

**Results** [C] (water-compare runs `out\water\20261023-145539` / `-150204` / `-151353`, rvkcompare spots): no errors / failed
variants; outdoor spots close to the engine with soft extra occlusion (jungle canopy, eaves, hero); monastery luma +4; pub +24
(brighter than the engine with `keep`: tuning open); crystal cave darker (-14); debug views smooth, no leaks visible at these
spots. Cost: ~0.4 ms GPU at 1920x1080 on an RX 7900 XTX (harbour hold: 3.56 ms with GI vs 3.15 ms without), 2047 probes x 64 rays
per frame at medium.

**Open**: interior volumes (portal rooms), true hemisphere SH from the engine (`eCHemisphere_PS`) instead of the most frequent
draw set, interior brightness tuning (the `keep` remainder over-brightens some rooms), SSAO policy, `water_rt` switching to the
captured light, lightmaps at hits, per-pass GPU timing via `-PerfFrame`.

## 10. Stage B frame data: built (2026-10-23)

([C] = measured / read in code.)

**Code** [C]: `src/enh/gbuffer.{h,cpp}` (passes `gbuffer.targets` at AfterDepthPrepass, `gbuffer.ao` at AfterOpaque order 20,
`gbuffer.debug` at BeforeGui; also a `d3d9::DrawReplacer` for the game's SSAO), `src/enh/material_variant.{h,cpp}` +
`shaders/include/rvk_material_variant.glsl` (embedded as text; the shared Gi / Gbuffer / GbufferMotion pixel shader variants,
replacing the GI variant code of section 9), `shaders/gbuffer/{gtao.comp, gtao_filter.comp, gbuffer_debug.frag, ao_white.frag,
gbuffer_common.glsl}`. Device: `Device::setGbuffer` / `gbufferArmed` / `setFrameAo`, `VariantSlot::Gbuffer` / `GbufferMotion`.
Translator: `GlslOptions::dotCaptures`, `Reflection::pixelInputs`.

**P5, G-buffer** [C]: extra colour attachments 1 and 2 of the first main view's solid pass when it renders into the scene HDR
target alone at the G-buffer's size. Normal = A2B10G10R10_UNORM (xy octahedral world normal via `rvkGiOctEncode`, z free, w =
id / 3: 1 static material, 2 character, 0 none); motion = R16G16_SFLOAT (previous uv - this uv); 8 bytes per pixel. Cleared at the
frame's first scope (loadOp CLEAR). Written by the Gbuffer variants of the material pixel shaders (`Device::gbufferEligible`: main
view solid, depth tested, not ONE/ONE additive, not sky / particles / precipitation / water, a first pass when lit); every other
draw in the scope keeps them (write mask 0 with EDS3, in the pipeline otherwise). The normal: the operand the shader dots with
`g_AmbientLight[0]` (`GlslOptions::dotCaptures`: normal-mapped, world space), else the interpolated TEXCOORD4 normal, else the
geometric one. Arming: the device prewarms the 3-attachment pipeline of every solid draw (`PipelineCache::prewarmOnce`) and switches
the attachments on once a frame's solid pass found all pipelines + variants (measured: "g-buffer armed: 301 solid draws, 0
missing"; with validation it took the 10 s timeout, 72 missing, then built at their draws).

**P6, motion** [C]: material pixels write the camera's motion of their surface point; characters their own: the capture vertex
shader variant (cap3) reads the previous frame's capture buffer of the same draw (header y/z = its address) and outputs the
previous world position at varying location 15 (TEXCOORD15; location 30 exceeded maxVertexOutputComponents 128:
VUID-RuntimeSpirv-Location-06272), read by the GbufferMotion pixel variant; needs the RT scene active (GI or RT reflections).
Pixels without a material (id 0: sky, effects) get the camera's motion from the hardware depth in the AO pass (motion is a storage
image there: needs shaderStorageImageExtendedFormats, else AO is unavailable). No TAA jitter yet.

**P7, GTAO** [C]: XeGTAO-style horizon search, 2 slices x 8 steps per side, radius `ao.radius` (default 1 m = 100 units, falloff
60 %), per-pixel interleaved gradient noise rotated per frame; normal from the depth (nearest neighbour per axis): the
normal-mapped G-buffer normal self-occluded (speckles on floors / terrain in the first test). Depth-aware 3x3 filter + temporal
accumulation (history 0.85, motion reprojection, clamped to the 3x3 raw range +- 0.1) into a ping-pong history (R32F). The
material shaders' Gbuffer variants reproject last frame's AO (`prevViewProj`) and scale all ambient registers (c14..c21, so the GI
too) by mix(1, ao, `ao.strength`). `ao.mode = replace` (default): the game's SSAO (`post_SSM.fx`, the shadow mask's red channel,
multiplies the whole lit result incl. the sun) is switched off by replacing its draws into the half-size A8R8G8B8 targets of the
ShadowMask pass (SSAO + 2 blurs, 800x450 at 1600x900) with a fullscreen write of 1 (log "the game's SSAO draws replaced (800x450
target)"); `add` = both. Draw replacers now hand a draw on when they leave it to the engine (enh/shadows handles the same pass).

**Settings**: `ao.enabled` (default off, Lighting), `ao.mode` replace|add, `ao.strength`, `ao.radius` (m); `gbuffer.debug` =
normals|motion|ao (Debug). rvk.log `d3d9: g-buffer requested / armed`, `enh: gbuffer:`. Offline: `rvk_shadertool corpus corpus
--gbuf | --gbuf-motion`.

**Results** [C] (`out\water\20261023-161012` AO vs off, `-161202` debug views): smooth contact AO at barrels / stools / beams /
corners / clothing; normal-map detail visible in the normals view; sky excluded; validation run with GI + AO + water: no messages.
Luma vs AO off: beach -7, harbour -4, hero -6, jungle +3, pub +20 (the pub's GI keeps its brightness).

**Open**: a faint arc pattern near the pub's right wall (stepping / temporal), strong contact shade under thin overlay meshes
(beach seaweed patches), no depth history for the temporal rejection, no TAA jitter / FSR yet, moving non-skinned objects have
camera-only motion, AO costs not measured separately.

## 11. Stage C screen probes: built (2026-10-23)

([C] = measured / read in code.)

**Code** [C]: `shaders/gi/sp_trace.comp`, `shaders/gi/sp_resolve.comp`, `shaders/gi/screen_common.glsl`, `shaders/gi/gi_shade.glsl` (the
hit shading, shared with `gi_trace.comp`); `src/enh/gi.cpp` `Gi::recordScreen` (after the DDGI update in the `gi` pass at AfterOpaque;
needs this frame's G-buffer, RT scene and hardware depth); `FrameBlock::sgi` (976 bytes). Setting `gi.screen` off|low|medium|high
(default medium, Advanced; needs RayQuery; turns the G-buffer on); debug `gbuffer.debug=screen_gi`.

**Method** [C] (after GI-1.0, Boisse et al. 2023, adapted): one probe per tile at a per-frame jittered pixel; tiles / rays per probe: low
16x16 / 8, medium 16x16 / 16, high 8x8 / 16. Cosine-weighted hemisphere rays around the G-buffer normal, one ray per invocation (64 per
workgroup), shaded by `gi_shade.glsl` like the DDGI probe rays (sun + one point light with shadow rays, the DDGI at hits, sky on misses).
Probe rays are 40 m (4000 units); a ray that runs out takes the DDGI's light at its end (`rvkGiLookupFast` evaluated towards -dir).
The probe stores the LUMINANCE ratio traced irradiance / DDGI irradiance at its point and normal (cap 2; neutral where the DDGI is
< 2e-3). `sp_resolve`: per pixel the 2x2 nearest probes, weighted bilinear x tangent-plane distance x normal similarity, then temporal
accumulation (0.95, motion reprojection, clamp to the probes' range +- 0.25) into a ping-pong RGBA16F image. The material shaders'
Gbuffer variants scale their DDGI registers by last frame's factor at the reprojected position.

**Cost** [C] (a player's quicksave `Risen_Save_0007`: harbour town, detail trees / objects 4x, view 2x, GI high, 1600x900, RX 7900 XTX).
First version (a thread per probe looping over 16 rays, 8x8 tiles, 80 m rays, full DDGI lookup + 200 m sun rays at hits): pass `gi` 29.5 ms
of 32 ms GPU, 28 fps; screen probes off: GPU 4.7 ms (96 fps, CPU-bound); GI off 1.86 ms. After the fix (one ray per invocation,
`rvkGiLookupFast` at hits = trilinear without visibility, 40 m rays, 120 m sun shadow rays, 16x16 tiles at low / medium): medium GPU
7-8.5 ms total frame (~80-90 fps, CPU-bound at ~11 ms). The measurements had the player's own game running on the same GPU (the high /
low windows are contaminated).

**Fixes in the same commit** [C]: the reprojected screen-probe factor and the AO clamp their lookup to the previous screen's edge (a hard
band appeared at the screen edge when turning: the strip new on screen had no correction); the DDGI "inside" flag has hysteresis on a
smoothed back-face share (key.w bits 16-23); variant SPIR-V cache tags = base + hash of the embedded GLSL (`materialVariantTag`).

**Flicker investigation** [C] (12 consecutive captures of a still view at the quicksave, luma std mean): D3D9 1.2, Vulkan GI off + game
shadow map 2.0, GI off + forced 4096 map 3.0, GI on 4.6 -> 3.7 after the hysteresis. The shadows moving near the big house are the game's
palms in the wind (present in D3D9); detail 4x and the 4096 map make more / sharper moving shadows; GI adds faint grain in shaded areas.

**Open**: the DDGI's own multi-bounce now uses the cheap lookup (possible leaks through walls at the second bounce); one-frame lag of AO /
screen probes (solved in section 12); remaining GI grain;
the `gi.screen` high cost over time (unverified, measurement contaminated); the per-pixel ratio is luminance only (no colour bleeding
from near bounces).

## 12. Follow-ups after stage C (2026-10-23)

([C] = measured / read in code.)

**Stable screen probe filter (015bfda)** [C]: the `sp_resolve` 3 x 3 probes are weighted by a Gaussian of the distance to each TILE
CENTRE (sigma one tile) x tangent-plane x normal weights. Weighting by the probe's own (per-frame jittered) pixel made the filter flicker.
Grain (luma std mean, 12 frames of a still view at the player's quicksave): 2x2 3.72, 3x3 jittered weights 4.29, 3x3 stable 2.33, screen
probes off 3.13, GI off 2.98; a later run of the same build family gave 3.42 (the run-to-run spread from the palms' wind motion is large:
treat +-1 as noise). Tried and reverted: per-channel ratios (colour noise, 3.7 -> 4.3) and removing the engine's indoor fill from the kept
remainder (the pub's barrels went black: there the fill is the only light).

**Same-frame AO and screen probes (ebff985)** [C]: the RT scene builds its TLAS at AfterDepthPrepass (AfterOpaque only for frames without a
z pre-pass); characters come from the previous frame's vertex captures (`Device::vertexCapturedPrev`). Screen probes (own pass `gi.screen`
at AfterDepthPrepass, using the last DDGI update's light / volume) and GTAO (AfterDepthPrepass, history RG16F ao + view depth) run on this
frame's depth with depth normals and camera-only temporal reprojection. The material shaders' Gbuffer variants `texelFetch` them at their
own pixel where the stored view depth matches theirs (2 %, >= 4 units): no reprojection lag, ghosting or screen-edge band. Draws not in the
z pre-pass (characters, alpha) keep the uncorrected DDGI and no AO. The G-buffer motion fill stays at AfterOpaque (`gtao.comp` mode 2).
Player quicksave (harbour town, detail 4x, 1600x900): 95.8 fps, GPU ~8.3 ms, CPU-bound ~10.4 ms; validation clean.

**Open**: characters / alpha: see section 14 (depth-gathered fallback); the GTAO
arc pattern next to the pub wall persists; characters lag one frame in the RT scene (the RT shadows take this frame's pose from the cascades' draws, rt-shadows.md 7; every character the z pre-pass draws is skinned by compute before the TLAS is built, rt-shadows.md 10).

## 13. Interior brightness: a minimum ambient (2026-10-24)

([C] = measured in the game.)

**Finding** [C]: the old "pub +24 luma, cave -14" numbers no longer hold. Whole-image luma (the water-compare table's `px` mask
varies between runs and is not usable indoors; compare the full frame, letterbox cropped) of GI on vs engine at the rvkcompare spots
was already within +-6 (pub -5.2, monastery +1.9, cave -5.7, jungle -1.9, beach -3.0, harbour +0.2). What was wrong is local: the pub's
barrels, tables and floor patches in sun shadow went **black** (`gi.strength=0` and screen probes off do not change it: it is the
DDGI plus the `keep` remainder). Cause [C] (a `gi.debug=irradiance` view with f / L0 written out): in an interior the engine's
hemisphere is dim (the zone's weather: pub sky L0 ~0.12), so the sky-derived factor `f = L0(engine) / L0(sky)` is ~1 and the `keep`
remainder `eng - sky * f` is ~0; the probes only get sun patches through the windows, so shadowed objects had no ambient at all
while the engine lights them with its indoor fill (dynamic objects have no lightmap).

**Change** [C] (`shaders/include/rvk_material_variant.glsl`, `rvkMvGi`): a minimum ambient. The average (L0 of the final registers)
is lifted by a constant on c15.w / c16.w / c17.w to `min(L0(engine), RVK_MV_FLOOR_MAX) * RVK_MV_INDOOR_FLOOR` (0.15 and 0.85) where
it is lower. The cap leaves bright (outdoor) engine ambient alone, so canopy / contact shade is untouched; only deep darks are lifted.
No setting (the two defines can be overridden by the C++ prelude). A first version scaled by the sky-derived indoor factor
`1 - f` did nothing for exactly the reason above.

| spot (whole-image luma, GI - engine) | before | after |
|---|---|---|
| pub_interior | -5.2 | -5.1 (barrels / table now visible, as the engine) |
| crystal_cave | -5.7 | +1.7 |
| monastery_hall | +1.9 | +1.2 |
| jungle | -1.9 | -1.0 |
| beach_sun | -3.0 | -2.1 |
| harbour_docks | +0.2 | +0.3 |

Run `out\water\20261024-130906` (before: `-125229`), 1600x900, GI on at the player's defaults (screen probes medium). Validation run (pub +
cave): no messages; `rvk_shadertool corpus corpus --gi / --gbuf / --gbuf-motion`: 0 failures; rvk_tests 131 ok.

**Open**: the true hemisphere SH from the engine would give a reliable sky (and `f`) indoors; with it the remainder could keep exactly
the engine's non-sky ambient instead of this cap.

## 14. Characters / alpha: a depth-gathered correction (2026-10-24)

([C] = measured in the game.)

**Problem** [C]: the same-frame AO and screen probe images (sections 12) are valid only where the z pre-pass wrote the pixel; a
character or alpha draw's own pixel holds the background's stored view depth, the 2 % depth match fails and the draw kept the
uncorrected DDGI and no AO (a character in a corner was lit as if in the open).

**Change** [C] (`shaders/include/rvk_material_variant.glsl`, `rvkMvGather`): where the match fails, a depth-aware gather of the same
image: 12 fixed taps on a spiral (radius 4..20 px, no per-pixel noise: stable), a tap counts with weight `1 - |z - myZ| / tol` x
`1 / (1 + r / 8)` (tol = max(5 % of the depth, 15 units)); the weighted average is blended in by a confidence (share of valid weight,
full at half the taps valid), so with no neighbour at the surface's depth (a character against the far sky) nothing is applied and
there is no halo from the background's values. AO and the screen probe factor use the same helper (AO in .x / depth .y, probes
rgb / depth .a). Only the Gbuffer variants have it; no setting.

**Check** [C]: hero_closeup / hero_idle / pub_idle with `show_actors=1`, before (`out\water61024-132406`) vs after
(`-131809`): the hero is a little more shaded (hero-region luma 110.6 -> 109.3, 107.8 -> 107.4), no halo or outline at the silhouettes,
pub unchanged within the candle flicker; validation clean, no variant compile errors; `rvk_shadertool corpus corpus --gi / --gbuf /
--gbuf-motion` 0 failures; rvk_tests 131 ok.
Cost (quicksave `Risen_Save_0007`, detail 2x, GI + AO on, 1600x900, `-Perf`, two 5 s windows each): GPU 8.00 / 8.27 ms with it vs
7.66 / 7.88 ms without (~+0.35 ms); CPU-bound at ~10.5 ms either way.

**Open**: pixels with no neighbour at their depth (a character in front of distant terrain, alpha over the sky) stay uncorrected;
the 12 taps could drop to 8 if the 0.35 ms matters (it is probably the alpha-tested foliage that fails the match as well).

## 15. Colour bleeding: a filtered chroma ratio (2026-10-24)

([C] = measured / read in code.)

**Method** [C]: the screen probe stores (luminance ratio, chroma red, chroma blue) instead of a replicated luminance ratio
(`sp_trace.comp`). Chroma = (traced / traced luminance) / (DDGI / DDGI luminance) per channel, clamped to 0.6 .. 1.6, renormalised to
unit luminance (green follows from it) and blended to 1 by `gi.bleed` (0 = the old luminance-only behaviour exactly). Only where both
irradiances exceed 2e-3. `sp_resolve.comp` filters the chroma over the same 3 x 3 probes with a wider Gaussian (sigma two tiles; the
luminance keeps one tile) and accumulates it with a longer history (1 - 0.3 x (1 - 0.95) = 0.985 vs 0.95). The history needs no extra
channel: a resolved texel is `k x chroma` with unit-luminance chroma, so its luminance is `k` and colour / luminance the chroma. The
material shaders' clamp of the factor is 3.2 (luminance cap 2 x chroma up to 1.6; was 2). Bleed is applied at the probe, so the
history holds the blended values (no shrinking over time).

**Setting**: `gi.bleed` (Lighting, Advanced, 0..1, default 0.5, needs RayQuery); rvk.log `enh: gi: on (... bleed 0.50 ...)`.

**Checks** [C]: `rvk_tests` 131 / 131 (settings count 74), corpus `--gi` 2246 / `--gbuf` 2325 / `--gbuf-motion` 2325 ok, validation run
(4 spots, bleed 1) 0 messages. A/B bleed 0 vs 1 (`out\water61024-133702`): whole-frame luma delta within 1 (pub -0.9 = candle
flicker, unfrozen), mean abs RGB difference 0.2 (harbour) .. 2.2 (jungle, wind-animated foliage dominates the difference). Frozen-time
bursts of 11 frames (bleed 0 / 0.5 / 1, `-Burst 12 -Interval 1`): chromaticity std x1000 pub 0.47 / 0.51 / 0.53, monastery 0.12 /
0.12 / 0.13, harbour 0.58 for all: no measurable colour noise. The pub warms slightly with bleed (mean red 35.1 -> 37.1).

**Not done / open**: the effect is subtle at the rvkcompare spots (no strongly coloured surface beside a neutral one among them: a
dedicated spot is missing); the grain measurement at the player's quicksave (palms in the wind, the rtgi.md 12 method) and the cost
(`-Perf`) were not run: the resolve adds a handful of ALU ops and no fetches. The default 0.5 rests on "no noise, no artefacts",
not on a demonstrated improvement.


## 16. Multi-bounce leaks: a visibility-aware lookup at probe-ray hits (2026-10-24)

([C] = measured / read in code.)

**Change** [C]: `rvkGiLookupHit` (`shaders/include/rvk_gi.glsl`) = `rvkGiCascadeSample` for the finest cascade holding the hit (the
normal lookup's weights: trilinear x wrap-around backface x Chebyshev visibility from the depth moments, the normal bias along the
hit normal, no cascade blend), used by `gi_shade.glsl` for the DDGI probe rays' hits (second bounce) and the screen probes' hit
shading. The screen probes' ray ends (`sp_trace.comp`, no surface normal) keep `rvkGiLookupFast`. No setting.

**Is the leak visible?** [C] A/B of both lookups (`gi.debug=irradiance` + the final image, `out\water\20261024-134700` cheap vs
`-134954` visibility; spots pub_interior, monastery_hall, harbour_docks, jungle). Irradiance view mean abs difference (0..255): pub
1.9, monastery 1.0, jungle 0.7, harbour 0.2; final image 3.1 / 0.8 / 1.9 / 0.2. The pub gets a little more irradiance (luma 41.3 ->
42.2): the wall behind the bar no longer takes a darker second bounce from probes across the wall; the monastery changes at the
doorway / fireplace. No obvious light leak through a thin wall was visible with the cheap lookup in any of these spots: the change
is small and mostly a smoother, more local second bounce.

**Cost** [C]: quicksave of the harbour town (GI + screen probes high, detail 2x, 1600x900, `-Perf`, two runs per variant): GPU per
frame cheap 10.17 / 11.78 ms, visibility 10.81 / 9.67 ms: within the run-to-run noise (another game shares the GPU); the frame
stays CPU-bound at ~10.7 ms (interval p50), `gi` CPU recording unchanged (0.024 ms). No separate `-PerfFrame` pass time was taken.

**Verdict**: kept (negligible cost, more correct second bounce). Validation clean (A/B run with `-Validation`), `rvk_tests` 131 / 131,
corpus `--gi` / `--gbuf` / `--gbuf-motion` 0 failures.

**Open**: no scene with a clear thin-wall leak was found among the spots (a dedicated one: a lit room next to a dark one, would
show it better); the screen probes' ray ends still use the cheap lookup; `-PerfFrame` pass times for `gi` / `gi.screen`.

## 17. The engine's hemisphere light, read directly (2026-10-24)

([C] = measured / read in code, [I] = inferred.)

**RE** [C] (Ghidra dumps `B:\DevDrive\risen-ghidra\gi\hemi_dump.txt`, `sh_dump.txt`, `b5bb0_dump.txt`): `eCHemisphere_PS` (vftable 0x9a5200) keeps
its colours at GeneralAmbient +0x48, BackLight +0x60, GroundLight +0x78 (bCFloatColor: 3 floats), intensity +0x94, SunLight fill +0xa0,
IndoorAmbientColor +0xc8 (3 floats), a dirty flag at +0xd8 and the result of `UpdateSHHemisphere` (0x593eb0) at **+0xdc: a
`bTSphericalHarmonics3<bCVector4>`, 9 x vec4 (0x90 bytes), coefficient k at +0xdc + 16 k (rgb; .w unused)**. `GetSphericalHarmonics`
(0x593c90) re-runs the update when dirty and returns it. `eCHemisphere_PS::AddToLightList` (virtual, 0x593c20, exported) updates it
the same way and folds it into the light set's `eSShaderMaterialLightList` (FUN_18014b390): **7 registers at list +0xb8 in the
c15..c21 layout of section 1** (c15..c17 = (L1x, L1y, L1z, L0 - C7) per channel, c18..c20, c21.rgb = C8) and the indoor colour at list
+0x128 (3 floats). `FUN_1806b5bb0` (0x6b5bb0, unexported) then writes a draw's constants from that list scaled by its illumination
(`f` at illumination +8, static SH at +0x94 when the byte at +0x90 is set): regs = SH x f + static, `.w` of c15..c17 += (1 - f) x indoor.

**Code** [C]: `src/engine/hemisphere.{h,cpp}`: a post-hook of `AddToLightList` (symbol `hemisphereAddToLightList`, Vulkan mode, installed
with the scene hooks) copies the list's 7 registers, the indoor colour and the intensity under a mutex; `hemisphere::latest()`.
`Gi::pickLight` takes `sky_` / `indoor_` from it (the draw tallies stay as the fallback and for the log); `water.cpp` gives the
water RT reflections' hit lighting the same SH + indoor (it used the water draw's own constants). rvk.log:
`engine: hemisphere light N (object ...)` once per distinct object (always 1 so far), `enh: gi: ... sky source engine hemisphere` and
`enh: gi: hemisphere vs draws: max register difference ...` every 5 s.

**Confirmed in game** [C]: the hemisphere's 7 registers equal the most frequent draw set exactly (max register difference 0.0000 in
every 5 s window of a six-spot run, outdoors and in the pub / cave / monastery) and its indoor colour equals c14 (0.110, 0.110, 0.130
by day, 0.040, 0.040, 0.052 in the dungeon weather). There is one hemisphere object, weather driven: the sky is dim (L0 0.12-0.14) while the
Dungeon / interior weather state is blended in (pub, cave), 0.72-0.86 on a sunny beach. So **the engine's "sky" indoors is its fill light,
not a missing outdoor sky**: that is why the minimum ambient of section 13 stays. Test: with the floor at 0 (true sky in place) the
pub's left wall, net and pillar fall into black (dark share <12: 0.47 vs 0.39 with the floor, `out\water\20261024-142158` vs `-141714`) and
the cave drops from +1.2 to -3.9 luma against the engine.

**Effect** [C] (whole-image luma, enhanced minus engine; `out\water\20261024-130906` before, `-141714` now; the engine's own image moves
by +-2 between runs through weather / time): pub +0.8 (was -3.9, engine state differs), cave +1.2 (+1.3), monastery -0.6 (+0.9), jungle -0.9
(-0.8), beach -5.0 (-1.6; engine +2.1 in this run), harbour -0.4 (+0.3): unchanged within the noise, as expected from identical values.
What changes is robustness: the sky is exact from the first frame, follows the weather without the "covers 30 % of the ambient
draws" heuristic and survives frames with few outdoor draws. Validation (GI + water + RT reflections, six spots): no messages; rvk_tests 131 / 131.

**Not done / negative** [C/I]: the per-object `f` and the static SH are only visible inside `FUN_1806b5bb0` (unexported; its callers are
unnamed): exact `f` would need an RVA hook (no precedent in this repo, pinned to this Engine.dll build) and a per-draw channel into the
variant (the draw's constants are all the shader sees). The bound `f <= min_c L0(draw) / L0(sky)` is exact for draws without
static lights (the sky only) and too high for lit ones, which only shifts a small sky share into the kept remainder; the benefit did not
justify the hook. Open: a per-draw `f` through that hook, indoor zones as portal-room volumes.

## 18. Ambient floor tuned down (2026-10-24)

([C] = measured.) User feedback: the minimum-ambient floor of section 13 (share 0.85 of the engine's average ambient, capped at
L0 0.15) looked brighter than the game, indoors most. Measured with `water-compare.ps1 -EngineSetting 'water.enabled=true',
'gi.enabled=false' -Setting 'gi.enabled=true'` (8 spots, the engine pictures reused across the variants) and a script over the
side-by-sides: luma of shaded pixels (engine luma < 60) enhanced minus engine, and the share of pixels below luma 12 (a hole
count; engine in the last column).

| floor (share / cap) | pub shaded dL | pub dark | cave shaded dL | cave dark | lava dark | monastery dark | outdoor shaded dL (beach / jungle / harbour) |
|---|---|---|---|---|---|---|---|
| 0.85 / 0.15 (c9988dd) | +0.4 | 0.360 | +1.4 | 0.453 | 0.479 | 0.403 | -2.5 / -0.9 / -1.0 |
| 0.5 / 0.10 | -0.8 | 0.512 | -3.3 | 0.649 | 0.465 | 0.424 | -4.1 / -1.7 / -2.1 |
| 0.75 / 0.15 | +1.1 (0.35-0.44 between runs) | 0.35-0.44 | +0.9 | 0.482 | 0.481 | 0.408 | -3.6 / -1.5 / -2.1 |
| **0.6 / 0.15 (now)** | +1.2 | 0.360 | **+0.1** | **0.519** | 0.473 | 0.411 | -3.9 / -0.95 / -1.9 |
| engine | | 0.374 | | 0.519 | 0.407 | 0.376 | |

Findings [C]: (1) the floor barely touches outdoors (outdoor dark share equals the engine's at every share; the outdoor
shaded difference is the GI's own occlusion, -1 to -4); (2) a share of 0.5 / cap 0.10 opens black holes indoors (pub 0.51,
cave 0.65 vs 0.37 / 0.52): the pub needs a floor near 0.09 L0; (3) fading the floor out by the engine's L0 (tried: 0.12-0.30,
0.20-0.40, 0.40-0.70) darkens the cave to 0.64 like the low floor: the cave's engine ambient is bright (L0 above ~0.5), so L0
cannot tell the cave from sunny outdoors; the fade was dropped. The floor is added before the AO, so the engine-AO-darkened
corners scale it down (rvkMvAo). Result: share 0.6, cap 0.15 (`RVK_MV_INDOOR_FLOOR`): the cave equals the engine in shaded
pixels (+0.07, dark share 0.519 = 0.519), the pub 0.360 (engine 0.374), pub left wall / net / pillar visible, no black holes.
Validation clean, `rvk_tests` 131/131, corpus `--gi` / `--gbuf` / `--gbuf-motion` 0 failures. The run-to-run spread of the pub's
dark share is about +-0.04 (candles); the lava cave stays 0.07 darker in holes than the engine (0.473 vs 0.407, not from the floor:
the same at every share).

## 19. The world's lights, direct light in the probes, glowing lava (2026-10-24)

([C] = measured / read in code, [I] = inferred.)

**Why** [C]: the GI knew only the point lights that the objects drawn in a frame carried in their constants (`Gi::observe`, <= 4 per
draw, 32 kept). Where the engine's baked lighting is replaced (`gi.lightmaps=replace`), what the lightmaps carried (the direct
light of the static lamps on the walls, then bounced) was gone: lamps lit only what the engine lit per pixel, the rays saw their
bounce only on surfaces they happened to hit, and lava (its glow is a baked lightmap on a lit material, below) went dull.

**The engine's light registry** [C] (headless Ghidra, `B:\DevDrive\risen-ghidra\lights_dump.txt`, `lights2_dump.txt`): the
illumination admin (`eCIlluminationAdmin`, found through the `this` of `FindWightedStaticLights` 0x5765a0 / `RegisterDynamicLightPS`
0x577040: pass-through hooks, `engine/lights.cpp`) holds
* `+0x38` the dynamic lights (`eCDynamicLight_PS*`; data `+0x40`, count `+0x48`): only the lights registered at cache-in (a handful: the
  sun / moon classes, vtables 0x9a5200 / 0x9a3dc8), **not** every dynamic point light,
* `+0x68` an `eTSphereTree<eCStaticLight_PS*>`: root index `tree+0x20`, node array `tree+0x30`, 0x50-byte nodes (sphere x y z r at +0,
  light payload at +0x10, next sibling +0x28, first child +0x38, flags +0x48, bit 4 = leaf with a payload). It holds the static lights of
  the **cached-in world** (848 - 1370 in the town, 0 at the new-game beach where the objects carry theirs from earlier);
* `eCStaticLight_PS` fields: rgb `+0x30`, intensity `+0x40`, range `+0x44`, position `+0x6c` (`eCStaticPointLight_PS`, vftable 0x9a95c8)
  or `+0x58` (`eCStaticAmbientLight_PS`, 0x9a8250). The colour constant the shaders get is rgb x intensity x `DAT_1809f1730` (= 4.0)
  x 0.5: over 10,000 matches the drawn constants are 0.49 - 0.50 of rgb x intensity x 4 [C] (`kDrawShare`);
* a dynamic `eCPointLight_PS` (vftable 0x9a7440) hands its exact constants (flicker included) through `AddToLightList` 0x5976b0 into a
  scratch `eSShaderMaterialLightList` (count byte +0x34, entry i at i x 0x40: position +0x38, 1/R^2 +0x44, colour +0x58);
  none were registered in the tested places.
* The objects keep the lights found when their illumination was last computed (the draws' lists reach 130 - 160 m from the camera
  in the town): the tree is only what is loaded now. `lod.view` (cache-in spheres, lod.md 6) grows it.

**What is built** [C]: `src/engine/lights.{h,cpp}` (`collect`: the tree walk pruned by the node spheres, <= 60,000 nodes, SEH-guarded
reads, on the render thread; read-only: nothing the engine's draws or cubemap passes consume changes). `Gi::pickLight` merges
the registry's lights within 160 m (+ their range) of the camera with the drawn objects' lights that are none of them (within 8
units), ranks them by luminance x range^2 / (distance^2 + range^2) and keeps the best `gi.light_count` (default and cap 128;
`GiPassParams::lights`, `GI_MAX_LIGHTS`). Setting `gi.lights=nearby|world` (default world, Lighting, Advanced; nearby = the old
behaviour). rvk.log `enh: gi: world lights: N used of M static (K in the tree ...)`, `lights in use`, `the drawn objects' lights reach`.
* **Bounce**: the hit shading (`gi_shade.glsl`) samples the 128 lights as before (one, in proportion to its unshadowed light, with a
  shadow ray), so surfaces near far lamps are lit when the probe rays / screen probes hit them.
* **Direct light in the probes** (`gi.lights=world` and `gi.lightmaps=replace`; `p.flags.z` bit 0): `gi_trace.comp` spends one
  visibility ray per light and probe (light j by invocation j % 64: a 128-bit mask per probe, stored behind the rays), `gi_blend.comp`
  adds each visible light as a delta of pi x colour x falloff (the engine's `col x N.L x (1 - d^2/R^2)` in acc units) to the probe's SH.
  This stands in for the baked direct light: the lamps' light reaches walls the engine does not light per pixel. It is off in `keep` mode
  (the baked lighting and the static SH remainder carry it there: it would count twice). Near the camera the engine's own <= 3 per-pixel
  lights add the same light sharply on top of the probes' smooth part [I: slightly bright near lamps in replace mode; not visible in the
  tested spots].
* **Emissive**: `kRtUvEmissive` (`RVK_RT_UV_EMISSIVE`, record `uvSet` bit 0x1000) marks materials by name (lava / magma, not stones;
  `isEmitterName` in `enh/rt_material.cpp`): a ray that hits one returns pow(diffuse, 2.2) x `gi.emissive` (default 1, 0..4) as radiance.
  The engine has no emission term to read: the lava material (`Nat_Lava_01`) has no self-illumination role (`engine/materials` reads the
  role at +0x340 now: empty for `Nat_Lava_01`, a texture for chests), and the `XFX_PS_SELFILLUMINATION` macro is present on 35 % of the
  material pixel shaders (vegetation, ground: mostly a zero constant), so a macro test lit herbs and burnt ground [C: tried and removed].

**Results** [C] (water-compare runs `20261024-154655` / `-155050`, `gi.lightmaps=replace` on both sides; whole-image luma computed from
the side-by-sides: the table's `px` mask is not usable indoors):

| spot | nearby (old) -> world + direct | dark pixels (luma < 12) |
|---|---|---|
| monastery_hall | 37.0 -> 42.5 | 0.462 -> 0.327 (the far wall, the arch and the alcoves lit by the candles) |
| lava_cave | 7.6 -> 9.9 | 0.786 -> 0.714 (the lava floor and the pillars glow red / orange) |
| pub_interior | 21.0 -> 21.8 | 0.098 -> 0.092 |
| harbour_night | 26.3 -> 26.1 | 0.217 -> 0.219 (the tree held no lights near the camera yet) |
| lava_cave, `gi.emissive` 0 -> 1 | 10.1 -> 11.8 | 0.725 -> 0.674 (the lava floor around the pools turns orange) |

`gi.lights=world` without the direct term (keep mode) changes the whole-image luma by < 1.5 at the monastery (control run nearby vs
nearby: +1.4; the earlier table's -14 .. -20 were the water mask, not the picture). Validation clean (`-Validation`, no VUID lines).
Cost at the monastery (`RisenTest.exe`, vsync off, median GPU per frame while turning): nearby 2.10 ms, world + direct 2.19 ms,
world keep 2.08 ms, nearby keep 1.98 ms; CPU `gi @AfterOpaque` 0.05 -> 0.14 ms per frame.

**Frustum culling** [C]: the engine hands an object only the lights of the light set found at its last update, so the lights of what
is outside the view drop out of the drawn lists as the camera turns. `rvk_lightturn` (this repo's mod; `run.ps1 -Mode vulkan
-RvkLogLevel debug -Mods rvk_lightturn -Scenario rvk_lightturn -Setting 'gi.enabled=true'`, one full turn at the monastery,
`-Param place=x;y;z`) logs a line per frame: the drawn objects' light count changes 75 times and ranges 3 .. 15 during the turn, the
GI's world set stays at 129 in all 1938 frames of the sweep. The extended, range-aware, out-of-frustum set therefore exists on the RT
side only (a read of the registry, no frustum test at all): **the engine's own culling, per-draw light lists, constants and cubemap
shadow passes are not touched** (the two hooks call the original and remember `this`; `AddToLightList` is called on dynamic point
lights only while `gi.lights=world` and GI are on, into a scratch list). A/B against the previous commit (de6407d, built in a worktree) with GI,
water and shadows off (`rvk_camera` scenario, `-LogDraws 400`): the first 400 draws (shaders, targets, states, textures) are identical
line for line, and the frames' pass structures agree (`Main{DepthPrepass(391) ShadowMask(9) Solid(852) Refracted(6) Alpha(21) ...}` in both;
the cascade passes appear on the frames the stride of `debug.shadow_stride` updates them, in both builds) [C]. No cubemap shadow pass
occurs in that scene; no image comparison was made [open].

**Open**: the registry holds only what is cached in (no lights beyond about the cache-in radius, none at the new-game beach where the
objects' own lists are the only source); dynamic `eCPointLight_PS` lights are untested (none registered in the tested places);
emissive surfaces other than lava / magma (lamp glass, fire meshes) need a name list or a self-illumination evaluation; the emission
uses the diffuse colour, not the self-illumination texture; the probes' direct term and the engine's per-pixel lights overlap near lamps
in replace mode.

## 20. Steadier probes, a spatio-temporal resolve, directional correction (2026-10-29)

([C] = measured / read in code, [I] = inferred.)

**Why / what is not possible** [C]: AMD's FSR Ray Regeneration and Radiance Caching are DX12-only in FSR SDK 2.4 (no Vulkan DLL; the
older FidelityFX Denoiser covered shadows / reflections only; `third_party/amd_fidelityfx/VERSION.md`). They also target a noisy
per-pixel signal; our GI is a probe cache. The work stays in our own passes.

**Measurement** [C]: `tools/gi_noise.py <dir>` = per-pixel temporal std of luma over a burst of a still view (rvkcompare spots freeze
the game time), mean over pixels (`tstd`). Still views converge, so the number is small (baseline 0.057 of 255 over pub / monastery /
jungle / harbour); the diagnostic `-Environment 'RVK_GI_HISTORY=0'` (scale of the screen probes' history weight) shows the per-frame
quality of the sampling + spatial filter, which is what a moving camera sees after every disocclusion.

**Changes**
* *Steadier sampling* [C] (`gi_trace.comp`, `sp_trace.comp`): the screen probes' hemisphere directions are a rank-1 lattice shifted per
  tile (interleaved gradient noise: neighbouring probes unrelated) and per frame (R2 step); the point-light pick of a hit is
  stratified over the rays of a probe (golden-ratio sequence) instead of independent draws; a per-ray firefly cap at `10 x DDGI
  luminance + 0.3`. DDGI: adaptive history in `gi_blend.comp`: the base hysteresis rose 0.97 -> 0.98, the new rays' weight jumps to
  0.15 where the probe's average luminance changed by more than ~45-90 % (a lit lamp, the sun coming out), floor 1 / (count + 1).
* *Spatio-temporal resolve* [C] (`sp_resolve.comp`): per tap validated history (stored view depth vs the reprojected one, 3 %),
  per-pixel frame count (second image `sgi.stats`), weight of the new frame max(1 / (count + 1), 1 - history); a disoccluded
  pixel restarts instead of blending another surface; the spatial filter widens from 3 x 3 to 5 x 5 probes (sigma 1 -> 1.6 tiles) while
  the count is below 16; the probes' geometry (position + packed normal) is a tile image (`sgi.geometry`), the resolve no longer re-derives
  9 depth normals per pixel.
* *Directional correction* [C] (`gi.directional`, default 0.5): `sp_trace` also estimates the tangential gradient of the traced
  irradiance (cosine-weighted flow, 1 / cos kept >= 0.3) and subtracts the DDGI's own gradient (`spGradRegs`, scaled by the ratio);
  the resolve filters / accumulates it (`sgi.stats` rgb), the material variant adds it to the registers' L1 vector and moves the constant
  term so the irradiance at the geometric normal is unchanged (`rvkMvGi`). `FrameBlock::sgi.w` = the second image's slot.

**Results** [C] (spots pub_interior / monastery_hall / jungle / harbour_docks, `gi.screen` medium, 8 pictures 1 frame apart; the pub's
absolute luma differs between runs: eye adaptation, its rows are not comparable):

| tstd mean | history on | history off |
|---|---|---|
| before (HEAD) | 0.057 | 0.138 |
| steadier sampling + resolve, `gi.directional` 0 | 0.059 | 0.126 |
| + directional 1 | 0.061 | 0.147 |

monastery_hall, history off: 0.255 -> 0.149 (-42 %); jungle 0.103 -> 0.105, harbour 0.171 -> 0.172 (unchanged); jungle with the directional
term: 0.013 -> 0.054 (history on), 0.105 -> 0.144 (off). Validation clean (`-Validation`, sync layer not run), `rvk_tests`, corpus
`--gbuf / --gi / --gbuf-motion` 0 failures. Visually (same-build A/B, `gi.directional` 0 vs 1): leaf-scale shading differences in the
jungle canopy, a slightly darker / more contrasty shaded wall beside the monastery's candelabra [I: near a lamp the traced flow is
strongly one-sided; the engine's per-pixel lights already give that light direction]. Subtle in both: hence the default 0.5.

**Honest verdict** [I]: in still views the old pipeline was already steady (the history converges); the gains are in the first frames
after a disocclusion / camera cut and at the monastery's candle-lit interiors, not in the converged image. The directional correction
adds a little noise for a subtle gain; it is a setting, default 0.5.

**Open**: moving-camera noise needs a metric that survives motion (a reference render with the history converged vs a single frame of
the same pose after a cut); ring-2 spatial widening could also use the `variance` of the probes; the firefly cap near lamps may darken
legitimately bright near-field light (the DDGI is coarse there): raising `10 x` is the knob.

## 21. Deeper shadows than the engine: measured, foliage rays, shadow fill (2026-10-29)

([C] = measured, [I] = inferred.) User observation: with the ray-traced lighting the shadows are much deeper / darker.

**Measured** [C] (`tools/gi_shade_stats.py`; `water-compare.ps1 -EngineSetting 'water.enabled=true','gi.enabled=false' -Setting
'gi.enabled=true'`, engine pictures reused; luma of the shaded pixels = engine luma < 60, dark = share below luma 12, p25 of the whole
image; engine -> GI with solid foliage):

| spot | shaded luma dL | dark share | p25 |
|---|---|---|---|
| beach_sun | -6.7 | 0.012 -> 0.019 | 51.6 -> 43.1 |
| lake_jungle | -5.2 | 0.034 -> 0.172 | 25.9 -> 16.1 |
| shadow_inland_a | -5.4 | 0.048 -> 0.129 | 29.3 -> 18.4 |
| harbour_docks / jungle / swamp_camp | -2.6 / -2.3 / -3.2 | ~0 -> ~0 | -2.4 / -3.2 / -4.1 |
| crystal_cave | 0.0 | 0.361 -> 0.362 | 9.6 -> 9.6 |

So yes: the shade under trees, cliffs and in the lee of the beach is 5 - 40 % darker than the engine's, the caves are equal (the whole-
image luma stays within +-3 because the lit parts are unchanged). The engine's ambient is a flat sky SH that every shaded point
receives in full (plus its screen-space AO); the traced light is occluded by what is really there and bounces little (one bounce off
dark ground, no grass / leaf cards in the TLAS, [I] part of why the forest floor loses most). Physically defensible, but deeper than the
game's art direction and it crushes detail (lake_jungle's lower right).

**Changes** [C]
* `gi.cutouts` (Debug, default **tested**): the probe rays alpha-test foliage instead of treating each leaf card / frond as solid
  (dense canopies blocked the sky through their transparent texels). lake_jungle dark 0.172 -> 0.157, shadow_inland_a 0.129 -> 0.084.
  Cost (quicksave, 1600 x 900, `-PerfFrame` 24 frames): `gi.screen` 0.60 -> 0.98 ms, `gi` 0.44 -> 0.55 ms, frame GPU 2.64 -> 3.14 ms; fps
  unchanged (CPU-bound, 232).
* `gi.shadow_fill` (Lighting, Advanced, default **0.25**): the ambient never falls below this share of the engine's ambient
  (`rvkMvGi`: `want = max(floor, le x fill)`, before the AO, so contact shade still darkens it). Tested 0.3 / 0.5 with tested foliage:
  lake_jungle dark 0.157 -> 0.088 / 0.051 (engine 0.034), p25 17.4 -> 19.4 / 22.0 (engine 25.9); beach_sun shaded -7.1 -> -6.1 / -2.9;
  shadow_inland_a p25 21.6 -> 23.7 / 25.1. **Side effect**: the same floor lifts interiors whose engine ambient is bright: crystal_cave
  shaded +4.9 / +9.1 above the engine (dark 0.361 -> 0.181 / 0.128), because the material shader cannot tell cave from forest shade
  (the engine's ambient and its sky factor are alike there, section 13 / 18). Default 0.25 is the compromise; 0 = the deep traced shade.
  (The pub rows of that run are not comparable: its eye adaptation differs by 10 luma between runs.)

**Open (solved in section 24: the vertex AO; the default is now 0.5)**: telling indoor from outdoor shade (the sun cascades' coverage, the zone's indoor flag) would let the fill apply outdoors only;
grass / leaf cards in the TLAS and a second bounce would put real light back into the shade instead of an artificial floor.

**With the shipped defaults** [C] (`out\water\20261029-161846`, `-Validation` clean, no VUID / SYNC lines; shaded luma GI - engine, p25 GI / engine):
beach_sun -6.2 (44.4 / 51.6), lake_jungle -3.8 (18.8 / 25.9), shadow_inland_a -0.4 (23.1 / 29.3), jungle -1.6, swamp_camp -3.1, harbour_docks -2.6,
monastery_hall -0.4, pub_interior -1.5; crystal_cave +3.4 (dark share 0.215 against the engine's 0.361: the floor's side effect). Before
(solid foliage, no fill): beach -6.7, lake -5.2 (p25 16.1), shadow_inland_a -5.4 (p25 18.4), cave 0.0.


## 22. Leaf cards in the traced light: a negative result (2026-10-29)

([C] = measured.) The RT scene holds SpeedTree branches / fronds in their rest pose and **no leaf cards** unless a consumer asks for the
wind-animated trees (`RtScene::setAnimated`: the vertex-shader capture refits one BLAS per tree from the previous frame, rt-shadows.md 6).
`gi.foliage` (off | near 40 m | far 80 m; `Gi` is now a consumer next to the RT shadows; `setAnimated` keeps a range per consumer and uses
the largest) puts the leaves into the rays of the GI. Hypothesis: leaf cards occlude and bounce, so the forest shade is truer.

Result [C] (`out\water\20261029-162812` off / `-163020` near, validation clean / `-163236` far; shaded luma GI - engine, dark share):
beach_sun -5.8 / -5.9 / -4.0; jungle -1.7 / -1.6 / -1.3; lake_jungle -4.3 / -4.4 / -4.6 (dark 0.103 / 0.105 / 0.106); shadow_inland_a
-3.7 / -4.0 / -3.8; swamp_camp -3.4 / -3.5 / -3.5: no measurable change, and a side by side of lake_jungle with leaves off / far is indistinguishable
(the frond canopy and the bushes already carry the occlusion; the cut-outs now tested let the sky through either way). Cost (quicksave,
1600 x 900): GPU per frame 3.03 / 3.46 / 3.62 ms, `gi` + `gi.screen` 1.53 / 1.89 / 2.00 ms, CPU interval p50 4.34 / 4.50 / 4.66 ms,
fps 235.8 / 224.3 / 219.2 (CPU-bound: -5 / -7 %); 69 / 160 captured trees. So the default is **off**; the setting stays for scenes with
dense canopies (a later cheaper capture would make it worthwhile). Grass was not tried: its vertex shader class (Vegetation) writes new rows
every frame (volatile ranges, rt-shadows.md 5), and the leaves' result says foliage detail is not what makes the shade deep.

The deeper shade therefore comes from what is *missing as light* (the ground's weak single bounce, the sky term's occlusion by the
large geometry), not from missing occluders: section 21's fill is the right knob for now.


## 23. Shade deficit: diagnosis, the far-field fix (2026-10-29)

([C] = measured, [I] = inferred.) Problem: with `gi.enabled` the shade under trees / cliffs / beside walls outdoors is darker than the engine's
flat ambient (section 21); the fill is a floor, not light. Hypotheses tested here: a per-pixel bounce / AO pass would help (not built: see
"What the numbers say"), missing foliage light, an energy loss in the hit shading.

**Diagnostic** [C]: hidden `RVK_GI_DIAG=1` (process environment; `water-compare.ps1` passes it on). `sp_trace.comp` adds per probe the averages
over its rays into a host-visible counter buffer (fixed point, wrapping `uint`s read as deltas each frame, `Gi::logDiag`, rvk.log
`enh: gi diag [shaded|sun-lit] ...` every 5 s), in two classes: the probe's surface is *shaded* (N.L <= 0.05 or its sun shadow ray is blocked)
or *sun-lit*. Per class: the engine's ambient at the probe's normal (`rvkGiEvalRegs(sky, N)`, the hemisphere), the DDGI's, the traced
irradiance (acc units, the cosine-weighted ray average), and what the rays carry: far-field rays (no hit within 40 m), hit rays split
into sun / point / bounce (DDGI at the hit) / emission, albedo^2.2, back faces, near-hit shares, and "all rays as the engine's sky" (the
no-occluder reference: = the engine's ambient, a check of the units). `python -I tools/gi_diag.py <water-compare dir>` matches the 5 s windows
to the spots' capture times. Same `gi.shadow_fill=0`, spots of the water-compare set.

**Finding 1: the far field was wrong** [C]. A screen-probe ray that runs out (40 m) took the DDGI volume's irradiance **towards -dir** at its
end (`rvkGiEvalRegs(regs, -dir)`): the light of a surface facing us, i.e. for a ray into the open sky the dim ground light, and always a
cosine-blurred value instead of the radiance coming along the ray. Measured at `beach_sun` (probes on the open beach, sun-lit class):
91 % of the rays escape and carry 0.140 where the engine's sky on the same rays is 0.647; the traced irradiance is **21 %** of the engine's
ambient (0.151 vs 0.718). The fix: the radiance arriving along `dir` = the far probe's SH with the cosine convolution undone
(`rvkGiSkyRadiance(regs, dir)`, the same operation the engine's own sky gets as radiance): 0.574 vs 0.647 (89 %), traced **82 %**.

| screen-probe light, % of the engine's ambient (traced / engine) | before | after |
|---|---|---|
| beach_sun, sun-lit / shaded | 21 / 26 | 82 / 39 |
| lake_jungle, sun-lit / shaded | 28 / 18 | 64 / 31 |
| swamp_camp, sun-lit / shaded | 18 / 12 | 51 / 28 |
| jungle, sun-lit / shaded | 45 / 36 | 68 / 55 |
| harbour_docks, sun-lit / shaded | 45 / 18 | 63 / 27 |
| crystal_cave shaded (its engine ambient is a floor / indoor fill) | 4 | 15 |
| pub_interior / monastery_hall shaded (97 - 99 % of the rays hit walls) | 6 / 7 | 6 / 9 |

The whole-image luma hides most of this (sun-lit pixels are dominated by the sun term, the ambient only shows in shade and through the
`pow(acc, 0.45)` the engine applies); shaded luma at `gi.shadow_fill=0`, GI - engine (`tools/gi_shade_stats.py`; run-to-run spread of one spot
is +-1.5 (eye adaptation, waves; the pub's engine reference differs by ~9 luma and is not comparable)):

| spot | before: dL / dark / p25 | after: dL / dark / p25 | engine dark / p25 |
|---|---|---|---|
| beach_sun | -5.9 / 0.020 / 44.2 | -3.4 / 0.017 / 48.1 (other runs -1.2 .. -2.2) | 0.012 / 51.6 |
| lake_jungle | -5.0 / 0.165 / 16.8 | -2.5 / 0.094 / 21.5 | 0.034 / 25.9 |
| shadow_inland_a | -1.4 / 0.087 / 21.7 | -0.6 / 0.063 / 24.1 (other runs -2.3 .. -4.1) | 0.048 / 29.3 |
| jungle | -1.4 / 0.000 / 28.5 | -1.2 / 0.000 / 28.8 | 0 / 30.6 |
| swamp_camp | -3.1 / 0.000 / 30.3 | -1.7 / 0.000 / 31.8 | 0 / 34.1 |
| harbour_docks | -1.8 / 0.001 / 32.2 | -1.5 / 0.001 / 32.4 | 0 / 33.8 |
| crystal_cave | 0.0 / 0.360 / 9.8 | +0.1 / 0.358 / 9.8 | 0.361 / 9.6 |
| monastery_hall | -0.5 / 0.215 / 15.0 | -0.4 / 0.214 / 15.1 | 0.167 / 18.7 |

With the default fill 0.25 (`out\water\20261029-161846` before, `-173249` after): beach -6.2 -> -3.4, lake -3.8 -> -2.8 (p25 18.8 -> 21.6, dark
0.103 -> 0.081), swamp -3.1 -> -2.0, harbour -2.6 -> -1.7, jungle -1.6 -> -1.2, shadow_inland_a -0.4 -> +1.2, monastery -0.4 -> +0.2; crystal_cave
+3.4 -> +3.6 (the fill's side effect, unchanged). Caves / interiors are not brighter than before (the fix only changes rays that escape; the
pub and monastery shade has 1 - 2 % escaping rays).

**Finding 2: back faces** [C]: 5 - 10 % of the screen-probe rays in shade (beach 5 %, lake 9 %, swamp 5 - 7 %) hit a back face and returned black (the
DDGI probes' "the ray started inside geometry" test, meant for probes in the air). A screen probe starts on a visible surface, so
`gGiTwoSided` (set by `sp_trace.comp`) shades them like any two-sided surface (the hit surface normals are oriented against the ray already).
Effect small (shaded luma ~+0.5, within the noise); principled, kept. The DDGI probes keep the inside test.

**What the numbers say about the rest** [C / I]: after the fix the remaining difference is the sky seen *through* the occluders. Lake_jungle's
shaded probes: 34 % of the rays escape (far field 0.194 vs the engine's sky on them 0.249: 78 %), 57 % hit something (<2 m 18 %, <10 m 37 %);
the hits carry 0.035 in total (mean radiance 0.06 per hit ray: albedo^2.2 0.05 x E ~1.2), where the engine's flat ambient gives those
directions the sky's 0.73. The traced irradiance of the shade is **31 %** of the engine's, which the `pow(acc, 0.45)` shows as ~0.6 x the
brightness: the engine lights a shaded surface as if it saw the whole sky; no ray-traced estimate can supply light that is not there
(albedos of Risen's ground / bark / leaves are 0.04 - 0.07 linear: a sunlit neighbour reflects 0.2 - 0.3, the sky's 0.73). Tested and **rejected**
(each measured with the diag and the picture stats, far-field fix on, fill 0):
* *Foliage transmission* (a leaf card seen from below lit by the sun and sky on its far side, `transmit` 0.5 x the opposite side's light, a shadow
  ray): foliage is 8 - 13 % of the shaded rays at jungle / lake and carries 0.002 - 0.007 of the 0.13 - 0.23 traced: lake dL -2.7 vs -2.4 (no change).
  Leaf cards in the RT scene (section 22) change as little.
* *Hit albedo x2* (a stand-in for the low-mip Jensen loss, `pow(mean)` vs `mean(pow)` ~ +20 % at most): lake shaded 32 -> 36 % of the engine's, luma
  unchanged (-2.4).
* *Near hits blended to the engine's sky* (hits < 1.5 m fade to the unoccluded ambient: contact shade is the engine's SSAO's job): beach -2.0, lake
  -2.6, jungle -0.9: no change (the loss is large-scale occlusion, not contact).
* *A per-pixel short-range bounce / AO pass*: not built. `gi.screen=high` already gives 16 rays per 8 x 8 tile; the diag shows that where the light
  is lost is in what the rays hit (dark, shaded hits) and in the far field (now fixed), not in the ray density or placement.
* far field towards +dir as *irradiance* (without the deconvolution): 68 % of the engine's sky on the beach rays (vs 89 % as radiance).

**Verdict** [C / I]: the GI now supplies what it was losing by a bug (ambient on open ground 21 % -> 82 %; shaded luma of the open spots +2 .. +3;
p25 / dark share of lake_jungle and beach_sun half-way to the engine's). The rest of the engine-vs-GI difference is physical occlusion of an
art-directed flat ambient, and not recoverable by the GI itself. What would be calibrated: (a) `gi.shadow_fill` as a floor, which needs an indoor /
outdoor gate to keep caves untouched (separate work); (b) a signal the probes have for free: the share of rays that escape (shaded: lake 34 %,
swamp 44 %, jungle 50 %, harbour 46 %, beach 38 % vs crystal_cave 18 %, pub 1 %, monastery 2 %) separates canopy shade (sky visible
through gaps) from enclosed spaces better than the engine's ambient does; a lift of the traced light towards the engine's weighted by it is the
candidate for a gain [I, untested].

**Cost and noise** [C]: `gi.screen` at AfterDepthPrepass, lake_jungle 1920 x 1080 `-PerfFrame 4300` (24 frames): legacy far field 1.124 / 1.125 ms vs
fixed 1.156 / 1.105 ms (pairs of runs); `gi` at AfterOpaque 0.634 / 0.611 vs 0.591 / 0.627 ms: no measurable cost. Noise (`tools/gi_noise.py`, pub / monastery /
jungle / harbour, 8 pictures 1 frame apart): history on 0.064 (section 20: 0.057 - 0.061); history off (`RVK_GI_HISTORY=0`) 0.185 against 0.126 - 0.147
before (jungle 0.357 against 0.105 - 0.144): radiance from the far field has more contrast than the blurred irradiance had, so the unfiltered
per-frame sampling is noisier; with the temporal history on the converged picture is as steady as before. Validation (`-Validation`, nine
spots): no VUID / SYNC lines. `rvk_tests` 192 / 192; corpus `--gi` 2246 PS ok, `--gbuf` / `--gbuf-motion` 0 failures.


## 24. Indoor / outdoor signal for the shadow fill: the vertex AO (2026-10-29)

([C] = measured in the game, [I] = inferred.) Problem: `gi.shadow_fill` (section 21) lifted interiors whose engine ambient is bright (crystal_cave
shaded +3.4 .. +9 above the engine's, dark share 0.361 -> 0.215): the material shader cannot tell cave from forest shade.

**What the engine knows, and what does not work** [C]
* The weather is not an indoor signal: the pub, the monastery and the crystal cave run in a Sunny weather zone (rvkcompare's calibrated
  weights: pub Sunny_Half_02 0.87, cave Sunny_Full 0.67, monastery Sunny_Full); only the lava cave is `Dungeon_Blue6_Big` (sky L0 0.046, indoor
  0.30). `engine::weatherStates()` therefore only flags dungeon zones; sky L0 / indoor colour are weather values (0.33 in the pub, 0.68 in the
  cave, 0.14 in rain), not a class.
* The per-draw outdoor factor `f` (portal-room openings, section 1 / 17) is not visible to the shader except through the registers, and the
  cave is not a portal room: of the crystal cave's draws 71 sit at f(L0) = f(L1) = 1.00 with the full sunny sky (0.67), 8 at 0.8, 4 at ~0.16;
  the monastery hall has 12 of 37 at 0.13 (portal-room objects). Exact `f` would need the `FUN_1806b5bb0` RVA hook (section 17): not done.
* **The signal is in the shader itself** [C]: `ge_default_phong.fx` line 217, `colAmbient = lerp(g_IndoorAmbientColor, colAmbient,
  PassData.m_fVertexAmbientOcclusion)`: the ambient the engine really shows is `lerp(c14, SH(N), AO_v)`, and `AO_v` is the vertex colour alpha
  (TEXCOORD4.w, `vNormalAndAO`), baked by the level designers. `gi.debug=vertex_ao` shows it (white = 1): level meshes of caves, the pub
  and the monastery are black / dark grey (AO_v 0 .. 0.5, smooth gradients on the walls, brighter near windows), the beach sand is 1, rocks and
  shaded terrain mid grey, vegetation 1; dynamic objects (furniture, barrels, crystals, candelabras) are 1 (they are lit by the SH x f path).

**Change** [C] (`rvkMvGi`, `rvk_mvVao` set by the prologue from `vertexNormal.w`): the fill is a share of the ambient *shown at this pixel*:
`shown = mix(c14, le, AO_v)` (c14 before the GI override; without `RVK_MV_HAS_IND` or TEXCOORD4: `le`), `want = max(min(le, 0.15) * 0.6, shown * fill)`.
So caves / interiors (AO_v ~ 0) keep their old dim floor (the engine shows its indoor colour 0.04 .. 0.12 there), open terrain gets the fill, and
doorways / cave mouths are continuous because the baked vertex data is (no per-frame state, nothing to flicker). Objects with AO_v = 1 in a
cave still get `le * fill` (as the engine lights them with the sky SH). The default became 0.5 (0.25 was the compromise for the side effect).

**Results** [C] (`out\water\20261029-1704xx .. 1724xx`, engine pictures `engmerge`; shaded luma GI - engine, dark share, p25; fill 0 / 0.25 / 0.4 / 0.5 / 0.7):

| spot | dSh | dark | p25 (engine) |
|---|---|---|---|
| crystal_cave | -0.0 / -0.0 / 0.0 / -0.1 / 0.1 (old build 0.25: +3.4) | 0.356 / 0.361 / 0.360 / 0.361 / 0.355 (engine 0.361; old 0.215) | 9.9 / 9.8 / 9.9 / 9.8 / 10.0 (9.6) |
| pub_interior | 3.8 / 3.7 / 3.6 / 3.3 / 2.9 (eye adaptation, same at fill 0) | 0.075 / 0.073 / 0.076 / 0.081 / 0.077 (0.102) | 18.1 / 18.1 / 18.1 / 17.9 / 17.9 (14.8) |
| monastery_hall | -0.8 / -0.1 / -0.6 / -0.6 / -0.3 | 0.218 / 0.213 / 0.205 / 0.197 / 0.182 (0.167) | 14.8 / 15.2 / 15.9 / 16.4 / 17.5 (18.7) |
| lava_cave | engine run: -0.8 at the default | 0.274 (engine 0.211; 0.269 at fill 0, 0.271 at 0.5: lava flicker, not the fill) | 11.5 (12.8) |
| lake_jungle | -4.8 / -4.5 / -3.5 / -2.5 / -1.1 | 0.167 / 0.108 / 0.076 / 0.063 / 0.044 (0.034) | 16.7 / 18.5 / 20.6 / 21.8 / 24.2 (25.9) |
| beach_sun | -6.1 / -5.8 / -4.5 / -4.4 / -2.4 | 0.021 / 0.022 / 0.019 / 0.018 / 0.013 (0.012) | 44.3 / 44.5 / 46.1 / 46.6 / 48.6 (51.6) |
| shadow_inland_a | -2.6 / -3.6 / -2.4 / -1.6 / -0.8 (its whole-image luma drifts 64 .. 83) | 0.082 / 0.088 / 0.063 / 0.056 / 0.043 (0.048) | 21.8 / 21.0 / 24.2 / 25.8 / 26.8 (29.3) |
| jungle | -0.9 / -1.4 / -0.8 / -0.8 / +0.3 | 0 | 28.6 / 28.6 / 29.1 / 29.3 / 30.5 (30.6) |

Interiors are independent of the fill (crystal cave, monastery, pub identical within the run noise at every value), outdoors the
default 0.5 beats the old default 0.25 / the old 0.3 rows (lake_jungle p25 21.8 against 18.8, dark 0.063 against 0.103; shadow_inland_a p25 27.3).
Final run with the shipped default and `-Validation` (`-172125`): beach -4.5, crystal_cave -0.1 (dark 0.364), harbour_docks -1.3, jungle -1.3,
lake_jungle -2.7, monastery -0.6, shadow_inland_a -0.4, swamp_camp -2.0; no VUID / SYNC line. (Its pub row, dark 0.209, is the engine
reference being from another session: eye adaptation / camera, the side by side looks the same; same-session fill runs above are flat.)
`rvk_tests` 192 / 192, corpus `--gbuf / --gi / --gbuf-motion` 0 failures.

**Open / limits** [I]: dynamic objects in caves (AO_v 1) get the full-sky fill; outdoor pixels under a canopy only get a fill as large as the
baked AO lets them (terrain under trees is mid grey, so there the fill is lower than 0.5 of the sky: the reason 0.5 is needed where 0.25 of the sky
was); a doorway walk (rvk_rtwalk) was not run: the signal is static vertex data, and the monastery debug view shows the smooth gradient at windows.

## 25. Combined verification of 23 + 24 (2026-10-29)

([C] = measured; merged build b1a708c, `-Validation` clean, rvk_tests 192/192, corpus `--gbuf / --gi / --gbuf-motion` 0 failures.)
Runs `out\water\20261029-175925` (shipped defaults, `gi.shadow_fill` 0.5), `-180220` (0.25), `-180511` (0). Shaded luma GI - engine / dark
share / p25 (engine) at the defaults: beach_sun -3.1 / 0.018 / 48.7 (51.6), lake_jungle -2.1 / 0.055 / 23.6 (25.9; dark 0.034), shadow_inland_a
-0.1 / 0.033 / 26.8 (29.3), jungle -0.8, swamp_camp -1.5, harbour_docks -1.2; crystal_cave +0.2 / 0.359 (0.361), monastery_hall -0.4 / 0.197
(0.167); the pub (eye adaptation moves it by ~10 luma between runs) -2.8. Before 23 + 24 (section 21): lake -3.8, shadow_inland_a -0.4 at fill
0.25 but cave +3.4. The fill now matters less (lake dark share 0.093 at fill 0, 0.055 at 0.5) because the far field supplies the open sky;
0.5 stays (interiors are unaffected, section 24).

Noise [C] (`tools/gi_noise.py`, 4 spots): history on 0.064 (before section 23: 0.057 - 0.061), history off 0.225 (before: 0.126 - 0.147): the
sky-contrasty far field is noisier per frame; the walking capture (`out\gi\20261029-181400-merged-motion`) shows no grain / ghosting. If
disocclusion grain is reported, the first knob is a wider spatial filter for fresh pixels (`sp_resolve.comp` ring) or a lerp of the far
field towards its irradiance form.


## 26. Screen probes with lights in the probes (2026-11-04)

With `gi.lights=world` + `gi.lightmaps=replace` the DDGI value holds the point lights' direct light; the screen probes' traced side did not, so the ratio stripped it (monastery screen bias -77 %, MAE 0.405). `sp_trace.comp` now adds one stratified, shadowed light sample at the probe's own surface per ray (`flags.z` bit 0). Monastery: bias -19 %, MAE 0.190, lit-image error 48 -> 33 %; the other seven spots unchanged within noise. Measurements, the corrected reference definition and the rejected experiments (longer screen reach, sea proxy, no-sky fallback, `gi.screen=high`): path-tracing.md 10. Developer mask `RVK_GI_EXP` (`-Environment`).

## 27. The sky of escaping rays: the sky cube evaluated, not used (2026-11-04)

Letting the screen probes' escaping rays read the engine's sky cube (LDR display-space, no fixed relation to the hemisphere ambient: cube^2.2 / SH sky 0.2 - 2.4 across spots, structure spread 1.5 - 2, sun disc inside it) was measured and rejected; replacing the far-probe field by the hemisphere SH (`RVK_GI_EXP=64`) is worse everywhere outdoors (beach -36 %, lake +18 %, shadow_inland +24 % screen bias). Tables and reasoning: path-tracing.md 11. Shipped state unchanged; new hidden diagnostics (`sky cube:` terms of `enh: gi diag`, `tools/gi_sky_diag.py`).

## 28. Lighting verification round (2026-11-05): what the clustered table's lamp shadows do and do not reach

Verification of gpu-scene.md 9.10 in an own test copy (`B:\DevDrive\rvk-work\copies\risen-test-vk-lightv`, mutex `rvk-lightverify`). **Test-baseline gotcha**: `bin/rvk/settings.toml` of a run holds `lighting.clustered=false, lighting.full_lit=false`; a `water-compare` A/B of the lamp shadows therefore compared nothing (identical arms, mean |d| 0.9) until both arms got `-Setting 'lighting.clustered=true','lighting.full_lit=true'` explicitly (engine arm `lighting.light_shadows=off`). Findings:
* **Lamp shadows work where the light is a table light**: with `rvk_pointshadow cast=false` + `lighting.debug=shadows` the hero's shadow and the palm leaves' cut-out shapes show (quality medium); Vulkan and D3D12 give the same debug picture at pub_interior (pixel-identical shapes).
* **Bug (fixed, shader `rvkMvCluster`)**: an engine register light keeps its slot and the table twin is excluded (9.10 finding 3), and the shadow factor was applied only to table lights that fill free slots. In the lit pub / monastery the engine's three lights fill every slot (`lighting.debug=slots`: dim blue = no slot filled by the table), so the main lamp light was never shadowed (`debug=shadows`: the lit wall and furniture "untested", dark). Fix: the table twin of a kept engine light (not the shadow-channel ones) hands over its `shadow id`; the slot's colour is scaled by the same ray-traced visibility.
* **Unverified at the rvkcompare spots**: after the fix the pub's wall is still "untested" in `debug=shadows`; at the teleported spots the registry holds only a few lights (clusters view: 1 - 3 lights per cluster at the pub, "a light the registry does not hold at a teleport spot", gpu-scene.md 9.10 gates), so the engine lights have no table twin there. Judge engine-light shadows in a walked-in session (savegame), not at a teleport spot. `rvk_lightturn` at the monastery did not reach the monastery in the first 2,300 frames of this run (outdoor frames in the screenshots).
* Spot numbers (Vulkan, engine arm `light_shadows=off`, test `nearby`, mean |d| / luma): harbour_night 1.0 / -1.1 %, monastery_hall 1.2 - 2.0 / -0.7 %, pub_interior 0.4 - 0.9 / -1.1 %: lamp shadows are visually subtle at the spots (noise floor of the spots ~1).
* Not done in this round: `many` mode image evidence + cost, torch / spell temporal stability, physical-style recheck, D3D12 testdemo gate.

### 28.1 Continuation (2026-11-05): evidence per item

* **Debug view `lighting.debug=shadows` extended**: green = an engine light the table does not know, yellow = known twin without a shadow id (beyond the nearest 8 / 31), purple = engine shadow-channel light, dark blue = no dynamic lamp. At pub_interior the lit wall is plain black (= no kept engine light, no table pick: it is lit by lightmaps), the rest white (tested, lit); monastery_hall: the far room's lights are yellow (no id: outside the nearest-8 reach), everything near white. So the engine-light twin path has nothing to shade at the rvkcompare spots; a visible difference of the fix was not obtained.
* **Lamp shadows at the pub, off vs nearby** (crop of the hero at the table candle, 4x): the hero's face / shirt and the table are a little darker on the lamp-turned-away side with shadows on; no distinct shadow shape (e.g. his shadow on the panelled wall) is visible in either picture: the effect is subtle at these spots.
* **many (31) vs off**, Vulkan: luma harbour_night +3.3 %, monastery +1.7 %, pub +1.3 % (mean |d| 1.7 / 2.2 / 0.8; control noise ~1, +-1.9 % luma): the sign is positive (brighter), which shadows cannot cause alone; judged noise (NPC / flicker) but systematic: open.
* **Cost** (`-PerfFrame 4500`, 24 frames, monastery_hall, RisenTest.exe, 1600x900): pass `light.shadow` Vulkan nearby 0.07 - 0.08 ms, many 0.033 ms; D3D12 nearby 0.038, many 0.077 ms. Total GPU per frame varies 1.2 - 2.1 ms between runs independent of the setting (the hold state), so only the pass numbers are usable.
* **Physical style A/B** (both backends, started with each style; original vs physical): luma pub -10.6 % (D3D12 -8.6 %), harbour_night -4.4 % (-4.8), monastery -0.9 % (-2.0); saturation pub 0.555 -> 0.512, monastery 0.703 -> 0.676, harbour 0.309 -> 0.316; mean |d| pub 4.3 / monastery 8.7 / harbour 3.0. Look: the warm floor pool around the table candle largely disappears (steeper far falloff), the pub reads darker, the monastery banners / stone slightly less saturated. Vulkan and D3D12 agree within 1 - 2 %. It is not "identical vividness": physical is an opt-in look change. Run-time switch (`set lighting.style physical` in an original-started session): the picture equals the physical-from-start picture (luma 40.8 vs 39.5, mean |d| 2.1 vs original 3.8).
* **Torch**: standing at the harbour torch wall (8 frames x 3 apart): stable, flame flicker only; no popping seen. Spells (rvk_spells at 100 - 150 frame spacing): fireball / frost orbs and the impact are drawn, lamp shadows on, no artefact seen; spacing too wide to judge latency.
* Gates: `rvk_tests` 229 / 0, `rvk_rhitest` PASS, `dxil-check embedded` 61 / 61, `rvk_shadertool corpus corpus --cluster` 2483 shaders, `dxil-check corpus corpus --cluster` 2483 shaders OK, `rvk_d3d9test` PASS both backends, testdemo 7 / 7 on Vulkan and D3D12 (`-Validation`, `RVK_NO_GBV=1`).

## 29. The DDGI update runs this frame, before the solid pass (2026-11-30, latency item 9)

[C] The probe trace + blend (`gi` pass) moved from AfterOpaque to **AfterDepthPrepass** (order 8, after `rt.scene` -100 = this frame's TLAS, characters
and tree wind of rt-shadows.md 16; before `gi.screen` 10, which therefore traces with this frame's light and volume header, no longer `lastHeader_` of the
previous frame). `Device::setGiHeader` invalidates the FrameBlock, so the frame's solid draws read this frame's volume. A second registration at
AfterOpaque is the fallback for frames without a z pre-pass (one update per memory epoch, `updatedEpoch_`). The RT scene already builds at
AfterDepthPrepass for every holder (GI only included); the AfterOpaque consumers (water RT, material RT, lamp shadows) are unchanged. The multi-bounce
recurrence (probes read the previous blend's SH at the hit) and the hysteresis (0.98 / 0.95) are unchanged. The probe buffers' end barrier is still the
update's own; nothing earlier in the frame reads them any more than before (the old solid pass read them after the previous frame's update).

Light inputs at the new point (RE: both `AddToLightList` virtuals run once per frame from `eCLightSet::UpdateIllumination`, update phase, before DoRender):
* sky SH + indoor: the hemisphere post-hook = this frame's. Proven: `hemisphere's light had changed since the update in 0 frames`.
* sun direction: `-engine::shadowmaps::trueSunVector` (the light's own, exact; as the RT shadows); dot with the draws' c24 of the last frame 1.0000.
* world lights: `engine::lights::collect` (registry, this frame).
* **still last frame's**: the sun *colour* (tallied from the solid draws' c22; the light object's `AddToLightList` 0x591d90 writes list +0x04, a hook like the
  hemisphere's would make it this frame's: colour moves with the time of day only) and the drawn objects' point lights that are no registry light
  (fallback list, `lights_`).

Proof counters (`enh: gi: update order` every 5 s): the first solid draw of a frame finds the volume updated this frame (`consumedSame_` vs stale),
`gi.screen` same-frame count, and `RVK_GI_LATE=1` restores the old order for A/B. GPU-validated Full run: 0 VUID, 244-323 of 244-323 frames same-frame.

### 29.1 The scene light of this frame, one source (lat/7, 2026-11-30)

`engine/scene_light.*` (Vulkan mode, installed beside the hemisphere hook): a post-hook of `eCDirectionalLight_PS::AddToLightList` (0x591d90, decorated `?AddToLightList@eCDirectionalLight_PS@@MEAAXAEAUeSShaderMaterialLightList@@@Z`: **MEAAX, not UEAAX**) reads the sun the light set was just filled with: list +0x04 = colour x intensity (c22), +0x14 = specular x intensity (c23), +0x24 = -direction (c24); the list is zeroed right before the lights run (`eCLightSet::UpdateIllumination` 0x579c70), so the post-hook sees exactly this light. It runs per light set in the update phase, before DoRender [C: the hook values equal the lit draws' c22 / c24 of the same frame to 0.00000 over 10^5 draws per 5 s]. Freshness: `frameSeq` advances at the first main view of a frame (`scene_hooks`), the hook stamps `frameSeq + 1`; a stamp >= the current sequence = "a light set carried the sun in this frame's update" (about 93-99 % of frames outdoors; a frame without it = no sun in range / loading: consumers keep their draw-constant fallback). Fog: the main camera's `eCGfxFog` object (db +0x14c8, or `ms_pMasterFog`; the weather admin writes it in the update phase) is read when the first main view of the frame begins (eSGfxFogData +0x18 enable, +0x1c ARGB, +0x28 start, +0x2c end, +0x30 density) and converted with SetFog's formula to c3 / c4 (`fog(Fog&)`; equals the draws' c3 / c4 exactly). Indoor colour and sky SH: the hemisphere hook (17). `RVK_SCENE_LIGHT_OLD=1` = consumers use the old draw-constant sources (A/B).
* GI: the sun colour and direction (normalised c24) come from the hook (the c22 tally is the fallback; `trueSunVector` the second fallback); direction check vs the draws' c24: max diff 0.00000.
* Water RT reflections (`WaterRt::record`, AfterRefractionCopy): sun, fog from the hook, sky SH + indoor from the hemisphere hook, at the pass (the water draw's `setLight` runs after the pass: it is only the fallback and the comparison). Material RT (`MaterialRt`): sun + fog from the hook, the lit draws' constants the fallback.
* Log lines every 5 s (`enh: gi: sun ...`, `enh: water.rt: light ...`, `enh: materials.rt: light ...`): "light from this frame's update: sun N frames, fallback M; fog ...; hook vs draw constants over D draws: ... (max abs diff)".
* Not changed: the drawn objects' fallback point lights (`lights_`, the registry walk is this frame's); the water bodies' planes / boxes (`WaterRt::seeBody`) come from earlier water draws and stay up to 120 frames (geometry persistence: the sea grid and ponds do not move; no this-frame source exists before the water draw).
