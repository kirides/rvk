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

}  // namespace rvk::enh::sdsmfit
