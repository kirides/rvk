#include "vk/frames.h"

#include <algorithm>
#include <chrono>
#include <format>

#include <spdlog/spdlog.h>

#include "core/gpu_events.h"
#include "vk/context.h"

namespace rvk::vk {

bool Frames::create(Context& ctx) {
    ctx_ = &ctx;
    VkSemaphoreTypeCreateInfo tci{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
    tci.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    tci.initialValue = 0;
    VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &tci};
    if (vkCreateSemaphore(ctx.device(), &sci, nullptr, &timeline_) != VK_SUCCESS) {
        return false;
    }
    ctx.setName(timeline_, VK_OBJECT_TYPE_SEMAPHORE, "rvk frame timeline");
    for (auto& s : slots_) {
        VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        pci.queueFamilyIndex = ctx.queueFamily();
        if (vkCreateCommandPool(ctx.device(), &pci, nullptr, &s.pool) != VK_SUCCESS) {
            return false;
        }
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = s.pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        vkAllocateCommandBuffers(ctx.device(), &ai, &s.cmd);
        vkAllocateCommandBuffers(ctx.device(), &ai, &s.upload);
        if (ctx.namesEnabled()) {
            const auto i = static_cast<std::size_t>(&s - slots_);
            names::object(ctx, s.pool, VK_OBJECT_TYPE_COMMAND_POOL, std::format("rvk frame slot {} pool", i));
            names::object(ctx, s.cmd, VK_OBJECT_TYPE_COMMAND_BUFFER, std::format("rvk frame slot {} commands", i));
            names::object(ctx, s.upload, VK_OBJECT_TYPE_COMMAND_BUFFER, std::format("rvk frame slot {} uploads", i));
        }
    }
    return newChunk(kChunkSize);
}

void Frames::destroy() {
    if (ctx_ == nullptr) {
        return;
    }
    waitIdle();
    runRetired(UINT64_MAX);
    for (auto& c : chunks_) {
        vmaDestroyBuffer(ctx_->allocator(), c.buffer, c.allocation);
    }
    chunks_.clear();
    freeChunks_.clear();
    for (auto& s : slots_) {
        if (s.pool != VK_NULL_HANDLE) {
            vkDestroyCommandPool(ctx_->device(), s.pool, nullptr);
            s.pool = VK_NULL_HANDLE;
        }
    }
    if (timeline_ != VK_NULL_HANDLE) {
        vkDestroySemaphore(ctx_->device(), timeline_, nullptr);
        timeline_ = VK_NULL_HANDLE;
    }
    ctx_ = nullptr;
}

std::uint64_t Frames::completedValue() const {
    std::uint64_t v = 0;
    if (vkGetSemaphoreCounterValue(ctx_->device(), timeline_, &v) == VK_ERROR_DEVICE_LOST) {
        ctx_->reportDeviceLost("vkGetSemaphoreCounterValue");
    }
    return v;
}

void Frames::waitFor(std::uint64_t value) const {
    if (value == 0 || ctx_->lost()) {
        return;  // (a lost device: submissions are dropped, their values are never signalled, nothing is worth waiting for)
    }
    VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
    wi.semaphoreCount = 1;
    wi.pSemaphores = &timeline_;
    wi.pValues = &value;
    // waited in slices (DXVK: 5 s): a GPU that stops making progress is logged instead of hanging silently, a loss seen here
    // gets the device-fault report (before, only submit / present reported it); the wait goes on (a slow driver recovers)
    constexpr std::uint64_t kSliceNs = 4'000'000'000ull;
    for (int slice = 1;; ++slice) {
        const VkResult r = vkWaitSemaphores(ctx_->device(), &wi, kSliceNs);
        if (r == VK_SUCCESS) return;
        if (r == VK_ERROR_DEVICE_LOST) {
            ctx_->reportDeviceLost("vkWaitSemaphores");
            return;
        }
        if (r != VK_TIMEOUT) {
            spdlog::error("vulkan: vkWaitSemaphores (frame value {}): {}", value, resultString(r));
            return;
        }
        spdlog::warn("vulkan: the GPU has not finished frame value {} after {} s (completed {})", value, slice * 4,
                     completedValue());
        if (slice == 1) {
            // a stall: written to the cross-process board, and what the other renderer processes on this GPU did just before (a page fault in
            // one of them stalls every process until the driver resets the GPU; core/gpu_events.h, rt-shadows.md 11.2)
            gpuevents::record(gpuevents::Kind::Stall, std::format("vulkan, frame value {}", value));
            for (const std::string& o : gpuevents::reportOthers()) spdlog::warn("vulkan: {}", o);
        }
    }
}

void Frames::waitIdle() {
    if (ctx_ != nullptr) {
        ctx_->waitIdle();
    }
}

void Frames::begin(bool continuation) {
    Slot& s = slots_[slot()];
    lastSlotWaitMs_ = 0.0;
    const auto t0 = std::chrono::steady_clock::now();
    if (frameValue_ > kInFlight && completedValue() < frameValue_ - kInFlight) {
        waitFor(frameValue_ - kInFlight);
    }
    if (!continuation || memoryEpoch_ == 0) {
        // a new frame: the next memory slot; whatever recorded with it last must have completed (normally long done: it is two frames back)
        memSlot_ = (memSlot_ + 1) % kInFlight;
        ++memoryEpoch_;
        trimRing();  // (before this slot's chunks come back: what is free now was not needed by the frames in flight)
        MemSlot& m = mem_[memSlot_];
        if (m.lastValue != 0 && completedValue() < m.lastValue) waitFor(m.lastValue);
        for (std::size_t c : m.chunks) {
            freeChunks_.push_back(c);
        }
        m.chunks.clear();
        currentChunk_ = SIZE_MAX;
        ring_->ptr = nullptr;  // (the next allocation takes a chunk)
    }
    lastSlotWaitMs_ = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    runRetired(completedValue());
    vkResetCommandPool(ctx_->device(), s.pool, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(s.cmd, &bi);
    s.uploadBegun = false;
    recording_ = true;
}

VkCommandBuffer Frames::uploadCmd() {
    Slot& s = slots_[slot()];
    if (!s.uploadBegun) {
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(s.upload, &bi);
        s.uploadBegun = true;
    }
    return s.upload;
}

bool Frames::submit(VkSemaphore waitAcquire, VkSemaphore signalRendered) {
    Slot& s = slots_[slot()];
    VkCommandBufferSubmitInfo cbs[2]{};
    std::uint32_t ncb = 0;
    if (s.uploadBegun) {
        vkEndCommandBuffer(s.upload);
        cbs[ncb++] = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, s.upload, 0};
    }
    vkEndCommandBuffer(s.cmd);
    cbs[ncb++] = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, s.cmd, 0};

