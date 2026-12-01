#include "enh/sdsm_fit.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace rvk::enh::sdsmfit {

namespace sm = engine::shadowmaps;

std::uint32_t encode(float v) {
    std::uint32_t b;
    std::memcpy(&b, &v, sizeof b);
    return (b & 0x80000000u) != 0u ? ~b : (b | 0x80000000u);
}

float decode(std::uint32_t u) {
    const std::uint32_t b = (u & 0x80000000u) != 0u ? (u & 0x7fffffffu) : ~u;
    float f;
    std::memcpy(&f, &b, sizeof f);
    return f;
}

void encodeBins(const sm::SdsmFrame& frame, std::uint32_t words[kBinWords]) {
    for (int i = 0; i < kBins; ++i) {
        const float* b = frame.bounds[i];
        std::uint32_t* w = words + i * 4;
        if (!(b[0] <= b[1]) || !(b[2] <= b[3])) {
            w[0] = w[1] = w[2] = w[3] = 0;  // an empty bin (min > max)
            continue;
        }
        w[0] = encode(b[1]);
        w[1] = encode(-b[0]);
        w[2] = encode(b[3]);
        w[3] = encode(-b[2]);
    }
}

void buildMatrices(const float v[16], const float lo[3], const float hi[3], int size, float bias, float proj[16], float vp[16], float tex[16], float snap[2]) {
    // native/effect_compose.cpp shadowProjection (the engine's UpdateCamera) + the texel snap + the texture matrix, as effect_ops_setup.cpp composeCamera
    const float sx = 2.0f / (hi[0] - lo[0]);
    const float sy = 2.0f / (hi[1] - lo[1]);
    const float sz = 1.0f / (hi[2] - lo[2]);
    const float tx0 = (lo[0] + hi[0]) * -0.5f * sx;
    const float ty0 = (lo[1] + hi[1]) * -0.5f * sy;
    const float tz0 = -(sz * lo[2]);
    const float tpx = v[12] * sx + tx0;
    const float tpy = v[13] * sy + ty0;
    const float r = 2.0f / static_cast<float>(size);
    const float fx = std::fmod(tpx, r), fy = std::fmod(tpy, r);
    snap[0] = fx;
    snap[1] = fy;
    const float p[16] = {sx, 0, 0, 0, 0, sy, 0, 0, 0, 0, sz, 0, tx0 - fx, ty0 - fy, tz0, 1.0f};
    std::memcpy(proj, p, sizeof p);
    const auto mul = [](const float a[16], const float b[16], float out[16]) {
        for (int i = 0; i < 4; ++i) {
            for (int c = 0; c < 4; ++c) out[i * 4 + c] = a[i * 4] * b[c] + a[i * 4 + 1] * b[4 + c] + a[i * 4 + 2] * b[8 + c] + a[i * 4 + 3] * b[12 + c];
        }
    };
    mul(v, p, vp);
    const float e = 0.5f / static_cast<float>(size) + 0.5f;
    const float bm[16] = {0.5f, 0, 0, 0, 0, -0.5f, 0, 0, 0, 0, 1.0f, 0, e, e, -bias, 1.0f};
    float t1[16];
    mul(p, bm, t1);
    mul(v, t1, tex);
}

