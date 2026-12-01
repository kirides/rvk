// Enhanced shadows (src/enh/shadows.*, src/engine/shadow_maps.*, docs/research/shadows.md): the engine's split formula and
// the hardware depth of a cascade's quad back to depth-map units.

#include <cmath>
#include <cstring>

#include "d3d9/scene.h"
#include "engine/shadow_maps.h"
#include "enh/rt_shadows.h"
#include "enh/sdsm_fit.h"
#include "enh/shadows.h"
#include "test.h"

using namespace rvk;

TEST(shadows_engine_split_formula) {
    // High: 3 cascades, range 7500, factor 0.4 -> 1 / 1012 / 2230 (the splits rvk.log measured)
    namespace sm = engine::shadowmaps;
    CHECK(std::fabs(sm::splitStart(7500.0f, 0.4f, 0, 3) - 1.0f) < 1e-3f);
    CHECK(std::fabs(sm::splitStart(7500.0f, 0.4f, 1, 3) - 1012.0f) < 2.0f);
    CHECK(std::fabs(sm::splitStart(7500.0f, 0.4f, 2, 3) - 2230.0f) < 2.0f);
    // Medium: 5000, 0.65 -> 1090 / 2269
    CHECK(std::fabs(sm::splitStart(5000.0f, 0.65f, 1, 3) - 1090.0f) < 2.0f);
    CHECK(std::fabs(sm::splitStart(5000.0f, 0.65f, 2, 3) - 2269.0f) < 2.0f);
}

TEST(shadows_minimal_sphere_covers_slice) {
    namespace sm = engine::shadowmaps;
    for (float tx : {0.6f, 1.0f, 1.8f}) {
        for (float ty : {0.5f, 0.75f, 1.0f}) {
            const float n = 1.0f, f = 1347.0f;
            const sm::SliceSphere s = sm::minimalSphere(tx, ty, n, f);
            CHECK(s.centreZ >= n && s.centreZ <= f);
            // every corner of the slice lies inside the sphere, and the farthest sits ON it
            float maxd = 0.0f;
            for (float z : {n, f})
                for (float sx : {-1.0f, 1.0f})
                    for (float sy : {-1.0f, 1.0f}) {
                        const float dx = sx * tx * z, dy = sy * ty * z, dz = z - s.centreZ;
                        maxd = std::fmax(maxd, std::sqrt(dx * dx + dy * dy + dz * dz));
                    }
            CHECK(std::fabs(maxd - s.radius) < 1e-3f * s.radius);
            // never larger than the sphere around the far plane's centre
            const float k = tx * tx + ty * ty;
            CHECK(s.radius <= std::fmax(f * std::sqrt(k), std::sqrt((f - n) * (f - n) + n * n * k)) + 1e-3f);
        }
    }
}

TEST(shadows_hardware_z_to_depth_map) {
    // a D3D left-handed perspective projection, near 25, far 60000 (High): z' = (z f / (f - n) - n f / (f - n)) / z
    d3d9::scene::Mat4 p{};
    const float n = 25.0f, f = 60000.0f;
    p.at(0, 0) = 1.0f;
    p.at(1, 1) = 1.7f;
    p.at(2, 2) = f / (f - n);
    p.at(2, 3) = 1.0f;
    p.at(3, 2) = -n * f / (f - n);
    for (float z : {1012.0f, 2230.0f, 7500.0f}) {
        const float hw = (z * p.at(2, 2) + p.at(3, 2)) / z;
        float d = 0.0f;
        CHECK(enh::viewDepthOfHardwareZ(p, hw, f, d));
        CHECK(std::fabs(d * f - z) < z * 1e-3f);
    }
    float d = 0.0f;
    d3d9::scene::Mat4 ortho = d3d9::scene::Mat4::identity();
    CHECK(!enh::viewDepthOfHardwareZ(ortho, 0.5f, f, d));
}

