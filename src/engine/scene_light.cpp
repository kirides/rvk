#include "engine/scene_light.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include "core/hooks.h"
#include "engine/memread.h"
#include "engine/symbols.h"

namespace rvk::engine::scenelight {
namespace {

constexpr std::size_t kListColour = 0x04, kListSpecular = 0x14, kListDir = 0x24;

using AddFn = void (*)(void* self, void* list);
Hook<AddFn> g_add;

std::mutex g_mutex;
Sun g_sun;
bool g_haveSun = false;
Fog g_fog;
bool g_haveFog = false;
std::uint64_t g_seq = 0;
std::uint64_t g_lastFrameValue = ~0ull;
Counters g_counters;
bool g_freshCounted = false;

void detourAdd(void* self, void* list) {
    g_add.original(self, list);
    Sun s;
    if (list == nullptr || !readAt(list, kListColour, s.colour) || !readAt(list, kListSpecular, s.specular) || !readAt(list, kListDir, s.dir)) return;
    std::lock_guard lock(g_mutex);
    ++g_counters.sunCalls;
    s.stamp = g_seq + 1;
    g_sun = s;
    g_haveSun = true;
}

}  // namespace

std::uint64_t frameSeq() {
    std::lock_guard lock(g_mutex);
    return g_seq;
}

void beginMainView(std::uint64_t frameValue, const void* db) {
    std::lock_guard lock(g_mutex);
    if (frameValue == g_lastFrameValue) return;
    g_lastFrameValue = frameValue;
    ++g_seq;
    ++g_counters.frames;
    if (g_haveSun && g_sun.stamp >= g_seq) ++g_counters.sunFreshFrames;
    // eCGfxFog::Execute(db +0x14c8), unless ms_pMasterFog is set (eSGfxFogData: +0x18 enable, +0x1c ARGB, +0x28 start, +0x2c end, +0x30 density)
    const void* fog = nullptr;
    if (const auto* master = sym().gfxMasterFog; master != nullptr) {
        const void* m = nullptr;
        if (safeRead(master, &m, sizeof(m)) && m != nullptr) fog = m;
    }
    if (fog == nullptr && !readAt(db, 0x14c8, fog)) return;
    std::uint8_t enable = 0;
    std::uint32_t argb = 0;
    float start = 0, end = 0, density = 0;
    if (fog == nullptr || !readAt(fog, 0x18, enable) || !readAt(fog, 0x1c, argb) || !readAt(fog, 0x28, start) || !readAt(fog, 0x2c, end) ||
        !readAt(fog, 0x30, density)) {
        return;
    }
    Fog f;
    if (enable == 1) {
        f.c3[0] = static_cast<float>(argb >> 16 & 0xffu) / 255.0f;
        f.c3[1] = static_cast<float>(argb >> 8 & 0xffu) / 255.0f;
        f.c3[2] = static_cast<float>(argb & 0xffu) / 255.0f;
        if (0.0f < density) {
            const float k = 1.0f / ((end - start) / density);
            f.c4[0] = -(k * start);
            f.c4[1] = k;
            f.c4[2] = density;
        }
    }
    f.stamp = g_seq;
    g_fog = f;
    g_haveFog = true;
}

bool sun(Sun& out, bool& fresh) {
    std::lock_guard lock(g_mutex);
    if (!g_haveSun) return false;
    out = g_sun;
    fresh = g_sun.stamp >= g_seq;
    return true;
}

bool fog(Fog& out) {
    std::lock_guard lock(g_mutex);
    if (!g_haveFog || g_fog.stamp != g_seq) return false;
    out = g_fog;
    return true;
}

Counters counters() {
    std::lock_guard lock(g_mutex);
    return g_counters;
}

namespace {
float maxDiff(const float* a, const float* b) {
    float m = 0;
    for (int i = 0; i < 3; ++i) m = std::max(m, std::abs(a[i] - b[i]));
    return m;
}
}  // namespace

void apply(Usage& u, float* sunColour, float* sunDir, float* fogColour, float* fogParams) {
    // RVK_SCENE_LIGHT_OLD=1: the consumers keep the draw constants of the last draws (the old source), for A/B pictures
    static const bool old = [] {
        char v[8]{};
        return GetEnvironmentVariableA("RVK_SCENE_LIGHT_OLD", v, sizeof(v)) > 0 && v[0] == '1';
    }();
    if (old) {
        u.sunFallback += (sunColour != nullptr || sunDir != nullptr) ? 1 : 0;
        u.fogFallback += (fogColour != nullptr || fogParams != nullptr) ? 1 : 0;
        return;
    }
    Sun s;
    bool fresh = false;
    if (sunColour != nullptr || sunDir != nullptr) {
        if (sun(s, fresh) && fresh) {
            if (sunColour != nullptr) std::memcpy(sunColour, s.colour, 12);
            if (sunDir != nullptr) std::memcpy(sunDir, s.dir, 12);
            ++u.sunThis;
        } else {
            ++u.sunFallback;
        }
    }
    Fog f;
    if (fogColour != nullptr || fogParams != nullptr) {
        if (fog(f)) {
            if (fogColour != nullptr) std::memcpy(fogColour, f.c3, 12);
            if (fogParams != nullptr) std::memcpy(fogParams, f.c4, 12);
            ++u.fogThis;
        } else {
            ++u.fogFallback;
        }
    }
}

void compare(Usage& u, const float* c22, const float* c24, const float* c3, const float* c4) {
    Sun s;
    bool fresh = false;
    if (sun(s, fresh) && fresh) {
        if (c22 != nullptr) u.dSunColour = std::max(u.dSunColour, maxDiff(c22, s.colour));
        if (c24 != nullptr) u.dSunDir = std::max(u.dSunDir, maxDiff(c24, s.dir));
        ++u.compared;
    }
    Fog f;
    if (fog(f)) {
        if (c3 != nullptr) u.dFogColour = std::max(u.dFogColour, maxDiff(c3, f.c3));
        if (c4 != nullptr) u.dFogParams = std::max(u.dFogParams, maxDiff(c4, f.c4));
    }
}

std::string describe(const Usage& u) {
    const Counters c = counters();
    return fmt::format(
        "light from this frame's update: sun {} frames, fallback {}; fog {} / fallback {}; hook vs draw constants over {} draws: sun colour {:.5f} dir {:.5f}, "
        "fog colour {:.5f} params {:.5f} (max abs diff); a sun in a light set in {} of {} frames",
        u.sunThis, u.sunFallback, u.fogThis, u.fogFallback, u.compared, u.dSunColour, u.dSunDir, u.dFogColour, u.dFogParams, c.sunFreshFrames, c.frames);
}

bool install() {
    const auto& s = sym();
    if (s.directionalLightAddToLightList == nullptr) {
        spdlog::warn("engine: eCDirectionalLight_PS::AddToLightList not found: the sun light comes from the draws' constants");
        return false;
    }
    return g_add.install("eCDirectionalLight_PS::AddToLightList", reinterpret_cast<AddFn>(s.directionalLightAddToLightList), &detourAdd);
}

}  // namespace rvk::engine::scenelight
