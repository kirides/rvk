// Same-frame SDSM cascade fit (docs/research/shadows.md 10.3): a 1:1 port of engine/shadow_maps.cpp sdsm::fit / merge / quantUp / step / snap / margin (the per-
// cascade box from the reduction's bins) plus the engine's eCShadowMapDirectionalLight2::UpdateCamera matrix build (0x5a13e0: ortho from the box, the origin-
// anchored texel snap with an exact fmodf, ClipDepth, the texture matrix bias x P x V) for each of up to 4 cascades, and the second view table's cascade blocks
// (c0..c3 = the columns of view x projection). Thread c < 4 fits cascade c; all 64 threads copy the table blocks. The float arithmetic of the matrix chain is
// `precise` (no fused multiply-add): the engine computes it with plain SSE, the same box must give the same bits (the in-game compare counts differences).
// CPU reference: enh/sdsm_fit.cpp cpuFit.

#include "sdsm_fit.hlsli"

groupshared float4 gsVp[4][4];  // per cascade the four columns of view x projection
groupshared uint gsOk[4];

float4 jobLoad(uint off) { return rvkRawLoad<float4, 16>(rvkAddrAdd(rvkAddr(pc.job), off)); }
uint4 jobLoadU(uint off) { return rvkRawLoad<uint4, 16>(rvkAddrAdd(rvkAddr(pc.job), off)); }
void outStore(uint off, float4 v) { rvkRwStore<float4, 16>(rvkAddrAdd(rvkAddr(pc.res), off), v); }
void outStoreU(uint off, uint4 v) { rvkRwStore<uint4, 16>(rvkAddrAdd(rvkAddr(pc.res), off), v); }

// the reduction's order-preserving encoding back to a float (sdsm_reduce.comp.hlsl sdsmEnc)
float sdsmDec(uint u) {
    uint b = (u & 0x80000000u) != 0u ? (u & 0x7fffffffu) : ~u;
    return asfloat(b);
}

static const float kFrac[16] = {1.0, 1.04427373, 1.09050775, 1.13878858, 1.18920708, 1.24185777, 1.29683959, 1.35425556,
                                1.41421354, 1.47682619, 1.54221082, 1.61049032, 1.68179286, 1.75625217, 1.8340081, 1.91520655};

// the smallest value of the grid 2^(k / 16) not below v: 2^floor(k / 16) (exact, from the exponent bits) x the fraction constant (engine/shadow_maps.cpp quantUp)
float quantUp(float v) {
    if (!(v > 1e-6)) return 1e-6;
    int k = int(ceil(log2(v) * 16.0 - 1e-3));
    float p2 = asfloat(uint((k >> 4) + 127) << 23);
    return kFrac[k & 15] * p2;
}

struct Axis {
    float cur;
    float peak;
    int calm;
};

float stepAxis(inout Axis a, float need, int calmFrames) {
    need = max(need, 1e-3);
    if (!(a.cur > 0.0) || need > a.cur) {
        a.cur = quantUp(need);
        a.peak = 0.0;
        a.calm = 0;
        return a.cur;
    }
    a.peak = max(a.peak, need);
    a.calm += 1;
    if (a.calm >= calmFrames) {
        float target = quantUp(a.peak);
        if (target < a.cur) a.cur = target;
        a.peak = 0.0;
        a.calm = 0;
    }
    return a.cur;
}

Axis axisFromWords(uint4 w) {
    Axis a;
    a.cur = asfloat(w.x);
    a.peak = asfloat(w.y);
    a.calm = int(w.z);
    return a;
}
uint4 axisToWords(Axis a) { return uint4(asuint(a.cur), asuint(a.peak), uint(a.calm), 0u); }

// C's fmodf, exactly (the engine's texel snap uses the CRT's): the remainder of the mantissas by shift and subtract
float fmodExact(float x, float y) {
    uint ux = asuint(x), uy = asuint(y);
    uint sgn = ux & 0x80000000u;
    uint ex = (ux >> 23) & 0xffu, ey = (uy >> 23) & 0xffu;
    uint mx = ux & 0x7fffffu, my = uy & 0x7fffffu;
    if (ex == 0xffu || ey == 0xffu || (uy << 1) == 0u) return asfloat(0x7fc00000u);
    if (ex != 0u) mx |= 0x800000u; else ex = 1u;
    if (ey != 0u) my |= 0x800000u; else ey = 1u;
    if (ex < ey || (ex == ey && mx < my)) return x;
    for (; ex > ey; --ex) {
        if (mx >= my) mx -= my;
        mx <<= 1;
    }
    if (mx >= my) mx -= my;
    if (mx == 0u) return asfloat(sgn);
    while (mx < 0x800000u && ex > 1u) {
        mx <<= 1;
        --ex;
    }
    uint bits = sgn | (mx >= 0x800000u ? ((ex << 23) | (mx & 0x7fffffu)) : mx);
    return asfloat(bits);
}

