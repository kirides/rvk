// The screen-space planar mirror of one flat water body (setting water.mirror, src/enh/water_mirror.cpp, docs/research/water.md): every pixel of the scene above the
// water's plane is mirrored across it and projected; the nearest mirrored point wins each half-size texel (an atomic min of depth | source pixel). The image has the
// form of the ray-traced one (water_rt.comp): the colour seen in a flat mirror at each pixel, premultiplied with its coverage; water.frag bends its lookup by the
// waves and fills the holes with the screen-space march, which it saves wherever the mirror has the answer.
//
// Ported from GD3D11's Sspr.hlsl (the user's own code): one thread per full-size source pixel (every other one made the mirrored shore line crawl), the fade over the
// first units above the plane, the vertical fill.

#include "rvk_common.hlsli"

[[vk::image_format("rgba16f")]] RWTexture2D<float4> outImage : register(u0, space1);

// mirror: enh::WaterMirrorPush
struct WaterMirrorPush {
    RVK_PASS_PUSH_HEADER
    uint4 tex;     // x depth map (t2D), y refraction copy (t2D), z linear clamp sampler, w point clamp sampler
    uint4 dims;    // x scene width, y height, z image width, w height
    float4 plane;  // the water's surface: y = x * a + z * b + c (xyz)
    uint2 keys;    // the key buffer (read-write), one word per image texel
    uint mode;     // 0 clear the keys, 1 project the scene's pixels, 2 write the image
    uint pad;
};
RVK_PUSH(WaterMirrorPush, pc);

static const uint kEmpty = 0xFFFFFFFFu;
static const float kFade = 30.0;  // world units above the plane over which a source fades in: the contact line blends instead of cutting hard

uint keyAt(uint2 p) { return (p.y * pc.dims.z + p.x) * 4u; }
float2 sourceUv(RvkFrame f, uint2 px) { return (float2(px) + 0.5) * f.viewport.zw; }
float viewDepth(RvkFrame f, float2 uv) { return rvkSample2DLod(pc.tex.x, pc.tex.w, uv, 0.0).r * f.cameraPos.w; }
// the signed distance above the plane
float heightOf(float3 p, float3 n) { return dot(n, p - float3(0.0, pc.plane.z, 0.0)); }

[numthreads(8, 8, 1)]
void CSMain(uint3 gid : SV_DispatchThreadID) {
    uint2 id = gid.xy;
    if (pc.mode == 0u) {
        if (all(id < pc.dims.zw)) RVK_BUF_STORE(pc.keys, keyAt(id), kEmpty);
        return;
    }
    RvkFrame f = rvkLoadFrame(pc.frame);
    float3 n = normalize(float3(-pc.plane.x, 1.0, -pc.plane.y));
    if (pc.mode == 1u) {
        if (any(id >= pc.dims.xy)) return;
        float2 uv = sourceUv(f, id);
        float z = viewDepth(f, uv);
        if (!(z > 0.0) || z >= f.cameraPos.w * 0.995) return;  // the sky: the water's sky cube
        float3 p = rvkWorldFromViewDepth(f, uv, z);
        float h = heightOf(p, n);
        if (h <= 1.0) return;  // the bed and the waterline
        float4 c = mul(float4(p - n * (2.0 * h), 1.0), f.viewProj);
        if (c.w <= 1.0) return;
        float2 m = float2(c.x / c.w * 0.5 + 0.5, 0.5 - c.y / c.w * 0.5);
        if (any(m < float2(0.0, 0.0)) || any(m >= float2(1.0, 1.0))) return;
        uint2 at = min(uint2(m * float2(pc.dims.zw)), pc.dims.zw - 1u);
        uint depth = uint(clamp(log2(1.0 + c.w) / log2(1.0 + 200000.0), 0.0, 1.0) * 254.0);
        rvkRwAtomicMin(rvkAddrAdd(rvkAddr(pc.keys), keyAt(at)), (depth << 24) | (id.y << 12) | id.x);
        return;
    }
    if (any(id >= pc.dims.zw)) return;
    // an empty texel takes a vertical neighbour (the mirror stretches along y)
    uint key = RVK_BUF_LOAD(pc.keys, keyAt(id));
    static const int fill[4] = {-1, 1, -2, 2};
    [unroll] for (uint k = 0u; k < 4u; ++k) {
        int y = int(id.y) + fill[k];
        if (key == kEmpty && y >= 0 && y < int(pc.dims.w)) key = RVK_BUF_LOAD(pc.keys, keyAt(uint2(id.x, uint(y))));
    }
    float4 result = float4(0.0, 0.0, 0.0, 0.0);
    if (key != kEmpty) {
        float2 uv = sourceUv(f, uint2(key & 4095u, (key >> 12) & 4095u));
        float3 c = rvkSample2DLod(pc.tex.y, pc.tex.w, uv, 0.0).rgb;
        float h = heightOf(rvkWorldFromViewDepth(f, uv, viewDepth(f, uv)), n);
        // the picture's edges: what is mirrored from beyond them is unknown
        float2 edge = smoothstep(float2(0.0, 0.0), float2(0.03, 0.03), uv) * smoothstep(float2(0.0, 0.0), float2(0.03, 0.03), 1.0 - uv);
        float w = smoothstep(1.0, kFade, h) * edge.x * edge.y;
        if (!(any(isnan(c)) || any(isinf(c)))) result = float4(c * w, w);
    }
    outImage[int2(id)] = result;
}
