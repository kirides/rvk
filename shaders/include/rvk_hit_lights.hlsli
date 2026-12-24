// The engine's point lights at a reflection ray's hit (src/enh/hit_lights.*): the engine's own terms (falloff 1 - d^2 / R^2, N.L, the soft terminator of its material
// shaders), summed where the material adds them: before the 0.45 curve. Every light in reach costs a shadow ray, so only the first ones count; the list is sorted by
// relevance to the camera. Without shadow rays the caller passes no lights: they would shine through walls.
#pragma once

#include "rvk_rt_trace.hlsli"

static const uint RVK_HIT_LIGHTS_MAX = 64u;       // enh::kHitLightsMax
static const uint RVK_HIT_LIGHTS_SHADOWED = 4u;

// lights: xy the list's address (per light: position + 1 / R^2, colour + R), z its length
float3 rvkHitLights(RvkFrame f, uint4 lights, float3 P, float3 N, float3 G) {
    float3 sum = float3(0.0, 0.0, 0.0);
    uint traced = 0u;
    const uint n = min(lights.z, RVK_HIT_LIGHTS_MAX);
    for (uint i = 0u; i < n && traced < RVK_HIT_LIGHTS_SHADOWED; ++i) {
        const RvkAddr at = rvkAddrAdd(rvkAddr(lights.xy), i * 32u);
        float4 lp = rvkRawLoad<float4, 16>(at);
        float3 d = lp.xyz - P;
        float d2 = dot(d, d);
        if (d2 * lp.w >= 1.0) continue;
        float dist = sqrt(max(d2, 1e-4));
        float3 L = d / dist;
        float k = (1.0 - d2 * lp.w) * clamp(dot(N, L), 0.0, 1.0) * clamp(4.0 * dot(G, L), 0.0, 1.0);
        if (k <= 0.004) continue;
        ++traced;
        // (18 units short of the light, as the lamp shadows: the flame sits inside its own holder)
        sum += rvkRawLoad<float4, 16>(rvkAddrAdd(at, 16u)).rgb * (k * rvkRtVisibility(f, P + G * 4.0, L, 2.0, max(dist - 18.0, 2.5), 0.0, 0.0, RVK_RT_TRACE_OPAQUE));
    }
    return sum;
}