TEST(shadows_rt_mode_ranges) {
    // the ray-traced range replaces the enhanced cascades 0 (1 / 1347 units) and 1 (up to 2945): near 15 m, extended 35 m
    CHECK(enh::RtShadows::modeRangeMetres(0) == 0.0f);
    CHECK(enh::RtShadows::modeRangeMetres(1) == 15.0f);
    CHECK(enh::RtShadows::modeRangeMetres(2) == 35.0f);
    CHECK(sizeof(enh::RtShadowParams) == 96);
}

// ---- SDSM fit math (shadows.md 8.9) ----

namespace {
engine::shadowmaps::SdsmFrame emptySdsm() {
    engine::shadowmaps::SdsmFrame f;
    for (auto& b : f.bounds) {
        b[0] = 1.0f;
        b[1] = -1.0f;
        b[2] = 1.0f;
        b[3] = -1.0f;
    }
    return f;
}
int binOf(const engine::shadowmaps::SdsmFrame& f, float z) {
    return static_cast<int>(std::floor(std::log(z / f.zMin) * static_cast<float>(f.kBins) / std::log(f.zMax / f.zMin)));
}
}  // namespace

TEST(sdsm_merge_takes_the_bins_of_the_slice) {
    namespace sm = engine::shadowmaps;
    sm::SdsmFrame f = emptySdsm();
    const auto put = [&](float z, float x0, float x1, float y0, float y1) {
        float* b = f.bounds[binOf(f, z)];
        b[0] = x0;
        b[1] = x1;
        b[2] = y0;
        b[3] = y1;
    };
    put(100.0f, -10.0f, 10.0f, 0.0f, 5.0f);
    put(500.0f, -50.0f, 20.0f, -8.0f, 30.0f);
    put(5000.0f, -900.0f, 700.0f, -400.0f, 650.0f);
    // a slice 1 .. 1347 sees the first two bins, not the far one
    const sm::sdsm::Bounds a = sm::sdsm::merge(f, 1.0f, 1347.0f);
    CHECK(a.any && a.minX == -50.0f && a.maxX == 20.0f && a.minY == -8.0f && a.maxY == 30.0f);
    CHECK(a.zLo <= 100.0f && a.zHi > 500.0f && a.zHi < 1347.0f * 1.2f);
    // the far slice only the last
    const sm::sdsm::Bounds b = sm::sdsm::merge(f, 2945.0f, 10000.0f);
    CHECK(b.any && b.minX == -900.0f && b.maxY == 650.0f);
    // a slice between the two groups is empty; so is one before the data's range
    CHECK(!sm::sdsm::merge(f, 1200.0f, 2000.0f).any);
    CHECK(!sm::sdsm::merge(f, 0.0f, 5.0f).any);
    // the bin edges are log spaced: edge 0 = zMin, edge kBins = zMax
    CHECK(std::fabs(sm::sdsm::binEdge(f, 0) - f.zMin) < 1e-3f);
    CHECK(std::fabs(sm::sdsm::binEdge(f, sm::SdsmFrame::kBins) - f.zMax) < 1e-1f);
}

TEST(sdsm_extent_steps_and_hysteresis) {
    namespace sm = engine::shadowmaps;
    // the grid: 2^(k / 16), never below the value, within 4.4 % above it
    for (float v : {1.0f, 37.5f, 1234.5f, 31303.0f}) {
        const float q = sm::sdsm::quantUp(v);
        CHECK(q >= v * 0.9999f && q <= v * 1.0443f);
        CHECK(std::fabs(sm::sdsm::quantUp(q) - q) < 1e-4f * q);  // idempotent: a grid value stays
    }
    sm::sdsm::Axis a;
    const float e0 = sm::sdsm::step(a, 1000.0f, 10);
    CHECK(e0 >= 1000.0f);
    // smaller needs keep the extent (the texel grid stays constant) for `calm` frames
    for (int i = 0; i < 9; ++i) CHECK(sm::sdsm::step(a, 800.0f, 10) == e0);
    // the 10th calm frame shrinks it to the grid value above the window's largest need
    const float e1 = sm::sdsm::step(a, 800.0f, 10);
    CHECK(e1 < e0 && e1 >= 800.0f && e1 <= 800.0f * 1.0443f);
    // growth is immediate and resets the window
    const float e2 = sm::sdsm::step(a, 1500.0f, 10);
    CHECK(e2 >= 1500.0f && e2 <= 1500.0f * 1.0443f);
    // a need that wobbles inside the window never shrinks below its peak
    sm::sdsm::Axis w;
    sm::sdsm::step(w, 1000.0f, 6);
    float last = 0.0f;
    for (int i = 0; i < 40; ++i) last = sm::sdsm::step(w, i % 3 == 0 ? 990.0f : 700.0f, 6);
    CHECK(last >= 990.0f);
}