// one box axis of sdsm::fit: the extent from the state, the centre snapped to whole texels of it; the sphere's side where there is no gain
void axisBox(inout Axis ext, float lo, float hi, float need, float sphereLo, float sphereHi, uint size, int calm, out float oLo, out float oHi) {
    oLo = sphereLo;
    oHi = sphereHi;
    float sphereSide = sphereHi - sphereLo;
    float slack = 1.0 + 3.0 / float(max(size, 1u));
    float e = need * slack;
    float extent = stepAxis(ext, min(e, sphereSide), calm);
    if (extent >= sphereSide || e >= sphereSide) return;
    float texel = extent / float(max(size, 1u));
    float c = 0.5 * (lo + hi);
    precise float cs = texel > 0.0 ? floor(c / texel + 0.5) * texel : c;
    oLo = cs - 0.5 * extent;
    oHi = cs + 0.5 * extent;
}

// the engine's UpdateCamera from a box: P (ortho + the origin-anchored snap), view x P, and the texture matrix (bias x P x V as the engine multiplies: V first)
void buildMatrices(float4 V[4], float3 lo, float3 hi, uint size, float bias, out float4 P[4], out float4 VP[4], out float4 TEX[4], out float2 snap) {
    precise float sx = 2.0 / (hi.x - lo.x);
    precise float sy = 2.0 / (hi.y - lo.y);
    precise float sz = 1.0 / (hi.z - lo.z);
    precise float tx0 = (lo.x + hi.x) * -0.5 * sx;
    precise float ty0 = (lo.y + hi.y) * -0.5 * sy;
    precise float tz0 = -(sz * lo.z);
    // the world origin's position in the box's NDC: the view's translation row through P (a point: scale + translation)
    precise float tpx = V[3].x * sx + tx0;
    precise float tpy = V[3].y * sy + ty0;
    float r = 2.0 / float(size);
    precise float fx = fmodExact(tpx, r);
    precise float fy = fmodExact(tpy, r);
    precise float p12 = tx0 - fx;
    precise float p13 = ty0 - fy;
    snap = float2(fx, fy);
    P[0] = float4(sx, 0.0, 0.0, 0.0);
    P[1] = float4(0.0, sy, 0.0, 0.0);
    P[2] = float4(0.0, 0.0, sz, 0.0);
    P[3] = float4(p12, p13, tz0, 1.0);
    [unroll] for (int i = 0; i < 4; ++i) {
        precise float4 row = V[i].x * P[0] + V[i].y * P[1] + V[i].z * P[2] + V[i].w * P[3];
        VP[i] = row;
    }
    float e = 0.5 / float(size) + 0.5;
    float4 B0 = float4(0.5, 0.0, 0.0, 0.0), B1 = float4(0.0, -0.5, 0.0, 0.0), B2 = float4(0.0, 0.0, 1.0, 0.0), B3 = float4(e, e, -bias, 1.0);
    float4 T1[4];
    [unroll] for (int j = 0; j < 4; ++j) {
        precise float4 row = P[j].x * B0 + P[j].y * B1 + P[j].z * B2 + P[j].w * B3;
        T1[j] = row;
    }
    [unroll] for (int k = 0; k < 4; ++k) {
        precise float4 row = V[k].x * T1[0] + V[k].y * T1[1] + V[k].z * T1[2] + V[k].w * T1[3];
        TEX[k] = row;
    }
}

