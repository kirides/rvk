# What was taken from GD3D11 in December 2026

A review of the recent Vulkan / D3D12 work in GD3D11 gave a ranked list; this is the record of what was built from it, what was measured and what was dropped.
GPU: RX 7900 XTX unless noted. Timings: `scripts/perf-ab.ps1`, player defaults, 1600x900, Full, frozen scenes.

## Correctness and compatibility

| what | where | how to test |
|---|---|---|
| Vertex positions are `Invariant` in SPIR-V (passes that test depth EQUAL compile the same position in different shaders) | `shader/dxc.cpp` `markPositionInvariant` | `rvk_d3d9test`, spirv-val |
| The exposure meter and the bloom input ignore NaN / Inf pixels (one bad pixel turned the whole picture black for seconds) | `post_lum_tile.comp`, `post_bright.comp` | |
| The dynamic-indexing features the shaders use are requested, not assumed | `vk/context.cpp` | validation |
| D3D12 is refused at the start when no swapchain can be made (DXVK's `dxgi.dll` without VKD3D-Proton), with the loaded DLL paths in rvk.log; a device that can not be created shows a message instead of ending silently | `d3d12_device.cpp` `canPresent`, `hal/vulkan/instance.cpp` `showStartError` | |
| `vulkan.serialize_submits` (off): a frame is submitted once the GPU finished the previous one, for drivers that hang otherwise | `Device::submitFrame` | setting, both backends |
| `vulkan.robust_access` (off, restart): out-of-bounds shader reads are defined | `vk/context.cpp` | setting |
| `RVK_VK_OFF=name,...` / `all`: optional Vulkan features count as missing, so the fallbacks can be tested on any GPU | `vk/feature_off.*` | environment |

Found with `RVK_VK_OFF=all`: `pipelines.keys` written with dynamic vertex input / EDS3 was replayed without them and built pipelines without vertex attributes; every
feature set has its own file now. D3D12 game runs with GPU-based validation take 10 - 20 s per new pipeline (instrumented at the first bind): use `RVK_NO_GBV=1` there.

## Picture

* **Water SSR in clip space** (`water.frag` `traceSSR`): the ray is projected as a line in clip space instead of re-projecting world points.
* **Mirror on calm water** (`water.mirror`, on; only with screen-space reflections and `rt.reflections=off`): `enh/water_mirror.*`, `water_mirror.comp`. The nearest body of
  water the camera is above gets a half-size image of the scene mirrored at its fitted plane (project every source pixel, keep the nearest, fill holes); `water.frag` looks
  it up like the RT image and traces only where it is empty. Off = no pipeline, no image.
* **Lamps at reflection hits** (`enh/hit_lights.*`, `rvk_hit_lights.hlsli`): what a ray hits outside the screen is lit by the 64 most important lamps near the camera (one
  list per frame, shared by the water and material passes), with at most four shadow rays per hit. `rt.reflection_tweaks` bit 256 = without.
* **Reflection history at half size** (`material_rt_filter.comp`): at an odd viewport size the history lookup drifted by up to half a texel per frame.

## Memory and cost

* **RT sun shadows: tile skip.** `rt_shadow_trace` writes an 8x8-tile mask; the filters copy tiles that are fully lit or fully dark. `RVK_RTS_TILES=0` = filter everything.
* **Upload rings are given back** after a burst (both backends): chunks unused for 10 s are freed, one spare stays.
* **D3D12 memory allocator** (D3D12MA): buffers and sampled textures share 16 MiB heaps; targets, depth and storage images stay committed. `RVK_D3D12_SUBALLOC=0` = committed.
* **Lit material shaders without their debug views** (`rvk_material_variant.hlsli`): the views of `lighting.debug` and the physical style are compiled in only when selected
  (`lighting.debug` therefore needs a restart now). RGA gfx1035, 17 lit requests: code 12560 -> 10698 B (-15 %), waves 5.12 -> 5.29. Tried and dropped: a late texture fetch
  (more registers, mean 113), packing the baked light (no gain).

### Timings

RX 7900 XTX, GPU frame in ms, A = without, B = with; +- is the spread between windows. No item shows a frame-time gain or loss outside the noise.

| item | scene | A | B | |
|---|---|---|---|---|
| water.mirror (RT reflections off) | harbour_docks | 1.713 +- 0.075 | 1.635 +- 0.005 | the pass itself 0.026 |
| | lake_jungle | 3.274 +- 0.057 | 3.331 +- 0.092 | |
| lamps at reflection hits | harbour_night | 3.107 +- 0.162 | 3.099 +- 0.084 | little of this view is reflective |
| RT shadow tile skip | jungle | 5.666 +- 0.276 | 5.330 +- 0.001 | 2 windows; the two filters together 0.138 -> 0.136: at most a tiny gain |
| lit shaders without debug views | jungle | 4.029 +- 0.046 | 3.998 +- 0.211 | 2 windows |
| | harbour_night | 2.954 +- 0.097 | 2.935 +- 0.025 | solid pass 0.863 -> 0.843 |
| robust_access on | jungle | 4.593 +- 0.569 | 4.642 +- 0.547 | 2 windows, noisy |
| D3D12 allocator | harbour_docks | 3.078 +- 0.026 | 3.121 +- 0.083 | 5 pairs; CPU 2.878 -> 2.930 +- 0.10 |

Not timed: serialize_submits, the ring trimming, clip-space SSR, any integrated GPU. Mirror on / off pictures at harbour_docks and lake_jungle look nearly the same.

## Dropped: two-phase Hi-Z occlusion of clusters

Measured with a probe (main depth reduced to 8x8 tiles of farthest depth, tested against the frustum-visible clusters of the same frame). Hidden share of the clustered
main z triangles: jungle 72 %, harbour_docks 84 %, swamp_camp 73 %, monastery_hall / pub_interior / crystal_cave 3 - 14 % (of few). That is 40 - 60 % of all main z triangles outdoors.

Upper bound of the gain: the compaction culled against the previous frame's tiles in a frozen scene (both z and solid; no second phase, so cheaper than the real thing).
Main z pass: harbour_docks 0.086 -> 0.087 ms, swamp_camp 0.484 -> 0.384 ms, where every other pass of that arm was 17 - 19 % faster too (clock noise): about 0.01 ms is left
for the cull. The frame did not get faster at harbour_docks (2.598 -> 2.654 +- 0.28). The pass is not limited by triangles on this GPU (7.34 of frame-ownership.md: the frustum cull saved
0 - 0.09 ms). A real version adds a second compaction, a second z pass and the reduction. Not built; nothing of the probe is in the tree. An integrated GPU was not measured.