    VkSemaphoreSubmitInfo wait{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    wait.semaphore = waitAcquire;
    wait.stageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    VkSemaphoreSubmitInfo signal[2]{};
    std::uint32_t nsignal = 0;
    signal[nsignal++] = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, timeline_, frameValue_, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0};
    if (signalRendered != VK_NULL_HANDLE) {
        signal[nsignal++] = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, signalRendered, 0, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0};
    }
    VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si.waitSemaphoreInfoCount = waitAcquire != VK_NULL_HANDLE ? 1u : 0u;
    si.pWaitSemaphoreInfos = &wait;
    si.commandBufferInfoCount = ncb;
    si.pCommandBufferInfos = cbs;
    si.signalSemaphoreInfoCount = nsignal;
    si.pSignalSemaphoreInfos = signal;
    const VkResult r = ctx_->queueSubmit(si);
    mem_[memSlot_].lastValue = frameValue_;
    recording_ = false;
    ++frameValue_;
    if (r != VK_SUCCESS) {
        if (!ctx_->lost()) spdlog::error("vulkan: vkQueueSubmit2: {}", resultString(r));  // (a lost device: reported once by Context::reportDeviceLost)
        return false;
    }
    return true;
}

void Frames::retire(std::function<void()> fn) {
    const std::lock_guard lock(retireMutex_);
    // between frames the last submitted frame (frameValue_ - 1) is the last possible user
    retired_.emplace_back(recording_ ? frameValue_ : frameValue_ - 1, std::move(fn));
}

void Frames::runRetired(std::uint64_t completed) {
    std::vector<std::function<void()>> due;
    {
        const std::lock_guard lock(retireMutex_);
        auto it = std::stable_partition(retired_.begin(), retired_.end(), [&](const auto& e) { return e.first > completed; });
        for (auto j = it; j != retired_.end(); ++j) {
            due.push_back(std::move(j->second));
        }
        retired_.erase(it, retired_.end());
    }
    for (auto& fn : due) {
        fn();
    }
}

