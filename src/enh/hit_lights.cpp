#include "enh/hit_lights.h"

#include <algorithm>
#include <cstring>
#include <vector>

#include "engine/lights.h"

namespace rvk::enh {
namespace {

constexpr float kRadius = 12000.0f;  // lights whose reach touches 120 m around the camera: what a reflection shows further away is small and fogged

struct Cache {
    std::uint64_t epoch = ~0ull;  // GameDevice::memoryEpoch: the frame the ring block belongs to
    std::uint32_t words[4]{};
    std::vector<engine::lights::WorldLight> lights;
};
Cache g_cache;  // render thread

}  // namespace

void hitLights(d3d9::Device& device, std::uint32_t out[4]) {
    Cache& c = g_cache;
    const std::uint64_t epoch = device.game().memoryEpoch();
    if (c.epoch != epoch) {
        c.epoch = epoch;
        std::memset(c.words, 0, sizeof c.words);
        const auto& cam = device.camera().valid ? device.camera() : device.lastCamera();
        engine::lights::Stats stats;
        if (engine::lights::collect(cam.position.data(), kRadius, c.lights, stats)) {
            std::erase_if(c.lights, [](const auto& l) { return !(l.range > 1.0f) || l.col[0] + l.col[1] + l.col[2] <= 1e-4f; });
            // as the GI ranks them: brightness x the share of the light's reach the camera is inside of
            const auto score = [&](const engine::lights::WorldLight& l) {
                const float dx = l.pos[0] - cam.position[0], dy = l.pos[1] - cam.position[1], dz = l.pos[2] - cam.position[2];
                const float r2 = l.range * l.range;
                return (l.col[0] + l.col[1] + l.col[2]) * r2 / (dx * dx + dy * dy + dz * dz + r2);
            };
            const std::size_t n = std::min<std::size_t>(c.lights.size(), kHitLightsMax);
            std::partial_sort(c.lights.begin(), c.lights.begin() + static_cast<std::ptrdiff_t>(n), c.lights.end(), [&](const auto& a, const auto& b) { return score(a) > score(b); });
            if (n > 0) {
                if (const rhi::RingAlloc a = device.ring(n * 32, 16); a.ptr != nullptr) {
                    auto* dst = reinterpret_cast<float*>(a.ptr);
                    for (std::size_t i = 0; i < n; ++i, dst += 8) {
                        const auto& l = c.lights[i];
                        const float v[8] = {l.pos[0], l.pos[1], l.pos[2], 1.0f / (l.range * l.range), l.col[0], l.col[1], l.col[2], l.range};
                        std::memcpy(dst, v, sizeof v);
                    }
                    c.words[0] = a.ref.low();
                    c.words[1] = a.ref.high();
                    c.words[2] = static_cast<std::uint32_t>(n);
                }
            }
        }
    }
    std::memcpy(out, c.words, sizeof c.words);
}

}  // namespace rvk::enh
