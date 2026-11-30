#pragma once

// The scene light of THIS frame, from the engine's own sources (docs/research/rtgi.md 29.x, water.md): the RT passes (water
// reflections, material reflections, GI) used to read the sun colour / direction and the fog from the lit draws' pixel shader
// constants (c22 / c24, c3 / c4), which exist only after the passes that need them ran (the previous frame's values).
//  * sun: a post-hook of eCDirectionalLight_PS::AddToLightList (0x591d90, run per light set by eCLightSet::UpdateIllumination in the
//    update phase, before DoRender): list +0x04 colour x intensity (= c22), +0x14 specular (= c23), +0x24 = -direction (= c24)
//  * fog: the main camera's eCGfxFog object (db +0x14c8: the weather admin writes it in the update phase), read when the frame's
//    first main view starts (scene_hooks), converted with SetFog's formula to c3 / c4
// Vulkan mode only; the hook runs on the engine's thread, readers on any thread.

#include <cstdint>
#include <string>

namespace rvk::engine::scenelight {

struct Sun {
    float colour[4]{};   // c22 (rgb x intensity)
    float specular[4]{}; // c23
    float dir[4]{};      // c24: the direction towards the light (the negated travel direction), not normalised
    std::uint64_t stamp = 0;  // the render frame (frameSeq) the update served
};

struct Fog {
    float c3[4]{};  // (R, G, B, 0) or 0 when the fog is disabled
    float c4[4]{};  // (-start k, k, density, 0) or 0
    std::uint64_t stamp = 0;
};

// render frame counter: advanced once per frame by the first main view (scene_hooks), the sun hook stamps frameSeq() + 1
std::uint64_t frameSeq();

// the first main view of a frame begins: advances the counter, reads the fog from the frustum database `db`
void beginMainView(std::uint64_t frameValue, const void* db);

// the latest sun; false until one was seen. `fresh` = the update that wrote it served this frame (no sun in any light set this
// frame -> false: indoors, menu)
bool sun(Sun& out, bool& fresh);
// this frame's fog (false when no main view began yet)
bool fog(Fog& out);

// the counters of the consumers' log lines
struct Counters {
    std::uint64_t sunCalls = 0;
    std::uint64_t frames = 0;       // frames begun
    std::uint64_t sunFreshFrames = 0;
};
Counters counters();

// What a consumer did with the light (its log line): this frame's source used / the fallback (the draw constants) kept, and the
// largest difference of the hook's value against the draw constants it replaces (compare)
struct Usage {
    std::uint64_t sunThis = 0, sunFallback = 0, fogThis = 0, fogFallback = 0;
    std::uint64_t compared = 0;
    float dSunColour = 0, dSunDir = 0, dFogColour = 0, dFogParams = 0;
};

// Overwrites sunColour / sunDir (c22 / c24 layout, xyz) and fogColour / fogParams (c3 / c4, xyz) with this frame's values where
// the sources have them (else the arrays keep the caller's fallback). Any pointer may be null (not used by the caller).
void apply(Usage& u, float* sunColour, float* sunDir, float* fogColour, float* fogParams);
// the difference of the sources against draw constants (`c22`, `c24`, `c3`, `c4`; null = skip), when the sources are fresh
void compare(Usage& u, const float* c22, const float* c24, const float* c3, const float* c4);
// "sun this frame N / fallback M, fog ..., max diff ..." for a log line
std::string describe(const Usage& u);

bool install();

}  // namespace rvk::engine::scenelight
