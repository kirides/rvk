#pragma once

// The same-frame cascade fit on the GPU (latency item 2, stage S2, docs/research/shadows.md 10.3; Full only, nothing consumes the result yet). Two passes at
// AfterDepthPrepass: the SDSM reduction of THIS frame (enh/sdsm, moved to order -170) and `shadows.sdsm_fit` (-160, before the parked cascade replay -150): the
// fit shader (shaders/shadows/sdsm_fit.comp.hlsl, a port of sdsm::fit + the engine's UpdateCamera matrix build) reads the reduction's bins and the inputs the
// UpdateCamera pre-hook collected (engine/shadow_maps GpuFit) and writes a GPU cascade block (box, view / projection / view-projection / texture matrices,
// fit-or-sphere flag, per cascade) and a SECOND view table copy of the cascade slots (4..7 meshes, 8..11 trees) with c0..c3 replaced. The CPU view table is
// not touched. RVK_SDSM_GPU_CHECK=1 additionally runs the same shader on the CPU path's exact inputs (the read-back reduction it used, its pose and state) and
// compares the result with the CPU fit and the engine's own matrices a few frames later (a read-back buffer, never the frame ring). Off = nothing exists.

#include <array>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>

#include "d3d9/device.h"
#include "enh/sdsm.h"
#include "enh/sdsm_fit.h"
#include "engine/shadow_maps.h"
#include "rhi/rhi.h"
#include "shader/abi.h"

namespace rvk::enh {

// mirror of shaders/shadows/sdsm_fit.hlsli SdsmFitPush
struct SdsmFitPush {
    shader::abi::PassPushHeader h;
    std::uint32_t job[2];
    std::uint32_t bins[2];
    std::uint32_t state[2];
    std::uint32_t res[2];
    std::uint32_t table[2];
    std::uint32_t copy[2];
    std::uint32_t misc[4];
};
static_assert(sizeof(SdsmFitPush) == 80 && sizeof(SdsmFitPush) <= shader::abi::kPushConstantBudget);

// mirror of shaders/shadows/shadow_finalize.comp.hlsl ShadowFinalizePush
struct ShadowFinalizePush {
    shader::abi::PassPushHeader h;
    std::uint32_t block[2];
    std::uint32_t params[2];
    std::uint32_t fit[2];
    std::uint32_t res[2];
};
static_assert(sizeof(ShadowFinalizePush) == 48 && sizeof(ShadowFinalizePush) <= shader::abi::kPushConstantBudget);

class SdsmGpu {
public:
    SdsmGpu(d3d9::Device& device, Sdsm& reduction);
    ~SdsmGpu();
    SdsmGpu(const SdsmGpu&) = delete;
    SdsmGpu& operator=(const SdsmGpu&) = delete;

    // render thread (the settings callbacks run at the frame boundary). On: the reduction moves to order -170, the fit pass is registered, the pre-hook collects
    void setActive(bool on, bool check, bool stats = false);  // stats: RVK_SDSM_GPU_CHECK=2, only the same-frame result is read back (box sizes, fallback reasons, extent steps; the fit stays in use)
    bool active() const { return on_; }

    static constexpr int kReductionOrder = -170, kFitOrder = -160;

    // ---- S3 (shadows.md 10.4) ----
    // The CPU's gate (the owned cascades will be drawn lean this frame): asked by the UpdateCamera pre-hook once per cascade update
    void setUseGate(std::function<bool()> gate) { gate_ = std::move(gate); }
    // what the enhanced mask needs of this frame's fit: valid after the fit pass recorded this frame with a cascade on the GPU fit
    struct MaskState {
        std::uint32_t mask = 0;        // bit c = cascade c's draws read the GPU fit's matrices
        float engTex[4][16]{};         // the engine's texture matrices (sphere box) of this frame's update
        std::array<std::uint32_t, 2> out{};  // the fit's Out buffer (read pair)
    };
    bool maskState(MaskState& s) const;
    // records the finalize dispatch (a pass at the current point): `block` = the mask's ShadowBlock in the frame ring (rows / texel as the CPU built them, read at the GPU's time),
    // the result goes to a device block; false = not recorded (the mask keeps the CPU's block). Fills `fit` (ShadowBlock::fit)
    bool finalizeMask(d3d9::Device& device, const rhi::RingAlloc& block, const sdsmfit::FinalizeIn& in, std::uint32_t fit[4]);
    bool useEnabled() const { return use_; }
    // S4: asked once per frame by the fit pass with the number of cascades it would fit: true = the enhanced mask will certainly draw this frame (else no cascade is overwritten)
    void setMaskGate(std::function<bool(int)> gate) { maskGate_ = std::move(gate); }
    // Shadows::replace gave this frame's mask up although the fit overwrote cascades (reason 0: no valid perspective camera, 1: no cascade / depth map): counted
    void noteMaskSkip(int reason);

private:
    static constexpr std::uint32_t kSlots = 4;
    struct Slot {
        std::unique_ptr<rhi::Buffer> readback;  // [same-frame Out][compare Out][second view table]
        std::uint64_t frame = 0;                // Device::frameValue() of the copying frame (0 = free)
        bool hasSame = false, hasCompare = false, hasTable = false;
        engine::shadowmaps::GpuFit fit;         // the CPU path's inputs / results this frame
        std::uint8_t cpuTable[sdsmfit::kTableBlocks * sdsmfit::kTableBlockBytes]{};  // the CPU view table's cascade slots at record time
        bool cpuTableValid = false;
        std::uint32_t cpuTableSet = 0;  // bit b: that block was written in the frame (an unwritten slot holds an older frame's content, nothing draws from it)
    };
    struct Stats;
    void record(d3d9::PassContext& ctx);
    bool ensureResources(rhi::Device& rdev);
    void poll();
    void compare(const Slot& s, const sdsmfit::Out& same, const sdsmfit::Out& cmp, const std::uint8_t* table);
    void report();

    d3d9::Device& dev_;
    Sdsm& reduction_;
    bool on_ = false, check_ = false, rbStats_ = false, failed_ = false, use_ = false, legacyMargin_ = false;
    std::function<bool()> gate_;
    std::function<bool(int)> maskGate_;
    struct MaskFrame {
        std::uint64_t frame = 0;
        MaskState s;
        bool finalized = false;
        rhi::RingAlloc reserved;  // the finalize's FinalizeIn block, claimed by the fit pass
    } maskFrame_;
    std::future<std::unique_ptr<rhi::Pipeline>> finBuild_;
    std::unique_ptr<rhi::Pipeline> finPipeline_;
    std::unique_ptr<rhi::Buffer> maskBuf_;
    std::uint32_t passId_ = 0;
    std::future<std::unique_ptr<rhi::Pipeline>> build_;
    std::unique_ptr<rhi::Pipeline> pipeline_;
    std::unique_ptr<rhi::Buffer> state_, outSame_, outCmp_, tableCopy_;
    std::array<Slot, kSlots> slots_;
    bool stateFresh_ = true;
    std::unique_ptr<Stats> stats_;
};

}  // namespace rvk::enh
