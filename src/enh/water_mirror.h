#pragma once
// The screen-space planar mirror of the nearest flat water body (setting water.mirror; shaders/water/water_mirror.comp.hlsl): for graphics cards without ray tracing
// (or with rt.reflections off). Runs at AfterRefractionCopy, before the water draws; the image has the form of the ray-traced one (enh/water_rt.h), so the water's
// shader reads it through the same path. Nothing exists while it is off.
#include <cstdint>
#include <future>
#include <memory>
#include <unordered_map>

#include "d3d9/device.h"
#include "rhi/rhi.h"
#include "shader/abi.h"

namespace rvk::enh {

// mirror of water_mirror.comp WaterMirrorPush
struct WaterMirrorPush {
    shader::abi::PassPushHeader h;
    std::uint32_t tex[4];
    std::uint32_t dims[4];
    float plane[4];
    std::uint32_t keys[2];
    std::uint32_t mode, pad;
};
static_assert(sizeof(WaterMirrorPush) == 80 && sizeof(WaterMirrorPush) <= shader::abi::kPushConstantBudget);

class WaterMirror {
public:
    explicit WaterMirror(d3d9::Device& device) : dev_(device) {}
    ~WaterMirror();
    WaterMirror(const WaterMirror&) = delete;
    WaterMirror& operator=(const WaterMirror&) = delete;

    void configure(bool on);
    bool on() const { return passId_ != 0; }
    // render thread, per replaced water draw of the main view: a flat body, its plane y = a x + b z + c and its world box (min x, min z, max x, max z)
    void seeBody(std::uint64_t id, const float plane[3], const float box[4], std::uint64_t frame);
    // the mirror image for a draw of the body with this plane in this frame's first main view (0 = none)
    std::uint32_t imageSlot(std::uint64_t frame, std::uint32_t mainView, const float plane[3], const float box[4]) const;

private:
    struct Seen {
        float plane[3]{}, box[4]{};
        std::uint64_t frame = 0;
    };
    void record(d3d9::PassContext& ctx);
    rhi::Pipeline* pipelineReady();

    d3d9::Device& dev_;
    std::uint32_t passId_ = 0;
    std::unique_ptr<rhi::Pipeline> pipeline_;
    std::future<std::unique_ptr<rhi::Pipeline>> building_;
    bool failed_ = false, logged_ = false;
    std::unique_ptr<rhi::Buffer> keys_;
    std::unordered_map<std::uint64_t, Seen> bodies_;  // by vertex buffer id
    float plane_[3]{};
    std::uint64_t imageFrame_ = ~0ull;
    std::uint32_t imageSlot_ = 0;
};

}  // namespace rvk::enh