void cpuFit(const Job& job, const std::uint32_t* bins, const std::uint32_t* stateIn, Out& out, std::uint32_t* stateOut) {
    std::memset(&out, 0, sizeof out);
    const std::uint32_t count = std::min(job.head[0], 4u);
    out.head[0] = count;
    sm::SdsmFrame d;
    d.zMin = job.redT[3];
    d.zMax = job.redPos[3];
    d.tanX = job.redTan[0];
    d.tanY = job.redTan[1];
    for (int i = 0; i < 3; ++i) {
        d.lightA[i * 3] = job.redA[i][0];
        d.lightA[i * 3 + 1] = job.redA[i][1];
        d.lightA[i * 3 + 2] = job.redA[i][2];
        d.axes[i * 3] = job.redAxes[i][0];
        d.axes[i * 3 + 1] = job.redAxes[i][1];
        d.axes[i * 3 + 2] = job.redAxes[i][2];
        d.pos[i] = job.redPos[i];
        d.lightT[i] = job.redT[i];
    }
    for (int i = 0; i < kBins; ++i) {
        const std::uint32_t* w = bins + i * 4;
        float* b = d.bounds[i];
        if (w[0] == 0 || w[1] == 0 || w[2] == 0 || w[3] == 0) {
            b[0] = 1.0f;
            b[1] = -1.0f;
            b[2] = 1.0f;
            b[3] = -1.0f;
        } else {
            b[0] = -decode(w[1]);
            b[1] = decode(w[0]);
            b[2] = -decode(w[3]);
            b[3] = decode(w[2]);
        }
    }
    const int calm = static_cast<int>(job.head[2]);
    const int size = static_cast<int>(job.head[3]);
    for (std::uint32_t c = 0; c < count; ++c) {
        const JobCascade& jc = job.c[c];
        Result& r = out.c[c];
        if (jc.slice[3] == 0.0f) {
            r.info[1] = static_cast<float>(kInvalid);
            continue;
        }
        sm::sdsm::Axis ext[2];
        for (int a = 0; a < 2; ++a) {
            std::uint32_t w[4] = {0, 0, 0, 0};
            if ((job.head[1] & kJobStateFromJob) != 0u) std::memcpy(w, jc.ext[a], sizeof w);
            else if ((job.head[1] & kJobReset) == 0u && stateIn != nullptr) std::memcpy(w, stateIn + (c * 2 + a) * 4, sizeof w);
            std::memcpy(&ext[a].cur, &w[0], 4);
            std::memcpy(&ext[a].peak, &w[1], 4);
            ext[a].calm = static_cast<int>(w[2]);
        }
        sm::sdsm::FitIn in;
        in.data = &d;
        in.n = jc.slice[0];
        in.f = jc.slice[1];
        for (int i = 0; i < 3; ++i) {
            for (int j = 0; j < 3; ++j) in.lightA[i * 3 + j] = jc.view[i][j];
            in.lightT[i] = jc.view[3][i];
            in.pos[i] = job.curPos[i];
            for (int j = 0; j < 3; ++j) in.axes[i * 3 + j] = job.curAxes[i][j];
        }
        in.tanX = job.curTan[0];
        in.tanY = job.curTan[1];
        in.size = size;
        in.sphereLo[0] = jc.sphereLo[0];
        in.sphereLo[1] = jc.sphereLo[1];
        in.sphereHi[0] = jc.sphereHi[0];
        in.sphereHi[1] = jc.sphereHi[1];
        in.driftCm = job.curTan[2];
        in.driftRad = job.curTan[3];
        if ((job.head[1] & kJobMargin) != 0u) {
            in.fixedCm = job.curAxes[0][3];
            in.relative = job.curAxes[1][3];
            in.filterTexels = job.curAxes[2][3];
        }
        sm::sdsm::FitOut fo;
        const bool fitted = sm::sdsm::fit(in, ext, calm, fo);
        float lo[3] = {jc.sphereLo[0], jc.sphereLo[1], jc.sphereLo[2]}, hi[3] = {jc.sphereHi[0], jc.sphereHi[1], jc.sphereHi[2]};
        if (fitted) {
            lo[0] = fo.lo[0];
            lo[1] = fo.lo[1];
            hi[0] = fo.hi[0];
            hi[1] = fo.hi[1];
        }
        r.info[0] = fitted ? 1.0f : 0.0f;
        r.info[1] = static_cast<float>(static_cast<std::uint32_t>(fo.fail));
        r.info[2] = fo.margin;
        r.info[3] = fo.sun;
        r.aux[0] = fo.dp;
        r.aux[1] = fo.angle;
        std::memcpy(r.lo, lo, sizeof lo);
        std::memcpy(r.hi, hi, sizeof hi);
        std::memcpy(r.view, jc.view, sizeof r.view);
        float snap[2];
        buildMatrices(&jc.view[0][0], lo, hi, size, jc.slice[2], &r.proj[0][0], &r.vp[0][0], &r.tex[0][0], snap);
        r.aux[2] = snap[0];
        r.aux[3] = snap[1];
        for (int a = 0; a < 2; ++a) {
            std::memcpy(&r.ext[a][0], &ext[a].cur, 4);
            std::memcpy(&r.ext[a][1], &ext[a].peak, 4);
            r.ext[a][2] = static_cast<std::uint32_t>(ext[a].calm);
            r.ext[a][3] = 0;
            if (stateOut != nullptr) std::memcpy(stateOut + (c * 2 + a) * 4, r.ext[a], 16);
        }
    }
}

