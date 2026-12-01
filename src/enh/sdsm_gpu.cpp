#include "enh/sdsm_gpu.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <format>
#include <string>

#include <spdlog/spdlog.h>

#include "gpuscene/view_table.h"
#include "shader/embedded.h"

namespace rvk::enh {

namespace sf = sdsmfit;
namespace sm = engine::shadowmaps;

struct SdsmGpu::Stats {
    double lastReport = 0.0;
    std::uint64_t passes = 0, noInput = 0, noReduction = 0, noRoom = 0, noTable = 0, compares = 0;
    // the same-frame result (read back with the check): per cascade fits / fallbacks by reason, box sides
    std::uint64_t fits[4]{}, sphere[4][6]{};
    double sideX[4]{}, sideY[4]{}, sphereSide[4]{}, margin[4]{}, sunMax[4]{};
    std::uint64_t sideN[4]{}, extGrow[4]{}, extShrink[4]{};
    int size = 0;
    float lastExt[4][2]{};  // the extent grid values of the previous read-back (changes = the box's size steps)
    // the compare against the CPU fit and the engine's matrices
    std::uint64_t cascades = 0, statusBad = 0, boxBad = 0, snapFlips = 0, marginBad = 0, extBad = 0;
    std::uint64_t matSnapFlips = 0, matSkipped = 0, matChecked = 0, matElems = 0, matExact = 0, matBad = 0;
    std::uint64_t tableCpuPrev = 0, tableChecked = 0, tableColBad = 0, tableRestBad = 0, tableCpuBad = 0, tableCpuChecked = 0, tableCpuUnset = 0;
    double maxBox = 0.0, maxMargin = 0.0, maxExt = 0.0, maxView = 0.0, maxProj = 0.0, maxTex = 0.0, maxVp = 0.0, maxTableCpu = 0.0;
    // S3: cascades on the GPU fit / on the CPU's matrices (by reason), the mask's finalize
    std::uint64_t useGpu = 0, useCpu[6]{}, maskUnfinal = 0, useFrames = 0, finPasses = 0, finCascades = 0, finSkipped = 0;
    std::uint64_t maskSkip[2]{};  // Shadows::replace gave the frame up after the fit overwrote cascades: no camera / no map
    int detail = 0;  // detail lines logged so far (capped)
    struct Hist { std::uint64_t counter = 0; float vp[4][16]{}; bool ok[4]{}; } hist[8];  // the engine's view x projection of the last updates (is the CPU table one frame old?)
};

namespace {

SdsmGpu* g_useOwner = nullptr;  // the instance the UpdateCamera pre-hook asks (one per device)

double steadySeconds() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

float relDiff(float a, float b) { return std::fabs(a - b) / std::max(1.0f, std::max(std::fabs(a), std::fabs(b))); }

bool bitEqual(float a, float b) { return std::memcmp(&a, &b, sizeof a) == 0; }

void floatBits(float v, std::uint32_t& w) { std::memcpy(&w, &v, sizeof w); }

// the job's shared part: the cascades' slices, views, sphere boxes
void fillCascades(sf::Job& j, const sm::GpuFit& fit) {
    j.head[0] = static_cast<std::uint32_t>(std::clamp(fit.count, 0, 4));
    j.head[2] = static_cast<std::uint32_t>(fit.calm);
    for (int c = 0; c < 4; ++c) {
        const sm::GpuFit::Cascade& e = fit.c[c];
        if (!e.valid) continue;
        if (j.head[3] == 0) j.head[3] = static_cast<std::uint32_t>(e.size);
        sf::JobCascade& jc = j.c[c];
        jc.slice[0] = e.n;
        jc.slice[1] = e.f;
        jc.slice[2] = e.bias;
        jc.slice[3] = 1.0f;
        std::memcpy(jc.view, e.view, sizeof jc.view);
        for (int k = 0; k < 3; ++k) {
            jc.sphereLo[k] = e.sphereLo[k];
            jc.sphereHi[k] = e.sphereHi[k];
        }
    }
}

void fillReduction(sf::Job& j, const float lightA[9], const float lightT[3], const float pos[3], const float axes[9], float tanX, float tanY, float zMin, float zMax) {
    for (int i = 0; i < 3; ++i) {
        for (int k = 0; k < 3; ++k) {
            j.redA[i][k] = lightA[i * 3 + k];
            j.redAxes[i][k] = axes[i * 3 + k];
        }
        j.redT[i] = lightT[i];
        j.redPos[i] = pos[i];
    }
    j.redT[3] = zMin;
    j.redPos[3] = zMax;
    j.redTan[0] = tanX;
    j.redTan[1] = tanY;
}

}  // namespace

SdsmGpu::SdsmGpu(d3d9::Device& device, Sdsm& reduction) : dev_(device), reduction_(reduction), stats_(std::make_unique<Stats>()) {}

SdsmGpu::~SdsmGpu() { setActive(false, false); }

void SdsmGpu::setActive(bool on, bool check, bool stats) {
    check = on && check;
    stats = on && stats && !check;
    if (on == on_ && check == check_ && stats == rbStats_) return;
    const bool wasOn = on_;
    on_ = on;
    check_ = check;
    rbStats_ = stats;
    static const bool legacy = [] {
        char e[8]{};
        return GetEnvironmentVariableA("RVK_SDSM_MARGIN", e, sizeof e) > 0 && e[0] == '0';
    }();
    legacyMargin_ = legacy;
    static const bool useOff = [] {
        char e[8]{};
        return GetEnvironmentVariableA("RVK_SDSM_GPU_USE", e, sizeof e) > 0 && e[0] == '0';
    }();
    use_ = on && !check && !useOff;  // (the check compares against the CPU's box: the engine must get it)
    sm::setGpuFit(on, check);
    gpuscene::viewtable().setCascadeOverlay(use_);
    if (use_) {
        g_useOwner = this;
        sm::setGpuUseQuery([]() -> bool {
            SdsmGpu* o = g_useOwner;
            return o != nullptr && o->use_ && o->pipeline_ && o->finPipeline_ && !o->failed_ && o->gate_ && o->gate_() && gpuscene::viewtable().active() && gpuscene::viewtable().ready();
        });
    } else {
        if (g_useOwner == this) g_useOwner = nullptr;
        sm::setGpuUseQuery(nullptr);
    }
    if (!on) {
        if (passId_ != 0) dev_.removePass(passId_);
        passId_ = 0;
        if (wasOn) reduction_.setOrder(0);
        if (build_.valid()) build_.get();
        pipeline_.reset();
        state_.reset();
        outSame_.reset();
        outCmp_.reset();
        tableCopy_.reset();
        if (finBuild_.valid()) finBuild_.get();
        finPipeline_.reset();
        maskBuf_.reset();
        maskFrame_ = {};
        for (Slot& s : slots_) s = {};
        stateFresh_ = true;
        *stats_ = Stats{};
        spdlog::info("enh: shadows: sdsm gpu fit off");
        return;
    }
    if (passId_ == 0) {
        reduction_.setOrder(kReductionOrder);
        passId_ = dev_.addPass(d3d9::inject::Point::AfterDepthPrepass, "shadows.sdsm_fit", [this](d3d9::PassContext& ctx) { record(ctx); }, this, kFitOrder);
    }
    if (check_ || rbStats_) {
        // (slots' read-back buffers are created with the rest at the first record)
        for (Slot& s : slots_) s = {};
    }
    spdlog::info("enh: shadows: sdsm gpu fit on (the reduction of this frame at order {}, the fit at {}{}{})", kReductionOrder, kFitOrder, check_ ? ", check against the CPU fit" : "",
                 use_ ? ", the owned cascades + the mask use it (S3)" : ", compute only: the consumers stay on the CPU path");
}

bool SdsmGpu::ensureResources(rhi::Device& rdev) {
    if (failed_) return false;
    if (!pipeline_) {
        if (!build_.valid()) {
            build_ = std::async(std::launch::async, [dev = &rdev]() {
                rhi::ComputePipelineDesc cd;
                cd.cs.spirv = shader::embedded::spirv("shadows/sdsm_fit.comp");
                cd.cs.dxil = shader::embedded::dxilOnDemand("shadows/sdsm_fit.comp");
                cd.name = "shadows.sdsm_fit";
                return dev->createComputePipeline(cd);
            });
            return false;
        }
        if (build_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return false;
        pipeline_ = build_.get();
        if (!pipeline_) {
            spdlog::error("enh: shadows: the sdsm fit pipeline failed: the CPU fit stays in charge this session");
            failed_ = true;
            return false;
        }
    }
    if (use_ && !finPipeline_) {
        if (!finBuild_.valid()) {
            finBuild_ = std::async(std::launch::async, [dev = &rdev]() {
                rhi::ComputePipelineDesc cd;
                cd.cs.spirv = shader::embedded::spirv("shadows/shadow_finalize.comp");
                cd.cs.dxil = shader::embedded::dxilOnDemand("shadows/shadow_finalize.comp");
                cd.name = "shadows.finalize";
                return dev->createComputePipeline(cd);
            });
        } else if (finBuild_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            finPipeline_ = finBuild_.get();
            if (!finPipeline_) {
                spdlog::error("enh: shadows: the mask finalize pipeline failed: the GPU fit is not consumed this session (compute only)");
                use_ = false;
                gpuscene::viewtable().setCascadeOverlay(false);
            }
        }
    }
    constexpr VkBufferUsageFlags kUsage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (!state_) state_ = rdev.createBuffer({sf::kStateBytes, kUsage, rhi::Memory::Device, "sdsm fit state"});
    if (!outSame_) outSame_ = rdev.createBuffer({sizeof(sf::Out), kUsage, rhi::Memory::Device, "sdsm fit result"});
    if (!outCmp_) outCmp_ = rdev.createBuffer({sizeof(sf::Out), kUsage, rhi::Memory::Device, "sdsm fit check result"});
    if (!tableCopy_) tableCopy_ = rdev.createBuffer({sf::kTableBlocks * sf::kTableBlockBytes, kUsage, rhi::Memory::Device, "sdsm cascade view table"});
    if (!state_ || !outSame_ || !outCmp_ || !tableCopy_) {
        spdlog::error("enh: shadows: the sdsm fit buffers could not be created: the CPU fit stays in charge this session");
        failed_ = true;
        return false;
    }
    if (check_ || rbStats_) {
        for (Slot& s : slots_) {
            if (s.readback) continue;
            s.readback = rdev.createBuffer({2 * sizeof(sf::Out) + sf::kTableBlocks * sf::kTableBlockBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, rhi::Memory::Readback, "sdsm fit read-back"});
            if (!s.readback) {
                spdlog::error("enh: shadows: the sdsm fit read-back could not be created: no check this session");
                check_ = false;
                break;
            }
        }
    }
    return true;
}

void SdsmGpu::record(d3d9::PassContext& ctx) {
    if (ctx.mainView != 1 || !on_ || failed_) return;
    if (check_ || rbStats_) poll();
    if (maskFrame_.s.mask != 0 && !maskFrame_.finalized && maskFrame_.frame != 0 && maskFrame_.frame != dev_.stats().frames) ++stats_->maskUnfinal;  // (the mask never ran its finalize: the engine's own mask / a skipped frame)
    if (maskFrame_.frame != dev_.stats().frames) maskFrame_.s.mask = 0;
    report();
    rhi::Device* rdev = dev_.rhi();
    sm::GpuFit fit;
    if (rdev == nullptr || !sm::takeGpuFit(fit)) {
        ++stats_->noInput;
        return;
    }
    if (!ensureResources(*rdev)) return;
    const rhi::Buffer* bins = nullptr;
    const sm::SdsmFrame* meta = nullptr;
    const bool haveSame = reduction_.recordedThisFrame(bins, meta);
    Slot* slot = nullptr;
    if (check_ || rbStats_) {
        for (Slot& s : slots_) {
            if (s.frame == 0 && s.readback) {
                slot = &s;
                break;
            }
        }
    }
    const bool haveCmp = slot != nullptr && fit.haveData;
    if (!haveSame && !haveCmp) {
        ++stats_->noReduction;
        return;
    }
    rhi::CommandList& cl = ctx.cmd;
    rhi::GameDevice& game = dev_.game();
    gpuscene::ViewTable& vt = gpuscene::viewtable();
    const bool tableOk = vt.active() && vt.ready();
    if (!tableOk) ++stats_->noTable;
    if (stateFresh_) cl.fillBuffer(*state_, 0, sf::kStateBytes, 0);
    cl.bufferBarrier(*state_, rhi::BufferAccess::ShaderWrite);
    cl.bufferBarrier(*outSame_, rhi::BufferAccess::ShaderWrite);
    cl.bufferBarrier(*outCmp_, rhi::BufferAccess::ShaderWrite);
    cl.bufferBarrier(*tableCopy_, rhi::BufferAccess::ShaderWrite);
    cl.bindPipeline(*pipeline_);
    std::uint32_t useMask = 0;  // S3: below
    const auto run = [&](const sf::Job& job, const rhi::Buffer& binsBuf, const std::uint32_t* binsRef, rhi::Buffer& out, bool withTable) {
        rhi::RingAlloc a = game.allocRing(sizeof(sf::Job), 16);
        if (a.ptr == nullptr || a.ref.null()) {
            ++stats_->noRoom;
            return false;
        }
        std::memcpy(a.ptr, &job, sizeof job);
        SdsmFitPush push{};
        push.h.frame = ctx.frameBlock.bits;
        push.h.passId = 1;
        const auto jr = a.ref.pair();
        push.job[0] = jr[0];
        push.job[1] = jr[1];
        push.bins[0] = binsRef[0];
        push.bins[1] = binsRef[1];
        const auto sr = state_->shaderRefRw(0), orr = out.shaderRefRw(0), cr = tableCopy_->shaderRefRw(0);
        push.state[0] = sr[0];
        push.state[1] = sr[1];
        push.res[0] = orr[0];
        push.res[1] = orr[1];
        push.copy[0] = cr[0];
        push.copy[1] = cr[1];
        if (withTable) {
            const auto tr = vt.ref().pair();
            push.table[0] = tr[0];
            push.table[1] = tr[1];
            push.misc[0] = check_ ? 1u : 0u;  // (the copy is only read back by the check)
            if (useMask != 0) {
                const auto rw = vt.refRw();
                push.misc[1] = rw[0];
                push.misc[2] = rw[1];
            }
        }
        (void)binsBuf;
        cl.setPushConstants(&push, sizeof push);
        cl.dispatch(1, 1, 1);
        return true;
    };
    // S3: which cascades the owned draws read from the GPU fit this frame. Eligible = the engine got the sphere box (fit.use), the cascade scopes are all still held (nothing
    // replayed before this pass, so the in-place write comes first) and none of the cascade's scope got a draw that carries its own constants (composed: the CPU's matrices)
    if (use_ && haveSame && tableOk) {
        ++stats_->useFrames;
        const auto pf = dev_.parkedFrame();
        const int count = std::clamp(fit.count, 0, 4);
        const bool parkOk = pf.scopes != 0 && pf.pending == pf.scopes && static_cast<int>(pf.scopes) >= count && count <= 3;
        // everything the mask's finalize needs is claimed NOW, before any cascade is overwritten in place: the pipeline, the result block, the finalize's parameter block in the
        // frame ring, a perspective main camera. Missing anything = every cascade stays on the CPU matrices this frame (the mask then needs no finalize)
        // S4 (shadows.md 10.5): the enhanced mask must be certain to draw this frame (every condition Shadows::replace checks that can be known now): else no cascade is overwritten
        const bool planned = !maskGate_ || maskGate_(count);
        bool finOk = finPipeline_ != nullptr && planned;
        if (finOk && !maskBuf_) {
            maskBuf_ = rdev->createBuffer({sizeof(sf::MaskGpu), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, rhi::Memory::Device, "shadows mask gpu block"});
        }
        finOk = finOk && maskBuf_ != nullptr && dev_.camera().valid;
        maskFrame_.reserved = rhi::RingAlloc{};
        if (finOk) {
            maskFrame_.reserved = game.allocRing(sizeof(sf::FinalizeIn), 16);
            finOk = maskFrame_.reserved.ptr != nullptr && !maskFrame_.reserved.ref.null();
        }
        for (int c = 0; c < count; ++c) {
            if (fit.use && fit.c[c].valid && parkOk && pf.composed[c] == 0 && !finOk) ++stats_->useCpu[planned ? 4 : 5];  // the mask's finalize could not be claimed / the mask will not be drawn by the enhanced pass
            else if (!fit.use) ++stats_->useCpu[0];                           // a check / warm-up frame, or the owned cascades are not on
            else if (!fit.c[c].valid) ++stats_->useCpu[1];               // no sphere box for this cascade
            else if (!parkOk) ++stats_->useCpu[2];                       // the scopes were replayed already / do not match the cascades
            else if (pf.composed[c] != 0) ++stats_->useCpu[3];           // composed draws in the cascade's scope
            else {
                useMask |= 1u << c;
                ++stats_->useGpu;
            }
        }
        if (useMask != 0) {
            cl.bufferBarrier(*vt.buffer(), rhi::BufferAccess::ShaderWrite);  // (the compaction's reads at the frame head are done; the cascades' draws come after the barrier below)
        }
    }
    bool ranSame = false, ranCmp = false;
    if (haveSame) {
        sf::Job j{};
        fillCascades(j, fit);
        j.head[1] = ((fit.cut || stateFresh_) ? sf::kJobReset : 0u) | (useMask << 8) | (legacyMargin_ ? 0u : sf::kJobMargin);
        // the reduction is this frame's: the fit sees no motion; the margin is the same-frame one (sdsm_fit.h: sampling stride + jitter, filter reach, floor)
        fillReduction(j, meta->lightA, meta->lightT, meta->pos, meta->axes, meta->tanX, meta->tanY, meta->zMin, meta->zMax);
        std::memcpy(j.curPos, j.redPos, sizeof j.curPos);
        j.curPos[3] = 0.0f;
        std::memcpy(j.curAxes, j.redAxes, sizeof j.curAxes);
        j.curTan[0] = meta->tanX;
        j.curTan[1] = meta->tanY;
        j.curAxes[0][3] = sf::kSameFixedCm;
        j.curAxes[1][3] = sf::sameRelative(meta->pixelTan, Sdsm::kStride);
        j.curAxes[2][3] = sf::kSameFilterTexels;
        const auto br = bins->shaderRef(0);
        ranSame = run(j, *bins, br.data(), *outSame_, tableOk);
        if (ranSame) stateFresh_ = false;
    }
    if (haveCmp) {
        sf::Job j{};
        fillCascades(j, fit);
        j.head[1] = sf::kJobStateFromJob;
        fillReduction(j, fit.data.lightA, fit.data.lightT, fit.data.pos, fit.data.axes, fit.data.tanX, fit.data.tanY, fit.data.zMin, fit.data.zMax);
        std::memcpy(j.curPos, fit.pos, sizeof fit.pos);
        for (int i = 0; i < 3; ++i) {
            for (int k = 0; k < 3; ++k) j.curAxes[i][k] = fit.axes[i * 3 + k];
        }
        j.curTan[0] = fit.tan[0];
        j.curTan[1] = fit.tan[1];
        j.curTan[2] = fit.driftCm;
        j.curTan[3] = fit.driftRad;
        for (int c = 0; c < 4; ++c) {
            for (int a = 0; a < 2; ++a) {
                floatBits(fit.c[c].extPre[a].cur, j.c[c].ext[a][0]);
                floatBits(fit.c[c].extPre[a].peak, j.c[c].ext[a][1]);
                j.c[c].ext[a][2] = static_cast<std::uint32_t>(fit.c[c].extPre[a].calm);
            }
        }
        // the CPU path's reduction, re-encoded as the reduction pass writes it, in the frame's ring
        rhi::RingAlloc b = game.allocRing(sf::kBinWords * 4, 16);
        if (b.ptr != nullptr && !b.ref.null()) {
            sf::encodeBins(fit.data, static_cast<std::uint32_t*>(b.ptr));
            const auto br = b.ref.pair();
            ranCmp = run(j, *outCmp_, br.data(), *outCmp_, false);
        } else {
            ++stats_->noRoom;
        }
    }
    ++stats_->passes;
    if (useMask != 0) {
        if (ranSame) {
            cl.bufferBarrier(*vt.buffer(), rhi::BufferAccess::ShaderRead);  // (the replayed cascade scopes read the slots' c0..c3 through the frame's view pointer)
            maskFrame_.frame = dev_.stats().frames;
            maskFrame_.finalized = false;
            maskFrame_.s = MaskState{};
            maskFrame_.s.mask = useMask;
            for (int c = 0; c < 4; ++c) std::memcpy(maskFrame_.s.engTex[c], fit.c[c].engTex, sizeof maskFrame_.s.engTex[c]);
            maskFrame_.s.out = outSame_->shaderRef(0);
        } else {
            useMask = 0;
        }
    }
    if (slot != nullptr && (ranSame || ranCmp)) {
        cl.bufferBarrier(*outSame_, rhi::BufferAccess::ShaderRead);
        cl.bufferBarrier(*outCmp_, rhi::BufferAccess::ShaderRead);
        cl.bufferBarrier(*tableCopy_, rhi::BufferAccess::ShaderRead);
        cl.copyBuffer(*slot->readback, 0, *outSame_, 0, sizeof(sf::Out));
        if (check_) {
            cl.copyBuffer(*slot->readback, sizeof(sf::Out), *outCmp_, 0, sizeof(sf::Out));
            cl.copyBuffer(*slot->readback, 2 * sizeof(sf::Out), *tableCopy_, 0, sf::kTableBlocks * sf::kTableBlockBytes);
        }
        slot->frame = game.frameValue();
        slot->hasSame = ranSame;
        slot->hasCompare = ranCmp;
        slot->hasTable = ranSame && tableOk && check_;
        slot->fit = fit;
        slot->cpuTableValid = false;
        slot->cpuTableSet = 0;
        if (tableOk) {
            const shader::abi::ViewBlock2* blocks = vt.shadow();
            for (std::uint32_t b = 0; b < sf::kTableBlocks; ++b) {
                const std::uint32_t s = b < 4 ? shader::abi::kViewSlotCascade0 + b : shader::abi::kViewSlotDynamicFirst + (b - 4);
                std::memcpy(slot->cpuTable + b * sf::kTableBlockBytes, &blocks[s], sf::kTableBlockBytes);
                if (vt.setThisFrame(s)) slot->cpuTableSet |= 1u << b;
            }
            slot->cpuTableValid = true;
        }
    }
}

void SdsmGpu::poll() {
    rhi::GameDevice& game = dev_.game();
    for (Slot& s : slots_) {
        if (s.frame == 0 || game.completedFrame() < s.frame) continue;
        s.readback->invalidate();
        const auto* base = static_cast<const std::uint8_t*>(s.readback->map());
        if (base != nullptr) {
            sf::Out same, cmp;
            std::memcpy(&same, base, sizeof same);
            std::memcpy(&cmp, base + sizeof(sf::Out), sizeof cmp);
            compare(s, same, cmp, base + 2 * sizeof(sf::Out));
        }
        s.frame = 0;
    }
}

void SdsmGpu::compare(const Slot& s, const sf::Out& same, const sf::Out& cmp, const std::uint8_t* table) {
    Stats& st = *stats_;
    const sm::GpuFit& fit = s.fit;
    const int count = std::clamp(fit.count, 0, 4);
    const auto detail = [&](const std::string& what) {
        if (st.detail < 40) {
            ++st.detail;
            spdlog::warn("enh: shadows: sdsm gpu check: {}", what);
        }
    };
    // the same-frame result: fits / fallbacks, box sides
    for (int c = 0; c < count && s.hasSame; ++c) {
        const sf::Result& g = same.c[c];
        if (!fit.c[c].valid) continue;
        const int fail = std::clamp(static_cast<int>(g.info[1] + 0.5f), 0, 5);
        if (g.info[0] > 0.5f) ++st.fits[c];
        else ++st.sphere[c][fail];
        st.sideX[c] += g.hi[0] - g.lo[0];
        st.sideY[c] += g.hi[1] - g.lo[1];
        if (spdlog::should_log(spdlog::level::debug)) {
            spdlog::debug("enh: shadows: sdsm gpu update {} c{}: {} box {:.1f} x {:.1f} cm (sphere {:.1f}), margin {:.1f} cm, sun {:.1e} rad", fit.counter, c, g.info[0] > 0.5f ? "sdsm" : "sphere", g.hi[0] - g.lo[0], g.hi[1] - g.lo[1],
                          fit.c[c].sphereHi[0] - fit.c[c].sphereLo[0], g.info[2], g.info[3]);
        }
        st.sphereSide[c] += fit.c[c].sphereHi[0] - fit.c[c].sphereLo[0];
        st.margin[c] += g.info[2];
        st.sunMax[c] = std::max<double>(st.sunMax[c], g.info[3]);
        st.size = fit.c[c].size;
        if (st.sideN[c] != 0) {
            for (int a = 0; a < 2; ++a) {
                float cur;
                std::memcpy(&cur, &g.ext[a][0], sizeof cur);
                if (cur > st.lastExt[c][a] * 1.0001f) ++st.extGrow[c];
                else if (cur < st.lastExt[c][a] * 0.9999f) ++st.extShrink[c];
            }
        }
        for (int a = 0; a < 2; ++a) std::memcpy(&st.lastExt[c][a], &g.ext[a][0], sizeof(float));
        ++st.sideN[c];
    }
    if (!s.hasCompare) return;
    ++st.compares;
    for (int c = 0; c < count; ++c) {
        const sm::GpuFit::Cascade& e = fit.c[c];
        const sf::Result& g = cmp.c[c];
        if (!e.valid || !e.ran) continue;
        ++st.cascades;
        const bool gFitted = g.info[0] > 0.5f;
        const int gFail = static_cast<int>(g.info[1] + 0.5f);
        if (gFitted != e.fitted || gFail != static_cast<int>(e.fail)) {
            ++st.statusBad;
            detail(std::format("c{} status: gpu {} (fail {}) vs cpu {} (fail {}) (sun {} / {}, dp {} / {}, angle {} / {})", c, gFitted ? "fitted" : "sphere", gFail,
                               e.fitted ? "fitted" : "sphere", static_cast<int>(e.fail), g.info[3], e.sun, g.aux[0], e.dp, g.aux[1], e.angle));
            continue;
        }
        if (e.fitted) {
            const float d = std::max({std::fabs(g.lo[0] - e.lo[0]), std::fabs(g.lo[1] - e.lo[1]), std::fabs(g.hi[0] - e.hi[0]), std::fabs(g.hi[1] - e.hi[1])});
            st.maxBox = std::max(st.maxBox, static_cast<double>(d));
            const float texel = (e.hi[0] - e.lo[0]) / static_cast<float>(std::max(e.size, 1));
            if (d > 2e-3f) {
                if (d > 0.5f * texel && d < 1.5f * texel + 2e-3f) {
                    ++st.snapFlips;  // the centre snapped to the neighbouring texel (a float rounding at the .5 of the grid)
                } else {
                    ++st.boxBad;
                    detail(std::format("c{} box: gpu {:.3f} .. {:.3f} x {:.3f} .. {:.3f} vs cpu {:.3f} .. {:.3f} x {:.3f} .. {:.3f} (texel {:.4f})", c, g.lo[0], g.hi[0], g.lo[1], g.hi[1],
                                       e.lo[0], e.hi[0], e.lo[1], e.hi[1], texel));
                }
            }
            const float md = relDiff(g.info[2], e.margin);
            st.maxMargin = std::max(st.maxMargin, static_cast<double>(md));
            if (md > 1e-3f) {  // (the margin carries acos of a float dot product near 1: the CPU's own angle is quantised to ~3e-4 rad)
                ++st.marginBad;
                detail(std::format("c{} margin: gpu {} vs cpu {}", c, g.info[2], e.margin));
            }
            bool extBad = false;
            for (int a = 0; a < 2; ++a) {
                float cur, peak;
                std::memcpy(&cur, &g.ext[a][0], 4);
                std::memcpy(&peak, &g.ext[a][1], 4);
                const float ed = relDiff(cur, e.extPost[a].cur);   // the grid value: identical
                const float pd = relDiff(peak, e.extPost[a].peak);  // the window's largest need: follows the margin's noise
                st.maxExt = std::max(st.maxExt, static_cast<double>(std::max(ed, pd)));
                if (ed > 1e-5f || pd > 1e-3f || static_cast<int>(g.ext[a][2]) != e.extPost[a].calm) extBad = true;
            }
            if (extBad) {
                ++st.extBad;
                detail(std::format("c{} extent state differs: gpu ({} {} {}) ({} {} {}) vs cpu ({} {} {}) ({} {} {})", c, g.ext[0][0], g.ext[0][1], g.ext[0][2], g.ext[1][0], g.ext[1][1],
                                   g.ext[1][2], e.extPost[0].cur, e.extPost[0].peak, e.extPost[0].calm, e.extPost[1].cur, e.extPost[1].peak, e.extPost[1].calm));
            }
        }
        // the matrices against the engine's, when the engine built them from the same box
        const float bd = std::max({std::fabs(g.lo[0] - e.engBox[0]), std::fabs(g.lo[1] - e.engBox[1]), std::fabs(g.hi[0] - e.engBox[3]), std::fabs(g.hi[1] - e.engBox[4])});
        if (!e.engine || bd > 2e-3f) {
            ++st.matSkipped;
            continue;
        }
        // a texel snap that went the other way (the world origin's NDC lies within a rounding of a texel boundary: fmod wraps): one whole texel (2 / size) in proj[12 / 13]
        const float wrap = 2.0f / static_cast<float>(std::max(e.size, 1));
        if (std::fabs(g.proj[3][0] - e.engProj[12]) > 0.5f * wrap || std::fabs(g.proj[3][1] - e.engProj[13]) > 0.5f * wrap) {
            ++st.matSnapFlips;
            continue;
        }
        ++st.matChecked;
        float engVp[16];
        for (int r = 0; r < 4; ++r) {
            for (int k = 0; k < 4; ++k) {
                engVp[r * 4 + k] = e.engView[r * 4] * e.engProj[k] + e.engView[r * 4 + 1] * e.engProj[4 + k] + e.engView[r * 4 + 2] * e.engProj[8 + k] + e.engView[r * 4 + 3] * e.engProj[12 + k];
            }
        }
        {
            Stats::Hist& h = st.hist[fit.counter & 7];
            if (h.counter != fit.counter) h = Stats::Hist{};
            h.counter = fit.counter;
            std::memcpy(h.vp[c], engVp, sizeof engVp);
            h.ok[c] = true;
        }
        const auto cmpMat = [&](const char* name, const float* gm, const float* em, double& maxd) {
            for (int i = 0; i < 16; ++i) {
                ++st.matElems;
                if (bitEqual(gm[i], em[i])) {
                    ++st.matExact;
                    continue;
                }
                const float d = relDiff(gm[i], em[i]);
                maxd = std::max(maxd, static_cast<double>(d));
                if (d > 1e-5f) {
                    ++st.matBad;
                    detail(std::format("c{} {}[{}]: gpu {:.9g} vs engine {:.9g}", c, name, i, gm[i], em[i]));
                }
            }
        };
        cmpMat("view", &g.view[0][0], e.engView, st.maxView);
        cmpMat("proj", &g.proj[0][0], e.engProj, st.maxProj);
        cmpMat("tex", &g.tex[0][0], e.engTex, st.maxTex);
        cmpMat("vp", &g.vp[0][0], engVp, st.maxVp);
        // the CPU view table's cascade blocks (what the owned cascades read today): c0..c3 are the columns of view x projection
        if (s.cpuTableValid) {
            const Stats::Hist* prev = nullptr;
            for (const auto& h : st.hist) {
                if (h.counter + 1 == fit.counter && h.ok[c]) prev = &h;
            }
            for (int blk : {c, c + 4}) {
                const auto* cpu = reinterpret_cast<const float*>(s.cpuTable + blk * sf::kTableBlockBytes);
                bool any = false;
                for (int k = 0; k < 16; ++k) any = any || cpu[k] != 0.0f;
                if (!any) continue;  // (never set)
                if ((s.cpuTableSet & (1u << blk)) == 0) {
                    ++st.tableCpuUnset;  // not written this frame: no draw reads it, its content is an older frame's
                    continue;
                }
                ++st.tableCpuChecked;
                for (int k = 0; k < 4; ++k) {
                    for (int r = 0; r < 4; ++r) {
                        const float d = relDiff(g.vp[r][k], cpu[k * 4 + r]);
                        st.maxTableCpu = std::max(st.maxTableCpu, static_cast<double>(d));
                        if (d > 1e-5f) {
                            ++st.tableCpuBad;
                            if (prev != nullptr) {
                                bool same = true;  // the whole c0..c3 of the table block equals the PREVIOUS update's view x projection
                                for (int kk = 0; kk < 4 && same; ++kk)
                                    for (int rr = 0; rr < 4; ++rr) same = same && relDiff(prev->vp[c][rr * 4 + kk], cpu[kk * 4 + rr]) <= 1e-5f;
                                if (same) ++st.tableCpuPrev;
                            }
                            detail(std::format("c{} CPU table slot block {} c{}[{}]: gpu vp {:.9g} vs table {:.9g}", c, blk, k, r, g.vp[r][k], cpu[k * 4 + r]));
                            k = 4;
                            break;
                        }
                    }
                }
            }
        }
    }
    // the second view table (the same-frame dispatch): c0..c3 = the columns of this result's view x projection, the rest = the CPU table's block
    if (s.hasTable && table != nullptr) {
        for (int b = 0; b < 8; ++b) {
            const int c = b & 3;
            if (c >= count || !fit.c[c].valid) continue;
            const auto* blk = reinterpret_cast<const float*>(table + b * sf::kTableBlockBytes);
            const sf::Result& g = same.c[c];
            ++st.tableChecked;
            bool colBad = false;
            for (int k = 0; k < 4; ++k) {
                for (int r = 0; r < 4; ++r) colBad = colBad || !bitEqual(blk[k * 4 + r], g.vp[r][k]);
            }
            if (colBad) ++st.tableColBad;
            if (b < 4 && s.cpuTableValid && std::memcmp(blk + 16, s.cpuTable + b * sf::kTableBlockBytes + 64, sf::kTableBlockBytes - 64) != 0) ++st.tableRestBad;
        }
    }
}

void SdsmGpu::noteMaskSkip(int reason) {
    if (on_ && use_ && maskFrame_.frame == dev_.stats().frames && maskFrame_.s.mask != 0) ++stats_->maskSkip[reason != 0 ? 1 : 0];
}

bool SdsmGpu::maskState(MaskState& out) const {
    if (!on_ || !use_ || maskFrame_.s.mask == 0 || maskFrame_.frame != dev_.stats().frames) return false;
    out = maskFrame_.s;
    return true;
}

bool SdsmGpu::finalizeMask(d3d9::Device& device, const rhi::RingAlloc& block, const sf::FinalizeIn& in, std::uint32_t fit[4]) {
    rhi::Device* rdev = device.rhi();
    MaskState ms;
    if (rdev == nullptr || block.ptr == nullptr || block.ref.null() || !maskState(ms)) return false;
    if (!finPipeline_) {
        ++stats_->finSkipped;  // (the use gate waits for it: not expected)
        return false;
    }
    if (!maskBuf_) return false;
    const rhi::RingAlloc pa = maskFrame_.reserved;  // (claimed by the fit pass)
    if (pa.ptr == nullptr || pa.ref.null()) {
        ++stats_->finSkipped;
        return false;
    }
    std::memcpy(pa.ptr, &in, sizeof in);
    bool ok = false;
    device.runPassNow("shadows.finalize", [&](d3d9::PassContext& ctx) {
        rhi::CommandList& cl = ctx.cmd;
        cl.bufferBarrier(*maskBuf_, rhi::BufferAccess::ShaderWrite);
        cl.bindPipeline(*finPipeline_);
        ShadowFinalizePush push{};
        push.h.frame = ctx.frameBlock.bits;
        push.h.passId = 2;
        const auto br = block.ref.pair(), pr = pa.ref.pair(), rw = maskBuf_->shaderRefRw(0);
        push.block[0] = br[0];
        push.block[1] = br[1];
        push.params[0] = pr[0];
        push.params[1] = pr[1];
        push.fit[0] = ms.out[0];
        push.fit[1] = ms.out[1];
        push.res[0] = rw[0];
        push.res[1] = rw[1];
        cl.setPushConstants(&push, sizeof push);
        cl.dispatch(1, 1, 1);
        cl.bufferBarrier(*maskBuf_, rhi::BufferAccess::ShaderRead);
        ok = true;
    });
    if (!ok) {
        ++stats_->finSkipped;
        return false;
    }
    maskFrame_.finalized = true;
    const auto rd = maskBuf_->shaderRef(0);
    fit[0] = rd[0];
    fit[1] = rd[1];
    fit[2] = 1;
    fit[3] = 0;
    ++stats_->finPasses;
    stats_->finCascades += static_cast<std::uint64_t>(std::popcount(ms.mask & in.head[1]));
    return true;
}

void SdsmGpu::report() {
    Stats& st = *stats_;
    const double now = steadySeconds();
    if (st.lastReport == 0.0) {
        st.lastReport = now;
        return;
    }
    if (now - st.lastReport < 5.0) return;
    st.lastReport = now;
    std::string sides;
    for (int c = 0; c < 4; ++c) {
        if (st.sideN[c] == 0) continue;
        std::string why;
        for (int r = 1; r < 6; ++r) {
            if (st.sphere[c][r] != 0) why += std::format("{}{}:{}", why.empty() ? "" : "/", r == 1 ? "sun" : r == 2 ? "fov" : r == 3 ? "motion" : r == 4 ? "empty" : "invalid", st.sphere[c][r]);
        }
        const double n = static_cast<double>(st.sideN[c]);
        sides += std::format("{}c{}: {} fits, sphere {} [{}], box {:.0f} x {:.0f} cm (sphere {:.0f}), {:.3f} x {:.3f} cm per texel, margin {:.1f} cm, sun {:.1e} rad, extent steps +{} -{}", sides.empty() ? "" : "; ", c, st.fits[c],
                             st.sideN[c] - st.fits[c], why.empty() ? "-" : why, st.sideX[c] / n, st.sideY[c] / n, st.sphereSide[c] / n, st.sideX[c] / n / std::max(st.size, 1), st.sideY[c] / n / std::max(st.size, 1),
                             st.margin[c] / n, st.sunMax[c], st.extGrow[c], st.extShrink[c]);
    }
    if (use_) {
        spdlog::info("enh: shadows: sdsm gpu use (5 s): {} frames, cascades on the GPU fit {}, on the CPU's matrices {} (check / lean-off frame or no owned cascades {}, no sphere box {}, scopes replayed early / not matching {}, "
                     "composed draws in the scope {}, finalize not claimable {}, enhanced mask not planned {}); mask finalize: {} passes ({} cascades), skipped {}, frames whose mask never finalized {} (must be 0; "
                     "mask replace skipped the frame: no camera {} / no cascade or depth map {})",
                     st.useFrames, st.useGpu, st.useCpu[0] + st.useCpu[1] + st.useCpu[2] + st.useCpu[3] + st.useCpu[4] + st.useCpu[5], st.useCpu[0], st.useCpu[1], st.useCpu[2], st.useCpu[3], st.useCpu[4], st.useCpu[5],
                     st.finPasses, st.finCascades, st.finSkipped, st.maskUnfinal, st.maskSkip[0], st.maskSkip[1]);
    }
    spdlog::info("enh: shadows: sdsm gpu (5 s): fits {} passes (no input {}, no reduction {}, no room {}, no cpu table {}){}{}", st.passes, st.noInput, st.noReduction, st.noRoom, st.noTable,
                 check_ || rbStats_ ? "; read back: " : " (per-cascade fit counts need RVK_SDSM_GPU_CHECK=1 / 2)", sides);
    if (check_) {
        spdlog::info("enh: shadows: sdsm gpu check (5 s): {} fits compared ({} cascades): box max |d| {:.5f} cm, margin {:.2e}, extent {:.2e}; matrices {} checked / {} skipped (box differs) / {} texel-snap flips: view {:.2e} proj {:.2e} tex {:.2e} vp {:.2e}, {} of {} elements bit-identical; "
                     "CPU table {} blocks written this frame (+{} not written: older content, unused) (max rel {:.2e}, {} of the mismatches = the previous update's matrix); second table {} blocks; MISMATCHES: status {}, box {} (+{} one-texel snap flips), margin {}, extent {}, matrix elements {}, table columns {} / rest {} / vs CPU {}",
                     st.compares, st.cascades, st.maxBox, st.maxMargin, st.maxExt, st.matChecked, st.matSkipped, st.matSnapFlips, st.maxView, st.maxProj, st.maxTex, st.maxVp, st.matExact, st.matElems,
                     st.tableCpuChecked, st.tableCpuUnset, st.maxTableCpu, st.tableCpuPrev, st.tableChecked, st.statusBad, st.boxBad, st.snapFlips, st.marginBad, st.extBad, st.matBad, st.tableColBad, st.tableRestBad,
                     st.tableCpuBad);
    }
    const int detailKept = st.detail;
    st = Stats{};
    st.lastReport = now;
    st.detail = detailKept;
}

}  // namespace rvk::enh
