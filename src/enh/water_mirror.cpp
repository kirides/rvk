#include "enh/water_mirror.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

#include <spdlog/spdlog.h>

#include "enh/rhi_scope.h"
#include "shader/embedded.h"

namespace rvk::enh {
namespace {

// the two planes agree within a few units over the box: the draw shows the mirrored surface
bool samePlane(const float a[3], const float b[3], const float box[4]) {
    const float xs[2] = {box[0], box[2]}, zs[2] = {box[1], box[3]};
    for (const float x : xs)
        for (const float z : zs)
            if (std::abs((a[0] - b[0]) * x + (a[1] - b[1]) * z + a[2] - b[2]) > 10.0f) return false;
    return true;
}

}  // namespace

WaterMirror::~WaterMirror() {
    configure(false);
    if (building_.valid()) building_.get();
}

void WaterMirror::configure(bool on) {
    if (on && passId_ == 0 && !failed_) {
        rhi::Device* rdev = dev_.rhi();
        if (rdev == nullptr) return;
        if (!pipeline_ && !building_.valid()) {
            building_ = std::async(std::launch::async, [rdev] {
                rhi::ComputePipelineDesc d;
                d.cs.spirv = shader::embedded::spirv("water/water_mirror.comp");
                d.cs.dxil = shader::embedded::dxilOnDemand("water/water_mirror.comp");
                d.name = "water.mirror";
                return rdev->createComputePipeline(d);
            });
        }
        passId_ = dev_.addPass(d3d9::inject::Point::AfterRefractionCopy, "water.mirror", [this](d3d9::PassContext& ctx) { record(ctx); }, this);
    } else if (!on && passId_ != 0) {
        dev_.removePass(passId_);
        passId_ = 0;
        dev_.releaseTransient("water.mirror");
        keys_.reset();
        bodies_.clear();
        imageFrame_ = ~0ull;
        imageSlot_ = 0;
    }
}

void WaterMirror::seeBody(std::uint64_t id, const float plane[3], const float box[4], std::uint64_t frame) {
    if (passId_ == 0) return;
    Seen& s = bodies_[id];
    std::memcpy(s.plane, plane, sizeof s.plane);
    std::memcpy(s.box, box, sizeof s.box);
    s.frame = frame;
}

std::uint32_t WaterMirror::imageSlot(std::uint64_t frame, std::uint32_t mainView, const float plane[3], const float box[4]) const {
    return frame == imageFrame_ && mainView == 1 && samePlane(plane, plane_, box) ? imageSlot_ : 0u;
}

rhi::Pipeline* WaterMirror::pipelineReady() {
    if (pipeline_) return pipeline_.get();
    if (failed_ || !building_.valid() || building_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return nullptr;
    pipeline_ = building_.get();
    if (!pipeline_) {
        failed_ = true;
        spdlog::error("enh: water.mirror: the compute pipeline failed: the mirror stays off this session");
    }
    return pipeline_.get();
}

void WaterMirror::record(d3d9::PassContext& ctx) {
    if (ctx.mainView != 1) return;
    const std::uint64_t frame = dev_.frameValue();
    const auto& cam = dev_.camera().valid ? dev_.camera() : dev_.lastCamera();
    // the nearest body drawn in the last frames that the camera is above
    const Seen* best = nullptr;
    float bestD = 0.0f;
    for (auto it = bodies_.begin(); it != bodies_.end();) {
        const Seen& b = it->second;
        if (frame > b.frame + 8) {
            it = bodies_.erase(it);
            continue;
        }
        const float dx = std::max({b.box[0] - cam.position[0], 0.0f, cam.position[0] - b.box[2]});
        const float dz = std::max({b.box[1] - cam.position[2], 0.0f, cam.position[2] - b.box[3]});
        const float d = dx * dx + dz * dz;
        if (cam.position[1] > b.plane[0] * cam.position[0] + b.plane[1] * cam.position[2] + b.plane[2] && (best == nullptr || d < bestD)) {
            best = &b;
            bestD = d;
        }
        ++it;
    }
    if (best == nullptr || ctx.depthMap == nullptr || ctx.refraction == nullptr || ctx.sceneHdr == nullptr) return;
    rhi::Pipeline* const pipeline = pipelineReady();
    if (pipeline == nullptr) return;
    rhi::CommandList& cmd = ctx.cmd;
    if (!dev_.readable(ctx.depthMap, cmd) || !dev_.readable(ctx.refraction, cmd)) return;
    const std::uint32_t sw = ctx.sceneHdr->desc().width, sh = ctx.sceneHdr->desc().height;
    const std::uint32_t w = (sw + 1) / 2, h = (sh + 1) / 2;
    if (sw > 4096 || sh > 4096) return;  // (the keys hold 12-bit source pixels: the screen-space march alone above that)
    rhi::Texture* out = dev_.transient("water.mirror", {VK_FORMAT_R16G16B16A16_SFLOAT, {w, h}});
    const std::uint64_t bytes = static_cast<std::uint64_t>(w) * h * 4;
    if (keys_ == nullptr || keys_->desc().size != bytes) {
        keys_ = dev_.rhi()->createBuffer({bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, rhi::Memory::Device, "water.mirror keys"});
    }
    if (out == nullptr || keys_ == nullptr) return;

    WaterMirrorPush push{};
    push.h.frame = ctx.frameBlock.bits;
    push.h.passId = passId_;
    push.tex[0] = ctx.depthMap->bindlessSlot();
    push.tex[1] = ctx.refraction->bindlessSlot();
    push.tex[2] = dev_.samplerFor(true, true);
    push.tex[3] = dev_.samplerFor(false, true);
    push.dims[0] = sw;
    push.dims[1] = sh;
    push.dims[2] = w;
    push.dims[3] = h;
    std::memcpy(push.plane, best->plane, sizeof best->plane);
    const auto ref = keys_->shaderRefRw(0);
    if (ref[0] == 0 && ref[1] == 0) return;
    push.keys[0] = ref[0];
    push.keys[1] = ref[1];

    RhiScope rs(dev_, cmd);
    if (!rs) return;
    rhi::CommandList& cl = rs.cl();
    rhi::Texture* outT = rs.wrap(*out);
    cl.transition(*outT, VK_IMAGE_LAYOUT_GENERAL);
    cl.bindPipeline(*pipeline);
    rhi::Texture* const storage[] = {outT};
    cl.setStorageTextures(storage);
    for (std::uint32_t mode = 0; mode < 3; ++mode) {
        cl.bufferBarrier(*keys_, rhi::BufferAccess::ShaderWrite);
        push.mode = mode;
        cl.setPushConstants(&push, sizeof(push));
        cl.dispatch(((mode == 1 ? sw : w) + 7) / 8, ((mode == 1 ? sh : h) + 7) / 8, 1);
    }
    cl.transition(*outT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    std::memcpy(plane_, best->plane, sizeof plane_);
    imageFrame_ = frame;
    imageSlot_ = out->heapSampled();
    if (!logged_) {
        logged_ = true;
        spdlog::info("enh: water.mirror: first mirror image {}x{}, plane y = {:.4f} x + {:.4f} z + {:.1f}", w, h, plane_[0], plane_[1], plane_[2]);
    }
}

}  // namespace rvk::enh