void fitCascade(uint c, uint size, int calm, uint flags) {
    const uint jb = J_CASCADE + c * J_STRIDE;
    const uint ob = O_CASCADE + c * O_STRIDE;
    float4 slice = jobLoad(jb);
    if (slice.w == 0.0) {
        outStore(ob, float4(0.0, 5.0, 0.0, 0.0));
        return;
    }
    float4 V[4] = {jobLoad(jb + 16), jobLoad(jb + 32), jobLoad(jb + 48), jobLoad(jb + 64)};
    float4 sLo = jobLoad(jb + 80), sHi = jobLoad(jb + 96);
    Axis ext0, ext1;
    if ((flags & 1u) != 0u) {
        ext0 = axisFromWords(jobLoadU(jb + 112));
        ext1 = axisFromWords(jobLoadU(jb + 128));
    } else if ((flags & 2u) != 0u) {
        ext0.cur = ext0.peak = ext1.cur = ext1.peak = 0.0;
        ext0.calm = ext1.calm = 0;
    } else {
        ext0 = axisFromWords(rvkRwLoad<uint4, 16>(rvkAddrAdd(rvkAddr(pc.state), c * 32u)));
        ext1 = axisFromWords(rvkRwLoad<uint4, 16>(rvkAddrAdd(rvkAddr(pc.state), c * 32u + 16u)));
    }
    const float4 redT = jobLoad(J_RED_T), redPos = jobLoad(J_RED_POS), redTan = jobLoad(J_RED_TAN);
    const float4 curPos = jobLoad(J_CUR_POS), curTan = jobLoad(J_CUR_TAN);
    const float zMin = redT.w, zMax = redPos.w, n = slice.x, f = slice.y;
    uint fail = 0u;
    float margin = 0.0, sun = 0.0, dp = 0.0, angle = 0.0;
    float2 boxLo = sLo.xy, boxHi = sHi.xy;
    // the sun turned since the reduction (the bounds are in its light axes)
    [unroll] for (int i = 0; i < 3; ++i) {
        float3 e = jobLoad(J_RED_A + uint(i) * 16u).xyz - V[i].xyz;
        precise float e2 = e.x * e.x + e.y * e.y + e.z * e.z;
        sun = max(sun, sqrt(e2));
    }
    if (sun > 0.05) {
        fail = 1u;
    } else if (abs(redTan.x - curTan.x) > 0.01 * curTan.x || abs(redTan.y - curTan.y) > 0.01 * curTan.y) {
        fail = 2u;
    } else {
        float3 d = curPos.xyz - redPos.xyz;
        precise float dd2 = d.x * d.x + d.y * d.y + d.z * d.z;
        dp = sqrt(dd2);
        [unroll] for (int a = 0; a < 3; ++a) {
            float4 ra = jobLoad(J_RED_AXES + uint(a) * 16u), ca = jobLoad(J_CUR_AXES + uint(a) * 16u);
            precise float dd = ra.x * ca.x + ra.y * ca.y + ra.z * ca.z;
            angle = max(angle, acos(clamp(dd, -1.0, 1.0)));
        }
        if (dp > 400.0 || angle > 0.35) fail = 3u;
    }
    float4 bnd = float4(0.0, 0.0, 0.0, 0.0);  // merged min x, max x, min y, max y
    if (fail == 0u) {
        bool any = false;
        if (f > n && zMax > zMin && f >= zMin) {
            float scale = float(SDSM_FIT_BINS) / log(zMax / zMin);
            int lo = n <= zMin ? 0 : clamp(int(floor(log(n / zMin) * scale)), 0, int(SDSM_FIT_BINS) - 1);
            int hi = f >= zMax ? int(SDSM_FIT_BINS) - 1 : clamp(int(floor(log(f / zMin) * scale)), 0, int(SDSM_FIT_BINS) - 1);
            for (int i = lo; i <= hi; ++i) {
                uint4 w = rvkRawLoad<uint4, 16>(rvkAddrAdd(rvkAddr(pc.bins), uint(i) * 16u));
                if (w.x == 0u || w.y == 0u || w.z == 0u || w.w == 0u) continue;
                float b0 = -sdsmDec(w.y), b1 = sdsmDec(w.x), b2 = -sdsmDec(w.w), b3 = sdsmDec(w.z);
                if (!(b0 <= b1) || !(b2 <= b3)) continue;
                if (!any) {
                    bnd = float4(b0, b1, b2, b3);
                    any = true;
                } else {
                    bnd = float4(min(bnd.x, b0), max(bnd.y, b1), min(bnd.z, b2), max(bnd.w, b3));
                }
            }
        }
        if (!any) fail = 4u;
    }
    Axis extOut0 = ext0, extOut1 = ext1;
    if (fail == 0u) {
        float2 shift = V[3].xy - redT.xy;
        precise float m = dp + angle * f;
        // the constant terms: the late CPU path's (30 cm, 1 % of f) or the job's (the same-frame margin: sampling stride + jitter, filter reach, floor; shadows.md 10.5)
        float fixedCm = 30.0, relative = 0.01, filterCm = 0.0;
        if ((flags & 4u) != 0u) {
            fixedCm = jobLoad(J_CUR_AXES).w;
            relative = jobLoad(J_CUR_AXES + 16u).w;
            filterCm = jobLoad(J_CUR_AXES + 32u).w * (sHi.x - sLo.x) / float(size);
        }
        m = m + (fixedCm + curTan.z + curTan.w * f + filterCm);
        m = m + relative * f;
        m = m + sun * 1.5 * f;
        margin = m;
        float2 lo = float2(bnd.x + shift.x - m, bnd.z + shift.y - m);
        float2 hi = float2(bnd.y + shift.x + m, bnd.w + shift.y + m);
        float2 need = hi - lo;
        if (!(need.x > 0.0 && need.y > 0.0) || !isfinite(need.x + need.y + lo.x + lo.y)) {
            fail = 4u;
        } else {
            float2 asp = float2(max(need.x, 0.5 * need.y), max(need.y, 0.5 * need.x));
            axisBox(extOut0, lo.x, hi.x, asp.x, sLo.x, sHi.x, size, calm, boxLo.x, boxHi.x);
            axisBox(extOut1, lo.y, hi.y, asp.y, sLo.y, sHi.y, size, calm, boxLo.y, boxHi.y);
        }
    }
    if (fail != 0u) {
        boxLo = sLo.xy;
        boxHi = sHi.xy;
        extOut0 = ext0;
        extOut1 = ext1;
    }
    // the engine's matrices of this box
    float4 P[4], VP[4], TEX[4];
    float2 snap;
    buildMatrices(V, float3(boxLo, sLo.z), float3(boxHi, sHi.z), size, slice.z, P, VP, TEX, snap);
    outStore(ob, float4(fail == 0u ? 1.0 : 0.0, float(fail), margin, sun));
    outStore(ob + 16u, float4(boxLo, sLo.z, 0.0));
    outStore(ob + 32u, float4(boxHi, sHi.z, 0.0));
    outStore(ob + 48u, float4(dp, angle, snap));
    [unroll] for (int r = 0; r < 4; ++r) {
        outStore(ob + 64u + uint(r) * 16u, V[r]);
        outStore(ob + 128u + uint(r) * 16u, P[r]);
        outStore(ob + 192u + uint(r) * 16u, VP[r]);
        outStore(ob + 256u + uint(r) * 16u, TEX[r]);
    }
    outStoreU(ob + 320u, axisToWords(extOut0));
    outStoreU(ob + 336u, axisToWords(extOut1));
    if ((flags & 1u) == 0u) {
        rvkRwStore<uint4, 16>(rvkAddrAdd(rvkAddr(pc.state), c * 32u), axisToWords(extOut0));
        rvkRwStore<uint4, 16>(rvkAddrAdd(rvkAddr(pc.state), c * 32u + 16u), axisToWords(extOut1));
    }
    // the table block's c0..c3: the columns of view x projection
    gsVp[c][0] = float4(VP[0].x, VP[1].x, VP[2].x, VP[3].x);
    gsVp[c][1] = float4(VP[0].y, VP[1].y, VP[2].y, VP[3].y);
    gsVp[c][2] = float4(VP[0].z, VP[1].z, VP[2].z, VP[3].z);
    gsVp[c][3] = float4(VP[0].w, VP[1].w, VP[2].w, VP[3].w);
    gsOk[c] = 1u;
}

