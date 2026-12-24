#include "enh/water_rt.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <vector>

#include <spdlog/spdlog.h>

#include "core/caps.h"
#include "engine/hemisphere.h"
#include "engine/scene_light.h"
#include "enh/hit_lights.h"
#include "enh/rhi_scope.h"
#include "enh/rt_scene.h"
#include "shader/embedded.h"

namespace rvk::enh {

namespace {

// the tiers (docs/research/rt-reflections.md 3.3)
struct Tier {
    std::uint32_t scale;        // screen pixels per reflection pixel (per axis)
    std::uint32_t traceFlags;   // RVK_RT_TRACE_OPAQUE (1): cut-outs solid
    std::uint32_t shadows;      // 0 none, 1 cut-outs solid, 2 alpha-tested
    float reach;                // world units
};
constexpr Tier kTiers[3] = {
    {2, 1, 0, 15000.0f},  // low
    {2, 0, 1, 20000.0f},  // medium
    {1, 0, 2, 30000.0f},  // high
};

}  // namespace

WaterRt::WaterRt(d3d9::Device& device, RtScene* scene) : dev_(device), scene_(scene) {
    if (scene_ == nullptr || !scene_->supported()) return;
    rhi::Device* rdev = dev_.rhi();
    if (rdev == nullptr) {
        failed_ = true;
        return;
    }
    // the compute pipeline in the background from the start: turning the tier on later costs no frame (Device::createComputePipeline is thread-safe)
    building_ = buildPipeline(false);
}

std::future<std::unique_ptr<rhi::Pipeline>> WaterRt::buildPipeline(bool debug) {
    rhi::Device* rdev = dev_.rhi();
    return std::async(std::launch::async, [rdev, debug]() {
        // the production shader has no compare code (tweak 32, RVK_WATER_RT_DEBUG): its scratch copy and debug arrays cost 20-30 % of the pass (shader-isa.md 8)
        constexpr const char* kDebug = "RVK_WATER_RT_DEBUG=1";
        rhi::ComputePipelineDesc d;
        d.cs.spirv = debug ? shader::embedded::spirvVariant("water/water_rt.comp", kDebug) : shader::embedded::spirv("water/water_rt.comp");
        d.cs.dxil = debug ? shader::embedded::dxilVariantOnDemand("water/water_rt.comp", kDebug) : shader::embedded::dxilOnDemand("water/water_rt.comp");
        d.name = debug ? "water.rt (compare)" : "water.rt";
        return rdev->createComputePipeline(d);
    });
}

WaterRt::~WaterRt() {
    configure(0, 0, 0);
    if (building_.valid()) building_.get();  // (retired with the device's frames)
    if (buildingDebug_.valid()) buildingDebug_.get();
}

bool WaterRt::available() const { return scene_ != nullptr && scene_->supported() && !failed_; }

void WaterRt::configure(int tier, int tweaks, int debug) {
    tier_ = available() ? std::clamp(tier, 0, 3) : 0;
    tweaks_ = tweaks;
    debug_ = debug;
    const bool want = tier_ > 0;
    if (want && !held_) {
        scene_->acquire(this);
        held_ = true;
        passId_ = dev_.addPass(d3d9::inject::Point::AfterRefractionCopy, "water.rt", [this](d3d9::PassContext& ctx) { record(ctx); }, this);
        imageFrame_ = ~0ull;
    } else if (!want && held_) {
        if (passId_ != 0) dev_.removePass(passId_);
        passId_ = 0;
        scene_->release(this);
        held_ = false;
        dev_.releaseTransient("water.rt");
        imageFrame_ = ~0ull;
        imageSlot_ = 0;
    }
}

void WaterRt::seeBody(std::uint64_t id, const Body& b, std::uint64_t frame) {
    if (tier_ == 0) return;
    Seen& s = bodies_[id];
    s.body = b;
    s.frame = frame;
}

rhi::Pipeline* WaterRt::pipelineReady() {
    // tweak 32 (the compare) needs the variant with the compare code, built on first use in the background: the pass skips until it is ready
    const bool debug = (tweaks_ & 32) != 0;
    std::unique_ptr<rhi::Pipeline>& pipe = debug ? pipelineDebug_ : pipeline_;
    std::future<std::unique_ptr<rhi::Pipeline>>& building = debug ? buildingDebug_ : building_;
    if (pipe) return pipe.get();
    if (debug && !building.valid() && !failedDebug_ && dev_.rhi() != nullptr) building = buildPipeline(true);
    if (failed_ || failedDebug_ || !building.valid()) return nullptr;
    if (building.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return nullptr;
    pipe = building.get();
    if (!pipe) {
        spdlog::error("enh: water.rt: the compute pipeline{} failed: rt.reflections stays off this session", debug ? " (compare)" : "");
        (debug ? failedDebug_ : failed_) = true;
        return nullptr;
    }
    spdlog::info("enh: water.rt: compute pipeline{} ready", debug ? " (compare)" : "");
    return pipe.get();
}

void WaterRt::record(d3d9::PassContext& ctx) {
    if (ctx.mainView != 1 || tier_ == 0) return;
    const std::uint64_t frame = dev_.frameValue();
    // the RT scene of this submission, the engine's depth map and refraction copy, the compute pipeline
    rhi::Pipeline* const pipeline = dev_.rtSceneValid() && ctx.depthMap != nullptr && ctx.refraction != nullptr && ctx.sceneHdr != nullptr ? pipelineReady() : nullptr;
    if (pipeline == nullptr) {
        ++skipped_;
        return;
    }
    // the bodies drawn lately (the sea grid and each lake / river / pond), nearest first
    const auto& cam = dev_.camera().valid ? dev_.camera() : dev_.lastCamera();
    std::vector<std::pair<float, const Body*>> list;
    for (auto it = bodies_.begin(); it != bodies_.end();) {
        if (frame > it->second.frame + 120) {
            it = bodies_.erase(it);
            continue;
        }
        const Body& b = it->second.body;
        const float dx = std::max({b.box[0] - cam.position[0], 0.0f, cam.position[0] - b.box[2]});
        const float dz = std::max({b.box[1] - cam.position[2], 0.0f, cam.position[2] - b.box[3]});
        list.emplace_back(dx * dx + dz * dz, &b);
        ++it;
    }
    if (list.empty()) {
        ++skipped_;
        return;
    }
    std::sort(list.begin(), list.end(), [](const auto& l, const auto& r) { return l.first < r.first; });
    rhi::CommandList& cmd = ctx.cmd;
    if (!dev_.readable(ctx.depthMap, cmd) || !dev_.readable(ctx.refraction, cmd)) {
        ++skipped_;
        return;
    }
    const Tier& t = kTiers[tier_ - 1];
    const std::uint32_t sw = ctx.sceneHdr->desc().width, sh = ctx.sceneHdr->desc().height;
    // low bandwidth mode (docs/research/low-bandwidth.md): one ray per 2x2 pixels at every tier (High: 1x1 -> 2x2)
    const std::uint32_t scale = caps::lowBandwidth(16) ? std::max(t.scale, 2u) : t.scale;
    const std::uint32_t w = (sw + scale - 1) / scale, h = (sh + scale - 1) / scale;
    rhi::Texture* out = dev_.transient("water.rt", {VK_FORMAT_R16G16B16A16_SFLOAT, {w, h}});
    const rhi::RingAlloc pa = dev_.ring(sizeof(WaterRtParams), 16);
    if (out == nullptr || pa.ptr == nullptr) {
        ++skipped_;
        return;
    }
    WaterRtParams p{};
    p.tex[0] = ctx.depthMap->bindlessSlot();
    p.tex[1] = ctx.refraction->bindlessSlot();
    p.tex[2] = dev_.samplerFor(true, true);
    p.tex[3] = dev_.samplerFor(false, true);
    const std::uint32_t n = static_cast<std::uint32_t>(std::min<std::size_t>(list.size(), kWaterRtMaxBodies));
    p.info[0] = w;
    p.info[1] = h;
    p.info[2] = scale;
    p.info[3] = n;
    p.trace[0] = t.traceFlags | ((tweaks_ & 1) != 0 ? 1u : 0u);
    p.trace[1] = (tweaks_ & 2) != 0 ? 0u : t.shadows;
    // RVK_RT_ONEQUERY=1: the one-query traces for the whole session (= tweak 16; rt-reflections.md 3.3.1)
    static const bool oneQuery = [] {
        char v[8]{};
        return GetEnvironmentVariableA("RVK_RT_ONEQUERY", v, sizeof(v)) > 0 && v[0] == '1';
    }();
    p.trace[2] = static_cast<std::uint32_t>(tweaks_) | (oneQuery ? 16u : 0u);
    p.trace[3] = static_cast<std::uint32_t>(debug_);
    p.reach[0] = t.reach;
    p.reach[1] = 0.0015f;  // a slightly wider cone than a mirror's (the water is never quite still)
    p.reach[2] = 20000.0f;
    // the light of THIS frame (engine/scene_light.*, the hemisphere hook): the water draw's constants (setLight) come after this pass,
    // they are the fallback (no sun in a light set, no main view yet)
    Light lit = light_;
    {
        engine::hemisphere::Light hemi;
        if (engine::hemisphere::latest(hemi)) {
            std::memcpy(lit.sh, hemi.regs, sizeof(lit.sh));
            std::memcpy(lit.indoor, hemi.indoor, sizeof(hemi.indoor));
        }
        engine::scenelight::apply(lightUse_, lit.sunColor, lit.sunDir, lit.fogColor, lit.fogParams);
    }
    std::memcpy(p.fogColor, lit.fogColor, 16);
    std::memcpy(p.fogParams, lit.fogParams, 16);
    std::memcpy(p.indoor, lit.indoor, 16);
    std::memcpy(p.sh, lit.sh, sizeof(p.sh));
    std::memcpy(p.sunColor, lit.sunColor, 16);
    std::memcpy(p.sunDir, lit.sunDir, 16);
    if (p.trace[1] != 0 && (tweaks_ & 256) == 0) hitLights(dev_, p.lights);  // (they need shadow rays)
    for (std::uint32_t i = 0; i < n; ++i) {
        const Body& b = *list[i].second;
        p.plane[i][0] = b.plane[0];
        p.plane[i][1] = b.plane[1];
        p.plane[i][2] = b.plane[2];
        p.plane[i][3] = b.outdoor;
        std::memcpy(p.box[i], b.box, 16);
    }
    std::memcpy(pa.ptr, &p, sizeof(p));
    WaterRtPush push{};
    push.h.frame = ctx.frameBlock.bits;
    push.h.passId = passId_;
    push.params[0] = pa.ref.low();
    push.params[1] = pa.ref.high();
    // tweak 32 (rt-reflections.md 3.3.1): the differing rays of the compare, read back (a frame or two late) and logged every 60 frames
    // (Vulkan only: a D3D12 readback heap cannot be written by a shader; there the compare shows in the picture only)
    if ((tweaks_ & 32) != 0 && dev_.rhi() != nullptr && dev_.rhi()->caps().backend == rhi::Backend::Vulkan) {
        constexpr std::uint64_t kDiagBytes = 64 + 16 * 128;
        if (diag_ == nullptr) {
            diag_ = dev_.rhi()->createBuffer({kDiagBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, rhi::Memory::Readback, "water.rt compare"});
            if (diag_ != nullptr) std::memset(diag_->map(), 0, kDiagBytes);
            diagFrame_ = frame;
        }
        if (diag_ != nullptr) {
            if (frame >= diagFrame_ + 60) {
                diag_->invalidate();
                const auto* w = static_cast<const std::uint32_t*>(diag_->map());
                const std::uint32_t n = w[0];
                diagRays_ += n;
                spdlog::info("enh: water.rt: compare: {} differing rays in 60 frames (run {})", n, diagRays_);
                for (std::uint32_t i = 0; i < std::min(n, 16u); ++i) {
                    const std::uint32_t* r = w + 16 + i * 32;
                    float v[16];
                    std::memcpy(v, r, sizeof(v));
                    const std::uint32_t* d = r + 16;
                    spdlog::info("enh: water.rt: compare ray o ({:.2f} {:.2f} {:.2f}) dir ({:.4f} {:.4f} {:.4f}) w0 {:.4f} spread {:.5f} max {:.0f}: one query hit {} t {:.4f} rec {} prim {} bary ({:.4f} {:.4f}); "
                                 "opaque-first hit {} t {:.4f} rec {} prim {} bary ({:.4f} {:.4f}); opaque only hit {} t {:.4f} rec {} prim {}; one-query record flags 0x{:x} uvSet 0x{:x} alpha 0x{:x} "
                                 "segments {} instance {}, its alpha test again {}; trace flags {}",
                                 v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], d[0], v[9], d[1], d[2], v[12], v[13], d[3], v[10], d[4], d[5], v[14], v[15], d[6], v[11], d[7], d[8], d[9], d[10],
                                 d[11], d[14], d[15], d[12], d[13]);
                }
                std::memset(diag_->map(), 0, kDiagBytes);
                diag_->flush();
                diagFrame_ = frame;
            }
            const auto ref = diag_->shaderRefRw(0);
            push.pad[0] = ref[0];
            push.pad[1] = ref[1];
        }
    }

    RhiScope rs(dev_, cmd);
    if (!rs) {
        ++skipped_;
        return;
    }
    rhi::CommandList& cl = rs.cl();
    rhi::Texture* outT = rs.wrap(*out);
    cl.transition(*outT, VK_IMAGE_LAYOUT_GENERAL);
    cl.bindPipeline(*pipeline);
    rhi::Texture* const storage[] = {outT};
    cl.setStorageTextures(storage);
    cl.setPushConstants(&push, sizeof(push));
    cl.dispatch((w + 7) / 8, (h + 7) / 8, 1);
    // -> the water draws' pixel shaders
    cl.transition(*outT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    imageFrame_ = frame;
    imageSlot_ = out->heapSampled();
    lastBodies_ = n;
    lastWidth_ = w;
    lastHeight_ = h;
    if (passes_++ == 0) {
        spdlog::info("enh: water.rt: first reflection image {}x{} (tier {}, 1 ray per {}x{} pixels), {} water bodies", w, h, tier_, scale,
                     scale, n);
    }
    logStats();
}

void WaterRt::logStats() {
    const double now = dev_.secondsSinceCreate();
    if (now - lastLog_ < 5.0) return;
    lastLog_ = now;
    spdlog::info("enh: water.rt: tier {}, image {}x{}, {} bodies, {} passes ({} skipped: no RT scene / inputs / pipeline yet)", tier_, lastWidth_,
                 lastHeight_, lastBodies_, passes_, skipped_);
    spdlog::info("enh: water.rt: {}", engine::scenelight::describe(lightUse_));
}

}  // namespace rvk::enh