// A burst (a world load, the first frame's uploads) grows the ring for the rest of the session: chunks that no frame needed for 10 s are given back, one spare stays.
// Free chunks are idle on the GPU: begin() waited for the slot that used them last.
void Frames::trimRing() {
    constexpr std::uint64_t kWindowMs = 10000;
    constexpr std::size_t kSpare = 1;
    idleMin_ = std::min(idleMin_, freeChunks_.size());
    const std::uint64_t now = GetTickCount64();
    if (trimWindow_ == 0) trimWindow_ = now;
    if (now - trimWindow_ < kWindowMs) return;
    if (idleMin_ > kSpare) {
        std::ranges::sort(freeChunks_, {}, [&](std::size_t i) { return chunks_[i].size; });  // (oversized ones go first)
        VkDeviceSize bytes = 0;
        for (std::size_t n = idleMin_ - kSpare; n > 0; --n) {
            Chunk& c = chunks_[freeChunks_.back()];
            freeChunks_.pop_back();
            bytes += c.size;
            vmaDestroyBuffer(ctx_->allocator(), c.buffer, c.allocation);
            c = {};
        }
        spdlog::info("vulkan: upload ring: {} MiB unused for 10 s given back ({} chunks were idle)", bytes >> 20, idleMin_);
    }
    idleMin_ = SIZE_MAX;
    trimWindow_ = now;
}

bool Frames::newChunk(VkDeviceSize minSize) {
    if (!freeChunks_.empty()) {
        for (auto it = freeChunks_.begin(); it != freeChunks_.end(); ++it) {
            if (chunks_[*it].size >= minSize && recording_) {
                currentChunk_ = *it;
                freeChunks_.erase(it);
                mem_[memSlot_].chunks.push_back(currentChunk_);
                return true;
            }
        }
    }
    Chunk c;
    c.size = std::max(kChunkSize, minSize);
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = c.size;
    bci.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
                VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;
    if (ctx_->features().rayTracing.enabled) {
        // dynamic vertex / index data lives here: a BLAS build may read it (docs/research/raytracing.md 2)
        bci.usage |= VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
    }
    VmaAllocationCreateInfo aci{};
    aci.priority = 0.5f;  // VK_EXT_memory_priority: the default (a zero-initialised priority is the lowest)
    aci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(ctx_->allocator(), &bci, &aci, &c.buffer, &c.allocation, &info) != VK_SUCCESS) {
        spdlog::error("vulkan: upload ring chunk of {} MiB failed", c.size >> 20);
        return false;
    }
    c.ptr = static_cast<std::uint8_t*>(info.pMappedData);
    VkBufferDeviceAddressInfo dai{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
    dai.buffer = c.buffer;
    c.address = vkGetBufferDeviceAddress(ctx_->device(), &dai);
    const auto index = static_cast<std::size_t>(std::ranges::find(chunks_, VkBuffer{VK_NULL_HANDLE}, &Chunk::buffer) - chunks_.begin());  // (a trimmed entry, else a new one)
    // per-draw constant blocks, dynamic vertex / index data and the FrameBlock are sub-ranges of these chunks (not nameable)
    names::object(*ctx_, c.buffer, VK_OBJECT_TYPE_BUFFER, std::format("rvk upload ring chunk {} ({} MiB)", index, c.size >> 20));
    if (index == chunks_.size()) chunks_.push_back(c);
    else chunks_[index] = c;
    if (recording_) {
        currentChunk_ = index;
        mem_[memSlot_].chunks.push_back(currentChunk_);
    } else {
        freeChunks_.push_back(index);
    }
    return true;
}

// Vulkan: the shader reference is the device address
rhi::RingAlloc Frames::makeAlloc(const Chunk& c, VkDeviceSize offset) {
    const VkDeviceAddress a = c.address + offset;
    return {reinterpret_cast<std::uint64_t>(c.buffer), offset, c.ptr + offset, rhi::GpuRef{a}, a};
}
// the slow path of the ring: the inline front end (rhi::RingChunkState::tryAlloc) did not fit
rhi::RingAlloc Frames::allocate(VkDeviceSize size, VkDeviceSize alignment, VkDeviceSize minOffset) {
    ring_->bytes += size;
    const VkDeviceSize first = (minOffset + alignment - 1) & ~(alignment - 1);
    if (const rhi::RingAlloc a = ring_->tryAlloc(size, alignment, first); a.ptr != nullptr) return a;
    if (!newChunk(first + size)) {
        return {};
    }
    const Chunk& c = chunks_[currentChunk_];
    ring_->buffer = reinterpret_cast<std::uint64_t>(c.buffer);
    ring_->ptr = c.ptr;
    ring_->ref = rhi::GpuRef{c.address};
    ring_->va = c.address;
    ring_->size = c.size;
    ring_->used = first + size;
    return makeAlloc(c, first);
}

}  // namespace rvk::vk
