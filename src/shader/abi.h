#pragma once

// The contract between translated D3D9 shaders (shader/glsl.cpp), hand-written shaders (shaders/**) and the Vulkan renderer.
// Its GLSL side is shaders/include/rvk_abi.glsl (embedded into every translated shader, #included by hand-written ones);
// change both together. rvk_tests (abi_glsl_layout_matches_cpp) compares the offsets of every block below with that file's
// SPIR-V. Design: docs/research/injection.md.
//
// Push constants of draws (112 bytes of the 128 every device has, vertex + fragment):
//   uint64 vsConsts      device address of the vertex shader's StageConsts
//   uint64 psConsts      device address of the pixel shader's StageConsts
//   uint64 draw          device address of the DrawBlock
//   uint64 frame         device address of the FrameBlock (one per frame and submission; 0 never: always uploaded)
//   uint64 prevVsConsts  last frame's StageConsts of the same geometry (motion vectors, VS capture); 0 = not tracked (yet)
//   uint32 drawId        the draw's index in the frame (= its draws::Record index)
//   uint32 flags         bits 0-7 draws::Kind, 8-11 scene::Pass, 12-15 scene::View, 16.. feature bits (kDrawFlag*)
//   uint64 vsWin[4]      the vertex shader's float constants by register window (kVsWindowFirst): translated shaders read c[n]
//   uint64 psWin[4]      through the window that owns register n (RVK_VSC / RVK_PSC), a StageConsts-shaped block whose c[] is
//                        BIASED so that c[n] keeps the D3D9 register number: the address is the block's base minus first * 16
//                        (only registers of the window are ever read). Legacy draws (split constants off, effects, hand-written
//                        shaders reading pc.vs / pc.ps): every window = the draw's one full StageConsts (vsConsts / psConsts).
//                        Split draws: vsConsts / psConsts are 0 and a window block holds only the registers its shader reads
//                        (docs/research/vulkanize/plan.md V2)
//
// StageConsts (std430): vec4 c[256]; ivec4 i[16]; uint b[16]          -> c at 0, i at 4096, b at 4352, 4416 bytes
// DrawBlock (std430):   uint tex[20]; uint smp[20]; vec4 posFix; uint alphaFunc; float alphaRef; uint pad[2]
//                       tex/smp: bindless texture / sampler indices of D3D9 samplers s0..s15 (pixel) and 16..19 (vertex s0..s3)
//                       posFix.xy: added to gl_Position.xy * w. D3D9 puts pixel centres on integer coordinates, Vulkan on
//                       +0.5; moving the geometry half a pixel right/down makes Vulkan sample where D3D9 did:
//                       (+1/width, -1/height) with the y-flipped viewport (rvk_vktest checks this)
//                       posFix.zw: reversed depth (debug.reverse_z): z' = z (1 + zw.x) + zw.y w; (0, 0) = none. Reversed: (-k - 1, 1),
//                       z' = w - k z with k = 1 - near / far, i.e. depth = near / view z (1 near, 0 at infinity); fragment depth
//                       written by a pixel shader: d' = d (1 + zw.x) + zw.y
//                       alphaFunc: D3DCMPFUNC (1 never .. 8 always) in bits 0..7; flags of jittered draws for the cut-outs
//                       (texkill; the alpha test if GREATER / GREATEREQUAL): kAlphaHashed (bit 8) the hashed cut-out, bits
//                       16..21 its noise's frame phase; kAlphaThicken (bit 10) the cut-out threshold lowered by
//                       (bits 24..31 / 255) x min(fwidth, 1); alphaRef: 0..255
//                       pad[0]: debug tint, RGBA8 (unpackUnorm4x8; 0 = none), read only by the tint variant of a pixel
//                       shader (TranslateOptions::tintEpilogue, the "tint draws" debug view); pad[1] unused
//                       psC5: pixel shader constant c5 of this draw (xy the camera obstacle fade, w the alpha reference: the
//                       register is half per-draw data), the pixel window kPsWindowFirst[1] of split draws
// FrameBlock (std430, 976 bytes): the main camera (current + previous), depth conventions, target size, jitter, time, frame
//                       index + flags, bindless slots of the tagged engine images, 16 vec4 feature parameters (below), the
//                       ray tracing scene (TLAS + geometry record addresses, RtGeometryRecord below), the GI volume (enh/gi)
//
// Pass shaders (injected passes, d3d9/inject.h) use their own pipeline layout: set 0 = this bindless set, set 1 = a push
// descriptor set of the pass, 128 bytes of push constants starting with PassPushHeader (GLSL RVK_PASS_PUSH_HEADER).
//
// Descriptor set 0 (bindless, update-after-bind, partially bound; vertex, fragment and compute stages):
//   binding 0: texture2D t2D[]   binding 1: textureCube tCube[]   binding 2: texture3D t3D[]   binding 3: sampler samp[]
//   index 0 of every texture array is a 1x1 (0,0,0,1) texture (D3D9's value of an unbound sampler).
//
// Varyings: location = varyingLocation(usage, usageIndex); vertex inputs: location = v# register index.

