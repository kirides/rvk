#pragma once

// The same-frame cascade fit's data (docs/research/shadows.md 10.3): the records the GPU pass shaders/shadows/sdsm_fit.comp.hlsl reads and writes, and its CPU
// reference. Pure (no device): the unit tests and rvk_rhitest use it. All records are made of float4 / uint4 units (the shader reads them by raw offsets;
// abi_blocks.cpp describes them for the ABI probe).

#include <cstddef>
#include <cstdint>

#include "engine/shadow_maps.h"

namespace rvk::enh::sdsmfit {

inline constexpr int kBins = engine::shadowmaps::SdsmFrame::kBins;
inline constexpr std::uint32_t kBinWords = kBins * 4;

// the extent state of one cascade axis in the state buffer / the job (sdsm::Axis: cur, peak, calm)
struct JobCascade {
    float slice[4];          // n, f, depth bias (split +0xf8), valid (1 / 0)
    float view[4][4];        // the cascade's view = the engine's inverse of the light view (split +0x60): rows, translation in row 3
    float sphereLo[4];       // the minimal sphere's box: xyz (the fallback and the cap; z = the engine's box z)
    float sphereHi[4];
    std::uint32_t ext[2][4]; // per axis: cur, peak (float bits), calm, 0 (the state when the job carries it)
};
static_assert(sizeof(JobCascade) == 144);

struct Job {
    std::uint32_t head[4];   // x = cascades, y = flags (bit 0: the extent state is the job's, bit 1: reset the state buffer), z = calm frames, w = map size
    float redA[3][4];        // the reduction's light basis (world -> light, rows), w 0
    float redT[4];           // xyz translation, w zMin
    float redPos[4];         // xyz camera position at the reduction, w zMax
    float redAxes[3][4];     // camera axes (inverse view rows 0..2)
    float redTan[4];         // tanX, tanY
    float curPos[4];         // the camera of the fit
    float curAxes[3][4];
    float curTan[4];         // tanX, tanY, drift cm, drift rad
    JobCascade c[4];
};
static_assert(sizeof(Job) == 240 + 4 * 144 && sizeof(Job) % 16 == 0);
inline constexpr std::uint32_t kJobStateFromJob = 1u, kJobReset = 2u;

enum Fail : std::uint32_t { kFitted = 0, kSun = 1, kFov = 2, kMotion = 3, kEmpty = 4, kInvalid = 5 };

struct Result {
    float info[4];           // x = 1 when the box is the reduction's (0: the sphere's), y = Fail, z = margin, w = sun turn
    float lo[4];             // the box (x, y fitted or sphere, z the sphere's)
    float hi[4];
    float aux[4];            // dp, angle, the texel snap's fmod x / y
    float view[4][4];        // rows (= the job's view)
    float proj[4][4];        // the engine's camera projection (ortho + snap)
    float vp[4][4];          // view x projection
    float tex[4][4];         // the texture matrix (split +0xa0)
    std::uint32_t ext[2][4]; // the extent state after the fit
};
static_assert(sizeof(Result) == 352);

struct Out {
    std::uint32_t head[4];   // x = cascades
    Result c[4];
};
static_assert(sizeof(Out) == 16 + 4 * 352);

inline constexpr std::uint32_t kStateBytes = 8 * 16;
inline constexpr std::uint32_t kTableBlocks = 8, kTableBlockBytes = 640;

// the reduction's order-preserving word of a float (sdsm_reduce.comp.hlsl sdsmEnc) and back
std::uint32_t encode(float v);
float decode(std::uint32_t u);
// a read-back reduction as the reduction pass's words (empty bins = 0): 128 x 4 words (max x, -x, max y, -y)
void encodeBins(const engine::shadowmaps::SdsmFrame& frame, std::uint32_t words[kBinWords]);

// the engine's matrices of a cascade box (eCShadowMapDirectionalLight2::UpdateCamera 0x5a13e0, as the shader builds them): view rows, the box (lo / hi xyz), the
// map size and the depth bias in; the camera projection, view x projection, the texture matrix and the snap's fmod values out
void buildMatrices(const float view[16], const float lo[3], const float hi[3], int size, float bias, float proj[16], float vp[16], float tex[16], float snap[2]);

// The CPU reference of the pass: every cascade of the job through sdsm::fit + buildMatrices, the extent state from the job (flag bit 0) or `stateIn` (8 uint4:
// cascade c axis a at [c * 2 + a]; null = zero), `bins` = the reduction's words. `stateOut` (optional) gets the new state
void cpuFit(const Job& job, const std::uint32_t* bins, const std::uint32_t* stateIn, Out& out, std::uint32_t* stateOut);

}  // namespace rvk::enh::sdsmfit