bool invert4(const float m[16], float out[16]) {
    double a[4][8];
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            a[r][c] = m[r * 4 + c];
            a[r][4 + c] = r == c ? 1.0 : 0.0;
        }
    }
    for (int col = 0; col < 4; ++col) {
        int piv = col;
        for (int r = col + 1; r < 4; ++r) {
            if (std::fabs(a[r][col]) > std::fabs(a[piv][col])) piv = r;
        }
        if (std::fabs(a[piv][col]) < 1e-30) return false;
        if (piv != col) {
            for (int c = 0; c < 8; ++c) std::swap(a[piv][c], a[col][c]);
        }
        const double inv = 1.0 / a[col][col];
        for (int c = 0; c < 8; ++c) a[col][c] *= inv;
        for (int r = 0; r < 4; ++r) {
            if (r == col) continue;
            const double f = a[r][col];
            if (f == 0.0) continue;
            for (int c = 0; c < 8; ++c) a[r][c] -= f * a[col][c];
        }
    }
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) out[r * 4 + c] = static_cast<float>(a[r][4 + c]);
    }
    return true;
}

void finalizeMask(const FinalizeIn& in, const float rows[12][4], const float texel[3][4], const float gpuTex[3][16], MaskGpu& out) {
    out = MaskGpu{};
    const int n = static_cast<int>(std::min<std::uint32_t>(in.head[0], 3u));
    float tw[3] = {in.twCpu[0], in.twCpu[1], in.twCpu[2]};
    float depthPerTexel[3] = {texel[0][3], texel[1][3], texel[2][3]};
    for (int c = 0; c < n; ++c) {
        float r[4][4];
        std::memcpy(r, rows[c * 4], sizeof r);
        if ((in.head[1] >> c & 1u) != 0u) {
            // delta = inverse(TEX_e) x TEX_gpu (row-vector product), rows' = delta^T x rows
            float delta[4][4];
            for (int i = 0; i < 4; ++i) {
                for (int k = 0; k < 4; ++k) {
                    delta[i][k] = in.invTex[c][i * 4] * gpuTex[c][k] + in.invTex[c][i * 4 + 1] * gpuTex[c][4 + k] + in.invTex[c][i * 4 + 2] * gpuTex[c][8 + k] + in.invTex[c][i * 4 + 3] * gpuTex[c][12 + k];
                }
            }
            for (int k = 0; k < 4; ++k) {
                for (int j = 0; j < 4; ++j) r[k][j] = delta[0][k] * rows[c * 4][j] + delta[1][k] * rows[c * 4 + 1][j] + delta[2][k] * rows[c * 4 + 2][j] + delta[3][k] * rows[c * 4 + 3][j];
            }
            float r0[3], r2[3];
            for (int k = 0; k < 3; ++k) {
                r0[k] = r[0][k] * in.scale[k];
                r2[k] = r[2][k] * in.scale[k];
            }
            const float size = texel[c][0];
            const float uvPerWorld = std::max(std::sqrt(r0[0] * r0[0] + r0[1] * r0[1] + r0[2] * r0[2]), 1e-12f);
            tw[c] = 1.0f / (uvPerWorld * size);
            depthPerTexel[c] = std::sqrt(r2[0] * r2[0] + r2[1] * r2[1] + r2[2] * r2[2]) * tw[c];
        }
        std::memcpy(out.cascade[c * 4], r, sizeof r);
    }
    for (int c = 0; c < n; ++c) {
        out.texel[c][0] = texel[c][0];
        out.texel[c][1] = texel[c][1];
        out.texel[c][2] = in.soft[3] * std::clamp(tw[0] / tw[c], 0.5f, 1.0f);
        out.texel[c][3] = depthPerTexel[c];
        out.softR[c] = in.soft[0] > 0.0f ? std::clamp(in.soft[0] / std::max(tw[c], 1e-3f), in.soft[1], in.soft[2]) : 0.0f;
    }
}

}  // namespace rvk::enh::sdsmfit
