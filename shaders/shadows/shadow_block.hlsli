// Enhanced shadows: the block the mask draw reads (push constant `draw` points at it instead of a DrawBlock: Device::prepareDraw
// takes DrawReplacement::block for a replaced draw). Included by shadow_mask.vert and shadow_mask.frag, so both see one layout.
// Mirror: enh::ShadowBlock (src/enh/shadows.h, static_assert'ed size; rvk_tests shadows_block_glsl_matches_cpp).
// Port of shadow_block.glsl; needs rvk_draw.hlsli (pc.draw). Read it through rvkShadowBlock().
#pragma once

#ifdef SHADOW_BLOCK_NO_DRAW
#include "rvk_common.hlsli"  // (a pass reads the block through its own push: shadow_pcss.comp)
#else
#include "rvk_draw.hlsli"
#endif

struct ShadowBlock {
    float4 cascade[12];  // cascade c: rows 4c..4c+3 of DepthToShadowMatrix (texcoord = (dot(row0, p), .., dot(row3, p)))
    float4 split;        // far end of each cascade in depth-map units (view depth / engine far)
    float4 texel[3];     // per cascade: x map size, y 1 / size, z tap spacing (texels), w shadow depth per texel of a 45 degree slope
    uint4 maps;          // bindless t2D of the cascades' depth maps, w cascades (1..3)
    uint4 res;           // x depth map (t2D), y point clamp sampler, z variance map (t2D, 0 = none), w linear clamp sampler
    float4 vsm[3];       // DepthToVarianceShadowMatrix rows
    float4 vsmParams;    // x MinVariance, y MinLightBleeding, z 1 / (1 - MinLightBleeding)
    float4 params;       // x blend band (fraction of a cascade's depth range), y fade band (of the last cascade), z constant
                         // bias (texels of a 45 degree slope), w steepest receiver slope the bias follows (tan)
    float4 target;       // x 1 / width, y 1 / height, z width, w height
    uint4 mode;          // x taps per axis (1..4), y debug view (0 off, 1 cascades, 2 cascade term only, 3 terrain term only,
                         // 4 the ray-traced term only, 5 the ray-traced coverage), z soft filter taps (2..4), w frame index
    uint4 rt;            // x the ray-traced visibility (t2D, enh/rt_shadows; 0 = none), y the soft shadow trace's result (t2D; 0 = none), zw 0
    float4 rtParams;     // x range (depth-map units), y blend band (fraction of the range), zw 0
    float4 depthRemap;   // read by the VERTEX shader (this block replaces the draw's DrawBlock: posFix is not there): x, y = the
                         // reversed-depth remap Device::depthRemap (z' = z + x + y at z = w = 1; 0 when the depth is not reversed)
    float4 soft;         // shadows.soft (PCSS): x penumbra width per unit of blocker distance (2 tan of the sun's half angle), y smallest filter radius (texels), zw 0
    float4 softR;        // xyz the blocker search radius per cascade (texels)
    uint4 fit;           // S3 (shadows.md 10.4): xy = the finalize's MaskGpu block (read; the cascade rows / texel / softR of the same-frame GPU fit), z = 1 when it replaces `cascade`, `texel`, `softR` above, w 0
};

// the GPU fit's version of the block's cascade-dependent fields (enh::sdsmfit::MaskGpu), written by shadow_finalize.comp
struct ShadowGpu {
    float4 cascade[12];
    float4 texel[3];
    float4 softR;
};
typedef RVK_REF(ShadowGpu) ShadowGpuPtr;

typedef RVK_REF(ShadowBlock) ShadowPtr;

// the cascade-dependent fields through one place: the block's own (the CPU's, from the engine's matrices) or the finalize's (the same-frame GPU fit)
float4 shadowRow(ShadowPtr b, uint c, uint k) {
    if (b.Get().fit.z != 0u) return rvkPtr<ShadowGpu, 16>(b.Get().fit.xy).Get().cascade[c * 4u + k];
    return b.Get().cascade[c * 4u + k];
}
float4 shadowTexel(ShadowPtr b, uint c) {
    if (b.Get().fit.z != 0u) return rvkPtr<ShadowGpu, 16>(b.Get().fit.xy).Get().texel[c];
    return b.Get().texel[c];
}
float3 shadowSoftR(ShadowPtr b) {
    if (b.Get().fit.z != 0u) return rvkPtr<ShadowGpu, 16>(b.Get().fit.xy).Get().softR.xyz;
    return b.Get().softR.xyz;
}

#ifndef SHADOW_BLOCK_NO_DRAW
ShadowPtr rvkShadowBlock() { return rvkPtr<ShadowBlock, 16>(pc.draw); }
#endif
