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
// bit 2: the margin's constant terms come from the job (curAxes rows' w: fixed cm, per-f share, filter texels) instead of the CPU path's 30 cm + 1 % of f (S4, shadows.md 10.5)
inline constexpr std::uint32_t kJobMargin = 4u;
// The same-frame margin (shadows.md 10.5): the reduction is this frame's, so the pose delta, the motion and the sun terms are 0 and what the margin still covers is
//  - the reduction's sampling: every kStride-th pixel of the depth in x / y, unprojected at the unjittered pixel centre: the bounds miss a pixel up to (kStride - 1) pixels
//    beyond the last sample, the sample's own half pixel and the FSR jitter's half pixel: kStride + 1 pixel footprints at the slice's far end (`pixelTan` x f, per f);
//  - the filter beyond the receivers: the mask's PCF grid reaches up to 4 texels (taps 4x4, taps <= 1 texel apart, + the gather's own texel) outside the last receiver pixel;
//  - a floor for the depth reconstruction (float position error of the unprojection, 24 bit depth at the far end).
// Bins and the engine's snap need no term: merge() takes whole bins (a slice's bounds are never short, up to one bin = 5.4 % deeper than f), and the extent slack of fit() (1 + 3 / size)
// covers the snap's 1.5 texels.
inline constexpr float kSameFixedCm = 2.0f;
inline constexpr float kSameFilterTexels = 4.0f;
inline float sameRelative(float pixelTan, std::uint32_t stride) { return static_cast<float>(stride + 1) * pixelTan; }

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

// ---- S3: the mask's finalize (shaders/shadows/shadow_finalize.comp.hlsl, docs/research/shadows.md 10.4) ----
// The enhanced mask reads the cascade rows the engine's post_SSM draw carries (DepthToShadowMatrix = D x the cascade's texture matrix, built from the engine's sphere
// box) and scalars derived from them. For a cascade on the GPU fit the rows are R_gpu = R_e x (TEX_e^-1 x TEX_gpu) (in the rows convention below) and the scalars are
// recomputed from them; the result is one device block the mask / soft passes read (ShadowBlock::fit) instead of the CPU's rows / texel / softR.
struct FinalizeIn {
    std::uint32_t head[4];   // x cascades (1..3), y bit c = cascade c is on the GPU fit, zw 0
    float scale[4];          // the camera's m00 / F, m11 / F, 1 / F (Shadows::drawMask's `scale`), w 0
    float soft[4];           // x 0.5 * (the sun cone's 2 tan) * the soft caster height (0 = the soft shadow's search radius is not wanted), y search min, z search max, w softness
    float twCpu[4];          // the CPU's texel world size per cascade (used for the cascades that are not on the GPU fit)
    float invTex[3][16];     // per cascade: the inverse of the engine's texture matrix (split +0xa0, rows)
};
static_assert(sizeof(FinalizeIn) == 64 + 3 * 64);
struct MaskGpu {
    float cascade[12][4];    // rows 4c..4c+3 of cascade c's DepthToShadowMatrix (the block's `cascade`, the GPU fit's for the cascades on it)
    float texel[3][4];       // the block's `texel`: x size, y 1 / size, z tap spacing, w shadow depth per texel
    float softR[4];          // the block's `softR`
};
static_assert(sizeof(MaskGpu) == 256);
inline constexpr std::uint32_t kMaskGpuOutCascade = 16, kMaskGpuOutStride = 352, kMaskGpuOutTex = 256;  // Out::c[c].tex's byte offset in Out
// pure CPU reference: block rows (12 x 4) / texel (3 x 4) as the CPU mask pass built them, the fit's texture matrices (3 x 16, rows)
void finalizeMask(const FinalizeIn& in, const float rows[12][4], const float texel[3][4], const float gpuTex[3][16], MaskGpu& out);
// the inverse of a row-major 4x4 (double precision inside); false when singular
bool invert4(const float m[16], float out[16]);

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