TEST(sdsm_fit_whole_cascade) {
    namespace sm = engine::shadowmaps;
    sm::SdsmFrame d = emptySdsm();
    for (int i = 0; i < 3; ++i) d.lightA[i * 4] = 1.0f;  // identity basis
    d.tanX = 1.0f;
    d.tanY = 0.6f;
    d.axes[0] = d.axes[4] = d.axes[8] = 1.0f;
    float* b = d.bounds[binOf(d, 500.0f)];
    b[0] = -300.0f;
    b[1] = 200.0f;
    b[2] = -100.0f;
    b[3] = 400.0f;
    sm::sdsm::FitIn in;
    in.data = &d;
    in.n = 1.0f;
    in.f = 1347.0f;
    std::memcpy(in.lightA, d.lightA, sizeof in.lightA);
    std::memcpy(in.axes, d.axes, sizeof in.axes);
    in.tanX = d.tanX;
    in.tanY = d.tanY;
    in.size = 4096;
    in.sphereLo[0] = in.sphereLo[1] = -2000.0f;
    in.sphereHi[0] = in.sphereHi[1] = 2000.0f;
    sm::sdsm::Axis ext[2];
    sm::sdsm::FitOut out;
    CHECK(sm::sdsm::fit(in, ext, 90, out));
    // the box contains the visible bounds plus the margin and is smaller than the sphere's
    CHECK(out.lo[0] <= -300.0f - 30.0f && out.hi[0] >= 200.0f + 30.0f && out.lo[1] <= -100.0f - 30.0f && out.hi[1] >= 400.0f + 30.0f);
    CHECK(out.hi[0] - out.lo[0] < 4000.0f && out.hi[1] - out.lo[1] < 4000.0f);
    // the sides are within 2:1 and the centre sits on whole texels of the extent
    const float sx = out.hi[0] - out.lo[0], sy = out.hi[1] - out.lo[1];
    CHECK(sx >= sm::sdsm::kMinAspect * sy * 0.999f && sy >= sm::sdsm::kMinAspect * sx * 0.999f);
    const float texel = sx / 4096.0f, c = 0.5f * (out.lo[0] + out.hi[0]);
    CHECK(std::fabs(c / texel - std::round(c / texel)) < 1e-2f);
    // the same inputs give the same box (the grid does not walk), a camera that moved widens it
    sm::sdsm::FitOut again;
    CHECK(sm::sdsm::fit(in, ext, 90, again) && again.lo[0] == out.lo[0] && again.hi[1] == out.hi[1]);
    in.pos[0] = 100.0f;
    sm::sdsm::FitOut moved;
    CHECK(sm::sdsm::fit(in, ext, 90, moved) && moved.margin > out.margin);
    // fallbacks: a turned sun, another field of view, a camera that jumped, an empty slice
    in.pos[0] = 0.0f;
    sm::sdsm::FitIn sun = in;
    sun.lightA[1] = 0.01f;  // a small turn: still an sdsm fit, the margin grows by turn * 1.5 * f
    sm::sdsm::FitOut turned;
    CHECK(sm::sdsm::fit(sun, ext, 90, turned) && turned.sun > 0.0099f && turned.margin > again.margin + 0.01f * 1.5f * 1347.0f * 0.99f);
    sun.lightA[1] = 0.1f;
    CHECK(!sm::sdsm::fit(sun, ext, 90, out) && out.fail == sm::sdsm::FitFail::Sun);
    sm::sdsm::FitIn fov = in;
    fov.tanX = 1.2f;
    CHECK(!sm::sdsm::fit(fov, ext, 90, out) && out.fail == sm::sdsm::FitFail::Fov);
    sm::sdsm::FitIn jump = in;
    jump.pos[2] = 1000.0f;
    CHECK(!sm::sdsm::fit(jump, ext, 90, out) && out.fail == sm::sdsm::FitFail::Motion);
    sm::sdsm::FitIn empty = in;
    empty.n = 3000.0f;
    empty.f = 9000.0f;
    CHECK(!sm::sdsm::fit(empty, ext, 90, out) && out.fail == sm::sdsm::FitFail::Empty);
}