[numthreads(64, 1, 1)]
void CSMain(uint tid : SV_GroupIndex) {
    uint4 head = jobLoadU(J_HEAD);
    uint count = min(head.x, 4u);
    if (tid < 4u) gsOk[tid] = 0u;
    GroupMemoryBarrierWithGroupSync();
    if (tid < count) fitCascade(tid, head.w, int(head.z), head.y);
    GroupMemoryBarrierWithGroupSync();
    // S3: the cascades whose job flag (bits 8..11) is set get c0..c3 of their view table slots (4 + c meshes, 8 + c trees) replaced IN PLACE by the columns of view x
    // projection; the thread that reads an element of the second-table copy writes the same element (no race between the two)
    uint inplace = (head.y >> 8) & 15u;
    bool copyOn = pc.misc.x != 0u;
    if (copyOn || inplace != 0u) {
        for (uint b = 0u; b < 8u; ++b) {
            uint c = b & 3u;
            uint slot = b < 4u ? 4u + b : 8u + (b - 4u);
            bool ok = gsOk[c] != 0u;
            bool wr = ok && ((inplace >> c) & 1u) != 0u;
            for (uint k = tid; k < 40u; k += 64u) {
                if (copyOn) {
                    float4 v = rvkRawLoad<float4, 16>(rvkAddrAdd(rvkAddr(pc.table), slot * 640u + k * 16u));
                    if (k < 4u && ok) v = gsVp[c][k];
                    rvkRwStore<float4, 16>(rvkAddrAdd(rvkAddr(pc.copy), b * 640u + k * 16u), v);
                }
                if (wr && k < 4u) rvkRwStore<float4, 16>(rvkAddrAdd(rvkAddr(pc.misc.yz), slot * 640u + k * 16u), gsVp[c][k]);
            }
        }
    }
    if (tid == 0u) {
        outStoreU(0u, uint4(count, 0u, 0u, 0u));
    }
}
