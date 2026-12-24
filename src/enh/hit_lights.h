#pragma once
// The world's lamps, torches and spells for the hits of the ray-traced reflections (water_rt, material_rt; docs/research/rt-reflections.md 3.7): a hit the screen does
// not show is lit by the sun and the hemisphere only, so a lamp-lit wall mirrored from outside the picture was dark. The lights come from the engine's registry
// (engine/lights: static + dynamic, as the GI takes them), the most relevant to the camera first. Collected on the first request of a frame, kept in the frame's ring.
#include <cstdint>

#include "d3d9/device.h"

namespace rvk::enh {

inline constexpr std::uint32_t kHitLightsMax = 64;  // RVK_HIT_LIGHTS_MAX (rvk_hit_lights.hlsli)

// `out` = the shader's `uint4 lights`: xy the list's address, z its length (0 = none), w 0. Render thread
void hitLights(d3d9::Device& device, std::uint32_t out[4]);

}  // namespace rvk::enh
