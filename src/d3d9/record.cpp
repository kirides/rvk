// d3d9::Device scope chunks: the draw packets the opaque passes produce, collected into rhi::DrawChunks and handed to
// the backend (GameDevice::scopeChunk), which records them on its record threads (the backend's GameRecord, docs/research/performance.md 12 + 14).

#include <algorithm>
#include <cstring>
#include <format>

#include <spdlog/spdlog.h>

#include "core/profile.h"
#include "d3d9/device.h"

namespace rvk::d3d9 {

// Which scopes the record threads take: the main view's z pre-pass and solid pass, the sun cascades' depth pass (the passes
// whose draws are batched: docs/research/performance.md 12), when the device has the threads' prerequisites.
bool Device::wantSecondaryScope() const {
    if (parkScope()) return true;  // (a parked scope is made of chunks, with or without the record threads)
    // with fewer than four hardware threads the workers would compete with the engine thread and the driver
    static const bool enoughCores = std::thread::hardware_concurrency() >= 4;
    if (!recordThreadsWanted_ || !enoughCores) return false;
    const scene::Phase phase = phases_.current();
    return (phase.view == scene::View::Main && (phase.pass == scene::Pass::DepthPrepass || phase.pass == scene::Pass::Solid)) ||
           (phase.view == scene::View::Shadow && phase.pass == scene::Pass::ShadowDepth);
}

// the scope's open chunk: built by the D3D9 model, moved to the backend at closeChunk
DrawChunk& Device::currentChunk() {
    if (!chunksOpen_) {
        workChunk_.packets.clear();
        workChunk_.clears.clear();
        workChunk_.colorCount = colorCount_;
        std::copy(colorFormats_, colorFormats_ + kRenderTargets, workChunk_.colorFormats);
        workChunk_.depthFormat = depthFormat_;
        workChunk_.stencilFormat = stencilFormat_;
        chunksOpen_ = true;
    }
    return workChunk_;
}

void Device::emitPacket(const DrawPacket& p) {
    DrawChunk& c = currentChunk();
    c.packets.push_back(p);
    if (c.packets.size() >= kChunkPackets) closeChunk();
}

void Device::emitClear(const ClearOp& op) {
    DrawChunk& c = currentChunk();
    DrawPacket p;
    p.op = DrawPacket::Op::Clear;
    p.first = static_cast<std::uint32_t>(c.clears.size());
    c.clears.push_back(op);
    c.packets.push_back(p);
}

// hand the open chunk to the backend: a record worker starts on it at once (when the scope began secondary)
void Device::closeChunk() {
    if (!chunksOpen_) return;
    RVK_ZONE("Device::closeChunk");
    chunksOpen_ = false;
    game_->scopeChunk(std::move(workChunk_));
}

void Device::scopeLabel(bool begin, const char* text) {
    closeChunk();  // the labels stay in order with the chunks around them
    game_->scopeLabel(begin, text);
}

void Device::finishSecondaryScope() {
    closeChunk();  // the backend waits for the scope's chunks and executes them in order at its endScope
}

// ---- parked cascade scopes (docs/research/shadows.md 10) --------------------------------------------------------------------------

// A sun cascade's scope: a depth-only scope (no colour target) into a depth image tagged ShadowMap (ExecuteShadowMap tags the DF24 / DF16 cascade maps; the terrain map
// and the point-light atlas have colour targets, the sky cube is no depth map). Before the first ExecuteShadowMap of an image its clear scope is an ordinary one.
bool Device::parkScope() const {
    if (!cascadePark_ || ds_ == nullptr || ds_->texture() == nullptr || ds_->texture()->isNull() || !ds_->texture()->isDepth()) return false;
    if (ds_->texture()->role() != scene::ImageRole::ShadowMap) return false;
    for (const Surface* s : rt_) {
        if (s != nullptr && s->texture() != nullptr && !s->texture()->isNull() && !s->texture()->isDepth()) return false;
    }
    return true;
}

void Device::setCascadePark(bool on, bool replayPass) {
    if (on == cascadePark_ && replayPass == (parkPassId_ != 0 || !on)) return;
    if (!on) flushParked(ParkReason::Off);
    cascadePark_ = on;
    if (on && !replayPass && parkPassId_ != 0) {
        removePass(parkPassId_);
        parkPassId_ = 0;
    }
    if (on && replayPass && parkPassId_ == 0) {
        // at AfterDepthPrepass, after native.depth_z (-200) and before the RT scene (-100): the capture writes of the cascades' vertex shaders are complete
        // before the TLAS is built from them, and nothing before the z pre-pass has waited for them
        parkPassId_ = addPass(inject::Point::AfterDepthPrepass, "shadows.cascade_park", [this](PassContext&) { flushParked(ParkReason::AfterDepth); }, this, -150);
    } else if (!on && parkPassId_ != 0) {
        removePass(parkPassId_);
        parkPassId_ = 0;
    }
    spdlog::info("gpu: cascade park {}", on ? "on (Full: the sun cascades execute at AfterDepthPrepass)" : "off");
}

Device::ParkedFrame Device::parkedFrame() const {
    ParkedFrame f;
    if (parkFrame_ != frameValue()) return f;
    f.scopes = parkIdx_;
    f.pending = parkedPending_;
    std::copy(std::begin(parkComposed_), std::end(parkComposed_), std::begin(f.composed));
    return f;
}

void Device::flushParked(ParkReason why) {
    if (parkedPending_ == 0) return;
    endRendering();  // (a parked scope that is still open is held first; an ordinary open scope ends: the replay begins its own)
    const std::uint32_t n = game_->parkedScopes();
    if (n == 0) {
        parkedPending_ = 0;
        return;
    }
    const std::size_t r = static_cast<std::size_t>(why);
    parkStats_.replayed[r] += n;
    ++parkStats_.flushes[r];
    game_->replayParked();
    parkedPending_ = 0;
    invalidateRecordingState();
    if (game_->timestampsEnabled()) {
        const std::uint32_t slot = game_->frameSlot();
        game_->timestampMark(frameList(), slot, rhi::TimestampStream::Main,
                             game_->timestampDetails(slot) ? std::format("{} parked cascade scopes ({})", n, why == ParkReason::AfterDepth ? "AfterDepthPrepass" : "fallback") : std::string());
    }
}

void Device::parkReport() {
    const auto now = std::chrono::steady_clock::now();
    if (now - parkReported_ < std::chrono::seconds(5)) return;
    parkReported_ = now;
    if (!cascadePark_ && parkStats_.parked == parkLast_.parked) return;
    const ParkStats& s = parkStats_;
    const ParkStats& l = parkLast_;
    const auto d = [&](ParkReason r) { return s.replayed[static_cast<std::size_t>(r)] - l.replayed[static_cast<std::size_t>(r)]; };
    const auto f = [&](ParkReason r) { return s.flushes[static_cast<std::size_t>(r)] - l.flushes[static_cast<std::size_t>(r)]; };
    spdlog::info("gpu: cascade park (5 s): {} scopes parked, replayed at AfterDepthPrepass {} ({} passes); fallback flushes: inject point {} ({} scopes), submit {} ({}), texture read {} ({}), "
                 "texture released {} ({}), park turned off {} ({})",
                 s.parked - l.parked, d(ParkReason::AfterDepth), f(ParkReason::AfterDepth), f(ParkReason::Inject), d(ParkReason::Inject), f(ParkReason::Submit), d(ParkReason::Submit),
                 f(ParkReason::Read), d(ParkReason::Read), f(ParkReason::Release), d(ParkReason::Release), f(ParkReason::Off), d(ParkReason::Off));
    std::string composed;
    for (std::size_t k = 0; k < std::size(s.composedKind); ++k) {
        const std::uint64_t n = s.composedKind[k] - l.composedKind[k];
        if (n != 0) composed += std::format("{}{} {}", composed.empty() ? "" : ", ", draws::name(static_cast<draws::Kind>(k)), n);
    }
    if (!composed.empty()) spdlog::info("gpu: cascade park (5 s): plain (composed) draws in the cascade scopes by kind: {} (with a vertex capture: {})", composed, s.composedCaptured - l.composedCaptured);
    parkLast_ = s;
}

}  // namespace rvk::d3d9
