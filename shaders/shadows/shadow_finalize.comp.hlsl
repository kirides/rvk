// The enhanced mask's finalize for the same-frame cascade fit (docs/research/shadows.md 10.4; CPU reference: enh/sdsm_fit.cpp finalizeMask). One group, thread c < 3 =
// cascade c. The mask pass's block (the CPU's rows / texel, built from the ENGINE's matrices = the sphere box) is read; for a cascade on the GPU fit the rows become
// R_e x (TEX_e^-1 x TEX_gpu) (the rows convention: texcoord_k = dot(row_k, p)) and the scalars derived from the rows are recomputed; the result goes to a device block
// (enh::sdsmfit::MaskGpu) that shadow_cascade.hlsli reads in place of the block's own when ShadowBlock::fit.z != 0.

#define SHADOW_BLOCK_NO_DRAW
#include "shadow_block.hlsli"

struct ShadowFinalizePush {
    RVK_PASS_PUSH_HEADER
    uint2 block;  // the mask's ShadowBlock (read)
    uint2 params; // FinalizeIn (read)
    uint2 fit;    // the fit's Out (read): cascade c's texture matrix at 16 + c * 352 + 256
    uint2 res;    // MaskGpu (read-write)
};
RVK_PUSH(ShadowFinalizePush, pc);

groupshared float gsTw[3];
groupshared float gsDepth[3];

float4 inLoad(uint off) { return rvkRawLoad<float4, 16>(rvkAddrAdd(rvkAddr(pc.params), off)); }
uint4 inLoadU(uint off) { return rvkRawLoad<uint4, 16>(rvkAddrAdd(rvkAddr(pc.params), off)); }
void resStore(uint off, float4 v) { rvkRwStore<float4, 16>(rvkAddrAdd(rvkAddr(pc.res), off), v); }

[numthreads(32, 1, 1)]
void CSMain(uint tid : SV_GroupIndex) {
    ShadowPtr b = rvkPtr<ShadowBlock, 16>(pc.block);
    uint4 head = inLoadU(0u);
    uint n = min(head.x, 3u);
    float4 scale = inLoad(16u);
    float4 soft = inLoad(32u);
    float4 twCpu = inLoad(48u);
    float4 rows[4] = {float4(0, 0, 0, 0), float4(0, 0, 0, 0), float4(0, 0, 0, 0), float4(0, 0, 0, 0)};
    float tw = 1.0;
    float depthPerTexel = 0.0;
    float size = 1.0, invSize = 1.0;
    if (tid < 3u && tid < n) {
        uint c = tid;
        [unroll] for (uint k = 0u; k < 4u; ++k) rows[k] = b.Get().cascade[c * 4u + k];
        size = b.Get().texel[c].x;
        invSize = b.Get().texel[c].y;
        tw = c == 0u ? twCpu.x : (c == 1u ? twCpu.y : twCpu.z);
        depthPerTexel = b.Get().texel[c].w;
        if (((head.y >> c) & 1u) != 0u) {
            // delta = inverse(TEX_e) x TEX_gpu
            float4 t[4];
            [unroll] for (uint r = 0u; r < 4u; ++r) t[r] = rvkRawLoad<float4, 16>(rvkAddrAdd(rvkAddr(pc.fit), 16u + c * 352u + 256u + r * 16u));
            float4 delta[4];
            [unroll] for (uint i = 0u; i < 4u; ++i) {
                float4 inv = inLoad(64u + c * 64u + i * 16u);
                delta[i] = inv.x * t[0] + inv.y * t[1] + inv.z * t[2] + inv.w * t[3];
            }
            float4 old[4] = rows;
            // rows'[k] = sum_m delta[m][k] * rows[m]
            float4 dk0 = float4(delta[0].x, delta[1].x, delta[2].x, delta[3].x);
            float4 dk1 = float4(delta[0].y, delta[1].y, delta[2].y, delta[3].y);
            float4 dk2 = float4(delta[0].z, delta[1].z, delta[2].z, delta[3].z);
            float4 dk3 = float4(delta[0].w, delta[1].w, delta[2].w, delta[3].w);
            rows[0] = dk0.x * old[0] + dk0.y * old[1] + dk0.z * old[2] + dk0.w * old[3];
            rows[1] = dk1.x * old[0] + dk1.y * old[1] + dk1.z * old[2] + dk1.w * old[3];
            rows[2] = dk2.x * old[0] + dk2.y * old[1] + dk2.z * old[2] + dk2.w * old[3];
            rows[3] = dk3.x * old[0] + dk3.y * old[1] + dk3.z * old[2] + dk3.w * old[3];
            float3 r0 = rows[0].xyz * scale.xyz;
            float3 r2 = rows[2].xyz * scale.xyz;
            float uvPerWorld = max(length(r0), 1e-12);
            tw = 1.0 / (uvPerWorld * size);
            depthPerTexel = length(r2) * tw;
        }
        gsTw[c] = tw;
        gsDepth[c] = depthPerTexel;
    }
    GroupMemoryBarrierWithGroupSync();
    if (tid < 3u && tid < n) {
        uint c = tid;
        [unroll] for (uint k = 0u; k < 4u; ++k) resStore((c * 4u + k) * 16u, rows[k]);
        float spacing = soft.w * clamp(gsTw[0] / gsTw[c], 0.5, 1.0);
        resStore(192u + c * 16u, float4(size, invSize, spacing, gsDepth[c]));
        float softR = soft.x > 0.0 ? clamp(soft.x / max(gsTw[c], 1e-3), soft.y, soft.z) : 0.0;
        // softR.xyz: one lane per cascade, written as three floats of one float4 by cascade 0..2 would race: each lane writes its own 4 bytes
        rvkRwStore<float, 4>(rvkAddrAdd(rvkAddr(pc.res), 240u + c * 4u), softR);
    }
}