TEST(sdsm_snap_and_margin) {
    namespace sm = engine::shadowmaps;
    CHECK(std::fabs(sm::sdsm::snap(10.4f, 1.0f) - 10.0f) < 1e-6f);
    CHECK(std::fabs(sm::sdsm::snap(10.6f, 1.0f) - 11.0f) < 1e-6f);
    // the snapped centre is a whole number of texels, whatever the extent (the box of a constant extent walks on one grid)
    const float texel = 1.03f;
    for (float c : {-345.67f, 0.01f, 9999.9f}) {
        const float s = sm::sdsm::snap(c, texel);
        CHECK(std::fabs(s / texel - std::round(s / texel)) < 1e-3f);
    }
    // the margin grows with the camera's motion since the reduction and the slice's far end
    const float still = sm::sdsm::margin(0.0f, 0.0f, 1347.0f, 30.0f, 0.01f);
    const float moved = sm::sdsm::margin(50.0f, 0.05f, 1347.0f, 30.0f, 0.01f);
    CHECK(still > 30.0f && moved > still + 50.0f + 0.05f * 1347.0f - 1.0f);
    // axes: no turn = 0, a quarter turn about y = pi / 2 on the axes that move
    const float id[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    const float turn[9] = {0, 0, 1, 0, 1, 0, -1, 0, 0};
    CHECK(sm::sdsm::axesAngle(id, id) < 1e-3f);
    CHECK(std::fabs(sm::sdsm::axesAngle(id, turn) - 1.5707963f) < 1e-3f);
}

TEST(shadows_soft_params) {
    // the sun's cone: penumbra width per unit of blocker distance = 2 tan(half angle); a 0.6 degree half angle = 0.0209
    const float texel[3] = {1.2f, 2.6f, 8.9f};  // the enhanced cascades' world texels (shadows.md 4)
    const enh::SoftParams p = enh::softParams(0.6f, texel);
    CHECK(std::fabs(p.scale - 2.0f * std::tan(0.6f * 3.14159265f / 180.0f)) < 1e-6f);
    CHECK(std::fabs(p.scale - 0.02094f) < 1e-4f);
    // a 15 m caster throws a 0.5 * 0.0209 * 1500 = 15.7 units half penumbra: 13 texels at cascade 0, 6 at cascade 1, the minimum at cascade 2
    CHECK(std::fabs(p.searchRadius[0] - 13.09f) < 0.1f);
    CHECK(std::fabs(p.searchRadius[1] - 6.04f) < 0.1f);
    CHECK(p.searchRadius[2] == enh::kSoftSearchMin);
    // the radius is clamped (a huge sun, a tiny texel) and grows with the sun's size
    const float fine[3] = {0.05f, 0.05f, 0.05f};
    for (float r : enh::softParams(2.0f, fine).searchRadius) CHECK(r == enh::kSoftSearchMax);
    CHECK(enh::softParams(1.0f, texel).searchRadius[1] > enh::softParams(0.3f, texel).searchRadius[1]);
    // a zero or negative texel size does not divide by zero
    const float zero[3] = {0.0f, -1.0f, 0.0f};
    for (float r : enh::softParams(0.6f, zero).searchRadius) CHECK(std::isfinite(r) && r <= enh::kSoftSearchMax);
    // the half angle is clamped to a sane range
    CHECK(enh::softParams(-5.0f, texel).scale > 0.0f);
    CHECK(enh::softParams(90.0f, texel).scale < 0.4f);
}

// ---- the same-frame GPU fit (enh/sdsm_fit, shaders/shadows/sdsm_fit.comp.hlsl; shadows.md 10.3) ----

TEST(sdsm_gpu_words_round_trip) {
    namespace sf = enh::sdsmfit;
    for (float v : {0.0f, -0.0f, 1.0f, -1.0f, 123.456f, -98765.4f, 1e-6f}) {
        const float back = sf::decode(sf::encode(v));
        CHECK(std::memcmp(&back, &v, sizeof v) == 0);
    }
    // the encoding preserves order (the reduction takes maxima of the words)
    CHECK(sf::encode(-2.0f) < sf::encode(-1.0f) && sf::encode(-1.0f) < sf::encode(0.5f) && sf::encode(0.5f) < sf::encode(7.0f));
    // a read-back reduction re-encodes to what the pass writes: an empty bin is four zero words, the others decode to the same bounds
    engine::shadowmaps::SdsmFrame d = emptySdsm();
    float* b = d.bounds[17];
    b[0] = -30.5f;
    b[1] = 12.25f;
    b[2] = -4.0f;
    b[3] = 99.0f;
    std::uint32_t w[sf::kBinWords];
    sf::encodeBins(d, w);
    CHECK(w[0] == 0 && w[1] == 0 && w[2] == 0 && w[3] == 0);
    CHECK(sf::decode(w[17 * 4]) == 12.25f && -sf::decode(w[17 * 4 + 1]) == -30.5f && sf::decode(w[17 * 4 + 2]) == 99.0f && -sf::decode(w[17 * 4 + 3]) == -4.0f);
}

namespace {
// a job of one fitted cascade: identity light basis, a bin of visible pixels, the sphere box around it
enh::sdsmfit::Job syntheticJob(engine::shadowmaps::SdsmFrame& d, std::uint32_t* words) {
    namespace sf = enh::sdsmfit;
    d = emptySdsm();
    float* b = d.bounds[binOf(d, 500.0f)];
    b[0] = -300.0f;
    b[1] = 200.0f;
    b[2] = -100.0f;
    b[3] = 400.0f;
    sf::encodeBins(d, words);
    sf::Job j{};
    j.head[0] = 2;
    j.head[2] = 90;
    j.head[3] = 4096;
    for (int i = 0; i < 3; ++i) {
        j.redA[i][i] = 1.0f;
        j.redAxes[i][i] = 1.0f;
        j.curAxes[i][i] = 1.0f;
    }
    j.redT[3] = d.zMin;
    j.redPos[3] = d.zMax;
    j.redTan[0] = j.curTan[0] = 1.0f;
    j.redTan[1] = j.curTan[1] = 0.6f;
    const float slices[2][2] = {{1.0f, 1347.0f}, {2945.0f, 10000.0f}};  // the second sees no pixel: the sphere's box
    for (int c = 0; c < 2; ++c) {
        sf::JobCascade& jc = j.c[c];
        jc.slice[0] = slices[c][0];
        jc.slice[1] = slices[c][1];
        jc.slice[2] = 1e-4f + 3e-5f * static_cast<float>(c);
        jc.slice[3] = 1.0f;
        // a rotated light view with the camera far from the world origin
        const float ang = 0.7f;
        const float cs = std::cos(ang), sn = std::sin(ang);
        const float v[16] = {cs, 0, -sn, 0, 0, 1, 0, 0, sn, 0, cs, 0, 123456.0f, -4321.0f, 7777.0f, 1};
        std::memcpy(jc.view, v, sizeof v);
        for (int k = 0; k < 2; ++k) {
            jc.sphereLo[k] = -2000.0f * static_cast<float>(c + 1);
            jc.sphereHi[k] = 2000.0f * static_cast<float>(c + 1);
        }
        jc.sphereLo[2] = -100000.0f;
        jc.sphereHi[2] = 3000.0f;
    }
    // the reduction's light basis is the first cascade's view
    for (int i = 0; i < 3; ++i) {
        for (int k = 0; k < 3; ++k) j.redA[i][k] = j.c[0].view[i][k];
        j.redT[i] = j.c[0].view[3][i];
    }
    j.c[1].slice[3] = 1.0f;
    return j;
}
}  // namespace

TEST(sdsm_same_frame_margin_is_sampling_stride_plus_filter_reach) {
    namespace sf = enh::sdsmfit;
    namespace sm = engine::shadowmaps;
    sm::SdsmFrame d;
    std::uint32_t words[sf::kBinWords];
    sf::Job legacy = syntheticJob(d, words);
    legacy.head[1] = sf::kJobStateFromJob;
    sf::Out outLegacy;
    sf::cpuFit(legacy, words, nullptr, outLegacy, nullptr);
    // the late CPU path's margin: 30 cm + 1 % of the slice's far end (the pose delta is 0 in the synthetic job)
    CHECK(std::fabs(outLegacy.c[0].info[2] - (30.0f + 0.01f * 1347.0f)) < 1e-3f);
    sf::Job same = syntheticJob(d, words);
    same.head[1] = sf::kJobStateFromJob | sf::kJobMargin;
    const float pixelTan = 2.0f * 1.0f / 1600.0f;  // a 1600 px wide depth, tanX 1
    same.curAxes[0][3] = sf::kSameFixedCm;
    same.curAxes[1][3] = sf::sameRelative(pixelTan, 2);
    same.curAxes[2][3] = sf::kSameFilterTexels;
    sf::Out outSame;
    sf::cpuFit(same, words, nullptr, outSame, nullptr);
    const float sphereTexel = 4000.0f / 4096.0f;  // cascade 0's sphere box side / map size
    const float want = sf::kSameFixedCm + sf::kSameFilterTexels * sphereTexel + 3.0f * pixelTan * 1347.0f;
    CHECK(std::fabs(outSame.c[0].info[2] - want) < 1e-3f);
    CHECK(outSame.c[0].info[2] < 0.5f * outLegacy.c[0].info[2]);  // well below the legacy 43.5 cm
    // the tighter margin gives a box that is not wider
    CHECK(outSame.c[0].hi[0] - outSame.c[0].lo[0] <= outLegacy.c[0].hi[0] - outLegacy.c[0].lo[0]);
    // the flag unset keeps the legacy numbers whatever the job's w components hold
    sf::Job unflagged = same;
    unflagged.head[1] = sf::kJobStateFromJob;
    sf::Out outUn;
    sf::cpuFit(unflagged, words, nullptr, outUn, nullptr);
    CHECK(outUn.c[0].info[2] == outLegacy.c[0].info[2]);
}

TEST(sdsm_gpu_cpu_reference_is_the_fit_and_the_engine_matrices) {
    namespace sf = enh::sdsmfit;
    namespace sm = engine::shadowmaps;
    sm::SdsmFrame d;
    std::uint32_t words[sf::kBinWords];
    sf::Job job = syntheticJob(d, words);
    job.head[1] = sf::kJobStateFromJob;
    sf::Out out;
    sf::cpuFit(job, words, nullptr, out, nullptr);
    CHECK(out.head[0] == 2);
    const sf::Result& r0 = out.c[0];
    CHECK(r0.info[0] == 1.0f && r0.info[1] == 0.0f);  // fitted
    CHECK(out.c[1].info[0] == 0.0f && out.c[1].info[1] == static_cast<float>(sf::kEmpty));  // nothing visible in 2945 .. 10000: the sphere's box
    CHECK(out.c[1].lo[0] == -4000.0f && out.c[1].hi[1] == 4000.0f && out.c[1].hi[2] == 3000.0f);
    // the same inputs through sdsm::fit directly
    sm::sdsm::FitIn in;
    in.data = &d;
    in.n = 1.0f;
    in.f = 1347.0f;
    for (int i = 0; i < 3; ++i) {
        for (int k = 0; k < 3; ++k) {
            in.lightA[i * 3 + k] = job.c[0].view[i][k];
            in.axes[i * 3 + k] = i == k ? 1.0f : 0.0f;
        }
        in.lightT[i] = job.c[0].view[3][i];
    }
    d.zMin = job.redT[3];
    for (int i = 0; i < 3; ++i) {
        for (int k = 0; k < 3; ++k) d.lightA[i * 3 + k] = job.redA[i][k];
        d.lightT[i] = job.redT[i];
        d.axes[i * 4] = 1.0f;
    }
    d.tanX = 1.0f;
    d.tanY = 0.6f;
    in.tanX = 1.0f;
    in.tanY = 0.6f;
    in.size = 4096;
    in.sphereLo[0] = in.sphereLo[1] = -2000.0f;
    in.sphereHi[0] = in.sphereHi[1] = 2000.0f;
    sm::sdsm::Axis ext[2];
    sm::sdsm::FitOut fo;
    CHECK(sm::sdsm::fit(in, ext, 90, fo));
    CHECK(fo.lo[0] == r0.lo[0] && fo.hi[0] == r0.hi[0] && fo.lo[1] == r0.lo[1] && fo.hi[1] == r0.hi[1]);
    CHECK(r0.hi[0] - r0.lo[0] < 4000.0f);
    // the engine's matrices: the texture matrix = V x P x bias (the engine's `tex = bias; tex *= P; tex *= V` multiplies from the left), the box's x / y span [-1, 1]
    // in the projection, the snap puts the world origin on the texel grid of the [-1, 1] range
    const float* v = &r0.view[0][0];
    const float* p = &r0.proj[0][0];
    CHECK(std::fabs(p[0] * (r0.hi[0] - r0.lo[0]) - 2.0f) < 1e-4f && std::fabs(p[5] * (r0.hi[1] - r0.lo[1]) - 2.0f) < 1e-4f);
    CHECK(std::fabs(p[10] * (r0.hi[2] - r0.lo[2]) - 1.0f) < 1e-5f);
    const float texelNdc = 2.0f / 4096.0f;
    const float ox = v[12] * p[0] + p[12], oy = v[13] * p[5] + p[13];  // the world origin in the box's NDC
    CHECK(std::fabs(ox / texelNdc - std::round(ox / texelNdc)) < 0.02f && std::fabs(oy / texelNdc - std::round(oy / texelNdc)) < 0.02f);
    float bias[16];
    {
        for (int i = 0; i < 16; ++i) bias[i] = i % 5 == 0 ? 1.0f : 0.0f;
        bias[0] = 0.5f;
        bias[5] = -0.5f;
        bias[12] = bias[13] = 0.5f / 4096.0f + 0.5f;
        bias[14] = -1e-4f;
    }
    // a world point through the camera's clip transform and through the texture matrix: uv = clip * (0.5, -0.5) + 0.5 (+ the half texel), depth = clip z - bias
    const float w[4] = {5000.0f, 123.0f, -2500.0f, 1.0f};
    const auto row = [](const float* m, const float* x, float o[4]) {
        for (int k = 0; k < 4; ++k) o[k] = x[0] * m[k] + x[1] * m[4 + k] + x[2] * m[8 + k] + x[3] * m[12 + k];
    };
    float clip[4], tex[4];
    row(&r0.vp[0][0], w, clip);
    row(&r0.tex[0][0], w, tex);
    CHECK(std::fabs(tex[0] - (clip[0] * 0.5f + 0.5f / 4096.0f + 0.5f)) < 2e-4f && std::fabs(tex[1] - (clip[1] * -0.5f + 0.5f / 4096.0f + 0.5f)) < 2e-4f &&
          std::fabs(tex[2] - (clip[2] - 1e-4f)) < 2e-5f);
    // with the state from a buffer: the second fit starts from the first's extents (the state carried), a reset restarts
    std::uint32_t state[32] = {};
    job.head[1] = 0;
    sf::Out a, b;
    std::uint32_t next[32] = {};
    sf::cpuFit(job, words, state, a, next);
    sf::cpuFit(job, words, next, b, nullptr);
    CHECK(a.c[0].lo[0] == b.c[0].lo[0] && a.c[0].hi[1] == b.c[0].hi[1]);  // the same inputs: the same box (the extent grid does not walk)
    CHECK(b.c[0].ext[0][2] == 1u && a.c[0].ext[0][2] == 0u);  // the calm window counts: 0 after the growth, 1 on the repeat
    job.head[1] = sf::kJobReset;
    sf::Out reset;
    sf::cpuFit(job, words, next, reset, nullptr);
    CHECK(reset.c[0].ext[0][2] == 0u);
}

// S3 (shadows.md 10.4): the mask's finalize turns the engine's rows (D x TEX_e, transposed) into D x TEX_gpu without knowing D
TEST(sdsm_finalize_rows_follow_the_gpu_texture_matrix) {
    namespace sf = rvk::enh::sdsmfit;
    const float view[16] = {1, 0, 0, 0, 0, 0, 1, 0, 0, -1, 0, 0, 120, -40, 15, 1};
    float projE[16], vpE[16], texE[16], snapE[2], projG[16], vpG[16], texG[16], snapG[2];
    const float loE[3] = {-800, -700, -2000}, hiE[3] = {900, 800, 3000}, loG[3] = {-300, -250, -2000}, hiG[3] = {350, 420, 3000};
    sf::buildMatrices(view, loE, hiE, 2048, 0.001f, projE, vpE, texE, snapE);
    sf::buildMatrices(view, loG, hiG, 2048, 0.001f, projG, vpG, texG, snapG);
    // D: an arbitrary invertible affine map (clip -> world); rows convention: row k of R = column k of D x TEX
    const float D[16] = {2, 0.1f, 0, 0, 0, 3, 0.2f, 0, 0.3f, 0, 1.5f, 0, 10, -5, 4, 1};
    const auto mul = [](const float* a, const float* b, float* o) {
        for (int i = 0; i < 4; ++i)
            for (int k = 0; k < 4; ++k) o[i * 4 + k] = a[i * 4] * b[k] + a[i * 4 + 1] * b[4 + k] + a[i * 4 + 2] * b[8 + k] + a[i * 4 + 3] * b[12 + k];
    };
    float mE[16], mG[16];
    mul(D, texE, mE);
    mul(D, texG, mG);
    float rows[12][4]{}, texel[3][4]{};
    for (int k = 0; k < 4; ++k)
        for (int j = 0; j < 4; ++j) rows[k][j] = mE[j * 4 + k];
    for (int c = 0; c < 3; ++c) { texel[c][0] = 2048; texel[c][1] = 1.0f / 2048; texel[c][2] = 1; texel[c][3] = 1; }
    sf::FinalizeIn in{};
    in.head[0] = 1;
    in.head[1] = 1;
    in.scale[0] = in.scale[1] = in.scale[2] = 0.001f;
    in.soft[3] = 1.0f;
    in.twCpu[0] = 1.0f;
    CHECK(sf::invert4(texE, in.invTex[0]));
    float gpuTex[3][16]{};
    std::memcpy(gpuTex[0], texG, sizeof texG);
    sf::MaskGpu out;
    sf::finalizeMask(in, rows, texel, gpuTex, out);
    float worst = 0.0f;
    for (int k = 0; k < 4; ++k)
        for (int j = 0; j < 4; ++j) worst = std::max(worst, std::fabs(out.cascade[k][j] - mG[j * 4 + k]) / std::max(1.0f, std::fabs(mG[j * 4 + k])));
    CHECK(worst < 2e-5f);
    // a cascade not on the GPU keeps the CPU's rows
    in.head[1] = 0;
    sf::finalizeMask(in, rows, texel, gpuTex, out);
    CHECK(std::memcmp(out.cascade, rows, sizeof(float) * 16) == 0);
}