#include <cstddef>
#include <cstdint>

#include "shader/sm_ir.h"

namespace rvk::shader::abi {

inline constexpr std::uint32_t kBindingTex2D = 0;
inline constexpr std::uint32_t kBindingTexCube = 1;
inline constexpr std::uint32_t kBindingTex3D = 2;
inline constexpr std::uint32_t kBindingSamplers = 3;
// the ray tracing scene's TLAS (RT tier only): an array of acceleration structures, indexed by FrameBlock::rtInfo[3] (HLSL cannot
// make a ray query from an address); frames in flight use different slots
inline constexpr std::uint32_t kBindingTlas = 4;
inline constexpr std::uint32_t kMaxTlas = 8;

inline constexpr std::uint32_t kFloatConsts = 256;
inline constexpr std::uint32_t kIntConsts = 16;
inline constexpr std::uint32_t kBoolConsts = 16;
inline constexpr std::size_t kStageConstsIntOffset = kFloatConsts * 16;
inline constexpr std::size_t kStageConstsBoolOffset = kStageConstsIntOffset + kIntConsts * 16;
inline constexpr std::size_t kStageConstsSize = kStageConstsBoolOffset + kBoolConsts * 4;

inline constexpr std::uint32_t kPixelSamplers = 16;
inline constexpr std::uint32_t kVertexSamplers = 4;
inline constexpr std::uint32_t kVertexSamplerBase = 16;  // vertex shader s0..s3 -> DrawBlock slots 16..19
inline constexpr std::uint32_t kSamplerSlots = kPixelSamplers + kVertexSamplers;

struct DrawBlock {
    std::uint32_t tex[kSamplerSlots];
    std::uint32_t smp[kSamplerSlots];
    float posFix[4];
    std::uint32_t alphaFunc;
    float alphaRef;
    std::uint32_t pad[2];
    float psC5[4];
};
static_assert(sizeof(DrawBlock) == 208);
// DrawBlock::alphaFunc flags (docs/research/upscaling.md 17 / 19)
inline constexpr std::uint32_t kAlphaHashed = 0x100u;   // upscale.alpha_dither
inline constexpr std::uint32_t kAlphaThicken = 0x400u;  // upscale.cutout_thicken (strength in bits 24..31)

// Constant register windows (split constants, docs/research/vulkanize/V0-constants.md): a stage's float registers are
// partitioned by the engine's pools, each window has its own block (dirty tracking, upload) per draw.
//   VS: 0 c0..c11 (view), 1 c12..c30 (frame: wind, application camera rotation; fog), 2 c31..c231 (object: world, fade, bones,
//       instances, the particle / sky pools), 3 c232..c255 (material)
//   PS: 0 c0..c4 (view, fog), 1 c5 (view xy + alpha reference w: the DrawBlock's psC5), 2 c6..c13 (material), 3 c14..c223 (lights)
inline constexpr std::uint32_t kConstWindows = 4;
inline constexpr std::uint32_t kVsWindowFirst[kConstWindows + 1] = {0, 12, 31, 232, 256};
inline constexpr std::uint32_t kPsWindowFirst[kConstWindows + 1] = {0, 5, 6, 14, 224};
constexpr std::uint32_t constWindow(bool vertex, std::uint32_t reg) {
    const std::uint32_t* f = vertex ? kVsWindowFirst : kPsWindowFirst;
    std::uint32_t w = 0;
    while (w + 1 < kConstWindows && reg >= f[w + 1]) ++w;
    return w;
}

struct PushConstants {
    std::uint64_t vsConsts;
    std::uint64_t psConsts;
    std::uint64_t draw;
    std::uint64_t frame;
    std::uint64_t prevVsConsts;
    std::uint32_t drawId;
    std::uint32_t flags;
    std::uint64_t vsWin[kConstWindows];
    std::uint64_t psWin[kConstWindows];
    // every window = the stage's one full block (split constants off, hand-written shaders)
    void legacyWindows() {
        for (std::uint32_t i = 0; i < kConstWindows; ++i) {
            vsWin[i] = vsConsts;
            psWin[i] = psConsts;
        }
    }
};
static_assert(sizeof(PushConstants) == 112);
// every Vulkan device has at least 128 bytes of push constants: the rest is reserved for later fields
inline constexpr std::uint32_t kPushConstantBudget = 128;
static_assert(sizeof(PushConstants) <= kPushConstantBudget);

// ---- scene variant (docs/research/frame-ownership.md 7.10 / 8): the GPU-driven draw ABI ------------------------------------------------
// A scene variant of a translated / ubershader pair (TranslateOptions::sceneRecord, HLSL `RVK_SCENE_RECORD`) takes everything a draw's push block
// carries from a DrawRecord instead: the vertex shader reads the per-instance-rate stream `uint2 ref` (vertex input location kSceneRefLocation,
// semantic ATTR24; ref.x = record index, ref.y = free for later consumers: instance slot / template id), loads DrawRecord[recordBase + ref.x]
// from the per-frame record buffer and hands the record index to the pixel shader as a nointerpolation uint varying at kSceneVaryingLocation
// (TEXCOORD14: no game shader writes it; the translator refuses a shader that does). The push block of these draws is ScenePush (same 112 bytes;
// `frame` stays at offset 24 so the hooks' rvkLoadFrame(pc.frame) works unchanged; the window / DrawBlock members of PushConstants do not exist).
inline constexpr std::uint32_t kSceneRefLocation = 24;      // vertex input of the ref stream (above every D3D9 v# and the ubershader's compact locations)
inline constexpr std::uint32_t kSceneVaryingLocation = 14;  // VARY14: the record index, vertex -> pixel
inline constexpr std::uint32_t kDrawRecordSize = 128;

// One draw's windows onto the persistent tables (frame-ownership.md 8). Eight window bases (address pairs as in PushConstants::vsWin / psWin), the
// DrawBlock, the draw's flags, and room for the consumers of F2b+. The HLSL twin is RvkDrawRecord (uint4 only).
struct DrawRecord {
    std::uint64_t vsWin[kConstWindows];  // 0: vertex register windows 0..3 (kVsWindowFirst)
    std::uint64_t psWin[kConstWindows];  // 32: pixel register windows 0..3 (kPsWindowFirst)
    std::uint64_t draw;                  // 64: the DrawBlock (RvkDrawData)
    std::uint64_t prevVs;                // 72: a vertex capture address (draw variants; 0 = none)
    std::uint32_t drawId;                // 80: the draw's index in the frame
    std::uint32_t flags;                 // 84: PushConstants::flags (kind / pass / view / UBYTE4 bits)
    std::uint32_t instanceSlot;          // 88: the engine instance's slot in the instance table
    std::uint32_t part;                  // 92: MeshPart table index
    std::uint32_t materialSlot;          // 96: Material table slot
    std::uint32_t illumEntry;            // 100: Illumination table entry
    std::uint32_t c5w;                   // 104: ABI v2 (sceneView): the bits of pixel c5.w (the mask reference of the draw), RVK_PSC(5).w; v1 records: 0
    std::uint32_t reserved0;             // 108: F5-2: the cluster entry id (low 32 bits) of a culled record (args[3] != 0), else 0
    std::uint32_t args[4];               // 112: F2c-4c (persistent owned records; 0 elsewhere): indexCount, firstIndex, vertexOffset (int bits), 0 = the indirect arguments the GPU compaction
                                         // (shaders/gpuscene/owned_compact.comp.hlsl) copies; indexCount 0 = the record draws nothing. args[3] (F5-2) = rowFirst | rowCount << 16: the
                                         // cluster rows (gpuscene::ClusterRow, 32 bytes each) of the draw's range; 0 = not culled
};
static_assert(sizeof(DrawRecord) == kDrawRecordSize && alignof(DrawRecord) == 8);

// ---- S-4 vertex pulling (docs/research/frame-ownership.md 14.12, TranslateOptions::pullVertices, HLSL shaders/include/rvk_pull.hlsli) -------------------------------
// A pulled scene vertex shader has no vertex input but the ref stream: it reads its D3D9 inputs v0..v15 from the draw's static buffers (the mesh arena) by
// reference, in the format the input assembler would have converted. One VertexFetch per persistent DrawRecord slot, in a table parallel to the records
// (ScenePush::spare[0] = its base; block = base + slot * kVertexFetchSize). The indirect command's vertexOffset is 0 (D3D12's SV_VertexID ignores the base
// vertex, Vulkan's VertexIndex includes it): the shader adds baseVertex itself. Vertex address = ref[stream] + (SV_VertexID + baseVertex) * stride[stream] + offset.
inline constexpr std::uint32_t kVertexFetchSize = 128;
inline constexpr std::uint32_t kVertexFetchValid = 0x50554C4Cu;  // 'PULL'
// VertexFetch::attr format codes (the IA conversion each reproduces; 0 = the input is not declared: (0, 0, 0, 1))
enum class PullFormat : std::uint32_t {
    None = 0,
    Float1 = 1, Float2 = 2, Float3 = 3, Float4 = 4,  // R32[G32[B32[A32]]]_SFLOAT: (x, 0, 0, 1) ...
    Bgra8Unorm = 5,                                  // D3DCOLOR (B8G8R8A8_UNORM): bytes B, G, R, A -> (R, G, B, A) / 255
    Rgba8Uscaled = 6,                                // UBYTE4 (R8G8B8A8_USCALED): (b0, b1, b2, b3)
    Rgba8Unorm = 7,                                  // UBYTE4N, and UBYTE4 where the backend reads it as UNORM (D3D12: the push flag bit 17 + register scales it back)
    Rg16Snorm = 8, Rgba16Snorm = 9,                  // SHORT2N / SHORT4N: max(c / 32767, -1)
    Rg16Unorm = 10, Rgba16Unorm = 11,                // USHORT2N / USHORT4N: c / 65535
    Rg16Float = 12, Rgba16Float = 13,                // FLOAT16_2 / FLOAT16_4
};
inline constexpr std::uint32_t kPullAttrOffsetMask = 0xFFFu;  // attr word: byte offset in the vertex (bits 0..11), stream (12..13), format (16..23)
inline constexpr std::uint32_t kPullAttrStreamShift = 12;
inline constexpr std::uint32_t kPullAttrFormatShift = 16;
struct VertexFetch {
    std::uint32_t ref[4][2];   // 0: per stream the reference pair (rvkAddr) of its data as the draw binds it (the arena copy + the stream offset); unused streams 0
    std::uint32_t stride[4];   // 32: per stream the vertex stride in bytes (a multiple of 4)
    std::int32_t baseVertex;   // 48: the D3D9 base vertex index (the draw's vertexOffset minus the arena binding's shift)
    std::uint32_t valid;       // 52: kVertexFetchValid when the block was written for a pulled draw (0 = none: the draw is never pulled)
    std::uint32_t pad[2];      // 56: (pad[0]: CPU statistics, bytes fetched per vertex | those of POSITION0 << 16; no shader reads it)
    std::uint32_t attr[16];    // 64: per input register v0..v15 (offset | stream << 12 | format << 16), 0 = not declared
};
static_assert(sizeof(VertexFetch) == kVertexFetchSize);

struct ScenePush {
    std::uint64_t records;     // 0: the frame's DrawRecord buffer (record i at + i * kDrawRecordSize)
    std::uint64_t pad0;        // 8: (PushConstants::ps)
    std::uint64_t pad1;        // 16: (PushConstants::draw)
    std::uint64_t frame;       // 24: the FrameBlock, as in PushConstants
    std::uint32_t recordBase;  // 32: added to ref.x (a bucket of records that starts inside the buffer)
    std::uint32_t pad2;        // 36
    std::uint64_t views;       // 40: ABI v2 (sceneView): the view table (ViewBlock2 slot i at + i * kViewBlock2Size); 0 in v1 draws
    std::uint64_t spare[8];    // 48: to 112 bytes. spare[0] (HLSL spare1) = S-4: the VertexFetch table of a pulled draw (rvk_pull.hlsli; 0 elsewhere)
};
static_assert(sizeof(ScenePush) == sizeof(PushConstants) && offsetof(ScenePush, frame) == offsetof(PushConstants, frame));

// ---- scene ABI v2 (docs/research/frame-ownership.md 7.19 / 11, TranslateOptions::sceneView, HLSL RVK_SCENE_VIEW) -------------------------------
// The per-frame inputs of a draw leave its record: the view's registers and the pass-wide constants live once per view in a ViewBlock2 of the view table
// (ScenePush::views + slot * kViewBlock2Size), the slot is the ref stream's `y` (ref.y). A v2 shader reads VS windows 0 / 1 and PS window 0 from the view
// block (window base = block + offset - first register * 16: all offsets positive), posFix (half pixel + jitter + depth remap) and pixel c5.xyz from it,
// pixel c5.w from DrawRecord::c5w; the DrawBlock's own posFix / psC5 are not read. The varying VARY14 carries (view slot << kViewSlotShift) | record index.
inline constexpr std::uint32_t kViewBlock2Size = 640;
inline constexpr std::uint32_t kViewSlotShift = 24;
inline constexpr std::uint32_t kSceneRecordMask = (1u << kViewSlotShift) - 1u;
inline constexpr std::uint32_t kViewSlotMainZ = 0, kViewSlotMainSolid = 1, kViewSlotDbvp0 = 2, kViewSlotDbvp1 = 3, kViewSlotCascade0 = 4, kViewSlotDynamicFirst = 8;
struct ViewBlock2 {
    float vs0[12][4];    // 0:   vertex c0..c11 (VS window 0: window base = block)
    float ps0[5][4];     // 192: pixel c0..c4 (PS window 0: base = block + 192)
    float vs1[19][4];    // 272: vertex c12..c30 (VS window 1: base = block + 272 - 12 * 16 = block + 80)
    float posFix[4];     // 576: the DrawBlock's posFix of the view: 1/w + jitter.x, -1/h + jitter.y, depth remap (z, w)
    float c5[4];         // 592: pixel c5.xyz of the pass (w unused: DrawRecord::c5w)
    std::uint32_t flags[4];  // 608: x = the view's own flags (reserved), yzw 0
    std::uint32_t reserved[4];  // 624
};
static_assert(sizeof(ViewBlock2) == kViewBlock2Size && alignof(ViewBlock2) == 4);
inline constexpr std::uint32_t kViewVs0Offset = offsetof(ViewBlock2, vs0), kViewPs0Offset = offsetof(ViewBlock2, ps0), kViewVs1Offset = offsetof(ViewBlock2, vs1),
                               kViewPosFixOffset = offsetof(ViewBlock2, posFix), kViewC5Offset = offsetof(ViewBlock2, c5);
static_assert(kViewVs1Offset >= kVsWindowFirst[1] * 16, "the biased base of VS window 1 must not go below the block");

// PushConstants::flags
inline constexpr std::uint32_t kDrawKindMask = 0xffu;
inline constexpr std::uint32_t kDrawPassShift = 8;
inline constexpr std::uint32_t kDrawViewShift = 12;
inline constexpr std::uint32_t kDrawFlagTinted = 0x10000u;  // the tint debug view's variant draws it
// D3D12 only: bits 17..31 flag the vertex inputs v0..v14 that come from UBYTE4 attributes (UBYTE4 is read as UNORM: v * 255)
constexpr std::uint32_t drawFlags(std::uint32_t kind, std::uint32_t pass, std::uint32_t view) {
    return (kind & kDrawKindMask) | ((pass & 0xfu) << kDrawPassShift) | ((view & 0xfu) << kDrawViewShift);
}

// The per-frame block. Matrices: the engine's row-major, row-vector (v' = v * M) matrices stored as they are; GLSL's
// column-major mat4 reads them as the transpose, so `clip = viewProj * vec4(world, 1)` there.
struct FrameBlock {
    float viewProj[16];
    float invViewProj[16];
    float view[16];
    float proj[16];
    float invView[16];
    float invProj[16];
    float prevViewProj[16];     // = viewProj when kFramePrevValid is clear
    float prevInvViewProj[16];
    float cameraPos[4];         // xyz, w = engine far (c11.w: the depth map stores view depth / w)
    float prevCameraPos[4];
    float depthParams[4];       // projection near, projection far, engine far, 1 / engine far
    float viewport[4];          // scene target width, height, 1 / width, 1 / height (0 before it is known)
    float jitter[4];            // xy this frame's sub-pixel jitter in pixels, zw the previous frame's (0: no TAA yet)
    float time[4];              // seconds since the device was created, seconds since the previous frame, 0, 0
    std::uint32_t frameInfo[4]; // frame index (low 32 bits), kFrame* flags, main views so far this frame, 0
    std::uint32_t images[4];    // bindless t2D slots: scene HDR, refraction copy, depth map; tCube slot of the sky cube
    float params[16][4];        // feature parameters: kFrameParam* (an enhancement owns its indices)
    // the ray tracing scene (enh/rt_scene, docs/research/rt-reflections.md 3; zero while there is none this submission):
    // TLAS device address (low, high: GLSL accelerationStructureEXT(uvec2) needs no shaderInt64), geometry records address
    std::uint32_t rtScene[4];
    std::uint32_t rtInfo[4];    // instances in the TLAS, records, kFrameRt* flags, the TLAS slot in the bindless array (kBindingTlas)
    // the GI probe volume (enh/gi, docs/research/rtgi.md 5; GLSL shaders/include/rvk_gi.glsl): its header's device address
    // (low, high), kFrameGi* flags, 0
    std::uint32_t gi[4];
    // ambient occlusion of this frame (enh/gbuffer GTAO at AfterDepthPrepass, docs/research/rtgi.md 10): bindless t2D slot (R8 / R16F,
    // the scene target's size), bindless sampler, kFrameAo* flags, strength (float bits); the material shaders' GBuffer
    // variant reprojects it with the previous camera and scales the ambient by it
    std::uint32_t ao[4];
    // the screen probes' GI ratio of this frame (enh/gi, rtgi.md 11): bindless t2D slot (RGBA16F at the scene size:
    // rgb the factor on the DDGI irradiance, a = covered), bindless sampler, kFrameSgi* flags, the slot of the second image (RGBA16F: rgb
    // the directional correction, a = history count; 0 = none); this frame's, computed after the z pre-pass
    std::uint32_t sgi[4];
};
static_assert(sizeof(FrameBlock) == 976);
inline constexpr std::uint32_t kFrameSgiHalf = 2u;   // the sgi images have half the scene's size (low bandwidth mode): texel i = pixel 2 i
inline constexpr std::uint32_t kFrameSgiValid = 1u;  // sgi holds this frame's screen probe image
inline constexpr std::uint32_t kFrameGiValid = 1u;  // gi holds a volume header
inline constexpr std::uint32_t kFrameAoValid = 1u;  // ao holds this frame's AO image
inline constexpr std::uint32_t kFrameRtValid = 1u;  // rtScene holds this frame's TLAS (built at AfterDepthPrepass, AfterOpaque without a z pre-pass)
inline constexpr std::uint32_t kFrameCameraValid = 1u;      // this frame's main camera
inline constexpr std::uint32_t kFrameCameraPredicted = 2u;  // the previous frame's (no main view yet this frame)
inline constexpr std::uint32_t kFramePrevValid = 4u;        // the prev* fields hold the frame before
inline constexpr std::uint32_t kFrameReverseZ = 8u;         // the main view's hardware depth is reversed (see DrawBlock posFix.zw)
inline constexpr std::uint32_t kFrameParams = 16;
inline constexpr std::uint32_t kFrameParamDebugView = 0;   // debug.inject_view: x mode, y strength, z grid spacing
inline constexpr std::uint32_t kFrameParamMaterials = 2;   // materials.*: x quality (0 off .. 3), y specular strength, z environment strength, w debug view
inline constexpr std::uint32_t kFrameParamLod = 1;         // lod.trees: x the billboard fade distance scale (Device::lodModule)
inline constexpr std::uint32_t kFrameParamTreeMotion = 7;  // native.tree_motion=compare (frame-ownership.md 14.42): xy the compare buffer reference (uint bits), z 1 = on
inline constexpr std::uint32_t kFrameParamBoneMotion = 6;  // native.bone_motion=compare (frame-ownership.md 14.13): xy the compare buffer's read-write reference (uint bits), z 1 = on
inline constexpr std::uint32_t kFrameParamLightOcc = 8;    // lighting.occupancy (gpu-scene.md 9.15): z mode (0 off: the full cluster path, 1 on: empty clusters take the short path, 2 compare), xy the compare counters' read-write reference (uint bits)
inline constexpr std::uint32_t kFrameParamLights = 4;     // lighting.*: params[4].xy the light table buffer reference (enh/light_table), params[5] = enabled, style (0 original / 1 physical), debug view

// One geometry record per TLAS instance x geometry of the ray tracing scene (enh/rt_scene; GLSL RvkRtRecord in
// shaders/include/rvk_rt.glsl, reached as records[instanceCustomIndex + geometryIndex]). Vertex attributes are words
// `offset | D3DDECLTYPE << 16` (kRtAttribAbsent = not in the declaration). Material fields are filled from M9 P2 on.
struct RtGeometryRecord {
    std::uint32_t vertices[2];   // device address of vertex 0 (the draw's stream offset + base vertex applied)
    std::uint32_t indices[2];    // device address of the draw's first index
    std::uint32_t stride;        // vertex stride (bytes)
    std::uint32_t flags;         // kRtRecord* | draws::Kind << 8 | view bits << 16
    std::uint32_t normal;        // attribute words
    std::uint32_t texcoord0;
    std::uint32_t texcoord1;
    std::uint32_t texcoord6;     // the lightmap uv
    std::uint32_t color0;
    std::uint32_t instanceId;    // stable id of the instance in the registry (debug colours, temporal reuse)
    std::uint32_t albedoTex;     // bindless t2D slot of the diffuse texture (0 = none: kRtUvNoTexture's colour)
    std::uint32_t albedoSampler; // bindless sampler (the draw's sampler states of that slot)
    std::uint32_t alpha;         // alpha test: D3DCMPFUNC | reference (0..255) << 8 (func 8 = always); bits 16-23 kRtAlphaPackLodShift
    std::uint32_t uvSet;         // kRtUv*: which vertex uv set the albedo's coordinate follows from + flags
    // affine map of that uv set to the pixel shader's diffuse coordinate: u' = dot(uvMap[0].xy, uv) + uvMap[0].z, v' with
    // [1]; uvMap[0].w = the constant colour (RGBA8 bits) of kRtUvNoTexture, uvMap[1].w = the opacity texture's bindless slot
    // (kRtUvOpacityTexture)
    float uvMap[2][4];
    // material segments (kRtRecordSegmented): the materials of sub-ranges of this draw range, as the main view drew them
    // (the sun cascades draw a level mesh in one merged range, the main view per material): device address of
    // segmentCount RtMaterialSegment sorted by firstPrimitive; triangles outside every segment keep the record's material
    std::uint32_t segments[2];
    std::uint32_t segmentCount;
    std::uint32_t packWord;      // material pack word (enh/material_pack.h; 0 = none): the ORM / roughness map slot (bits 0-13), constants above
};
static_assert(sizeof(RtGeometryRecord) == 112);
// the material of the record's triangles [firstPrimitive, firstPrimitive + primitiveCount) (the record's fields of that name)
struct RtMaterialSegment {
    std::uint32_t firstPrimitive;
    std::uint32_t primitiveCount;
    std::uint32_t albedoTex;
    std::uint32_t albedoSampler;
    std::uint32_t alpha;
    std::uint32_t uvSet;
    std::uint32_t packWord;
    std::uint32_t pad;
    float uvMap[2][4];
};
static_assert(sizeof(RtMaterialSegment) == 64);
inline constexpr std::uint32_t kRtAttribAbsent = 0xFFFFFFFFu;
inline constexpr std::uint32_t kRtRecordIndex32 = 1u;      // 32-bit indices (else 16-bit)
inline constexpr std::uint32_t kRtRecordAlphaTested = 2u;  // the draw had an alpha test (non-opaque instance)
inline constexpr std::uint32_t kRtRecordSpeedTree = 4u;    // SpeedTree branches / fronds in their rest pose (no wind)
inline constexpr std::uint32_t kRtRecordInstanced = 8u;    // from an instanced batch
inline constexpr std::uint32_t kRtRecordNoDepthWrite = 16u; // a main-view solid draw of it had z writes off (not in the depth buffer)
inline constexpr std::uint32_t kRtRecordDepthBias = 32u;    // a main-view draw of it had a depth bias (the depth buffer is offset)
inline constexpr std::uint32_t kRtRecordSegmented = 64u;    // per-triangle materials: RtGeometryRecord::segments
inline constexpr std::uint32_t kRtRecordDynamic = 128u;     // a skinned draw's vertices captured this frame (world space)
inline constexpr std::uint32_t kRtRecordGlass = 1u << 25;   // a main-view blended pack glass mesh (materials.glass): TLAS mask kRtMaskGlass, only the glass pass sees it
inline constexpr std::uint32_t kRtRecordLayer = 1u << 24;   // a terrain layer: blended over the coplanar layers below by its vertex colour alpha (rvkRtHitSurface)
inline constexpr std::uint32_t kRtRecordKindShift = 8;   // bits 8-15: draws::Kind of the draw
inline constexpr std::uint32_t kRtRecordViewShift = 16;  // bits 16-23: views it was seen in (1 main, 2 sun cascades)
// RtGeometryRecord::uvSet (M9 P2, docs/research/rt-reflections.md 3.2)
inline constexpr std::uint32_t kRtUvSetMask = 0x3u;          // 0 = TEXCOORD0, 1 = TEXCOORD1 of the vertex
inline constexpr std::uint32_t kRtUvApprox = 0x4u;           // the pixel shader's coordinate is not affine in that set (parallax, ...)
inline constexpr std::uint32_t kRtUvNoTexture = 0x8u;        // no diffuse texture: uvMap[0].w holds a colour
inline constexpr std::uint32_t kRtUvHeuristic = 0x10u;       // slot from the bytecode fallback (s9), not the material graph
inline constexpr std::uint32_t kRtUvOpacityShift = 8;        // bits 8-9: the opacity's channel (0 r .. 3 a) of its texture
inline constexpr std::uint32_t kRtUvOpacityOpaque = 0x400u;  // the opacity is no texture: never cut out
inline constexpr std::uint32_t kRtUvOpacityTexture = 0x800u; // the opacity has its own texture (bindless slot in uvMap[1].w)
// bits 16-23 / 24-31: log2(width x height) x 8 of the albedo / the alpha test's texture (0 = unknown: the shader queries the size). The
// records carry them because a size query of a lane-varying bindless index is wrong on Vulkan (rt-reflections.md 3.3.1)
inline constexpr std::uint32_t kRtUvAlbedoAreaShift = 16;
inline constexpr std::uint32_t kRtUvOpacityAreaShift = 24;
// RtGeometryRecord / RtMaterialSegment .alpha bits 16-23: the material-pack map's mip offset against the albedo, 128 + 8 x log2(albedo width / map width)
// (0 = unknown; rvkRtPackLodOffset: a size query of a lane-varying index is wrong on Vulkan, rt-reflections.md 3.3.1)
inline constexpr std::uint32_t kRtAlphaPackLodShift = 16;
inline constexpr std::uint32_t kRtUvEmissive = 0x1000u;       // the material has a textured SelfIllumination role: the GI treats its diffuse colour as light it emits
// TLAS instance masks
inline constexpr std::uint32_t kRtMaskOpaque = 0x01u;
inline constexpr std::uint32_t kRtMaskAlphaTested = 0x02u;
inline constexpr std::uint32_t kRtMaskDynamic = 0x04u;  // characters (skinned draws captured per frame)
inline constexpr std::uint32_t kRtMaskGlass = 0x08u;    // glass panes (materials.glass): left out of every ray except the glass pass's

// Specialisation-constant ids reserved for variant hooks (TranslateOptions::extraGlobals: one SPIR-V module, the variant chosen
// per pipeline). The default translation declares none; the first enhancement that adds an extra output takes these.
inline constexpr std::uint32_t kSpecMotionOutput = 0;  // bool: write screen-space motion to an extra colour output
inline constexpr std::uint32_t kSpecNormalOutput = 1;  // bool: write the interpolated world normal to an extra output

// The first 16 bytes of every pass shader's push block (GLSL RVK_PASS_PUSH_HEADER)
struct PassPushHeader {
    std::uint64_t frame;  // FrameBlock address
    std::uint32_t passId;
    std::uint32_t passFlags;
};
static_assert(sizeof(PassPushHeader) == 16);

inline constexpr std::uint32_t kMaxVaryings = 32;
inline constexpr std::uint32_t kInvalidLocation = 0xFFFFFFFFu;

// Location of an interpolated value between the vertex and pixel shader (both sides use this mapping, so they link
// by semantic, as D3D9 does). kInvalidLocation for semantics that are not varyings (POSITION0, PSIZE).
constexpr std::uint32_t varyingLocation(Usage usage, std::uint32_t index) {
    switch (usage) {
    case Usage::TexCoord: return index < 16 ? index : kInvalidLocation;
    case Usage::Color: return index < 2 ? 16 + index : kInvalidLocation;
    case Usage::Fog: return 18;
    case Usage::Normal: return index < 2 ? 19 + index : kInvalidLocation;
    case Usage::Tangent: return index < 2 ? 21 + index : kInvalidLocation;
    case Usage::Binormal: return index < 2 ? 23 + index : kInvalidLocation;
    case Usage::Position: return index >= 1 && index < 3 ? 24 + index : kInvalidLocation;  // POSITION1/2: 25, 26
    case Usage::BlendWeight: return index == 0 ? 27 : kInvalidLocation;
    case Usage::BlendIndices: return index == 0 ? 28 : kInvalidLocation;
    case Usage::Depth: return index == 0 ? 29 : kInvalidLocation;
    case Usage::PSize: return kInvalidLocation;
    default: return kInvalidLocation;
    }
}

}  // namespace rvk::shader::abi
