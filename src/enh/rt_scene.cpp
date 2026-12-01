#include "enh/rt_scene.h"
#include "core/ws37.h"
#include "gpuscene/verify.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <format>
#include <string>

#include <spdlog/spdlog.h>

#include "engine/materials.h"
#include "engine/scene_table.h"
#include "enh/material_variant.h"
#include "enh/rhi_scope.h"
#include "enh/tree_wind.h"
#include "shader/embedded.h"
#include "engine/memread.h"
#include "shader/pass_push.h"

namespace rvk::enh {

namespace abi = shader::abi;
using d3d9::draws::Kind;
using d3d9::scene::Pass;
using d3d9::scene::View;

namespace {

constexpr std::uint8_t kDeclFloat1 = 0, kDeclFloat3 = 2;  // D3DDECLTYPE
constexpr std::uint32_t kInstanceDataBase = 32;           // c32 g_vInstanceData[200]
constexpr std::uint32_t kInstanceDataEnd = 232;
constexpr std::uint32_t kMaxBatch = 64;                    // instances read per instanced draw (the engine: <= 50)
constexpr std::uint64_t kChurnWindow = 90;   // frames: a range with kChurnLimit new instances in this many is volatile (rt-shadows.md 5)
constexpr std::uint32_t kChurnLimit = 48;
constexpr std::uint64_t kVolatileKeep = 3;   // frames a volatile range's instance stays in the TLAS after its last sighting
constexpr std::uint32_t kMaxCascadeTrees = 64;    // ... of them from the sun cascades' views (trees the main view does not draw), counted apart
constexpr std::uint32_t kMaxAnimatedTrees = 160;  // SpeedTree draws captured per frame (their captures take 32 bytes per vertex of the frame's ring)
// F4-5 (native.tree_wind): the stages line reads these (TreeWindState)
std::atomic<bool> g_treeWindArmed{false};
std::atomic<bool> g_treeWindRequested{false};
std::atomic<std::uint64_t> g_treeWindJobs{0}, g_treeWindOwned{0};
constexpr float kBoxMaxRadius = 2000.0f;        // world units (20 m): bigger objects (cliffs, level meshes) never become boxes
constexpr std::uint32_t kBoxMinTriangles = 64;  // a smaller BLAS gains nothing from a 12-triangle box
constexpr float kBoxShrink = 0.92f;             // the box's half extents relative to the object's bounds
constexpr float kTreeThin = 0.45f;              // a tree's box: the two short axes relative to the shrunk bounds
constexpr std::uint64_t kOpaqueRecent = 600;               // frames: "the main view draws this range opaque"
constexpr std::uint64_t kMaterialRefresh = 64;             // frames: a BLAS's material is resolved again (animated uv maps)
// why a draw was not taken (logged once each)
enum Reason : std::uint32_t {
    kReasonDeclaration = 1,
    kReasonBaseVertex,
    kReasonIndexRange,
    kReasonVertexRange,
    kReasonReadFailed,
    kReasonAsCreate,
    kReasonScratch,
};

double msSince(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

std::uint32_t word(const d3d9::VertexElement& e) { return static_cast<std::uint32_t>(e.offset) | (static_cast<std::uint32_t>(e.type) << 16); }

void split(rhi::GpuRef a, std::uint32_t (&out)[2]) {
    out[0] = a.low();
    out[1] = a.high();
}

// a buffer's location in both forms: the shader reference (records, push data) and the raw address (acceleration structure geometry)
rhi::GpuAddr addrOf(const rhi::Buffer& b, std::uint64_t offset = 0) {
    const std::array<std::uint32_t, 2> r = b.shaderRef(offset);
    return {rhi::GpuRef::fromWords(r[0], r[1]), b.gpuAddress() + offset};
}

// The alpha test of a geometry record (func | ref << 8, D3DCMP_*). SpeedTrees: the engine's cut-out is GREATER against the
// shader's MaskReference, 80 for every SpeedTree material (rt-albedo-facts.md 2); it is done by `texkill` in the z / shadow
// passes, so a draw's own alpha-test state (the last sighting's, any pass) says nothing about it. Others: the draw's state,
// else the masked material's own (GREATER MaskReference), else D3DCMP_ALWAYS.
constexpr std::uint32_t kSpeedTreeAlpha = 5u | (80u << 8);
std::uint32_t recordAlpha(std::uint32_t flags, std::uint32_t data, const RtMaterial* m) {
    if ((flags & abi::kRtRecordSpeedTree) != 0 && (flags & abi::kRtRecordAlphaTested) != 0) return kSpeedTreeAlpha;
    if ((data & 0xFFFFu) != 0) return data & 0xFFFFu;
    return m != nullptr && m->alpha != 0 ? m->alpha : 8u;
}

}  // namespace

RtScene::RtScene(d3d9::Device& device) : dev_(device) {
    registry_.onAdded = [this](const rt::Registry::Instance& in) {
        ++sceneEvents_;
        if (Blas* b = findBlas(in.blas)) {
            ++b->refs;
            in.user = b;
        }
    };
    registry_.onRemoved = [this](const rt::Registry::Instance& in) {
        ++sceneEvents_;
        if (in.gpuSlot != rtbuild::kNone) gpu_.inputSlots.release(in.gpuSlot, dev_.frameValue());  // (frame-ownership.md 14.43)
        if (Blas* b = findBlas(in.blas); b != nullptr && b->refs > 0) --b->refs;
        if (in.pinned) tableInstanceRemoved(in.key);
    };
}

RtScene::~RtScene() {
    consumers_.clear();
    deactivate();
}

bool RtScene::supported() const { return dev_.game().gameCaps().rayTracing; }

void RtScene::acquire(const void* consumer) {
    consumers_.insert(consumer);
    if (!active_ && supported() && !failed_) activate();
}

void RtScene::release(const void* consumer) {
    consumers_.erase(consumer);
    if (consumers_.empty() && active_) deactivate();
}

void RtScene::activate() {
    active_ = true;
    dev_.addDrawObserver(this);
    // before every other pass at AfterOpaque (they may trace it)
    // built right after the z pre-pass (the consumers that shade this frame's surfaces need it before the solid pass: the
    // screen probes); AfterOpaque builds it in frames without a z pre-pass
    passId_ = dev_.addPass(d3d9::inject::Point::AfterDepthPrepass, "rt.scene", [this](d3d9::PassContext& ctx) { record(ctx); }, this, -100);
    passId2_ = dev_.addPass(d3d9::inject::Point::AfterOpaque, "rt.scene", [this](d3d9::PassContext& ctx) { record(ctx); }, this, -100);
    // F4-5: the animated trees' wind by compute (the frame's observations of the solid pass, before a scene built at AfterOpaque takes them)
    passId3_ = dev_.addPass(d3d9::inject::Point::AfterOpaque, "rt.tree_wind", [this](d3d9::PassContext& ctx) {
        if (ctx.mainView == 1) recordTreeWind(ctx.cmd);
    }, this, -110);
    lastLog_ = std::chrono::steady_clock::now();
    iv_ = {};
    spdlog::info("rt: scene: on (TLAS cap {} instances, {} builds / {}k triangles per frame, BLAS budget {} MiB, radius {:.0f})",
                 limits_.maxInstances, limits_.buildsPerFrame, limits_.trianglesPerFrame / 1000, limits_.memoryBudget >> 20,
                 limits_.radius);
}

void RtScene::deactivate() {
    if (!active_) return;
    active_ = false;
    dev_.removeDrawObserver(this);
    if (passId_ != 0) dev_.removePass(passId_);
    if (passId2_ != 0) dev_.removePass(passId2_);
    if (passId3_ != 0) dev_.removePass(passId3_);
    passId_ = passId2_ = passId3_ = 0;
    logStats(true);
    tableClear();
    f81_.clear();
    f81c_.clear();
    treeTpl_.clear();
    f81PrevDigest_.clear();
    ++exclEpoch_;
    registry_.clear();
    dropDynamic(true, 0);
    destroySkin();
    destroyTreeWind();
    std::vector<std::uint64_t> ids;
    ids.reserve(blas_.size());
    for (const auto& [id, b] : blas_) ids.push_back(id);
    for (std::uint64_t id : ids) dropBlas(id, false);
    pending_.clear();
    layers_.clear();
    materials_.clear();
    destroyResources();
    dev_.setRtScene({});
    dev_.setStatus("rt.scene", {});
    spdlog::info("rt: scene: off (GPU memory released)");
}

// ---- draw observation -----------------------------------------------------------------------------------------------------

bool RtScene::observes(Kind kind, d3d9::scene::Phase phase) const {
    // characters: the main view's solid pass (also their motion) and the sun cascades' views (this frame's pose, before the main view)
    // (with the skinning pass: the z pre-pass's draws too, they carry this frame's bone matrices before the TLAS is built)
    if (kind == Kind::Skinned) {
        return dynamic_ && ((phase.view == View::Main && (phase.pass == Pass::Solid || (skinWanted_ && phase.pass == Pass::DepthPrepass))) ||
                            phase.view == View::Shadow);
    }
    if (kind == Kind::Refracted) return phase.view == View::Main;  // learnt as water (excluded in every view)
    if (kind != Kind::StaticMesh && kind != Kind::InstancedMesh && kind != Kind::SpeedTree) return false;
    if (phase.view == View::Shadow) return (views_ & 2) != 0;
    // the main view's alpha passes too: their (blended) meshes are learnt as not opaque, the cascades draw them unblended
    return phase.view == View::Main && (views_ & 1) != 0 &&
           (phase.pass == Pass::Solid || phase.pass == Pass::DepthPrepass || phase.pass == Pass::Alpha || phase.pass == Pass::AlphaLate);
}

std::string RtScene::describe(std::uint64_t frame, std::uint32_t index) const {
    for (const auto& [f, list] : contents_) {
        if (f != frame) continue;
        if (index >= list.size()) return std::format("record {} beyond the {} instances", index, list.size());
        const Entry& e = list[index];
        std::string s = std::format("instance #{} at ({:.0f}, {:.0f}, {:.0f}), flags 0x{:x} (kind {}, views {}{}{}{})", e.instanceId,
                                    e.translation[0], e.translation[1], e.translation[2], e.flags,
                                    d3d9::draws::name(static_cast<Kind>((e.flags >> abi::kRtRecordKindShift) & 0xFF)),
                                    (e.flags >> abi::kRtRecordViewShift) & 0xFF, (e.flags & abi::kRtRecordAlphaTested) ? ", alpha-tested" : "",
                                    (e.flags & abi::kRtRecordInstanced) ? ", instanced" : "", (e.flags & abi::kRtRecordNoDepthWrite) ? ", no z write" : (e.flags & abi::kRtRecordDepthBias) ? ", depth bias" : "");
        const auto it = blas_.find(e.blas);
        if (it == blas_.end()) return s + ", BLAS gone";
        const Blas& b = it->second;
        const rt::BlasKey& k = b.key;
        const RtMaterial* m = e.material != 0 ? materials_.get(e.material) : nullptr;
        if (m == nullptr) m = bestMaterial(b);
        const std::string mat = m == nullptr ? std::string("none")
                                             : std::format("#{} '{}' (of {} on the BLAS, albedo {}, uv 0x{:x}{}{})", e.material, m->name,
                                                           b.materials.size(), m->albedo != nullptr ? "yes" : "no", m->uvSet,
                                                           m->masked ? ", masked" : "", m->dead ? ", dead" : "");
        std::string slots;
        for (const Blas::MaterialSlot& ms : b.materials) {
            const RtMaterial* sm = materials_.get(ms.id);
            slots += std::format(" [#{} '{}' rank {}{}]", ms.id, sm != nullptr ? sm->name : std::string("gone"), ms.rank, ms.overlay ? " overlay" : "");
        }
        return s + std::format("; BLAS #{}: vb {}#{} + {} stride {}, ib {}#{} first {} x {} triangles, base {}, bounds ({:.0f} {:.0f} {:.0f})..({:.0f} "
                               "{:.0f} {:.0f}); material {} entity {} op 0x{:x}; rt material {}",
                               b.id, k.vb, k.vbGen, k.vertexOffset, k.stride, k.ib, k.ibGen, k.first, k.primitives, k.baseVertex,
                               b.bounds.min[0], b.bounds.min[1], b.bounds.min[2], b.bounds.max[0], b.bounds.max[1], b.bounds.max[2],
                               b.material, b.entity, b.opDesc, mat) + "; slots" + slots;
    }
    return std::format("frame {} not kept", frame);
}

void RtScene::setViews(std::uint8_t mask) {
    if (mask == views_) return;
    views_ = mask;
    ++exclEpoch_;
    registry_.clear();
    spdlog::info("rt: scene: sources {}", mask == 3 ? "main view + sun cascades" : mask == 1 ? "main view" : "sun cascades");
}

RtScene::Layout RtScene::layoutOf(const d3d9::VertexDecl* decl) {
    Layout l;
    if (decl == nullptr) return l;
    using shader::Usage;
    for (const d3d9::VertexElement& e : decl->elements()) {
        const auto usage = static_cast<Usage>(e.usage);
        if (usage == Usage::Position) {
            if (e.usageIndex == 0) {
                l.positionOk = e.stream == 0 && e.offset == 0 && e.type == kDeclFloat3;
            } else {
                l.unsupported = true;  // morph targets: positions + deltas
            }
            continue;
        }
        if (e.stream != 0) {
            if (usage == Usage::TexCoord && e.usageIndex == 4 && e.type == kDeclFloat1) {
                l.instanceStream = e.stream;
                l.instanceOffset = e.offset;
            }
            continue;
        }
        if (usage == Usage::Normal && e.usageIndex == 0) l.normal = word(e);
        else if (usage == Usage::TexCoord && e.usageIndex == 0) l.texcoord0 = word(e);
        else if (usage == Usage::TexCoord && e.usageIndex == 1) l.texcoord1 = word(e);
        else if (usage == Usage::TexCoord && e.usageIndex == 6) l.texcoord6 = word(e);
        else if (usage == Usage::Color && e.usageIndex == 0) l.color0 = word(e);
    }
    return l;
}

rt::BlasKey RtScene::keyOf(const d3d9::ReplaceQuery& q) {
    rt::BlasKey key;
    const d3d9::ResourceRef vr = q.vertexBuffer->ref(), ir = q.indexBuffer->ref();
    key.vb = vr.id;
    key.vbGen = vr.generation;
    key.ib = ir.id;
    key.ibGen = ir.generation;
    key.vertexOffset = q.vertexOffset;
    key.stride = q.vertexStride;
    key.first = q.first;
    key.primitives = q.primitives;
    key.baseVertex = q.baseVertex;
    key.index32 = q.indexBuffer->index32() ? 1u : 0u;
    key.strip = q.primitiveType == 5 ? 1u : 0u;
    return key;
}

// The engine's sub-meshes inside a depth-only draw (the main view's z pre-pass and the sun cascades run
// eCMeshResource2::RenderZPass: one draw over a merged index range of the opaque sub-meshes, masked ones alone, no
// eCSubMesh::Render and so no material in the draw tag; docs/research/rt-reflections.md 3.3). eCRenderContextMesh +0x28 =
// its eCMeshResource2; sub-meshes at +0x58 (pointer) / +0x60 (count), 0x48 bytes each: first index +0x28, index count +0x2c,
// eCMaterialResource2* +0x38 [C, Engine.dll RenderZPass 0x7603b0]. Sub-meshes lying wholly inside the draw's range, in
// primitives relative to its start.
bool RtScene::engineSubMeshes(const d3d9::ReplaceQuery& q, std::vector<EngineSub>& out) {
    out.clear();
    if (q.tag == nullptr || q.tag->source != d3d9::draws::Source::Mesh || q.tag->material != nullptr || q.tag->context == nullptr ||
        q.instanced || q.primitiveType != 4) {
        return false;
    }
    const void* mesh = nullptr;
    const std::uint8_t* subs = nullptr;
    std::int32_t count = 0;
    if (!engine::readAt(q.tag->context, 0x28, mesh) || mesh == nullptr || !engine::readAt(mesh, 0x58, subs) || subs == nullptr ||
        !engine::readAt(mesh, 0x60, count) || count <= 0 || count > 4096) {
        return false;
    }
    const std::uint64_t first = q.first, end = first + 3ull * q.primitives;
    for (std::int32_t i = 0; i < count; ++i) {
        std::uint32_t range[2]{};
        const void* material = nullptr;
        const std::uint8_t* sub = subs + static_cast<std::size_t>(i) * 0x48;
        if (!engine::safeRead(sub + 0x28, range, sizeof(range)) || !engine::readAt(sub, 0x38, material)) return false;
        if (material == nullptr || range[1] < 3 || range[0] < first || static_cast<std::uint64_t>(range[0]) + range[1] > end) continue;
        if ((range[0] - first) % 3 != 0) continue;
        out.push_back({static_cast<std::uint32_t>((range[0] - first) / 3), range[1] / 3, material});
    }
    std::sort(out.begin(), out.end(), [](const EngineSub& a, const EngineSub& b) { return a.firstPrimitive < b.firstPrimitive; });
    return !out.empty();
}

// A hardware batch (eCMeshResource2::ExecuteRenderInstances(sub) 0x7607b0, render-op node 0xffffff, desc & 0xff = the
// sub-mesh): the engine draws it without eCSubMesh::Render, so the draw tag has no material and the RT material fell back to
// the bytecode heuristic (never masked: the masked vegetation batches entered the TLAS opaque; frame-ownership.md 14.19.1).
// The op's sub-mesh +0x38 is the material the per-instance path (eCSubMesh::Render) tags; the draw's index range must lie
// inside the sub-mesh's (+0x28 first index, +0x2c count).
const void* RtScene::batchMaterial(const d3d9::ReplaceQuery& q) { return batchMaterialOf(q.tag, q.instanced, q.primitiveType, q.first, q.primitives); }

const void* RtScene::batchMaterialOf(const d3d9::draws::Tag* tag, bool instanced, std::uint32_t primitiveType, std::uint32_t qFirst, std::uint32_t qPrimitives) {
    if (tag == nullptr || !instanced || tag->source != d3d9::draws::Source::Mesh || tag->material != nullptr || tag->context == nullptr ||
        (tag->opDesc >> 8) != 0xffffffu || primitiveType != 4) {
        return nullptr;
    }
    const std::uint32_t sub = tag->opDesc & 0xffu;
    const void* mesh = nullptr;
    const std::uint8_t* subs = nullptr;
    std::int32_t count = 0;
    if (!engine::readAt(tag->context, 0x28, mesh) || mesh == nullptr || !engine::readAt(mesh, 0x58, subs) || subs == nullptr ||
        !engine::readAt(mesh, 0x60, count) || count <= 0 || count > 4096 || static_cast<std::int32_t>(sub) >= count) {
        return nullptr;
    }
    const std::uint8_t* s = subs + static_cast<std::size_t>(sub) * 0x48;
    std::uint32_t range[2]{};
    const void* material = nullptr;
    if (!engine::safeRead(s + 0x28, range, sizeof(range)) || !engine::readAt(s, 0x38, material) || material == nullptr) return nullptr;
    const std::uint64_t first = qFirst, end = first + 3ull * qPrimitives;
    if (first < range[0] || end > static_cast<std::uint64_t>(range[0]) + range[1]) return nullptr;
    return material;
}

// a depth-only draw's materials from the engine's sub-meshes: one sub-mesh over the whole range = the draw's material
// (`tagOut` gets it); several (a merged range) = per-triangle materials of the BLAS (engine segments, resolved once)
void RtScene::learnEngineMaterials(d3d9::Device& dev, const d3d9::ReplaceQuery& q, Blas& b, d3d9::draws::Tag& tagOut, bool& single) {
    single = false;
    if (q.tag == nullptr || q.tag->material != nullptr) return;
    if (const void* batch = batchHeuristic_ ? nullptr : batchMaterial(q); batch != nullptr) {
        tagOut = *q.tag;
        tagOut.material = batch;
        single = true;
        ++iv_.batchMaterials;
        return;
    }
    const bool depthOnly = q.phase.view == View::Shadow || q.phase.pass == Pass::DepthPrepass;
    if (!depthOnly) return;
    const std::uint64_t frame = dev.frameValue();
    if (b.engineChecked != 0 && frame < b.engineChecked + kMaterialRefresh * 4 && !b.engineDead) {
        if (b.engineSingle != nullptr) {
            tagOut = *q.tag;
            tagOut.material = b.engineSingle;
            single = true;
        }
        return;
    }
    std::vector<EngineSub> subs;
    if (!engineSubMeshes(q, subs)) {
        b.engineChecked = frame;
        return;
    }
    if (subs.size() == 1 && subs[0].firstPrimitive == 0 && subs[0].primitives == q.primitives) {
        b.engineSingle = subs[0].material;
        b.engineChecked = frame;
        b.engineDead = false;
        tagOut = *q.tag;
        tagOut.material = b.engineSingle;
        single = true;
        return;
    }
    b.engineChecked = frame;
    if (b.key.primitives < 64) return;
    // a merged range: each sub-mesh's material (the pool image of its diffuse: the depth pass samples none)
    std::vector<Blas::Segment> segs;
    d3d9::draws::Tag t = *q.tag;
    d3d9::ReplaceQuery qs = q;
    qs.tag = &t;
    for (const EngineSub& e : subs) {
        t.material = e.material;
        const std::uint32_t id = materials_.resolve(dev, qs);
        if (id == 0) continue;
        segs.push_back({e.firstPrimitive, e.primitives, 0, id});
    }
    for (const Blas::Segment& old : b.engineSegments) materials_.release(old.material);
    b.engineSegments = std::move(segs);
    b.engineSingle = nullptr;
    b.engineChecked = frame;
    b.engineDead = false;
    b.segmentsFrame = 0;  // the record's segment table again
    ++iv_.engineMerged;
}

std::uint8_t RtScene::viewBit(View v) const { return v == View::Main ? 1 : v == View::Shadow ? 2 : 4; }

namespace {
constexpr const char* kWhyLeaves = "leaves (op > 1)";  // (observe()'s reject reason and treeObserveNoop's test of "already logged": one pointer)
}

void RtScene::observe(d3d9::Device& dev, const d3d9::ReplaceQuery& q) {
    if (ordProbe_ != nullptr) *ordProbe_ = kOrdNothing;  // (14.44 verify: the outcome reached, set at the branches below)
    if (!active_) return;
    const bool timed = dev.perfEnabled();
    const auto t0 = timed ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    // F8-1 census (frame-ownership.md 14.30): observe() calls by kind x view / pass x source (composed / owned), their time and sightings
    const int ck = q.kind == Kind::StaticMesh ? 0 : q.kind == Kind::InstancedMesh ? 1 : q.kind == Kind::SpeedTree ? 2 : q.kind == Kind::Skinned ? 3 : 4;
    const int cv = q.phase.view == View::Shadow ? 3 : q.phase.view != View::Main ? 3 : q.phase.pass == Pass::DepthPrepass ? 0 : q.phase.pass == Pass::Solid ? 1 : 2;
    ObsCensus& cen = census_[ck][cv][dev.ownedReplayActive() ? 1 : 0];
    ++cen.calls;
    struct Timer {
        RtScene& s;
        ObsCensus& c;
        bool on;
        std::chrono::steady_clock::time_point t0;
        std::uint64_t sight0;
        ~Timer() {
            c.sightings += s.iv_.sightings - sight0;
            if (!on) return;
            const double ms = msSince(t0);
            s.iv_.observeMs += ms;
            c.ms += ms;
        }
    } timer{*this, cen, timed, t0, iv_.sightings};
    if (q.kind == Kind::Skinned) {
        observeSkinned(dev, q);
        return;
    }
    // F8-1: the observation coversDraw armed records the record's script (f81Finish at the end: kept, compared on a check frame)
    struct F81Recorder {
        RtScene& s;
        d3d9::Device& dev;
        bool on = false;
        ~F81Recorder() {
            if (on) s.f81Finish(dev);
        }
    } f81rec{*this, dev};
    if (f81Arm_.valid) {
        f81Scratch_.sights.clear();
        f81Scratch_.reached = f81Scratch_.bad = f81Scratch_.valid = false;
        f81Scratch_.instanced = f81Scratch_.fromStream = false;
        f81Scratch_.n = 0;
        f81Rec_ = &f81Scratch_;
        f81rec.on = true;
    }
    treeTplArm_ = nullptr;  // (treeRunFast arms the full observation below when it wants the template learned)
    if (q.kind == Kind::SpeedTree && q.phase.view == View::Main && q.phase.pass == Pass::DepthPrepass && treePreActive()) {
        observeTreePre(dev, q);
        return;
    }
    if (f81On_ && q.kind == Kind::SpeedTree && q.phase.view == View::Main && q.phase.pass == Pass::Solid && treeRunFast(dev, q)) return;
    ++iv_.observed;
    const auto skip = [&] { ++iv_.skipped; };
    const bool speedTree = q.kind == Kind::SpeedTree;
    // SpeedTree branches / fronds: the first rejection of each kind is logged (diagnostics)
    const auto reject = [&](const char* why) {
        if (speedTree && speedTreeLogged_.size() < 16 && speedTreeLogged_.insert(why).second) {
            spdlog::info("rt: scene: SpeedTree draw (op {}, {} {}, stride {}) not taken: {}", q.tag != nullptr ? q.tag->opDesc : 0u,
                         d3d9::scene::name(q.phase.view), d3d9::scene::name(q.phase.pass), q.vertexStride, why);
        }
        skip();
    };
    d3d9::Buffer* vb = q.vertexBuffer;
    d3d9::Buffer* ib = q.indexBuffer;
    // triangle lists; strips (SpeedTree branches / fronds) are converted to lists at build time
    if (q.primitiveType != 4 && q.primitiveType != 5) return reject("not a triangle list / strip");
    if (vb == nullptr || ib == nullptr || q.primitives == 0 || q.engineVs == nullptr) return skip();
    // water reflects, it is not reflected: its meshes are learnt from the main view's refracted / water draws and left out
    // of every view (the sun cascades draw the sea too, untagged: StaticMesh there)
    // the same holds for meshes the main view draws alpha-blended (shore overlays, glass, ...)
    // (a window of the pack's glass entries is drawn in the refracted pass like water, but it is no water: kept as a glass pane while a glass consumer exists)
    const bool mainBlended = q.phase.view == View::Main && q.blending;
    const bool realWater = q.tag != nullptr && q.tag->water != d3d9::draws::Water::None;
    const bool glassDraw = q.phase.view == View::Main && (q.blending || q.kind == Kind::Refracted) && !realWater && isGlassDraw(q);
    const bool water = !glassDraw && (q.kind == Kind::Refracted || realWater);
    if (water || (mainBlended && !glassDraw)) {
        learnExcluded(q, water);
        if (ordProbe_ != nullptr) *ordProbe_ = water ? kOrdExclWater : kOrdExclBlended;
        // the terrain: a z pre-pass of the range (opaque, its BLAS) and blended layers in the solid pass (each its own
        // material on the same geometry): the frame's first layer is the base, its material is the range's
        if (!water && q.vertexBuffer != nullptr && q.indexBuffer != nullptr && !q.vertexBuffer->ringCopied() &&
            !q.indexBuffer->ringCopied()) {
            const rt::BlasKey key = keyOf(q);
            if (const auto it = blasByKey_.find(key); it != blasByKey_.end()) {
                Blas* b = it->second;
                if (b != nullptr && blendLogged_.size() < 200 && blendLogged_.insert(reinterpret_cast<std::uintptr_t>(q.tag != nullptr ? q.tag->material : nullptr) ^ q.enginePs->hash).second) {
                    spdlog::info("rt: scene: main-view blended draw of BLAS #{} ({} {}): material '{}', blend {}/{}{}", b->id, d3d9::scene::name(q.phase.pass),
                                 q.instanced ? "instanced" : "plain", q.tag != nullptr && q.tag->material != nullptr ? engine::materials::resourceName(q.tag->material) : "?",
                                 q.srcBlend, q.dstBlend, q.blended ? " (alpha-over: a layer)" : "");
                }
                // the draw's instances (a plain draw's rows c33..c35; a batch's c[32 + 4 i + 1 ..], the instance stream is
                // 0, 1, 2, ...): the solid pass's layers (the terrain's base, objects fading in)
                if (b != nullptr && b->state != BlasState::Failed && q.phase.pass == Pass::Solid) {
                    if (ordProbe_ != nullptr) *ordProbe_ = kOrdLayer;
                    layerMaterial(dev, q, *b, nullptr, ordKeys_);
                }
            } else if (q.phase.pass == Pass::Solid && q.blended && !q.instanced) {
                // a range only drawn as blended layers (no BLAS of its own): the material of its first layer of the frame,
                // for the merged ranges that cover it (the z pre-pass / the cascades draw level meshes in one range)
                if (ordProbe_ != nullptr) *ordProbe_ = kOrdLayer;
                learnLayer(dev, q, key);
            }
        }
        return reject(water ? "water" : "blended in the main view");
    }
    if (q.phase.view == View::Main && (q.phase.pass == Pass::Alpha || q.phase.pass == Pass::AlphaLate) && !glassDraw) return skip();
    if (q.tag != nullptr && q.tag->material != nullptr && waterMaterials_.contains(q.tag->material)) return skip();
    if (q.blending && !glassDraw) return reject("blended");                          // alpha-blended: not P1
    if (ordProbe_ != nullptr) *ordProbe_ = kOrdOpaque;
    // SpeedTree leaves (op > 1): cards positioned by their vertex shader (wind, facing), so there is no rest pose to put in the
    // TLAS: only the animated capture of the main view's solid pass stands for them (observeTree), the static BLAS only gives
    // the topology and the material (`animatedOnly`)
    // (rt-shadows.md 15: a tree the main view does not draw (behind the camera) is drawn by the sun cascades: their draws feed the capture too)
    const bool treeView = (q.phase.view == View::Main && q.phase.pass == Pass::Solid) || (treeCascade_ && q.phase.view == View::Shadow);
    const bool leaf = speedTree && q.tag != nullptr && q.tag->opDesc > 1;
    const bool leafAnimated = leaf && animated_ && treeView;
    if (speedTree && (q.tag == nullptr || (leaf && !leafAnimated))) return reject(q.tag == nullptr ? "untagged" : kWhyLeaves);  // P4
    // the vertex shader's verdict (cached by its hash and the draw's instancing: most rejected draws stop here)
    {
        const std::uint64_t vsKey = q.engineVs->hash ^ (q.instanced ? 0x9E3779B97F4A7C15ull : 0ull) ^ (leafAnimated ? 0xD1B54A32D192ED03ull : 0ull);
        auto [it, fresh] = vsVerdict_.try_emplace(vsKey, nullptr);
        if (fresh) {
            const d3d9::ShaderSemantics& sem = q.engineVs->semantics;
            using S = d3d9::ShaderSemantics;
            const auto& instanceData = sem[d3d9::Semantic::InstanceData];
            if ((sem.flags & S::Material) == 0 || (sem.flags & (S::Skinned | S::Vegetation | (leafAnimated ? 0u : S::Leaves))) != 0) it->second = "vertex shader class";
            else if (!instanceData.present() || static_cast<std::uint32_t>(instanceData.reg) != kInstanceDataBase) it->second = "no g_vInstanceData at c32";
            else if (sem[d3d9::Semantic::InvView].present()) it->second = "g_vInvView";  // screen-aligned billboard meshes: camera-dependent
            else if (q.instanced != ((sem.flags & S::Instanced) != 0)) it->second = "instancing of the draw != of the VS";
            if (vsVerdict_.size() > 4096) vsVerdict_.clear();
        }
        if (it->second != nullptr) return reject(it->second);
    }
    if (vb->ringCopied() || ib->ringCopied()) return reject("dynamic buffers");   // dynamic geometry: one frame only
    if (q.vertexStride < 12 || q.vertexStride % 4 != 0 || q.vertexOffset % 4 != 0) return skip();
    const Layout layout = layoutOf(q.decl);
    if (!layout.positionOk || layout.unsupported || (q.instanced && layout.instanceStream < 0)) {
        if (declLogged_.size() < 64 && declLogged_.insert(q.decl).second) {
            std::string d;
            if (q.decl != nullptr) {
                for (const auto& e : q.decl->elements()) d += std::format(" {}{}@{}+{}:t{}", e.usage, e.usageIndex, e.stream, e.offset, e.type);
            }
            spdlog::info("rt: scene: skipping draws of declaration [{} ] ({} {}, stride {}): no POSITION FLOAT3 at offset 0 of stream 0, "
                         "morph targets or no instance stream",
                         d, d3d9::draws::name(q.kind), q.instanced ? "instanced" : "plain", q.vertexStride);
        }
        return skip();
    }
    // the buffers' current GPU copies (the draw binds them right after): a new generation drops what was built from the old
    // (the stride / index size hints as the draw's own binding gives them: the first use places the copy in the mesh arena)
    vb->gpu(q.vertexStride);
    ib->gpu(ib->index32() ? 4 : 2);
    const rhi::GpuAddr vbAddress = vb->gpuAddress(), ibAddress = ib->gpuAddress();
    if (vbAddress.null() || ibAddress.null()) return skip();
    const d3d9::ResourceRef vr = vb->ref(), ir = ib->ref();
    const rt::BlasKey key = keyOf(q);

    // the BLAS of the range, one lookup (a range with a BLAS cannot be a water key: learnExcluded drops its BLAS when it turns water)
    const auto known = blasByKey_.find(key);
    if (known == blasByKey_.end() && waterKeys_.contains(key)) return skip();
    // a range the main view draws only blended (the cascades draw it unblended) is not part of the scene
    const bool mainOpaque = q.phase.view == View::Main;
    if (!mainOpaque && !blendedKeys_.empty()) {
        if (const auto it = blendedKeys_.find(key); it != blendedKeys_.end() && it->second + kOpaqueRecent >= dev.frameValue()) {
            const Blas* knownBlas = known != blasByKey_.end() ? known->second : nullptr;
            if (knownBlas == nullptr || knownBlas->opaqueMainFrame + kOpaqueRecent < dev.frameValue()) return skip();
        }
    }
    const std::uint64_t frame = dev.frameValue();
    const double now = dev.secondsSinceCreate();
    Blas* b = nullptr;
    if (known != blasByKey_.end()) {
        b = known->second;
        if (b != nullptr) {
            // a later declaration may name more attributes (the shadow pass's can be shorter)
            Layout& l = b->layout;
            for (auto [dst, src] : {std::pair{&l.normal, layout.normal}, {&l.texcoord0, layout.texcoord0}, {&l.texcoord1, layout.texcoord1},
                                    {&l.texcoord6, layout.texcoord6}, {&l.color0, layout.color0}}) {
                if (*dst == abi::kRtAttribAbsent) *dst = src;
            }
        }
    }
    if (b == nullptr) {
        const std::uint64_t id = nextBlasId_++;
        Blas& nb = blas_[id];
        nb.id = id;
        nb.key = key;
        nb.vb = vb;
        nb.ib = ib;
        nb.vbAddress = vbAddress;
        nb.ibAddress = ibAddress;
        nb.layout = layout;
        nb.kind = static_cast<std::uint32_t>(q.kind);
        if (q.tag != nullptr) {
            nb.material = q.tag->material;
            nb.entity = q.tag->entity;
            nb.opDesc = q.tag->opDesc;
        }
        blasByKey_[key] = &nb;
        blasByBuffer_.emplace(vr.id, id);
        if (ir.id != vr.id) blasByBuffer_.emplace(ir.id, id);
        pending_.push_back(id);
        b = &nb;
    }
    if (b->state == BlasState::Failed) return skip();
    if (leaf) b->animatedOnly = true;
    if (glassDraw && !b->glass) {
        b->glass = true;
        spdlog::info("rt: scene: glass pane BLAS #{}: material '{}'", b->id, q.tag != nullptr && q.tag->material != nullptr ? engine::materials::resourceName(q.tag->material) : "?");
    }
    std::uint8_t materialRank = 0;
    bool overlay = false;
    // depth-only draws (z pre-pass, cascades) carry no material: the engine's sub-mesh of the range gives it
    d3d9::draws::Tag engineTag;
    bool single = false;
    learnEngineMaterials(dev, q, *b, engineTag, single);
    d3d9::ReplaceQuery qm = q;
    if (single) qm.tag = &engineTag;
    const std::uint32_t materialId = materialOf(dev, qm, *b, materialRank, overlay);
    b->lastUsedFrame = frame;
    b->lastUsedTime = now;
    if (mainOpaque) b->opaqueMainFrame = frame;
    if (f81Rec_ != nullptr) {
        F81Script& r = *f81Rec_;
        r.reached = true;
        r.blas = b->id;
        r.material = materialId;
        r.rank = materialRank;
        r.mainOpaque = mainOpaque;
        r.matSig = RtMaterials::signature(qm);
        r.tagMaterial = q.tag != nullptr ? q.tag->material : nullptr;
        r.engineMaterial = single ? engineTag.material : nullptr;
        r.engineBatch = single && q.instanced;
        r.engineDepth = single && !q.instanced;
        r.entity = q.tag != nullptr ? q.tag->entity : nullptr;
        r.opDesc = q.tag != nullptr ? q.tag->opDesc : 0;
        r.cls = tableClass(q.phase);
        // not replayable: a SpeedTree (wind / tree sets: observed per run), a glass pane, a leaf range, no material (resolve is asked again every time), a draw with
        // per-triangle engine materials of a merged range (engine segments, refreshed by the full observation)
        if (speedTree || b->glass || b->animatedOnly || glassDraw) r.bad = true, ++f8s_.glass;
        if (materialId == 0) r.bad = true, ++f8s_.noMaterial;
        if (q.tag != nullptr && q.tag->material == nullptr && !single && (q.phase.view == View::Shadow || q.phase.pass == Pass::DepthPrepass)) r.bad = true, ++f8s_.unreplayable;
    }

    // beyond the radius (bounds known once built): not taken (the registry would age it out again at once)
    const d3d9::scene::CameraBlock& camBlock = dev.camera().valid ? dev.camera() : dev.lastCamera();
    const auto outside = [&](const rt::Rows& rows) {
        if (!camBlock.valid || limits_.radius <= 0.0f || !b->bounds.valid()) return false;
        const rt::Sphere s = rt::worldSphere(b->bounds, rows);
        const float dx = s.c[0] - camBlock.position[0], dy = s.c[1] - camBlock.position[1], dz = s.c[2] - camBlock.position[2];
        return std::sqrt(dx * dx + dy * dy + dz * dz) - s.r > limits_.radius;
    };
    // SpeedTree fronds (op 1), leaf cards and leaf meshes (op > 1) are cut-outs; branches (op 0) are not unless the draw says so
    const bool alphaTested = q.alphaTest || (speedTree && q.tag->opDesc >= 1);
    const std::uint32_t flags = (key.index32 != 0 ? abi::kRtRecordIndex32 : 0u) | (alphaTested ? abi::kRtRecordAlphaTested : 0u) |
                                (q.depthBias && q.phase.view == View::Main ? abi::kRtRecordDepthBias : 0u) |
                                (speedTree ? abi::kRtRecordSpeedTree : 0u) | (b->glass ? abi::kRtRecordGlass : 0u) | (q.instanced ? abi::kRtRecordInstanced : 0u) |
                                (!q.depthWrite && q.phase.view == View::Main && q.phase.pass == Pass::Solid ? abi::kRtRecordNoDepthWrite : 0u) |
                                (static_cast<std::uint32_t>(viewBit(q.phase.view)) << abi::kRtRecordViewShift);
    // the instance's data word: the alpha test (func | ref << 8, 0 = none) and the draw kind << 16 (the latest sighting's;
    // flags are OR-ed over sightings, a kind must not be)
    const std::uint32_t alphaWord = (q.alphaTest ? (q.alphaFunc | (q.alphaRef << 8)) : 0u) | (static_cast<std::uint32_t>(q.kind) << 16);
    const std::uint8_t view = viewBit(q.phase.view);
    const auto rowsAt = [&](std::uint32_t reg, rt::Rows& rows) {
        // F2c-2: the world rows of a draw with an object-table window come from the table (3 float4: c33..c35), not the register file
        if (q.objectRows != nullptr && !q.instanced && reg == kInstanceDataBase + 1) {
            for (std::uint32_t r = 0; r < 3; ++r) std::memcpy(&rows[r * 4], q.objectRows + 4 * r, sizeof(float) * 4);
            return rt::finite(rows);
        }
        for (std::uint32_t r = 0; r < 3; ++r) std::memcpy(&rows[r * 4], dev.vsConstant(reg + r), sizeof(float) * 4);
        return rt::finite(rows);
    };
    if (!q.instanced) {
        rt::Rows rows;
        const bool finiteRows = rowsAt(kInstanceDataBase + 1, rows);
        const std::uint64_t owner = q.tag != nullptr ? rt::ownerKey(q.tag->entity, q.tag->opDesc) : 0;
        if (f81Rec_ != nullptr) {
            if (!finiteRows) f81Rec_->bad = true;
            else f81Rec_->sights.push_back({rt::instanceKey(b->id, rows), owner, rows, kInstanceDataBase + 1, flags, alphaWord, view});
        }
        if (!finiteRows || outside(rows)) return skip();
        ++iv_.sightings;
        // F8-0 check frame: the instance as it stands before this sighting (what a covered draw would have left untouched)
        rt::Registry::Instance pre;
        bool havePre = false;
        if (tableOn_ && tableCompare_ && !speedTree && tableCompareFrame(frame)) {
            if (const rt::Registry::Instance* p = registry_.find(rt::instanceKey(b->id, rows))) {
                pre = *p;
                havePre = true;
            }
        }
        auto sr = registry_.see(rt::instanceKey(b->id, rows), b->id, rows, owner, flags, alphaWord, view, frame, now);
        rt::Registry::Instance* in = sr.first;
        if (sr.second) noteNewInstance(*b, frame);
        if (in != nullptr && materialId != 0) applyMaterial(*in, materialId, materialRank, overlay, frame);
        if (in != nullptr && tableOn_ && in->ambiguous) tableDropInstance(in->key);
        if (in != nullptr && tableOn_ && !speedTree) tableObserved(q, *b, *in, rows, sr.second, havePre ? &pre : nullptr);
        if (in != nullptr && speedTree && q.phase.view == View::Main && q.phase.pass == Pass::Solid) treeSetNote(dev, *in);
        if (in != nullptr && speedTree && animated_ && treeView) {
            TreeBatch batch;
            observeTree(dev, q, *b, *in, rows, batch, 0, 1);
        }
        return;
    }
    // instanced batch: instance i reads g_vInstanceData[floor(4 v) + 1 ..] with v = its TEXCOORD4 (the instance stream)
    const std::uint32_t n = std::min(q.instances, kMaxBatch);
    float index[kMaxBatch];
    bool fromStream = readInstanceIndex(dev, layout.instanceStream, layout.instanceOffset, n, index);
    if (f81Rec_ != nullptr) {
        F81Script& r = *f81Rec_;
        r.instanced = true;
        r.fromStream = fromStream;
        r.stream = layout.instanceStream;
        r.streamOffset = layout.instanceOffset;
        r.n = n;
        r.index.assign(index, index + (fromStream ? n : 0));
    }
    if (!fromStream && speedTree && treeWind_ != 0) {
        // F4-5: the trees' instance stream is an identity ramp in every draw (the engine's 256-float one or ours, StaticOps::treeEnsureRamp; `instance stream check`
        // logs it), but an owned tree run (Device::ownedTreeObserve) and a packet-cache replay of a composed tree draw (no capture variant asked: replayable now) show
        // the observers a stream that cannot be read back: instance i = row i by construction
        for (std::uint32_t i = 0; i < n; ++i) index[i] = static_cast<float>(i);
        fromStream = true;
        ++tw_.rampAssumed;
    }
    TreeBatch treeBatch;
    const bool treeBatchOk = speedTree && animated_ && fromStream && treeView;
    for (std::uint32_t i = 0; i < n; ++i) {
        const float v = fromStream ? index[i] : static_cast<float>(i);
        if (fromStream && v != static_cast<float>(i)) {
            ++indexDeviations_;
            if (speedTree) ++tw_.rampMismatch;
        }
        if (!std::isfinite(v) || v < 0.0f || v > 64.0f) continue;
        const std::uint32_t reg = kInstanceDataBase + static_cast<std::uint32_t>(std::floor(4.0f * v + 0.5f)) + 1;
        if (reg + 2 >= kInstanceDataEnd) continue;
        rt::Rows rows;
        const bool finiteRows = rowsAt(reg, rows);
        if (f81Rec_ != nullptr) {
            if (!finiteRows) f81Rec_->bad = true;
            else f81Rec_->sights.push_back({rt::instanceKey(b->id, rows), 0, rows, reg, flags, alphaWord, view});
        }
        if (!finiteRows || outside(rows)) continue;
        ++iv_.sightings;
        auto sr = registry_.see(rt::instanceKey(b->id, rows), b->id, rows, 0, flags, alphaWord, view, frame, now);
        rt::Registry::Instance* in = sr.first;
        if (sr.second) noteNewInstance(*b, frame);
        if (in != nullptr && materialId != 0) applyMaterial(*in, materialId, materialRank, overlay, frame);
        if (in != nullptr && tableOn_ && in->ambiguous) tableDropInstance(in->key);
        if (in != nullptr && speedTree && q.phase.view == View::Main && q.phase.pass == Pass::Solid) treeSetNote(dev, *in);
        // the capture's instance k is the batch's k-th instance (the instance stream is 0, 1, 2, ...)
        if (in != nullptr && treeBatchOk && v == static_cast<float>(i)) observeTree(dev, q, *b, *in, rows, treeBatch, i, n);
    }
    if (treeTplArm_ != nullptr && speedTree && q.phase.view == View::Main && q.phase.pass == Pass::Solid) {
        // F8-1: what this full observation of an owned tree run decided once for the whole batch (the template of the next runs)
        TreeTpl nt;
        bool identity = fromStream;
        for (std::uint32_t i = 0; i < n && identity; ++i) identity = index[i] == static_cast<float>(i);
        nt.valid = identity && materialId != 0 && !b->glass && q.tag != nullptr && !single;
        nt.leaf = leaf;
        nt.animated = animated_;
        nt.key = key;
        nt.blas = b->id;
        nt.matSig = RtMaterials::signature(qm);
        nt.material = materialId;
        nt.flags = flags;
        nt.alphaWord = alphaWord;
        nt.exclEpoch = exclEpoch_;
        nt.rank = materialRank;
        nt.view = view;
        nt.tagMaterial = q.tag != nullptr ? q.tag->material : nullptr;
        nt.salt = static_cast<std::uint8_t>((reinterpret_cast<std::uintptr_t>(treeTplArm_) * 0x9E3779B97F4A7C15ull) >> 56);
        TreeTpl& t = treeTpl_[treeTplArm_];
        if (treeTplCompare_ && t.valid && nt.valid) {
            ++tts_.compared;
            const bool same = t.key == nt.key && t.blas == nt.blas && t.matSig == nt.matSig && t.flags == nt.flags && t.alphaWord == nt.alphaWord && t.rank == nt.rank &&
                              t.view == nt.view && t.leaf == nt.leaf &&
                              (t.material == nt.material || [&] {
                                  const RtMaterial* x = materials_.get(t.material);
                                  const RtMaterial* y = materials_.get(nt.material);
                                  return x == nullptr || (y != nullptr && x->albedo == y->albedo && x->opacity == y->opacity && x->uvSet == y->uvSet && x->alpha == y->alpha && x->masked == y->masked);
                              }());
            if (same) {
                ++tts_.matched;
            } else {
                ++tts_.differing;
                if (tts_.differing <= 4) spdlog::warn("rt: scene records: DIFFERING tree template (BLAS {} -> {}, material {} -> {}, flags 0x{:x} -> 0x{:x})", t.blas, nt.blas, t.material, nt.material, t.flags, nt.flags);
            }
        }
        if (nt.valid) ++tts_.learned;
        t = nt;
        treeTplArm_ = nullptr;
        treeTplCompare_ = false;
    }
    if (!instanceIndexChecked_ && fromStream && iv_.observed > 2000) {
        instanceIndexChecked_ = true;
        spdlog::info("rt: scene: instance stream check: {}", indexDeviations_ == 0 ? "TEXCOORD4 = 0, 1, 2, ... in every batch so far"
                                                                                   : std::format("{} instances deviate from 0, 1, 2, ...", indexDeviations_));
    }
}

void RtScene::treeSetNote(const d3d9::Device& dev, const rt::Registry::Instance& in) {
    const std::uint64_t frame = dev.frameValue();
    if (treeSet_.frame != frame) {
        treeSetClose(dev);
        treeSet_ = {frame, 0, 0, false};
    }
    if (dev.ownedTreeObservedFrame() == frame) treeSet_.owned = true;
    ++treeSet_.count;
    std::uint64_t h = in.key * 0x9E3779B97F4A7C15ull ^ (static_cast<std::uint64_t>(in.flags) * 0xC2B2AE3D27D4EB4Full) ^ (static_cast<std::uint64_t>(in.data) * 0x165667B19E3779F9ull);
    h ^= h >> 29;
    treeSet_.hash += h;
}

void RtScene::treeSetClose(const d3d9::Device& dev) {
    if (treeSet_.frame == ~0ull || treeSet_.count == 0) return;
    (void)dev;
    const bool owned = treeSet_.owned;
    const std::uint64_t id = treeSet_.hash * 31 + treeSet_.count;
    ++treeSets_[owned ? 1 : 0][id];
    treeSet_.count = 0;
}

// ---- F8-0 persistent table entries (docs/research/frame-ownership.md 7.20) ------------------------------------------------------

namespace {

std::uint64_t tableMix(std::uint64_t h, std::uint64_t v) {
    h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
    h *= 0xBF58476D1CE4E5B9ull;
    return h ^ (h >> 31);
}

// the 3 float4 world rows of the draw (VS c33..c35) from an entity's matrix (entity +0x60, 4x4): row r = columns 0..2 of the matrix (as the object table writes them)
void rowsOfWorld(const float* m, rt::Rows& rows) {
    for (int r = 0; r < 3; ++r) {
        for (int j = 0; j < 4; ++j) rows[static_cast<std::size_t>(r * 4 + j)] = m[4 * j + r];
    }
}

bool rowsNear(const rt::Rows& a, const rt::Rows& b) {
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::fabs(a[i] - b[i]) > 1e-5f + 1e-6f * std::fabs(a[i])) return false;
    }
    return true;
}

}  // namespace

std::uint8_t RtScene::tableClass(d3d9::scene::Phase p) {
    if (p.view == View::Shadow) return 4;
    if (p.view != View::Main) return 0;
    return p.pass == Pass::Solid ? 1 : p.pass == Pass::DepthPrepass ? 2 : 0;
}

std::uint64_t RtScene::tableKey(const void* entity, std::uint32_t opDesc, std::uint32_t first, std::uint32_t primitives) {
    return tableMix(tableMix(tableMix(reinterpret_cast<std::uintptr_t>(entity), opDesc), first), primitives);
}

void RtScene::setTableEntries(bool on, bool compare) {
    {  // diagnostics: keep running through DIFFERING (the counts show how often)
        char buf[8];
        tableNoTrip_ = GetEnvironmentVariableA("RVK_TABLE_NOTRIP", buf, sizeof(buf)) != 0;
    }
    tableCompare_ = compare;
    if (on == tableOn_) return;
    tableOn_ = on && !tableTripped_;
    if (!tableOn_) tableClear();
    spdlog::info("rt: scene table: persistent entries {}{}", tableOn_ ? "on" : "off", tableOn_ && compare ? std::format(" (check frame every {} frames)", kTableCompare) : "");
}

void RtScene::tableClear() {
    for (auto& [k, e] : table_) {
        if (rt::Registry::Instance* in = registry_.find(e.instKey)) in->pinned = false;
        ++entryGen_[e.idx];
        entryFree_.push_back(e.idx);
    }
    table_.clear();
    tableByInst_.clear();
    tableByOp_.clear();
}

void RtScene::tableErase(std::unordered_map<std::uint64_t, TableEntry, IdHash>::iterator it, bool unpin) {
    const TableEntry& e = it->second;
    if (unpin) {
        if (rt::Registry::Instance* in = registry_.find(e.instKey)) in->pinned = false;
    }
    bool others = false;
    {
        const auto range = tableByInst_.equal_range(e.instKey);
        for (auto o = range.first; o != range.second;) {
            if (o->second == it->first) {
                o = tableByInst_.erase(o);
            } else {
                others = true;
                ++o;
            }
        }
    }
    if (unpin && others) {
        if (rt::Registry::Instance* in = registry_.find(e.instKey)) in->pinned = true;  // (another entry still holds it)
    }
    const std::uint64_t opKey = tableMix(reinterpret_cast<std::uintptr_t>(e.entity), e.opDesc);
    const auto range = tableByOp_.equal_range(opKey);
    for (auto o = range.first; o != range.second; ++o) {
        if (o->second == it->first) {
            tableByOp_.erase(o);
            break;
        }
    }
    ++entryGen_[e.idx];  // (the covers that point at it are dead)
    entryFree_.push_back(e.idx);
    table_.erase(it);
}

// F2c-4b: an instance several unlike draws gave different materials: its entries go and it is not held again (its draws are observed, as without the table); it ages as an observed one
void RtScene::tableDropInstance(std::uint64_t instKey) {
    std::vector<std::uint64_t> keys;
    const auto range = tableByInst_.equal_range(instKey);
    for (auto o = range.first; o != range.second; ++o) keys.push_back(o->second);
    if (keys.empty()) return;
    for (const std::uint64_t k : keys) {
        if (const auto it = table_.find(k); it != table_.end()) {
            tableErase(it, false);
            ++ts_.ambiguousDropped;
        }
    }
    tableByInst_.erase(instKey);
    if (rt::Registry::Instance* in = registry_.find(instKey)) in->pinned = false;
}

// the registry dropped a pinned instance (aged by distance, its BLAS died, replaced, capped): its entry goes with it
void RtScene::tableInstanceRemoved(std::uint64_t instKey) {
    std::vector<std::uint64_t> keys;
    const auto range = tableByInst_.equal_range(instKey);
    for (auto o = range.first; o != range.second; ++o) keys.push_back(o->second);
    if (keys.empty()) return;
    ++ts_.instGone;
    for (const std::uint64_t k : keys) {
        if (const auto it = table_.find(k); it != table_.end()) tableErase(it, false);
    }
    tableByInst_.erase(instKey);
}

// observe()'s branches for a tree draw of the z pre-pass / a cascade up to the vertex shader verdict, replicated (every one of them rejects without touching the scene: only counters
// and the once-per-reason log line differ), and for a LEAF run of the main solid pass while the trees are not animated (the leaf cards are only taken with the wind compute / capture:
// about half of the owned solid runs of the jungle). Not a blended draw (learnExcluded), not water-tagged; branches / fronds of the solid pass are treeRunFast's.
bool RtScene::treeObserveNoop(const d3d9::CoverQuery& d) {
    if (!d3d9::treeReuse().load(std::memory_order_relaxed) || !active_ || d.kind != Kind::SpeedTree || d.tag == nullptr || d.engineVs == nullptr || d.blending) return false;
    const bool z = d.phase.view == View::Main && d.phase.pass == Pass::DepthPrepass;
    const bool solid = d.phase.view == View::Main && d.phase.pass == Pass::Solid;
    if (!z && !solid && d.phase.view != View::Shadow) return false;
    if (d.tag->water != d3d9::draws::Water::None || (d.primitiveType != 4 && d.primitiveType != 5)) return false;
    if (z && treePreActive()) return false;  // (lat/8: the z pre-pass's trees feed the wind compute)
    if (d.tag->opDesc > 1) {  // (a cascade's leaves feed the trees' capture while treeCascade_; a leaf outside the animated solid pass: "leaves (op > 1)", logged once; the main solid pass's leaves are taken while animated trees are on)
        if ((solid && animated_) || (treeCascade_ && animated_ && d.phase.view == View::Shadow)) return false;
        if (speedTreeLogged_.size() < 16 && !speedTreeLogged_.contains(kWhyLeaves)) return false;
        ++tts_.noop;
        return true;
    }
    if (solid) return false;  // (branches / fronds of the solid pass: treeRunFast / coversTreeRun / the full observation)
    const std::uint64_t vsKey = d.engineVs->hash ^ (d.instanced ? 0x9E3779B97F4A7C15ull : 0ull);
    const auto it = vsVerdict_.find(vsKey);
    if (it == vsVerdict_.end() || it->second == nullptr || (speedTreeLogged_.size() < 16 && !speedTreeLogged_.contains(it->second))) return false;  // (not known yet, or the verdict is to be logged by an observation first)
    ++tts_.noop;
    return true;
}

bool RtScene::coversDraw(const d3d9::CoverQuery& d) {
    f81Arm_.valid = false;
    if (d.kind == Kind::SpeedTree && treeObserveNoop(d)) return true;
    bool entryDecides = false;  // (an F8-0 entry exists for the draw: it decides, as before F8-1)
    const bool covered = tableCover(d, entryDecides);
    if (covered || entryDecides || !f81On_) return covered;
    return f81Cover(d);
}

bool RtScene::tableCover(const d3d9::CoverQuery& d, bool& entryDecides) {
    if (!tableOn_ || !active_ || d.kind != Kind::StaticMesh || d.instanced || d.blending || d.primitiveType != 4 || d.tag == nullptr ||
        d.tag->entity == nullptr || d.vertexBuffer == nullptr || d.indexBuffer == nullptr) {
        return false;
    }
    const std::uint8_t cls = tableClass(d.phase);
    if (cls == 0) return false;
    const bool timed = dev_.perfEnabled();
    const auto t0 = timed ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    const int ci = cls == 1 ? 0 : cls == 2 ? 1 : 2;
    ++ts_.asked[ci];
    bool covered = false;
    do {
        const auto it = table_.find(tableKey(d.tag->entity, d.tag->opDesc, d.first, d.primitives));
        if (it == table_.end()) {
            ++ts_.fallNone;
            break;
        }
        const TableEntry& e = it->second;
        entryDecides = true;
        if (e.entity != d.tag->entity || e.opDesc != d.tag->opDesc) {
            ++ts_.fallIdent;
            break;
        }
        if ((e.classMask & cls) == 0) {
            ++ts_.fallClass;
            break;
        }
        if (engine::scenetable::stamp(e.slot) != e.slotStamp) {  // (freed / reallocated / moved: the compact stamp of the slot)
            ++ts_.fallMoved;
            break;
        }
        // the BLAS key of the draw: the same buffers' generations, offsets and range as when it was learned
        const d3d9::ResourceRef vr = d.vertexBuffer->ref(), ir = d.indexBuffer->ref();
        const rt::BlasKey& k = e.key;
        if (k.vb != vr.id || k.vbGen != vr.generation || k.ib != ir.id || k.ibGen != ir.generation || k.vertexOffset != d.vertexOffset ||
            k.stride != d.vertexStride || k.first != d.first || k.primitives != d.primitives || k.baseVertex != d.baseVertex) {
            ++ts_.fallIdent;
            break;
        }
        if (RtMaterials::signature(d.engineVs, d.enginePs, d.tag->material, d.textures) != e.matSig[ci]) {
            ++ts_.fallMaterial;  // another shader / texture (a streamed-in image): the material is resolved again by the full observation
            break;
        }
        const std::uint64_t frame = dev_.frameValue();
        if (tableCompareFrame(frame)) {
            tableCheckFrame_ = frame;
            ++ts_.fallCompare;
            break;
        }
        if ((frame + e.salt) % kTableRelearn == 0) {
            ++ts_.fallRelearn;
            break;
        }
        ++ts_.covered[ci];
        covered = true;
        coveredEntry_ = &e;
    } while (false);
    if (timed) ts_.coverMs += msSince(t0);
    return covered;
}

// F2c-4b / F8-2 (frame-ownership.md 7.23): the persistent owned static draws of a pass. A record whose last sighting was covered by an entry skips everything while nothing it
// depends on moved: the retained draw (its own pointer), its derivation signature (texture slots / ready state, buffer bindings: the BLAS key's generations and the material's
// inputs), the pass's env epoch, the entry (alive: tableErase / tableClear bump entryGen_), the entity's scene-table slot (generation / version: the rows) and the relearn
// period; check frames always take the long way. Everything else is the per-draw procedure of ownedObserve: the pre-filter, then the full observation.
void RtScene::observeOwned(d3d9::Device& dev, const d3d9::OwnedFrame& f) {
    if (!active_) return;
    if (f.ordered) {
        observeOrdered(dev, f);
        return;
    }
    const auto tb0 = dev.perfEnabled() ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    struct BulkTimer {
        RtScene& s;
        bool on;
        std::chrono::steady_clock::time_point t0;
        ~BulkTimer() {
            if (on) s.bulkMs_ += msSince(t0);
        }
    } bulkTimer{*this, dev.perfEnabled(), tb0};
    ++bs_.calls;
    bs_.left += f.leftCount;
    const std::uint64_t frame = dev.frameValue();
    const bool compare = tableCompareFrame(frame);
    for (std::size_t i = 0; i < f.count; ++i) {
        const d3d9::Device::OwnedRecordView& r = f.records[i];
        if ((r.wanted & f.observerBit) == 0) continue;
        ++bs_.records;
        bs_.entered += r.entered ? 1 : 0;
        const d3d9::Device::CachedDraw& cd = *r.cd;
        if (r.id >= ownedCover_.size()) ownedCover_.resize(static_cast<std::size_t>(r.id) + 256);
        OwnedCover& oc = ownedCover_[r.id];
        if (!r.entered && !r.changed && !compare && oc.entry != nullptr && oc.cd == &cd && oc.sig == r.sig && oc.epoch == r.epoch && oc.entity == r.tag.entity &&
            oc.opDesc == r.tag.opDesc && oc.idx < entryGen_.size() && entryGen_[oc.idx] == oc.gen) {
            if (engine::scenetable::stamp(oc.slot) == oc.slotStamp && (frame + oc.salt) % kTableRelearn != 0) {
                const int ci = oc.cls == 1 ? 0 : oc.cls == 2 ? 1 : 2;
                ++ts_.asked[ci];
                ++ts_.covered[ci];
                ++bs_.skipped;
                continue;
            }
        }
        ++bs_.slow;
        oc.entry = nullptr;
        d3d9::CoverQuery cq = d3d9::coverOf(cd.query);
        cq.tag = &r.tag;
        cq.textures = cd.tex;
        coveredEntry_ = nullptr;
        f81Cur_ = {true, r.id, &cd, r.sig, r.epoch, r.changed, r.ow};
        struct CurReset {
            F81Key& k;
            ~CurReset() { k.valid = false; }
        } curReset{f81Cur_};
        const bool coveredNow = coversDraw(cq);
        if (coveredNow && coveredEntry_ == nullptr) {
            ++bs_.covered;  // (F8-1: the record's script replayed)
            continue;
        }
        if (coveredNow && coveredEntry_ != nullptr) {
            oc.cd = &cd;
            oc.entity = r.tag.entity;
            oc.opDesc = r.tag.opDesc;
            oc.sig = r.sig;
            oc.epoch = r.epoch;
            oc.entry = coveredEntry_;
            oc.idx = coveredEntry_->idx;
            oc.slot = coveredEntry_->slot;
            oc.slotStamp = coveredEntry_->slotStamp;
            oc.salt = coveredEntry_->salt;
            oc.gen = entryGen_[oc.idx];
            oc.cls = tableClass(cd.phase);
            ++bs_.covered;
            continue;
        }
        d3d9::Device::OwnedDrawScope scope(dev, r);
        scope.loadRegisters();
        observe(dev, scope.query());
        ++bs_.observed;
    }
}

// ---- 14.44: the ordered owned draws in bulk ------------------------------------------------------------------------------------------------------------------

// what observe() does with an ordered owned draw (the main view's static / instanced / refracted meshes of the solid list's blended / no-z-write ops and the alpha / refracted
// lists), from the retained query + tag alone: kOrdNothing (a reject / skip: opaque cut-outs of the alpha list, water materials, ...), kOrdExclBlended / kOrdExclWater (only
// learnExcluded: the alpha list's blended meshes, water), kOrdFull = the observation needs the draw's registers or more (the solid list's blended layers: their BLAS material per
// instance and learnLayer's resolve; glass; the opaque path). The branches are observe()'s, in its order; the verify frames compare the prediction with the outcome observe reaches
int RtScene::ordClassify(const d3d9::ReplaceQuery& q) {
    if (q.kind == Kind::Skinned || q.kind == Kind::SpeedTree) return kOrdFull;
    if (q.primitiveType != 4 && q.primitiveType != 5) return kOrdNothing;
    if (q.vertexBuffer == nullptr || q.indexBuffer == nullptr || q.primitives == 0 || q.engineVs == nullptr) return kOrdNothing;
    const bool mainBlended = q.phase.view == View::Main && q.blending;
    const bool realWater = q.tag != nullptr && q.tag->water != d3d9::draws::Water::None;
    const bool glassDraw = q.phase.view == View::Main && (q.blending || q.kind == Kind::Refracted) && !realWater && isGlassDraw(q);
    const bool water = !glassDraw && (q.kind == Kind::Refracted || realWater);
    if (water || (mainBlended && !glassDraw)) {
        if (!water && q.phase.pass == Pass::Solid) {
            // the solid list's blended layers: over a BLAS that learnExcluded keeps = the layer material from the record's window rows (kOrdLayer); a range drawn only as
            // layers (learnLayer resolves with the registers) or a BLAS learnExcluded drops: the long way
            if (q.vertexBuffer->ringCopied() || q.indexBuffer->ringCopied()) return kOrdExclBlended;
            ordKey_ = keyOf(q);
            const auto it = blasByKey_.find(ordKey_);
            if (it == blasByKey_.end()) return q.blended && !q.instanced ? kOrdFull : kOrdExclBlended;
            Blas* b = it->second;
            if (b == nullptr) return kOrdExclBlended;
            if (b->opaqueMainFrame + kOpaqueRecent < dev_.frameValue()) return kOrdFull;
            ordBlas_ = b;  // (kOrdLayer: the BLAS learnExcluded keeps, the key it stamps)
            return b->state == BlasState::Failed ? kOrdExclBlended : kOrdLayer;
        }
        return water ? kOrdExclWater : kOrdExclBlended;
    }
    if (q.phase.view == View::Main && (q.phase.pass == Pass::Alpha || q.phase.pass == Pass::AlphaLate) && !glassDraw) return kOrdNothing;
    if (q.tag != nullptr && q.tag->material != nullptr && waterMaterials_.contains(q.tag->material)) return kOrdNothing;
    if (q.blending && !glassDraw) return kOrdNothing;
    return kOrdFull;
}

void RtScene::observeOrdered(d3d9::Device& dev, const d3d9::OwnedFrame& f) {
    const auto t0 = dev.perfEnabled() ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    struct Timer {
        RtScene& s;
        bool on;
        std::chrono::steady_clock::time_point t0;
        ~Timer() {
            if (on) s.ob_.ms += msSince(t0);
        }
    } timer{*this, dev.perfEnabled(), t0};
    ++ob_.calls;
    ob_.left += f.leftCount;
    // verify frames (every 10th, between the owned path's check frames, which compose the ordered ops): every draw the classifier would do from its query takes the long way
    // and the outcome (+ a layer's instance keys) is compared
    const bool verify = gpuscene::periodic(dev.stats().frames + 5, 10);
    for (std::size_t i = 0; i < f.count; ++i) {
        const d3d9::Device::OwnedRecordView& r = f.records[i];
        if ((r.wanted & f.observerBit) == 0) continue;
        ++ob_.records;
        ob_.entered += r.entered ? 1 : 0;
        const d3d9::Device::CachedDraw& cd = *r.cd;
        ordQ_ = cd.query;
        ordQ_.tag = &r.tag;
        ordQ_.textures = cd.tex;
        const int predicted = ordClassify(ordQ_);
        if (predicted != kOrdFull && !verify) {
            if (predicted == kOrdLayer) {
                // = learnExcluded(q, false) for a range whose BLAS it keeps (the classifier's test): the blended stamp of the key
                blendedKeys_[ordKey_] = dev.frameValue();
                if (layerMaterial(dev, ordQ_, *ordBlas_, r.ow, nullptr)) {
                    ++ob_.fast[kOrdLayer];
                    continue;
                }
                ++ob_.layerFallback;  // (a material resolve due / a row outside the windows: the long way below; learnExcluded again changes nothing)
            } else {
                if (predicted == kOrdExclBlended || predicted == kOrdExclWater) learnExcluded(ordQ_, predicted == kOrdExclWater);
                ++ob_.fast[predicted];
                continue;
            }
        }
        // verify: the layer's instance keys from the window rows (nothing applied), against what the long way reads from the register file
        ordKeysA_.clear();
        ordKeysB_.clear();
        const bool layerCheck = verify && predicted == kOrdLayer;
        if (layerCheck) {
            if (!layerMaterial(dev, ordQ_, *ordBlas_, r.ow, &ordKeysA_, false)) ordKeysA_.push_back(0);
        }
        // the long way = what ownedObserve does per draw: the pre-filter (F8-0 entry / F8-1 script, with the record's identity), then the observation in the draw's state
        ++ob_.full;
        d3d9::CoverQuery cq = d3d9::coverOf(cd.query);
        cq.tag = &r.tag;
        cq.textures = cd.tex;
        coveredEntry_ = nullptr;
        f81Cur_ = {true, r.id, &cd, r.sig, r.epoch, r.changed, r.ow};
        struct CurReset {
            F81Key& k;
            ~CurReset() { k.valid = false; }
        } curReset{f81Cur_};
        int outcome = -1;
        if (coversDraw(cq)) {
            ++ob_.covered;
            outcome = kOrdOpaque;  // (only the opaque path's draws have entries / scripts)
        } else {
            d3d9::Device::OwnedDrawScope scope(dev, r);
            scope.loadRegisters();
            ordProbe_ = &outcome;
            ordKeys_ = layerCheck ? &ordKeysB_ : nullptr;
            observe(dev, scope.query());
            ordProbe_ = nullptr;
            ordKeys_ = nullptr;
            ++ob_.observed;
        }
        if (outcome >= 0 && outcome < kOrdOutcomes) ++ob_.by[outcome];
        if (verify && predicted != kOrdFull) {
            ++ob_.verified;
            if (outcome != predicted || ordKeysA_ != ordKeysB_) {
                ++ob_.differing;
                if (ordDiffLogged_ < 8) {
                    ++ordDiffLogged_;
                    spdlog::error("rt: scene ordered bulk: DIFFERING: draw (record {}, material '{}', {} {}, kind {}, blending {}) predicted outcome {} but the observation reached {} (layer instance keys from the windows {} vs the registers {})", r.id,
                                  r.tag.materialName != nullptr ? r.tag.materialName : "?", d3d9::scene::name(cd.phase.view), d3d9::scene::name(cd.phase.pass), d3d9::draws::name(cd.kind),
                                  cd.query.blending, predicted, outcome, ordKeysA_.size(), ordKeysB_.size());
                }
            }
        }
    }
}

void RtScene::logOrdered(double frames) {
    if (ob_.calls == 0) return;
    const OrdBulkStats& o = ob_;
    spdlog::info("rt: scene ordered bulk (5 s, per frame): {:.1f} calls, {:.0f} records ({:.1f} entered, {:.1f} left); from the query: nothing {:.0f}, blended range {:.0f}, water {:.0f}, layer from the window rows {:.0f} (fell back {:.0f}); long way {:.0f} "
                 "(covered by the pre-filter {:.0f}, observed {:.0f}; outcomes: nothing {:.0f}, blended {:.0f}, water {:.0f}, layer {:.0f}, opaque {:.0f}); verify: {} compared, DIFFERING {}; {:.3f} ms; fast layer gave up: row not in the windows {}, resolve {}; materialOf (all draws): memo {}, slot {}, refresh due {}, no slot {}, slot material gone {} / dead {}",
                 static_cast<double>(o.calls) / frames, static_cast<double>(o.records) / frames, static_cast<double>(o.entered) / frames, static_cast<double>(o.left) / frames,
                 static_cast<double>(o.fast[kOrdNothing]) / frames, static_cast<double>(o.fast[kOrdExclBlended]) / frames, static_cast<double>(o.fast[kOrdExclWater]) / frames,
                 static_cast<double>(o.fast[kOrdLayer]) / frames, static_cast<double>(o.layerFallback) / frames, static_cast<double>(o.full) / frames, static_cast<double>(o.covered) / frames, static_cast<double>(o.observed) / frames, static_cast<double>(o.by[kOrdNothing]) / frames,
                 static_cast<double>(o.by[kOrdExclBlended]) / frames, static_cast<double>(o.by[kOrdExclWater]) / frames, static_cast<double>(o.by[kOrdLayer]) / frames,
                 static_cast<double>(o.by[kOrdOpaque]) / frames, o.verified, o.differing, o.ms / frames, layerWhy_[0], layerWhy_[1], matPath_[0], matPath_[1], matPath_[2], matPath_[3], matPath_[4], matPath_[5]);
    std::fill(std::begin(matPath_), std::end(matPath_), 0ull);
    layerWhy_[0] = layerWhy_[1] = 0;
    ob_ = {};
}

bool RtScene::readInstanceIndex(d3d9::Device& dev, int stream, std::uint32_t offset, std::uint32_t n, float* index) const {
    if (stream < 0 || n == 0 || n > kMaxBatch) return false;
    const d3d9::Device::StreamSource src = dev.streamSource(static_cast<std::uint32_t>(stream));
    if (src.buffer == nullptr || src.stride < 4) return false;
    std::uint8_t bytes[kMaxBatch * 64];
    const std::uint32_t span = (n - 1) * src.stride + offset + 4;
    if (src.stride > 64 || span > sizeof(bytes) || !src.buffer->readCpu(src.offset, span, bytes)) return false;
    for (std::uint32_t i = 0; i < n; ++i) std::memcpy(&index[i], bytes + i * src.stride + offset, 4);
    return true;
}

// ---- F8-1: the RT scene from the owned record set (frame-ownership.md 14.30) ------------------------------------------------------------------------------------

namespace {
std::atomic<bool> g_recordsArmed{false};
std::atomic<std::uint64_t> g_recordsReplayed{0};
}  // namespace

RtRecordsState rtRecordsState() { return {g_recordsArmed.load(std::memory_order_relaxed), g_recordsReplayed.load(std::memory_order_relaxed)}; }

void RtScene::setRecordReplay(bool on) {
    {
        char buf[8];
        f81TlasAlways_ = GetEnvironmentVariableA("RVK_F81_TLAS", buf, sizeof(buf)) != 0;
    }
    if (on == f81On_) return;
    f81On_ = on;
    f81_.clear();
    f81c_.clear();
    treeTpl_.clear();
    treeTplArm_ = nullptr;
    f81Arm_.valid = false;
    f81Rec_ = nullptr;
    f81PrevDigest_.clear();
    f81PrevFrame_ = 0;
    g_recordsArmed.store(on, std::memory_order_relaxed);
    spdlog::info("rt: scene records: {} (owned draws' sightings replayed from their record scripts; check frame every {} frames, relearn every {})", on ? "on" : "off",
                 kRecordCheck, kRecordRelearn);
}

// ---- frame-ownership.md 14.43: the TLAS instances built on the GPU (native.rt_gpu_build) ------------------------------------------------------------------------

namespace {
std::atomic<bool> g_gpuBuildArmed{false};
std::atomic<std::uint64_t> g_gpuBuilt{0}, g_gpuDiffering{0}, g_gpuCompared{0};
}  // namespace

RtGpuBuildState rtGpuBuildState() {
    return {g_gpuBuildArmed.load(std::memory_order_relaxed), g_gpuBuilt.load(std::memory_order_relaxed), g_gpuDiffering.load(std::memory_order_relaxed),
            g_gpuCompared.load(std::memory_order_relaxed)};
}

void RtScene::setGpuBuild(bool on) {
    if (on == gpuOn_) return;
    gpuOn_ = on;
    if (!on) gpuRelease();
    g_gpuBuildArmed.store(on, std::memory_order_relaxed);
    spdlog::info("rt: gpu build: {} (TLAS instances + geometry records {}; check frame every {} frames: GPU output vs the CPU path, byte for byte)", on ? "on" : "off",
                 on ? "written by a compute pass from persistent tables" : "written by the CPU", kRecordCheck);
}

void RtScene::gpuRelease() {
    gpu_.release();
    gpuMats_.clear();
    for (const rt::Registry::Instance& in : registry_.instances()) in.gpuSlot = rtbuild::kNone;
    for (auto& [id, b] : blas_) {
        b.gpuRow = rtbuild::kNone;
        b.gpuRowFrame = 0;
    }
    gpuEntries_.clear();
    gpuLiterals_.clear();
    refInst_.clear();
    refRec_.clear();
}

std::uint64_t RtScene::materialStamp(const RtMaterial* m, const GpuMat& g) const {
    std::uint64_t h = 0xCBF29CE484222325ull;
    const auto fold = [&h](std::uint64_t v) { h = (h ^ v) * 0x100000001B3ull; };
    const auto tex = [&](const d3d9::Texture* t) {
        fold(reinterpret_cast<std::uintptr_t>(t));
        if (t == nullptr) return;
        fold(t->isNull() ? 1u : 0u);
        fold(t->layout() == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL ? 1u : 0u);
        fold(t->bindlessSlot());
        fold(static_cast<std::uint64_t>(t->desc().width) | static_cast<std::uint64_t>(t->desc().height) << 32);
    };
    if (m == nullptr) return h;
    fold(m->dead ? 1u : 0u);
    tex(m->albedo);
    if ((m->uvSet & abi::kRtUvOpacityTexture) != 0) tex(m->opacity);
    fold(reinterpret_cast<std::uintptr_t>(pack_));
    if (pack_ != nullptr) {
        const std::uint32_t gen = pack_->generation();
        fold(gen);
        // the pack map of the last evaluation: its pointer is valid only within the generation it came from (a reload frees the maps)
        if (g.packOwner == pack_ && g.packGen == gen) tex(g.packTex);
        else fold(0xA5A5A5A5u);
    }
    return h;
}

rtbuild::MaterialRow RtScene::materialRow(const RtMaterial* m, const MaterialFields& f) const {
    rtbuild::MaterialRow row{};
    row.albedoTex = f.albedoTex;
    row.albedoSampler = f.albedoSampler;
    row.uvSet = f.uvSet;
    row.packWord = f.packWord;
    row.packLod = f.packLod;
    row.alphaWord = m != nullptr ? m->alpha : 0u;
    row.bits = (m != nullptr ? rtbuild::kMatHas : 0u) | (m != nullptr && m->masked ? rtbuild::kMatMasked : 0u) |
               (m != nullptr && f.opacityTex != 0 && (m->uvSet & abi::kRtUvOpacityOpaque) == 0 ? rtbuild::kMatCut : 0u);
    row.opacityTex = f.opacityTex;
    std::memcpy(row.uvMap, f.uvMap, sizeof(row.uvMap));
    return row;
}

const RtScene::GpuMat* RtScene::gpuMaterial(std::uint32_t id, const RtMaterial* m, std::uint64_t frame, bool check) {
    if (m == nullptr) id = 0;
    auto [it, fresh] = gpuMats_.try_emplace(id);
    GpuMat& g = it->second;
    if (fresh) {
        g.slot = gpu_.matSlots.alloc();
        if (g.slot == rtbuild::kNone) {
            gpuMats_.erase(it);
            return nullptr;
        }
    }
    if (!fresh && g.frame == frame) return &g;
    g.frame = frame;
    const auto apply = [&](const MaterialFields& f, const d3d9::Texture* packTex) {
        g.f = f;
        g.packTex = packTex;
        g.packOwner = pack_;
        g.packGen = pack_ != nullptr ? pack_->generation() : 0u;
        g.stamp = materialStamp(m, g);
        const rtbuild::MaterialRow row = materialRow(m, f);
        rtbuild::MaterialRow& sh = gpu_.materials.shadow()[g.slot];
        if (!(sh == row)) {
            sh = row;
            gpu_.materials.mark(g.slot);
            ++gpu_.stats.matWrites;
        }
    };
    if (fresh || materialStamp(m, g) != g.stamp) {
        const d3d9::Texture* packTex = nullptr;
        const MaterialFields f = materialFields(m, &packTex);
        ++gpu_.stats.matEvals;
        apply(f, packTex);
    } else if (check) {
        // a reference frame: the row against a fresh evaluation (a change the stamp does not see would show here)
        const d3d9::Texture* packTex = nullptr;
        const MaterialFields f = materialFields(m, &packTex);
        ++gpu_.stats.matChecked;
        if (std::memcmp(&f, &g.f, sizeof(f)) != 0 || !(materialRow(m, f) == gpu_.materials.shadow()[g.slot])) {
            ++gpu_.stats.matStale;
            if (!gpuStaleLogged_) {
                gpuStaleLogged_ = true;
                spdlog::error("rt: gpu build: material row of '{}' (id {}) was STALE (albedo slot {} -> {}, uvSet {:#x} -> {:#x}, pack word {:#x} -> {:#x}): its stamp missed a change",
                              m != nullptr ? m->name : std::string("(none)"), id, g.f.albedoTex, f.albedoTex, g.f.uvSet, f.uvSet, g.f.packWord, f.packWord);
            }
            apply(f, packTex);
        }
    }
    return &g;
}

void RtScene::gpuAgeMaterials(std::uint64_t frame) {
    for (auto it = gpuMats_.begin(); it != gpuMats_.end();) {
        if (it->first != 0 && it->second.frame + 600 < frame) {
            gpu_.matSlots.release(it->second.slot, frame);
            it = gpuMats_.erase(it);
        } else {
            ++it;
        }
    }
}

std::uint32_t RtScene::gpuBlasRow(Blas& b, std::uint64_t frame) {
    if (b.gpuRow == rtbuild::kNone) {
        b.gpuRow = gpu_.blasSlots.alloc();
        if (b.gpuRow == rtbuild::kNone) return rtbuild::kNone;
        b.gpuRowFrame = 0;
    }
    if (b.gpuRowFrame == frame) return b.gpuRow;
    b.gpuRowFrame = frame;
    rtbuild::BlasRow row{};
    const std::uint64_t as = b.as != nullptr ? b.as->address() : 0;
    row.as[0] = static_cast<std::uint32_t>(as);
    row.as[1] = static_cast<std::uint32_t>(as >> 32);
    const rt::BlasKey& key = b.key;
    split(b.vbAddress.plus(static_cast<std::int64_t>(key.vertexOffset) + static_cast<std::int64_t>(key.baseVertex) * key.stride).ref, row.vertices);
    if (key.strip != 0) {
        if (b.listIndices != nullptr) split(addrOf(*b.listIndices).ref, row.indices);
    } else {
        split(b.ibAddress.plus(static_cast<std::int64_t>(key.first) * (key.index32 != 0 ? 4u : 2u)).ref, row.indices);
    }
    if (b.proxy.state == Blas::Proxy::State::Built && b.proxy.level == static_cast<std::uint32_t>(lodBias_) && b.proxy.as != nullptr && b.proxy.indices != nullptr) {
        const std::uint64_t pa = b.proxy.as->address();
        row.proxyAs[0] = static_cast<std::uint32_t>(pa);
        row.proxyAs[1] = static_cast<std::uint32_t>(pa >> 32);
        split(addrOf(*b.proxy.indices).ref, row.proxyIndices);
    }
    row.stride = key.stride;
    row.normal = b.layout.normal;
    row.texcoord0 = b.layout.texcoord0;
    row.texcoord1 = b.layout.texcoord1;
    row.texcoord6 = b.layout.texcoord6;
    row.color0 = b.layout.color0;
    rtbuild::BlasRow& sh = gpu_.blas.shadow()[b.gpuRow];
    if (std::memcmp(&sh, &row, sizeof(row)) != 0) {
        sh = row;
        gpu_.blas.mark(b.gpuRow);
        ++gpu_.stats.blasWrites;
    }
    return b.gpuRow;
}

std::uint32_t RtScene::gpuInput(rt::Registry::Instance& in, std::uint32_t blasRow, std::uint32_t matSlot, const float* boxRows) {
    bool dirty = false;
    if (in.gpuSlot == rtbuild::kNone) {
        in.gpuSlot = gpu_.inputSlots.alloc();
        if (in.gpuSlot == rtbuild::kNone) return rtbuild::kNone;
        rtbuild::InstanceInput& sh = gpu_.inputs.shadow()[in.gpuSlot];
        sh = rtbuild::InstanceInput{};
        std::memcpy(sh.rows, in.rows.data(), sizeof(sh.rows));
        dirty = true;
    }
    rtbuild::InstanceInput& sh = gpu_.inputs.shadow()[in.gpuSlot];
    if (sh.blasRow != blasRow || sh.material != matSlot || sh.flags != in.flags || sh.data != in.data || sh.instanceId != in.id) {
        sh.blasRow = blasRow;
        sh.material = matSlot;
        sh.flags = in.flags;
        sh.data = in.data;
        sh.instanceId = in.id;
        dirty = true;
    }
    if (boxRows != nullptr && std::memcmp(sh.boxRows, boxRows, sizeof(sh.boxRows)) != 0) {
        std::memcpy(sh.boxRows, boxRows, sizeof(sh.boxRows));
        dirty = true;
    }
    if (dirty) {
        gpu_.inputs.mark(in.gpuSlot);
        ++gpu_.stats.inputWrites;
    }
    return in.gpuSlot;
}

// the VS register `reg` .. reg + 2 as an owned window's CPU image holds them (null: no image there / not covered / across two windows)
const float* RtScene::windowRows(const d3d9::OwnedWindows& ow, std::uint32_t reg) {
    for (std::uint32_t w = 0; w < abi::kConstWindows; ++w) {
        const std::uint32_t first = abi::kVsWindowFirst[w], end = abi::kVsWindowFirst[w + 1];
        if (reg < first || reg >= end) continue;
        if (reg + 2 >= end) return nullptr;
        const d3d9::OwnedWindows::Win& x = ow.w[0][w];
        if (x.kind == d3d9::OwnedWindows::Kind::None || x.image == nullptr || reg + 3 > first + x.covered) return nullptr;
        return x.image + 4 * static_cast<std::size_t>(reg - first);
    }
    return nullptr;
}

// the owned record a draw belongs to: the bulk path's record view, else the per-draw owned observation's (null for composed draws)
RtScene::F81Key RtScene::f81Key(const d3d9::CoverQuery&) const {
    if (f81Cur_.valid) return f81Cur_;
    const d3d9::Device::OwnedObsInfo* info = dev_.ownedObsInfo();
    const d3d9::OwnedWindows* ow = dev_.ownedWindows();
    if (dev_.ownedObsDraw() == nullptr) {
        // a composed draw issued now: keyed by what it draws (the tag's context / op, its buffers, range, shaders, declaration, view / pass)
        const d3d9::ReplaceQuery* q = const_cast<d3d9::Device&>(dev_).immediateQuery();
        if (q == nullptr || dev_.ownedReplayActive() || q->tag == nullptr || q->vertexBuffer == nullptr || q->indexBuffer == nullptr) return {};
        std::uint64_t h = f81State(*q);
        const auto mix = [&h](std::uint64_t v) {
            h = (h ^ v) * 0x9E3779B97F4A7C15ull;
            h ^= h >> 31;
        };
        mix(reinterpret_cast<std::uintptr_t>(q->tag->context));
        mix(reinterpret_cast<std::uintptr_t>(q->tag->entity));
        mix(q->tag->opDesc);
        mix(q->vertexBuffer->ref().id);
        mix(q->indexBuffer->ref().id);
        // (+ the first instance's rows: a hardware batch composed per instance issues one draw of the same identity per instance, each its own script)
        {
            const float* w = ow != nullptr ? windowRows(*ow, kInstanceDataBase + 1) : nullptr;
            const float* rows = w != nullptr ? w : dev_.vsConstant(kInstanceDataBase + 1);
            std::uint64_t bits[6];
            std::memcpy(bits, rows, sizeof(bits));
            for (const std::uint64_t v : bits) mix(v);
        }
        F81Key k{true, 0, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(h | 1)), 0, 0, false, ow};
        k.composed = true;
        k.imm = q;
        return k;
    }
    if (info == nullptr) {
        // a composed draw's packet replay (no owned record: its registers are the composition's, live in the register file)
        if (dev_.ownedReplayActive()) return {};
        F81Key k{true, 0, dev_.ownedObsDraw(), 0, 0, false, ow};
        k.composed = true;
        return k;
    }
    if (ow == nullptr) return {};
    return {true, info->id, dev_.ownedObsDraw(), info->sig, info->epoch, info->changed, ow};
}

RtScene::F81Script& RtScene::f81Script(const F81Key& k) {
    if (k.composed) {
        if (f81c_.size() > 65536) f81c_.clear();  // (retained draws come and go: a bound, the scripts are relearned)
        return f81c_[k.cd];
    }
    if (k.id >= f81_.size()) f81_.resize(static_cast<std::size_t>(k.id) + 256);
    return f81_[k.id];
}

// where the observation reads a sighting's rows: an owned draw's window images (its registers are only loaded when it is observed); a composed replay's live
// register file (the composition's), or its owned object window when it has one (observe(): ReplaceQuery::objectRows)
const float* RtScene::f81Rows(const F81Key& k, std::uint32_t reg) const {
    if (k.ow != nullptr) {
        if (const float* w = windowRows(*k.ow, reg)) return w;
        if (!k.composed) return nullptr;
    }
    if (!k.composed || reg + 2 >= 256) return nullptr;
    return dev_.vsConstant(reg);
}

// the retained draw's states the script's flags / data word / sightings follow from (alpha test, depth bias / write, instancing, declaration, shaders, range)
std::uint64_t RtScene::f81State(const d3d9::ReplaceQuery& q) {
    std::uint64_t h = 0x84222325CBF29CE4ull;
    const auto mix = [&h](std::uint64_t v) {
        h = (h ^ v) * 0x9E3779B97F4A7C15ull;
        h ^= h >> 29;
    };
    mix((q.alphaTest ? 1u : 0u) | (q.depthBias ? 2u : 0u) | (q.depthWrite ? 4u : 0u) | (q.blending ? 8u : 0u) | (q.instanced ? 16u : 0u) | (static_cast<std::uint64_t>(q.primitiveType) << 8));
    mix(q.alphaFunc | (static_cast<std::uint64_t>(q.alphaRef) << 8) | (static_cast<std::uint64_t>(q.instances) << 16) | (static_cast<std::uint64_t>(q.kind) << 40));
    mix(reinterpret_cast<std::uintptr_t>(q.decl));
    mix(reinterpret_cast<std::uintptr_t>(q.engineVs));
    mix(reinterpret_cast<std::uintptr_t>(q.enginePs));
    mix(q.first | (static_cast<std::uint64_t>(q.primitives) << 32));
    mix(static_cast<std::uint32_t>(q.baseVertex) | (static_cast<std::uint64_t>(q.vertexOffset) << 32));
    mix(q.vertexStride | (static_cast<std::uint64_t>(q.phase.view) << 32) | (static_cast<std::uint64_t>(q.phase.pass) << 40));
    return h;
}

bool RtScene::f81Cover(const d3d9::CoverQuery& d) {
    if (!active_ || d.blending || d.primitiveType != 4 || d.tag == nullptr || (d.kind != Kind::StaticMesh && d.kind != Kind::InstancedMesh)) return false;
    const std::uint8_t cls = tableClass(d.phase);
    if (cls == 0) return false;
    const F81Key k = f81Key(d);
    if (!k.valid) return false;  // (a composed draw)
    const bool timed = dev_.perfEnabled();
    const auto t0 = timed ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    struct Timer {
        double& ms;
        bool on;
        std::chrono::steady_clock::time_point t0;
        ~Timer() {
            if (on) ms += msSince(t0);
        }
    } timer{f8s_.ms, timed, t0};
    const int ci = cls == 1 ? 0 : cls == 2 ? 1 : 2;
    ++f8s_.asked[ci];
    f8s_.composedAsked += k.composed ? 1 : 0;
    F81Script& s = f81Script(k);
    const std::uint64_t frame = dev_.frameValue();
    const bool check = gpuscene::periodic(frame, kRecordCheck);
    const std::uint64_t state = f81State(k.imm != nullptr ? *k.imm : static_cast<const d3d9::Device::CachedDraw*>(k.cd)->query);
    const bool same = s.valid && s.cd == k.cd && s.sig == k.sig && s.epoch == k.epoch && s.entity == d.tag->entity && s.opDesc == d.tag->opDesc &&
                      s.tagMaterial == d.tag->material && s.cls == cls && s.exclEpoch == exclEpoch_ && s.state == state;
    bool replay = false;
    if (!s.valid) ++f8s_.fallNew;
    else if (!same) ++f8s_.fallInvalid;
    else if (k.changed) ++f8s_.fallChanged;
    else if (check || (tableCompare_ && tableCompareFrame(frame))) ++f8s_.fallCheck;
    else if ((frame + s.salt) % kRecordRelearn == 0) ++f8s_.fallRelearn;
    else replay = f81Replay(s, d, k, true);
    if (replay) {
        ++f8s_.replayed[ci];
        f8s_.composedReplayed += k.composed ? 1 : 0;
        g_recordsReplayed.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    // the full observation that follows records the record's script (compared with the stored one on a check frame)
    f81Arm_ = k;
    f81ArmCompare_ = check && same && !k.changed && f81Replay(s, d, k, false);  // (compared only where the replay would have run)
    return false;
}

// every guard first, then the effects (a failed guard leaves the scene untouched: the draw is observed in full)
bool RtScene::f81Replay(F81Script& s, const d3d9::CoverQuery& d, const F81Key& k, bool apply) {
    Blas* b = findBlas(s.blas);
    if (b == nullptr || b->state == BlasState::Failed || b->glass || b->animatedOnly) {
        if (apply) ++f8s_.fallBlas;
        return false;
    }
    const std::uint64_t frame = dev_.frameValue();
    // the rows the draw's windows hold now = the script's (byte for byte: the instance keys, owners and spheres follow from them)
    for (const F81Sight& g : s.sights) {
        const float* src = f81Rows(k, g.reg);
        if (src == nullptr || std::memcmp(src, g.rows.data(), sizeof(g.rows)) != 0) {
            if (apply) ++f8s_.fallRows;
            return false;
        }
    }
    // the draw's buffers (their generations: a new GPU copy = another BLAS) and its material inputs (shaders, the bound textures, the tag's / engine's material)
    {
        const d3d9::ResourceRef vr = d.vertexBuffer != nullptr ? d.vertexBuffer->ref() : d3d9::ResourceRef{};
        const d3d9::ResourceRef ir = d.indexBuffer != nullptr ? d.indexBuffer->ref() : d3d9::ResourceRef{};
        const rt::BlasKey& bk = b->key;
        if (d.vertexBuffer == nullptr || d.indexBuffer == nullptr || bk.vb != vr.id || bk.vbGen != vr.generation || bk.ib != ir.id || bk.ibGen != ir.generation ||
            bk.vertexOffset != d.vertexOffset || bk.stride != d.vertexStride || bk.first != d.first || bk.primitives != d.primitives || bk.baseVertex != d.baseVertex) {
            if (apply) ++f8s_.fallBlas;
            return false;
        }
        const void* tagMaterial = (s.engineDepth || s.engineBatch) ? s.engineMaterial : d.tag->material;
        if (RtMaterials::signature(d.engineVs, d.enginePs, tagMaterial, d.textures) != s.matSig) {
            if (apply) ++f8s_.fallMaterial;
            return false;
        }
    }
    // an instanced draw: the instance indices observe() would read now = the script's (they pick the rows' registers)
    if (s.instanced) {
        float index[kMaxBatch];
        const bool fromStream = readInstanceIndex(dev_, s.stream, s.streamOffset, s.n, index);
        if (fromStream != s.fromStream || (fromStream && std::memcmp(index, s.index.data(), sizeof(float) * s.n) != 0)) {
            if (apply) ++f8s_.fallRows;
            return false;
        }
    }
    // the engine material of a depth-only / batch draw (learnEngineMaterials): the same pointer, not due for its re-check
    if (s.engineDepth && (b->engineChecked == 0 || b->engineDead || frame >= b->engineChecked + kMaterialRefresh * 4 || b->engineSingle != s.engineMaterial)) {
        if (apply) ++f8s_.fallEngine;
        return false;
    }
    if (s.engineBatch && (batchHeuristic_ || batchMaterialOf(d.tag, d.instanced, d.primitiveType, d.first, d.primitives) != s.engineMaterial)) {
        if (apply) ++f8s_.fallEngine;
        return false;
    }
    // the material slot materialOf would hit: same signature, alive, not due for its refresh
    Blas::MaterialSlot* slot = nullptr;
    for (Blas::MaterialSlot& m : b->materials) {
        if (m.id == s.material && m.sig == s.matSig) slot = &m;
    }
    const RtMaterial* mat = slot != nullptr ? materials_.get(slot->id) : nullptr;
    if (slot == nullptr || mat == nullptr || mat->dead || frame >= slot->resolved + kMaterialRefresh) {
        if (apply) ++f8s_.fallMaterial;
        return false;
    }
    // the cascades' rule for ranges the main view draws blended (observe: a recent blended draw and no recent opaque one = not part of the scene)
    if (!s.mainOpaque && !blendedKeys_.empty()) {
        if (const auto it = blendedKeys_.find(b->key); it != blendedKeys_.end() && it->second + kOpaqueRecent >= frame && b->opaqueMainFrame + kOpaqueRecent < frame) {
            if (apply) ++f8s_.fallBlended;
            return false;
        }
    }
    if (!apply) return true;  // (a check frame's question: would the record have been replayed?)
    // the effects of observe(): materialOf's slot hit (+ its memo), the BLAS's use stamps, each sighting
    const double now = dev_.secondsSinceCreate();
    slot->used = frame;
    slot->rank = std::max(slot->rank, s.rank);
    const bool overlay = slot->overlay;
    b->memoFrame = frame;
    b->memoSig = s.matSig;
    b->memoRank = s.rank;
    b->memoBlending = false;
    b->memoId = slot->id;
    b->memoOverlay = overlay;
    b->lastUsedFrame = frame;
    b->lastUsedTime = now;
    if (s.mainOpaque) b->opaqueMainFrame = frame;
    const d3d9::scene::CameraBlock& camBlock = dev_.camera().valid ? dev_.camera() : dev_.lastCamera();
    for (const F81Sight& g : s.sights) {
        if (camBlock.valid && limits_.radius > 0.0f && b->bounds.valid()) {
            const rt::Sphere sp = rt::worldSphere(b->bounds, g.rows);
            const float dx = sp.c[0] - camBlock.position[0], dy = sp.c[1] - camBlock.position[1], dz = sp.c[2] - camBlock.position[2];
            if (std::sqrt(dx * dx + dy * dy + dz * dz) - sp.r > limits_.radius) continue;  // (beyond the radius: observe skips the sighting too)
        }
        ++iv_.sightings;
        ++f8s_.sights;
        auto sr = registry_.see(g.key, b->id, g.rows, g.owner, g.flags, g.data, g.view, frame, now);
        rt::Registry::Instance* in = sr.first;
        if (sr.second) noteNewInstance(*b, frame);
        if (in != nullptr) applyMaterial(*in, s.material, s.rank, overlay, frame);
        if (in != nullptr && tableOn_ && in->ambiguous) tableDropInstance(in->key);
    }
    return true;
}

bool RtScene::f81Same(const F81Script& a, const F81Script& b, const char*& what) const {
    what = nullptr;
    if (a.blas != b.blas) what = "BLAS";
    else if (a.sights.size() != b.sights.size()) what = "instance count";
    else if (a.mainOpaque != b.mainOpaque || a.rank != b.rank || a.engineMaterial != b.engineMaterial) what = "draw class / engine material";
    else if (a.material != b.material) {
        // (a re-resolved slot gives a new id: the same content is the same record)
        const RtMaterial* x = materials_.get(a.material);
        const RtMaterial* y = materials_.get(b.material);
        const bool same = x != nullptr && y != nullptr && x->albedo == y->albedo && x->opacity == y->opacity && x->sampler == y->sampler && x->uvSet == y->uvSet &&
                          x->alpha == y->alpha && x->masked == y->masked && x->colour == y->colour && std::memcmp(x->uvMap, y->uvMap, sizeof(x->uvMap)) == 0;
        if (!same && x != nullptr) what = "material";
    }
    if (what == nullptr) {
        for (std::size_t i = 0; i < a.sights.size(); ++i) {
            const F81Sight& p = a.sights[i];
            const F81Sight& q = b.sights[i];
            if (p.key != q.key || p.reg != q.reg) what = "instance key";
            else if (std::memcmp(p.rows.data(), q.rows.data(), sizeof(p.rows)) != 0) what = "transform";
            else if (p.flags != q.flags) what = "flags (mask)";
            else if (p.data != q.data || p.view != q.view || p.owner != q.owner) what = "data / view / owner";
            if (what != nullptr) break;
        }
    }
    return what == nullptr;
}

// the end of an armed observation: the script is the record's (a check frame compares it with the stored one first)
void RtScene::f81Finish(d3d9::Device& dev) {
    F81Script& r = f81Scratch_;
    f81Rec_ = nullptr;
    const F81Key k = f81Arm_;
    f81Arm_.valid = false;
    if (!k.valid || k.cd == nullptr) return;
    F81Script& s = f81Script(k);
    // the rows came from the windows the record owns (else a replay could not check them)
    bool windows = true;
    for (const F81Sight& g : r.sights) {
        const float* src = f81Rows(k, g.reg);
        if (src == nullptr || std::memcmp(src, g.rows.data(), sizeof(g.rows)) != 0) windows = false;
    }
    if (!windows) ++f8s_.noWindow;
    const bool ok = r.reached && !r.bad && windows;
    if (f81ArmCompare_ && s.valid && ok) {
        ++f8s_.compared;
        const char* what = nullptr;
        if (f81Same(s, r, what)) {
            ++f8s_.matched;
        } else {
            ++f8s_.differing;
            if (f81FirstDiff_ == nullptr) f81FirstDiff_ = what;
            if (f8s_.differing <= 8) {
                spdlog::warn("rt: scene records: DIFFERING script of record {} ({} sightings -> {}, BLAS {} -> {}, material {} -> {}): {}", k.id, s.sights.size(), r.sights.size(), s.blas, r.blas,
                             s.material, r.material, what != nullptr ? what : "?");
            }
        }
    }
    f81ArmCompare_ = false;
    if (!ok) {
        s.valid = false;
        if (!r.reached) ++f8s_.unreplayable;
        return;
    }
    ++f8s_.learned;
    const std::uint8_t cls = s.cls;
    s.sights.swap(r.sights);
    s.cd = k.cd;
    s.sig = k.sig;
    s.epoch = k.epoch;
    s.blas = r.blas;
    s.material = r.material;
    s.rank = r.rank;
    s.matSig = r.matSig;
    s.mainOpaque = r.mainOpaque;
    s.tagMaterial = r.tagMaterial;
    s.engineMaterial = r.engineMaterial;
    s.engineDepth = r.engineDepth;
    s.engineBatch = r.engineBatch;
    s.instanced = r.instanced;
    s.fromStream = r.fromStream;
    s.stream = r.stream;
    s.streamOffset = r.streamOffset;
    s.n = r.n;
    s.index.swap(r.index);
    s.exclEpoch = exclEpoch_;
    s.learned = dev.frameValue();
    s.state = f81State(k.imm != nullptr ? *k.imm : static_cast<const d3d9::Device::CachedDraw*>(k.cd)->query);
    s.salt = static_cast<std::uint8_t>(tableMix(k.id, 0xF81) >> 40);
    s.valid = true;
    (void)cls;
    s.entity = r.entity;
    s.opDesc = r.opDesc;
    s.cls = r.cls;
}

// the TLAS compare of a check frame (observe path) with the frame before it (record path): the world instances by id with a hash of everything the GPU sees of them
// (transform, mask, flags, BLAS address, record words); only while the camera stood still (else instances legitimately age / appear)
void RtScene::f81TlasDigest(std::vector<F81Digest>& digest, const float camera[3]) {
    const std::uint64_t frame = dev_.frameValue();
    if (gpuscene::periodic(frame, kRecordCheck) && f81PrevFrame_ + 1 == frame && !f81PrevDigest_.empty()) {
        if (std::memcmp(camera, f81PrevCamera_, sizeof(f81PrevCamera_)) != 0) {
            ++f8s_.tlasSkipped;
        } else if (sceneEvents_ != f81PrevEvents_) {
            ++f8s_.tlasEvents;  // (an instance came / went, a BLAS was built / dropped between the two builds)
        } else {
            ++f8s_.tlasPairs;
            std::size_t i = 0, j = 0, diff = 0;
            while (i < digest.size() || j < f81PrevDigest_.size()) {
                const auto note = [&](const char* what, const F81Digest* now, const F81Digest* before) {
                    ++diff;
                    if (f8s_.tlasLogged >= 12) return;
                    ++f8s_.tlasLogged;
                    const F81Digest& e = now != nullptr ? *now : *before;
                    spdlog::info("rt: scene records: TLAS difference (check frame {}): instance #{} {} at ({:.0f}, {:.0f}, {:.0f}): mask 0x{:x} / 0x{:x}, flags 0x{:x} / 0x{:x}, BLAS 0x{:x} / 0x{:x}, "
                                 "albedo {} / {}, alpha 0x{:x} / 0x{:x} (check frame / frame before)",
                                 frame, e.id, what, e.t[0], e.t[1], e.t[2], now ? now->mask : 0u, before ? before->mask : 0u, now ? now->flags : 0u, before ? before->flags : 0u,
                                 now ? now->as : 0ull, before ? before->as : 0ull, now ? now->albedo : 0u, before ? before->albedo : 0u, now ? now->alpha : 0u, before ? before->alpha : 0u);
                };
                if (j >= f81PrevDigest_.size() || (i < digest.size() && digest[i].id < f81PrevDigest_[j].id)) {
                    note("only in the check frame", &digest[i], nullptr);
                    ++i;
                } else if (i >= digest.size() || f81PrevDigest_[j].id < digest[i].id) {
                    note("only in the frame before", nullptr, &f81PrevDigest_[j]);
                    ++j;
                } else {
                    if (digest[i].hash != f81PrevDigest_[j].hash) note("content differs", &digest[i], &f81PrevDigest_[j]);
                    ++i;
                    ++j;
                }
            }
            f8s_.tlasInstances += digest.size();
            f8s_.tlasDiffering += diff;
            if (diff != 0 && f8s_.tlasDiffering == diff) {
                spdlog::warn("rt: scene records: TLAS of check frame {} differs from the frame before in {} of {} world instances (still camera)", frame, diff, digest.size());
            }
        }
    }
    f81PrevDigest_.swap(digest);
    f81PrevEvents_ = sceneEvents_;
    std::memcpy(f81PrevCamera_, camera, sizeof(f81PrevCamera_));
    f81PrevFrame_ = frame;
}

void RtScene::logRecords(double frames) {
    if (!f81On_ && !f81TlasAlways_ && f8s_.asked[0] + f8s_.asked[1] + f8s_.asked[2] == 0) return;
    const F81Stats& t = f8s_;
    const auto sum3 = [](const std::uint64_t (&a)[3]) { return a[0] + a[1] + a[2]; };
    const std::uint64_t asked = sum3(t.asked), replayed = sum3(t.replayed);
    std::size_t scripts = 0;
    for (const F81Script& s : f81_) scripts += s.valid ? 1 : 0;
    for (const auto& [cd, s] : f81c_) scripts += s.valid ? 1 : 0;
    spdlog::info("rt: scene records (5 s): {}; per frame: owned draws asked {:.0f}, replayed from their scripts {:.0f} ({:.1f} %; main solid {}/{}, z {}/{}, cascades {}/{}; composed packet replays {}/{}), sightings replayed {:.0f}, "
                 "{:.3f} ms; scripts {} (learned {}); observed in full: new {}, record changed {}, rewritten {}, relearn {}, check frame {}, rows moved {}, BLAS {}, material slot {}, engine material {}, "
                 "blended range {}; not replayable: no sighting stage {}, no material {}, rows not from the windows {}, SpeedTree / glass {}; compare: {} scripts compared, matched {}, DIFFERING {}{}; "
                 "TLAS check frames vs the frame before (still camera, no scene event) {} ({} instances), differing instances {}, skipped: camera moved {}, scene event {}",
                 f81On_ ? "on" : "off", static_cast<double>(asked) / frames, static_cast<double>(replayed) / frames, asked != 0 ? 100.0 * static_cast<double>(replayed) / static_cast<double>(asked) : 0.0,
                 t.replayed[0], t.asked[0], t.replayed[1], t.asked[1], t.replayed[2], t.asked[2], t.composedReplayed, t.composedAsked, static_cast<double>(t.sights) / frames, t.ms / frames, scripts, t.learned, t.fallNew,
                 t.fallInvalid, t.fallChanged, t.fallRelearn, t.fallCheck, t.fallRows, t.fallBlas, t.fallMaterial, t.fallEngine, t.fallBlended, t.unreplayable, t.noMaterial, t.noWindow,
                 t.glass, t.compared, t.matched, t.differing, f81FirstDiff_ != nullptr ? std::format(" (first: {})", f81FirstDiff_) : std::string(), t.tlasPairs, t.tlasInstances,
                 t.tlasDiffering, t.tlasSkipped, t.tlasEvents);
    if (tts_.runs != 0) {
        spdlog::info("rt: scene records: owned SpeedTree runs (5 s, per frame): {:.0f} runs, {:.0f} from their templates ({:.1f} %), {:.0f} sightings; templates {} (learned {}), refused {}; "
                     "compare: {} templates compared, matched {}, DIFFERING {}",
                     static_cast<double>(tts_.runs) / frames, static_cast<double>(tts_.fast) / frames, 100.0 * static_cast<double>(tts_.fast) / static_cast<double>(tts_.runs),
                     static_cast<double>(tts_.sightings) / frames, treeTpl_.size(), tts_.learned, tts_.refused, tts_.compared, tts_.matched, tts_.differing);
    }
    if (tts_.noop != 0) spdlog::info("rt: scene records: tree draws that are no-ops to observe (z pre-pass, cascades, leaves while the trees are not animated) answered by coversDraw: {:.0f} per frame", static_cast<double>(tts_.noop) / frames);
    if (treeCoverRuns_ != 0) spdlog::info("rt: scene records: owned tree runs covered by their last sightings (coversTreeRun): {:.0f} runs / {:.0f} instances per frame", static_cast<double>(treeCoverRuns_) / frames, static_cast<double>(treeCoverInstances_) / frames);
    treeCoverRuns_ = treeCoverInstances_ = 0;
    tts_ = {};
    f8s_ = {};
    f81FirstDiff_ = nullptr;
}


// ---- F8-1: owned SpeedTree runs from their templates -----------------------------------------------------------------------------------------------------------------

bool RtScene::treeTplGuards(const TreeTpl& t, const d3d9::ReplaceQuery& q, const rt::BlasKey& key, Blas*& b, Blas::MaterialSlot*& slot) {
    if (q.tag == nullptr) {
        b = nullptr;
        slot = nullptr;
        return false;
    }
    return treeTplGuards(t, q.tag->material, q.tag->opDesc, RtMaterials::signature(q), key, b, slot);
}

bool RtScene::treeTplGuards(const TreeTpl& t, const void* tagMaterial, std::uint32_t opDesc, std::uint64_t matSig, const rt::BlasKey& key, Blas*& b, Blas::MaterialSlot*& slot) {
    const std::uint64_t frame = dev_.frameValue();
    b = nullptr;
    slot = nullptr;
    if (!t.valid || t.exclEpoch != exclEpoch_ || t.animated != animated_ || !(t.key == key) || tagMaterial != t.tagMaterial || opDesc > 1 != t.leaf) return false;
    b = findBlas(t.blas);
    if (b == nullptr || b->state == BlasState::Failed || !(b->key == key) || b->glass) return false;
    if (matSig != t.matSig) return false;
    for (Blas::MaterialSlot& m : b->materials) {
        if (m.id == t.material && m.sig == t.matSig) slot = &m;
    }
    const RtMaterial* mat = slot != nullptr ? materials_.get(slot->id) : nullptr;
    return slot != nullptr && mat != nullptr && !mat->dead && frame < slot->resolved + kMaterialRefresh;
}

bool RtScene::treeRunFast(d3d9::Device& dev, const d3d9::ReplaceQuery& q) {
    const void* cd = dev.ownedObsDraw();
    if (cd == nullptr || dev.ownedObsInfo() != nullptr || !q.instanced || q.vertexBuffer == nullptr || q.indexBuffer == nullptr || q.vertexBuffer->ringCopied() ||
        q.indexBuffer->ringCopied()) {
        return false;
    }
    ++tts_.runs;
    const std::uint64_t frame = dev.frameValue();
    TreeTpl& t = treeTpl_[cd];
    const bool check = gpuscene::periodic(frame, kRecordCheck);
    const rt::BlasKey key = keyOf(q);
    Blas* b = nullptr;
    Blas::MaterialSlot* slot = nullptr;
    const bool guards = treeTplGuards(t, q, key, b, slot);
    if (!guards || check || (frame + t.salt) % kRecordRelearn == 0) {
        if (t.valid && !guards) ++tts_.refused;
        treeTplArm_ = cd;
        treeTplCompare_ = check && guards;
        treeTplScratch_ = {};
        return false;
    }
    ++tts_.fast;
    const double now = dev.secondsSinceCreate();
    treeRunEffects(t, *b, *slot, frame, now);
    const bool overlay = slot->overlay;
    const d3d9::scene::CameraBlock& camBlock = dev.camera().valid ? dev.camera() : dev.lastCamera();
    const std::uint32_t n = std::min(q.instances, kMaxBatch);
    TreeBatch treeBatch;
    const bool treeBatchOk = animated_;
    // WS11: the run's cover record (a run = the batches of one Device::ownedTreeObserve call; the record is complete when the next run begins)
    // (animated trees take the wind jobs per frame: no cover, nothing recorded)
    TreeCover scratchCover;
    TreeCover& cover = animated_ ? scratchCover : treeCover_[cd];
    if (!animated_ && cover.serial != dev.ownedTreeRunSerial()) {
        cover.serial = dev.ownedTreeRunSerial();
        cover.n = 0;
        cover.bad = false;
        cover.rows.clear();
        cover.key.clear();
        cover.pos.clear();
    }
    for (std::uint32_t i = 0; i < n; ++i) {
        // (the identity instance stream of the owned runs: instance i = row i, observe()'s ramp case)
        const std::uint32_t reg = kInstanceDataBase + 4 * i + 1;
        if (reg + 2 >= kInstanceDataEnd) {
            cover.bad = true;
            continue;
        }
        rt::Rows rows;
        for (std::uint32_t r = 0; r < 3; ++r) std::memcpy(&rows[r * 4], dev.vsConstant(reg + r), sizeof(float) * 4);
        if (!rt::finite(rows)) {
            cover.bad = true;
            continue;
        }
        if (camBlock.valid && limits_.radius > 0.0f && b->bounds.valid()) {
            const rt::Sphere sp = rt::worldSphere(b->bounds, rows);
            const float dx = sp.c[0] - camBlock.position[0], dy = sp.c[1] - camBlock.position[1], dz = sp.c[2] - camBlock.position[2];
            if (std::sqrt(dx * dx + dy * dy + dz * dz) - sp.r > limits_.radius) {
                cover.bad = true;
                continue;
            }
        }
        ++iv_.sightings;
        ++tts_.sightings;
        auto sr = registry_.see(rt::instanceKey(b->id, rows), b->id, rows, 0, t.flags, t.alphaWord, t.view, frame, now);
        rt::Registry::Instance* in = sr.first;
        if (sr.second) noteNewInstance(*b, frame);
        if (in != nullptr) applyMaterial(*in, t.material, t.rank, overlay, frame);
        if (in != nullptr && tableOn_ && in->ambiguous) tableDropInstance(in->key);
        if (in != nullptr) treeSetNote(dev, *in);
        if (in != nullptr && treeBatchOk) observeTree(dev, q, *b, *in, rows, treeBatch, i, n);
        if (animated_) {
            // (no record)
        } else if (in == nullptr) {
            cover.bad = true;
        } else {
            cover.rows.insert(cover.rows.end(), rows.begin(), rows.end());
            cover.key.push_back(in->key);
            cover.pos.push_back(static_cast<std::uint32_t>(registry_.positionOf(*in)));
            ++cover.n;
        }
    }
    return true;
}

void RtScene::treeRunEffects(const TreeTpl& t, Blas& b, Blas::MaterialSlot& slot, std::uint64_t frame, double now) {
    // materialOf's slot hit + memo, the BLAS's stamps (as observe() leaves them)
    slot.used = frame;
    slot.rank = std::max(slot.rank, t.rank);
    b.memoFrame = frame;
    b.memoSig = t.matSig;
    b.memoRank = t.rank;
    b.memoBlending = false;
    b.memoId = slot.id;
    b.memoOverlay = slot.overlay;
    b.lastUsedFrame = frame;
    b.lastUsedTime = now;
    b.opaqueMainFrame = frame;  // (the main view's solid pass)
    if (t.leaf) b.animatedOnly = true;
}

// WS11 (frame-ownership.md 14.52): an owned tree run of the main view's solid pass whose instances are the ones the last complete run of its template saw (same rows, still in the
// registry at the position kept, still inside the radius) is covered: the guards and the stamps of treeRunFast, then per instance the refresh see() does for an existing instance,
// the material rule and the tree set note - without the key hashing and the lookups, and without the device loading the run's registers. Everything is checked before anything is
// applied; a relearn / check frame, animated trees (the wind jobs are per frame) and every guard that fails leave the run to treeRunFast.
bool RtScene::coversTreeRun(d3d9::Device& dev, const d3d9::CoverQuery& d, const void* cd, const float* const* rows, std::uint32_t count) {
    if (!d3d9::treeReuse().load(std::memory_order_relaxed) || !f81On_ || !active_ || animated_ || cd == nullptr || rows == nullptr || count == 0 || d.kind != Kind::SpeedTree || d.phase.view != View::Main || d.phase.pass != Pass::Solid || !d.instanced ||
        d.tag == nullptr || d.vertexBuffer == nullptr || d.indexBuffer == nullptr || d.vertexBuffer->ringCopied() || d.indexBuffer->ringCopied() || dev.ownedObsInfo() != nullptr) {
        return false;
    }
    const auto ct = treeCover_.find(cd);
    if (ct == treeCover_.end()) return false;
    TreeCover& cover = ct->second;
    // a complete record of an earlier run (this run's batches have not been observed yet), of this run's size
    if (cover.bad || cover.n != count) return false;
    const auto tt = treeTpl_.find(cd);
    if (tt == treeTpl_.end()) return false;
    const TreeTpl& t = tt->second;
    const std::uint64_t frame = dev.frameValue();
    if (gpuscene::periodic(frame, kRecordCheck) || (frame + t.salt) % kRecordRelearn == 0) return false;
    rt::BlasKey key;
    {
        const d3d9::ResourceRef vr = d.vertexBuffer->ref(), ir = d.indexBuffer->ref();
        key.vb = vr.id;
        key.vbGen = vr.generation;
        key.ib = ir.id;
        key.ibGen = ir.generation;
        key.vertexOffset = d.vertexOffset;
        key.stride = d.vertexStride;
        key.first = d.first;
        key.primitives = d.primitives;
        key.baseVertex = d.baseVertex;
        key.index32 = d.indexBuffer->index32() ? 1u : 0u;
        key.strip = d.primitiveType == 5 ? 1u : 0u;
    }
    Blas* b = nullptr;
    Blas::MaterialSlot* slot = nullptr;
    if (!treeTplGuards(t, d.tag->material, d.tag->opDesc, RtMaterials::signature(d.engineVs, d.enginePs, d.tag->material, d.textures), key, b, slot)) return false;
    const d3d9::scene::CameraBlock& camBlock = dev.camera().valid ? dev.camera() : dev.lastCamera();
    // every instance: its rows unchanged, still inside the radius, still the registry's instance at its position
    static thread_local std::vector<rt::Registry::Instance*> found;
    found.clear();
    for (std::uint32_t k = 0; k < count; ++k) {
        const float* r = rows[k] + 4;  // c33..c35 of the instance's four registers
        if (std::memcmp(r, &cover.rows[static_cast<std::size_t>(k) * 12], 12 * sizeof(float)) != 0) return false;
        if (camBlock.valid && limits_.radius > 0.0f && b->bounds.valid()) {
            rt::Rows rr;
            std::memcpy(rr.data(), r, sizeof(rr));
            const rt::Sphere sp = rt::worldSphere(b->bounds, rr);
            const float dx = sp.c[0] - camBlock.position[0], dy = sp.c[1] - camBlock.position[1], dz = sp.c[2] - camBlock.position[2];
            if (std::sqrt(dx * dx + dy * dy + dz * dz) - sp.r > limits_.radius) return false;
        }
        rt::Registry::Instance* in = registry_.at(cover.pos[k], cover.key[k]);
        if (in == nullptr || in->blas != b->id) return false;
        found.push_back(in);
    }
    // applied
    ++tts_.runs;
    ++tts_.fast;
    ++treeCoverRuns_;
    treeCoverInstances_ += count;
    const double now = dev.secondsSinceCreate();
    treeRunEffects(t, *b, *slot, frame, now);
    const bool overlay = slot->overlay;
    for (std::uint32_t k = 0; k < count; ++k) {
        rt::Registry::Instance* in = found[k];
        ++iv_.sightings;
        ++tts_.sightings;
        rt::Registry::refresh(*in, t.flags, t.alphaWord, t.view, frame, now);
        applyMaterial(*in, t.material, t.rank, overlay, frame);
        if (tableOn_ && in->ambiguous) tableDropInstance(in->key);
        treeSetNote(dev, *in);
    }
    return true;
}

// a plain draw of the table's class has just been observed in full (`in` = its registry instance after the sighting): compare it with its entry
// (check frames), then learn / refresh the entry and pin the instance
void RtScene::tableObserved(const d3d9::ReplaceQuery& q, const Blas& b, rt::Registry::Instance& in, const rt::Rows& rows, bool fresh,
                            const rt::Registry::Instance* pre) {
    if (q.kind != Kind::StaticMesh || q.tag == nullptr || q.tag->entity == nullptr || q.primitiveType != 4 || q.blending || q.instanced || b.glass ||
        b.animatedOnly || q.tag->water != d3d9::draws::Water::None) {
        return;
    }
    const std::uint8_t cls = tableClass(q.phase);
    if (cls == 0) return;
    const int ci = cls == 1 ? 0 : cls == 2 ? 1 : 2;
    ++ts_.observed[ci];
    const std::uint64_t frame = dev_.frameValue();
    const std::uint64_t ek = tableKey(q.tag->entity, q.tag->opDesc, q.first, q.primitives);
    auto it = table_.find(ek);
    if (in.ambiguous) {  // F2c-4b: unlike draws disagree on this instance's material: it stays on the observed path
        ++ts_.refusedAmbiguous;
        if (it != table_.end()) tableErase(it, true);
        return;
    }
    const std::uint32_t slotIndex = engine::scenetable::find(q.tag->entity);
    const engine::scenetable::Slot* slot = engine::scenetable::slot(slotIndex);
    if (slot == nullptr) {
        ++ts_.refusedNoSlot;
        if (it != table_.end()) tableErase(it, true);
        return;
    }
    rt::Rows derived;
    rowsOfWorld(slot->world, derived);
    if (!rowsNear(derived, rows)) {
        ++ts_.refusedRows;  // a hierarchy node / carried matrix: not the entity's own world matrix
        if (it != table_.end()) tableErase(it, true);
        return;
    }
    // the check frame: the entry as the last full observation left it against what this one found
    if (tableCompareFrame(frame)) {
        if (it != table_.end() && (it->second.classMask & cls) != 0 && it->second.slotGen == slot->generation && it->second.slotVersion == slot->version) {
            TableEntry& e = it->second;
            e.comparedFrame = frame;
            bool bad = false;
            if (pre == nullptr || e.instKey != in.key || e.blas != b.id || !(e.key == b.key)) {
                ++ts_.diffKey;
                bad = true;
            }
            if (!rowsNear(e.rows, rows) || !rowsNear(derived, e.rows)) {
                ++ts_.diffRows;
                bad = true;
            }
            // what the covered draw would have skipped: the sighting must change nothing of the instance it had (flags, data word, view bit, material)
            if (pre != nullptr) {
                if (pre->flags != in.flags) {
                    ++ts_.diffFlags;
                    bad = true;
                }
                if ((pre->data & 0xFFFFu) != (in.data & 0xFFFFu)) {  // (the kind in the high bits is the latest sighting's, diagnostics only)
                    ++ts_.diffData;
                    bad = true;
                }
                if ((pre->views & viewBit(q.phase.view)) != viewBit(q.phase.view)) {
                    ++ts_.diffFlags;
                    bad = true;
                }
                // the material is judged on the frame's final state (several draws over one instance: the last one counts): the first pre-state of each instance
                tableMatPre_.emplace(in.key, pre->material);
            }
            bad ? ++ts_.differing : ++ts_.matched;
            if (bad && ts_.differing <= 8) {
                spdlog::warn("rt: scene table: DIFFERING entry (entity {} op {} range {} x {}, class {}, view {}): key {} rows {} flags 0x{:x} -> 0x{:x} views {} -> {} data 0x{:x} -> 0x{:x} material {} -> {}",
                             q.tag->entity, q.tag->opDesc, q.first, q.primitives, cls, static_cast<int>(viewBit(q.phase.view)), pre != nullptr && e.instKey == in.key ? "same" : "differs",
                             rowsNear(e.rows, rows) ? "same" : "differ", pre != nullptr ? pre->flags : 0u, in.flags, pre != nullptr ? pre->views : 0u, in.views,
                             pre != nullptr ? pre->data : 0u, in.data, pre != nullptr ? pre->material : 0u, in.material);
            }
        } else if (it == table_.end() && !fresh && in.firstFrame + 2 <= frame) {
            ++ts_.missing;  // an old instance of an eligible draw that no entry held
        }
    }
    // learn / refresh
    if (it != table_.end()) {
        TableEntry& e = it->second;
        const bool same = e.instKey == in.key && e.blas == b.id && e.key == b.key && e.slotGen == slot->generation && e.slotVersion == slot->version;
        if (!same) {
            tableErase(it, true);
            it = table_.end();
        } else {
            e.classMask |= cls;
            e.matSig[ci] = RtMaterials::signature(q);
            e.flags = in.flags;
            e.data = in.data;
            e.material = in.material;
            in.pinned = true;
            ++ts_.relearned;
            return;
        }
    }
    // a level-of-detail switch: the entity's same op drawn from another vertex / index buffer replaces the entries of the old one
    const std::uint64_t opKey = tableMix(reinterpret_cast<std::uintptr_t>(q.tag->entity), q.tag->opDesc);
    {
        std::vector<std::uint64_t> stale;
        const auto range = tableByOp_.equal_range(opKey);
        for (auto o = range.first; o != range.second; ++o) {
            const auto other = table_.find(o->second);
            if (other == table_.end()) continue;
            if (other->second.key.vb != b.key.vb || other->second.key.vbGen != b.key.vbGen || other->second.key.ib != b.key.ib ||
                other->second.key.ibGen != b.key.ibGen) {
                stale.push_back(o->second);
            }
        }
        for (const std::uint64_t k : stale) {
            if (const auto o = table_.find(k); o != table_.end()) {
                tableErase(o, true);
                ++ts_.lodErased;
            }
        }
    }
    TableEntry e;
    if (!entryFree_.empty()) {
        e.idx = entryFree_.back();
        entryFree_.pop_back();
    } else {
        e.idx = static_cast<std::uint32_t>(entryGen_.size());
        entryGen_.push_back(1);
    }
    e.entity = q.tag->entity;
    e.opDesc = q.tag->opDesc;
    e.first = q.first;
    e.primitives = q.primitives;
    e.slot = slotIndex;
    e.slotGen = slot->generation;
    e.slotVersion = slot->version;
    e.slotStamp = engine::scenetable::stamp(slotIndex);
    e.key = b.key;
    e.blas = b.id;
    e.instKey = in.key;
    e.rows = rows;
    e.flags = in.flags;
    e.data = in.data;
    e.material = in.material;
    e.classMask = cls;
    e.salt = static_cast<std::uint8_t>(tableMix(in.key, 0x5A17) >> 40);  // per instance: every entry over one instance is observed again in the same frame (its final material is the last draw's)
    e.matSig[ci] = RtMaterials::signature(q);
    e.comparedFrame = tableCompareFrame(frame) ? frame : 0;
    table_.emplace(ek, e);
    tableByInst_.emplace(in.key, ek);
    tableByOp_.emplace(opKey, ek);
    in.pinned = true;
    ++ts_.learned;
}

// once per frame (the RT scene's pass, before the registry ages): an entry whose scene-table slot was freed, reallocated or moved no longer pins its
// instance (the instance ages as before; a moved object's draws fall through to the full observation and make a new one)
void RtScene::tableMaintain(std::uint64_t frame) {
    if (!tableOn_) return;
    if (!tableMatPre_.empty() && frame > tableCheckFrame_) {
        // the previous check frame's materials: the instance's final material against its first pre-state (same content, or the old one died)
        for (const auto& [key, preMaterial] : tableMatPre_) {
            const rt::Registry::Instance* in = registry_.find(key);
            if (in == nullptr || in->material == preMaterial) continue;
            if (in->ambiguous) {  // F2c-4b: unlike draws disagree (the instance is no longer held by an entry): the difference is the explained one
                ++ts_.ambiguousSkipped;
                continue;
            }
            const RtMaterial* a = preMaterial != 0 ? materials_.get(preMaterial) : nullptr;
            const RtMaterial* c = in->material != 0 ? materials_.get(in->material) : nullptr;
            const bool same = a != nullptr && c != nullptr && a->albedo == c->albedo && a->opacity == c->opacity && a->sampler == c->sampler &&
                              a->uvSet == c->uvSet && a->alpha == c->alpha && a->masked == c->masked && a->colour == c->colour;
            if (a == nullptr || a->dead || same) {
                ++ts_.materialIds;
            } else {
                ++ts_.diffMaterial;
                ++ts_.differing;
                if (ts_.diffMaterial <= 4) {
                    spdlog::warn("rt: scene table: DIFFERING material of instance {}: {} '{}' -> {} '{}' over a check frame (albedo {}/{} opacity {}/{} sampler {}/{} uvSet 0x{:x}/0x{:x} alpha {}/{} masked {}/{} colour {:x}/{:x} dead {}/{})", key, preMaterial,
                                 a != nullptr ? a->name : std::string("gone"), in->material, c != nullptr ? c->name : std::string("none"),
                                 a ? static_cast<const void*>(a->albedo) : nullptr, c ? static_cast<const void*>(c->albedo) : nullptr, a ? static_cast<const void*>(a->opacity) : nullptr, c ? static_cast<const void*>(c->opacity) : nullptr,
                                 a ? a->sampler : 0u, c ? c->sampler : 0u, a ? a->uvSet : 0u, c ? c->uvSet : 0u, a ? a->alpha : 0u, c ? c->alpha : 0u, a ? a->masked : false, c ? c->masked : false,
                                 a ? a->colour : 0u, c ? c->colour : 0u, a ? a->dead : false, c ? c->dead : false);
                }
            }
        }
        tableMatPre_.clear();
    }
    if (tableCheckFrame_ != 0 && tableCheckFrame_ != tableExtraCounted_ && frame > tableCheckFrame_) {
        // the previous check frame: entries none of whose draws was observed on it (off-screen / not drawn now) stay
        for (const auto& [k, e] : table_) ts_.extra += e.comparedFrame != tableCheckFrame_ ? 1u : 0u;
        ++ts_.checkFrames;
        tableExtraCounted_ = tableCheckFrame_;
    }
    for (auto it = table_.begin(); it != table_.end();) {
        const TableEntry& e = it->second;
        if (engine::scenetable::stamp(e.slot) != e.slotStamp) {
            const auto victim = it++;
            tableErase(victim, true);
            ++ts_.slotDropped;
        } else {
            ++it;
        }
    }
}

void RtScene::logTable(double frames) {
    if (!tableOn_ && ts_.asked[0] + ts_.asked[1] + ts_.asked[2] + ts_.learned == 0) return;
    std::size_t pinned = 0, mainOnly = 0, shadowOnly = 0, both = 0;
    for (const rt::Registry::Instance& in : registry_.instances()) {
        pinned += in.pinned ? 1 : 0;
        const bool m = (in.views & 1) != 0, sh = (in.views & 2) != 0;
        (m && sh ? both : m ? mainOnly : shadowOnly) += 1;
    }
    const TableStats& t = ts_;
    const auto sum3 = [](const std::uint64_t (&a)[3]) { return a[0] + a[1] + a[2]; };
    const std::uint64_t asked = sum3(t.asked), covered = sum3(t.covered);
    spdlog::info("rt: scene table (5 s): entries {} (pinned instances {} of {}: views main-only {} / cascade-only {} / both {}), per frame: covered draws skipped {:.0f} of {:.0f} asked ({:.1f} %; "
                 "main solid {}/{}, z {}/{}, cascades {}/{}), full observations of the class {:.0f}; fall-throughs: no entry {}, class {}, moved {}, buffers / range {}, material inputs {}, relearn {}, check frame {}; "
                 "learned {} (refreshed {}), refused: no slot {} / rows {}; erased: LOD {} / slot {} / instance gone {}; compare: matched {} / missing {} / extra {:.0f} per check frame ({} check frames) / DIFFERING {} "
                 "(key {} rows {} flags {} data {} material {}; material ids changed {}); observe {:.3f} ms/frame, pre-filter {:.3f} ms/frame",
                 table_.size(), pinned, registry_.size(), mainOnly, shadowOnly, both, static_cast<double>(covered) / frames, static_cast<double>(asked) / frames,
                 asked != 0 ? 100.0 * static_cast<double>(covered) / static_cast<double>(asked) : 0.0, t.covered[0], t.asked[0], t.covered[1], t.asked[1], t.covered[2], t.asked[2],
                 static_cast<double>(sum3(t.observed)) / frames, t.fallNone, t.fallClass, t.fallMoved, t.fallIdent, t.fallMaterial, t.fallRelearn, t.fallCompare, t.learned, t.relearned,
                 t.refusedNoSlot, t.refusedRows, t.lodErased, t.slotDropped, t.instGone, t.matched, t.missing, static_cast<double>(t.extra) / static_cast<double>(std::max<std::uint64_t>(1, t.checkFrames)), t.checkFrames, t.differing, t.diffKey, t.diffRows, t.diffFlags,
                 t.diffData, t.diffMaterial, t.materialIds, iv_.observeMs / frames, t.coverMs / frames);
    // key / rows / flags / data differences are never expected; a material that differs from the frame's final one is a rare ordering case of several draws
    // over one instance (a few per million compared draws): only a rate above 0.5 % trips
    const std::uint64_t hard = t.diffKey + t.diffRows + t.diffFlags + t.diffData;
    const bool tripped = hard != 0 || t.diffMaterial > std::max<std::uint64_t>(8, (t.matched + t.diffMaterial) / 200);
    if (tripped && tableOn_ && !tableNoTrip_) {
        tableTripped_ = true;
        tableOn_ = false;
        tableClear();
        spdlog::error("rt: scene table: turned off: {} entries DIFFERING from the full observation on the check frames (rt.table_entries stays set; restart to retry)", t.differing);
    }
    if (bs_.calls != 0 || t.refusedAmbiguous != 0 || t.ambiguousDropped != 0) {
        spdlog::info("rt: scene table bulk (5 s): {} observeOwned calls, per frame {:.0f} records ({:.1f} entered, {:.1f} left): skipped without a lookup {:.0f}, long way {:.0f} (covered by the pre-filter {:.0f}, observed in full {:.0f}); "
                     "ambiguous instances (unlike draws, different materials): learns refused {}, entries dropped {}, material differences skipped on check frames {}",
                     bs_.calls, static_cast<double>(bs_.records) / frames, static_cast<double>(bs_.entered) / frames, static_cast<double>(bs_.left) / frames, static_cast<double>(bs_.skipped) / frames,
                     static_cast<double>(bs_.slow) / frames, static_cast<double>(bs_.covered) / frames, static_cast<double>(bs_.observed) / frames, t.refusedAmbiguous, t.ambiguousDropped, t.ambiguousSkipped);
    }
    bs_ = {};
    ts_ = {};
}

// a range that gets new instances all the time (kChurnLimit within kChurnWindow frames) is volatile for a while
void RtScene::noteNewInstance(Blas& b, std::uint64_t frame) {
    if (frame >= b.churnStart + kChurnWindow) {
        b.churnStart = frame;
        b.churnNew = 0;
    }
    if (++b.churnNew >= kChurnLimit && b.volatileUntil < frame) {
        if (b.volatileUntil == 0) ++iv_.volatileBlas;
        b.volatileUntil = frame + 4 * kChurnWindow;
    }
    if (b.churnNew >= kChurnLimit) b.volatileUntil = frame + 4 * kChurnWindow;
}

void RtScene::learnExcluded(const d3d9::ReplaceQuery& q, bool water) {
    // water by material (all of its meshes) and draw range; alpha-blended meshes by draw range only, and only until the main
    // view draws that range opaque (objects fading in are drawn blended for a while)
    if (water && q.tag != nullptr && q.tag->material != nullptr && waterMaterials_.insert(q.tag->material).second) {
        ++exclEpoch_;  // (F8-1: the scripts learned before it may hold draws of it)
        spdlog::info("rt: scene: water material {} '{}' left out of the RT scene", q.tag->material,
                     q.tag->materialName != nullptr ? q.tag->materialName : "?");
    }
    if (q.vertexBuffer == nullptr || q.indexBuffer == nullptr || q.vertexBuffer->ringCopied() || q.indexBuffer->ringCopied()) return;
    const rt::BlasKey key = keyOf(q);
    if (water) {
        if (!waterKeys_.insert(key).second) return;
        ++exclEpoch_;
        if (const auto it = blasByKey_.find(key); it != blasByKey_.end()) dropBlas(it->second->id, false);
        return;
    }
    // blended: excluded unless the main view also draws the range opaque (multi-pass materials: an opaque base pass plus
    // blended layers on the same geometry, the terrain's; objects fading in)
    const std::uint64_t frame = dev_.frameValue();
    if (exclBase_ == 0) exclBase_ = frame;
    if (blendedKeys_.insert_or_assign(key, frame).second && exclLogged_ < 300 && frame > exclBase_ + 1500) {
        ++exclLogged_;
        const auto bit = blasByKey_.find(key);
        spdlog::info("rt: scene: EXCL new blended range ({} {}, BLAS {}, frame {}): material '{}'", d3d9::scene::name(q.phase.pass), q.instanced ? "instanced" : "plain",
                     bit != blasByKey_.end() && bit->second != nullptr ? std::to_string(bit->second->id) + " opaque main " + std::to_string(frame - bit->second->opaqueMainFrame) + " frames ago" : std::string("none"),
                     frame, q.tag != nullptr && q.tag->material != nullptr ? engine::materials::resourceName(q.tag->material) : "?");
    }
    if (const auto it = blasByKey_.find(key); it != blasByKey_.end()) {
        const Blas* b = it->second;
        if (b != nullptr && b->opaqueMainFrame + kOpaqueRecent < frame) {
            if (exclLogged_ < 300) {
                ++exclLogged_;
                spdlog::info("rt: scene: EXCL drop BLAS #{} (blended in the main view {} {}, last opaque main {} frames ago): material '{}'", b->id,
                             d3d9::scene::name(q.phase.pass), q.instanced ? "instanced" : "plain", frame - b->opaqueMainFrame,
                             q.tag != nullptr && q.tag->material != nullptr ? engine::materials::resourceName(q.tag->material) : "?");
            }
            dropBlas(b->id, false);
        }
    }
}

std::uint32_t RtScene::materialOf(d3d9::Device& dev, const d3d9::ReplaceQuery& q, Blas& b, std::uint8_t& rank, bool& overlay, bool* noResolve) {
    // layers blended otherwise than alpha-over (additive caustics, multiplied detail) are overlays, never a base
    if (q.blending && !q.blended) return 0;
    rank = q.phase.view != View::Main ? 1 : q.phase.pass != Pass::Solid ? 2 : q.blending ? 3 : 4;
    const std::uint64_t frame = dev.frameValue();
    const std::uint64_t sig = RtMaterials::signature(q);
    if (b.memoFrame == frame && b.memoSig == sig && b.memoRank == rank && b.memoBlending == q.blending && b.memoId != 0) {
        overlay = b.memoOverlay;
        ++matPath_[0];
        return b.memoId;
    }
    for (Blas::MaterialSlot& m : b.materials) {
        if (m.sig != sig) continue;
        const RtMaterial* mat = materials_.get(m.id);
        if (mat != nullptr && !mat->dead && frame < m.resolved + kMaterialRefresh) {
            m.used = frame;
            m.rank = std::max(m.rank, rank);
            // a range whose untextured material the main view draws as a blended layer: an overlay (the cascades and the
            // z pre-pass may have shown it first, unblended)
            if (q.blending && (mat->uvSet & shader::abi::kRtUvNoTexture) != 0) m.overlay = true;
            overlay = m.overlay;
            b.memoFrame = frame;
            b.memoSig = sig;
            b.memoRank = rank;
            b.memoBlending = q.blending;
            b.memoId = m.id;
            b.memoOverlay = m.overlay;
            ++matPath_[1];
            return m.id;
        }
        // a texture died or the refresh is due (animated uv maps): resolved again
        ++matPath_[mat == nullptr ? 4 : mat->dead ? 5 : 2];
        if (noResolve != nullptr) {
            *noResolve = true;
            return 0;
        }
        const std::uint32_t id = materials_.resolve(dev, q);
        if (id == 0) return 0;
        materials_.release(m.id);
        b.memoId = 0;  // the memoized id was just released
        m.id = id;
        m.resolved = m.used = frame;
        m.rank = std::max(m.rank, rank);
        overlay = m.overlay;
        return id;
    }
    ++matPath_[3];
    if (noResolve != nullptr) {
        *noResolve = true;
        return 0;
    }
    const std::uint32_t id = materials_.resolve(dev, q);
    if (id == 0) return 0;
    if (b.materials.size() >= kMaterialSlots) {
        const auto lru = std::min_element(b.materials.begin(), b.materials.end(), [](const auto& x, const auto& y) { return x.used < y.used; });
        if (b.memoId == lru->id) b.memoId = 0;
        materials_.release(lru->id);
        b.materials.erase(lru);
    }
    // alpha-blended with a texture as the opacity: caustics / decals over a floor (the cascades draw them unblended); a
    // blended layer that is no terrain layer (those: a diffuse texture, vertex-colour opacity): a wet specular layer with a
    // reflection map, an object fading in, an untextured strip
    engine::materials::ShaderInfo info;
    const bool known = engine::materials::active(info, q.tag != nullptr ? q.tag->material : nullptr);
    overlay = known && info.blendMode == 2 && info.opacity.source == engine::materials::Source::Sampler;
    if (q.blending && !(known && info.diffuse.source == engine::materials::Source::Sampler && info.opacity.source == engine::materials::Source::VertexColor)) {
        overlay = true;
    }
    b.materials.push_back({sig, id, frame, frame, rank, overlay});
    return id;
}

bool RtScene::layerMaterial(d3d9::Device& dev, const d3d9::ReplaceQuery& q, Blas& b, const d3d9::OwnedWindows* rowsFrom, std::vector<std::uint64_t>* keys, bool apply) {
    std::uint8_t rank = 0;
    bool overlay = false;
    // the draw's instances (a plain draw's rows c33..c35; a batch's c[32 + 4 i + 1 ..], the instance stream is 0, 1, 2, ...); read first: the fast path (rows from the
    // owned record's window images) gives up before anything changed when one is not in its windows
    const std::uint32_t count = q.instanced ? std::min(q.instances, kMaxBatch) : 1u;
    rt::Rows rowsOf[kMaxBatch];
    std::uint32_t n = 0;
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint32_t reg = kInstanceDataBase + (q.instanced ? 4 * i : 0) + 1;
        if (reg + 2 >= kInstanceDataEnd) break;
        rt::Rows& rows = rowsOf[n++];
        if (rowsFrom != nullptr) {
            const float* src = windowRows(*rowsFrom, reg);  // (the three rows reg .. reg + 2 of one window image)
            if (src == nullptr) {
                ++layerWhy_[0];
                return false;
            }
            std::memcpy(rows.data(), src, sizeof(float) * 12);
        } else {
            for (std::uint32_t r = 0; r < 3; ++r) std::memcpy(&rows[r * 4], dev.vsConstant(reg + r), sizeof(float) * 4);
        }
        if (keys != nullptr && rt::finite(rows)) keys->push_back(rt::instanceKey(b.id, rows));
    }
    if (!apply) return true;
    // a hardware batch fading in (blended, ExecuteRenderInstances: no material in the tag) takes its sub-mesh's material as the
    // opaque batches do (learnEngineMaterials), not the bytecode heuristic (rt-reflections.md 3.3.2)
    d3d9::draws::Tag batchTag;
    d3d9::ReplaceQuery qb = q;
    const void* batch = batchHeuristic_ ? nullptr : batchMaterial(q);
    if (batch != nullptr) {
        batchTag = *q.tag;
        batchTag.material = batch;
        qb.tag = &batchTag;
    }
    bool wouldResolve = false;
    const std::uint32_t id = materialOf(dev, qb, b, rank, overlay, rowsFrom != nullptr ? &wouldResolve : nullptr);
    if (wouldResolve) {
        ++layerWhy_[1];
        return false;
    }
    if (batch != nullptr) ++iv_.batchMaterials;
    // an untextured blended layer (a wet-sand specular layer with a cube as the diffuse, seen unblended in the
    // cascades / z pre-pass): the range's untextured materials are overlays on another surface (a textured
    // object fading in is drawn blended too: not this)
    if (const RtMaterial* layer = id != 0 ? materials_.get(id) : nullptr; layer != nullptr && (layer->uvSet & abi::kRtUvNoTexture) != 0) {
        for (Blas::MaterialSlot& m : b.materials) {
            const RtMaterial* mat = materials_.get(m.id);
            if (mat != nullptr && (mat->uvSet & abi::kRtUvNoTexture) != 0) m.overlay = true;
        }
    }
    for (std::uint32_t i = 0; id != 0 && i < n; ++i) {
        const rt::Rows& rows = rowsOf[i];
        if (!rt::finite(rows)) continue;
        if (rt::Registry::Instance* in = registry_.find(rt::instanceKey(b.id, rows))) applyMaterial(*in, id, rank, overlay, dev.frameValue());
    }
    return true;
}

void RtScene::learnLayer(d3d9::Device& dev, const d3d9::ReplaceQuery& q, const rt::BlasKey& key) {
    const std::uint64_t frame = dev.frameValue();
    Layer& l = layers_[key];
    if (l.seen == frame) return;  // the frame's first layer is the base
    l.seen = frame;
    const std::uint64_t sig = RtMaterials::signature(q);
    const RtMaterial* current = l.material != 0 ? materials_.get(l.material) : nullptr;
    if (current != nullptr && !current->dead && sig == l.sig && frame < l.resolved + kMaterialRefresh) return;
    // only terrain-like layers (a diffuse texture, vertex-colour opacity) are a base; overlays (caustics, specular layers,
    // decals) are not
    engine::materials::ShaderInfo info;
    if (!engine::materials::active(info, q.tag != nullptr ? q.tag->material : nullptr) || info.diffuse.source != engine::materials::Source::Sampler ||
        info.opacity.source != engine::materials::Source::VertexColor) {
        return;
    }
    const std::uint32_t id = materials_.resolve(dev, q);
    if (id == 0) return;
    const RtMaterial* m = materials_.get(id);
    if (m == nullptr || (m->uvSet & abi::kRtUvNoTexture) != 0) {
        materials_.release(id);
        return;
    }
    if (l.material != 0) materials_.release(l.material);
    l.material = id;
    l.sig = sig;
    l.resolved = frame;
}

void RtScene::applyMaterial(rt::Registry::Instance& in, std::uint32_t id, std::uint8_t rank, bool overlay, std::uint64_t frame) {
    if (rank < in.materialRank) return;                          // a better view gave it
    if (overlay && in.material != 0) return;                     // an overlay only while nothing else is known
    // F2c-4b: a second opaque draw of the frame that resolves another material: the winner is the last observed draw, which depends on which draws are observed
    if (rank == 4 && in.sightFrame == frame && in.sightRank == 4 && in.material != 0 && id != 0 && in.material != id) in.ambiguous = true;
    // blended layers: the first draw of the frame at this rank counts (the base); opaque passes over the same surface: the
    // last one (it covers the earlier ones in the depth buffer)
    if (rank != 4 && in.sightFrame == frame && in.sightRank == rank) return;
    in.sightFrame = frame;
    in.sightRank = rank;
    in.material = id;
    in.materialRank = rank;
}

RtScene::MaterialFields RtScene::materialFields(const RtMaterial* m, const d3d9::Texture** packTex) const {
    MaterialFields f;
    if (packTex != nullptr) *packTex = nullptr;
    const auto slotOf = [](d3d9::Texture* t) -> std::uint32_t {
        return t != nullptr && !t->isNull() && t->layout() == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL ? t->bindlessSlot() : 0u;
    };
    if (m == nullptr) {
        f.uvSet = abi::kRtUvNoTexture | abi::kRtUvHeuristic | (3u << abi::kRtUvOpacityShift);
        f.uvMap[0][0] = 1.0f;
        f.uvMap[1][1] = 1.0f;
        const std::uint32_t grey = 0xFF808080u;
        std::memcpy(&f.uvMap[0][3], &grey, 4);
        return f;
    }
    f.albedoTex = slotOf(m->albedo);
    f.opacityTex = (m->uvSet & abi::kRtUvOpacityTexture) != 0 ? slotOf(m->opacity) : f.albedoTex;
    f.albedoSampler = m->sampler;
    f.uvSet = m->uvSet | (f.albedoTex == 0 ? abi::kRtUvNoTexture : 0u);
    // the textures' sizes as log2(area) x 8 (the shaders' texture LOD: a size query of a lane-varying index is wrong on Vulkan, rt-reflections.md 3.3.1)
    const auto area8 = [](const d3d9::Texture* t) -> std::uint32_t {
        if (t == nullptr || t->isNull()) return 0u;
        const double a = static_cast<double>(std::max(t->desc().width, 1u)) * static_cast<double>(std::max(t->desc().height, 1u));
        return std::clamp(static_cast<std::uint32_t>(std::lround(std::log2(a) * 8.0)), 1u, 255u);
    };
    if (f.albedoTex != 0) f.uvSet |= area8(m->albedo) << abi::kRtUvAlbedoAreaShift;
    if (f.opacityTex != 0) f.uvSet |= area8((m->uvSet & abi::kRtUvOpacityTexture) != 0 ? m->opacity : m->albedo) << abi::kRtUvOpacityAreaShift;
    for (int row = 0; row < 2; ++row) {
        for (int c = 0; c < 3; ++c) f.uvMap[row][c] = m->uvMap[row][c];
    }
    std::memcpy(&f.uvMap[0][3], &m->colour, 4);
    std::memcpy(&f.uvMap[1][3], &f.opacityTex, 4);
    if (pack_ != nullptr && !m->name.empty()) {
        // (the map must be uploaded: the raster draws and the pack's prepare() do that; until then the entry is not used)
        const auto hit = pack_->lookup(m->name);
        if (packTex != nullptr) *packTex = hit.texture;
        if (hit.word != 0 && (hit.texture == nullptr || hit.texture->layout() == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)) {
            f.packWord = hit.word;
            // the map's mip offset against the albedo (the hit shading's lod: log2 of the width ratio, as the raster's derivatives give it)
            if (hit.texture != nullptr && !hit.texture->isNull() && f.albedoTex != 0 && m->albedo != nullptr && !m->albedo->isNull()) {
                const double d = std::log2(static_cast<double>(std::max(m->albedo->desc().width, 1u)) / static_cast<double>(std::max(hit.texture->desc().width, 1u)));
                f.packLod = static_cast<std::uint32_t>(std::clamp(128l + std::lround(d * 8.0), 1l, 255l));
            }
        }
        else if (hit.word == 0) f.packWord = pack_->deriveWord(m->spec);  // no entry: the roughness the engine's specular data implies (materials.derive_from_specular)
    }
    return f;
}

void RtScene::refreshSegments(Blas& b) {
    b.segments.clear();
    const rt::BlasKey& k = b.key;
    const std::uint64_t end = static_cast<std::uint64_t>(k.first) + 3ull * k.primitives;
    const auto range = blasByBuffer_.equal_range(k.vb);
    for (auto it = range.first; it != range.second; ++it) {
        if (it->second == b.id) continue;
        const Blas* sub = findBlas(it->second);
        if (sub == nullptr) continue;
        const rt::BlasKey& s = sub->key;
        if (s.strip != 0 || s.vb != k.vb || s.ib != k.ib || s.vbGen != k.vbGen || s.ibGen != k.ibGen || s.vertexOffset != k.vertexOffset || s.stride != k.stride ||
            s.baseVertex != k.baseVertex || s.index32 != k.index32 || s.first < k.first || (s.first - k.first) % 3 != 0 ||
            static_cast<std::uint64_t>(s.first) + 3ull * s.primitives > end) {
            continue;
        }
        if (std::none_of(sub->materials.begin(), sub->materials.end(), [](const auto& m) { return m.rank >= 3 && !m.overlay; })) continue;
        b.segments.push_back({(s.first - k.first) / 3, s.primitives, sub->id});
    }
    for (const auto& [s, l] : layers_) {
        if (l.material == 0 || s.strip != 0 || s.vb != k.vb || s.ib != k.ib || s.vbGen != k.vbGen || s.ibGen != k.ibGen || s.vertexOffset != k.vertexOffset ||
            s.stride != k.stride || s.baseVertex != k.baseVertex || s.index32 != k.index32 || s.first < k.first || (s.first - k.first) % 3 != 0 ||
            static_cast<std::uint64_t>(s.first) + 3ull * s.primitives > end) {
            continue;
        }
        b.segments.push_back({(s.first - k.first) / 3, s.primitives, 0, l.material});
    }
    // the engine's sub-meshes of the merged range (depth-only draws): where the main view showed no sub-range
    const std::size_t mainSegments = b.segments.size();
    for (const Blas::Segment& e : b.engineSegments) {
        const RtMaterial* m = materials_.get(e.material);
        if (m == nullptr || m->dead) {
            b.engineDead = true;
            continue;
        }
        b.segments.push_back(e);
    }
    iv_.engineSegments += b.segments.size() - mainSegments;
    // (the main view's first where both cover a range: stable sort, the main view's were pushed first)
    std::stable_sort(b.segments.begin(), b.segments.end(), [](const auto& x, const auto& y) { return x.firstPrimitive < y.firstPrimitive; });
    // overlapping sub-ranges: the first one
    std::uint32_t covered = 0;
    std::erase_if(b.segments, [&](const Blas::Segment& seg) {
        if (seg.firstPrimitive < covered) return true;
        covered = seg.firstPrimitive + seg.primitiveCount;
        return false;
    });
}

const RtMaterial* RtScene::bestMaterial(const Blas& b) const {
    const std::uint32_t id = bestMaterialId(b);
    return id != 0 ? materials_.get(id) : nullptr;
}

std::uint32_t RtScene::bestMaterialId(const Blas& b) const {
    const Blas::MaterialSlot* best = nullptr;
    for (const Blas::MaterialSlot& m : b.materials) {
        if (m.overlay && b.materials.size() > 1) continue;
        if (best == nullptr || m.rank > best->rank || (m.rank == best->rank && m.used > best->used)) best = &m;
    }
    return best != nullptr ? best->id : 0u;
}

void RtScene::textureReleased(const d3d9::Texture* texture) {
    if (active_) materials_.textureReleased(texture);
}

void RtScene::bufferChanged(std::uint64_t bufferId) {
    if (!active_) return;
    std::erase_if(waterKeys_, [&](const rt::BlasKey& k) { return k.vb == bufferId || k.ib == bufferId; });
    std::erase_if(blendedKeys_, [&](const auto& e) { return e.first.vb == bufferId || e.first.ib == bufferId; });
    std::erase_if(layers_, [&](auto& e) {
        if (e.first.vb != bufferId && e.first.ib != bufferId) return false;
        if (e.second.material != 0) materials_.release(e.second.material);
        return true;
    });
    const auto range = blasByBuffer_.equal_range(bufferId);
    if (range.first == range.second) return;
    std::vector<std::uint64_t> ids;
    for (auto it = range.first; it != range.second; ++it) ids.push_back(it->second);
    for (std::uint64_t id : ids) dropBlas(id, false);
}

RtScene::Blas* RtScene::findBlas(std::uint64_t id) {
    const auto it = blas_.find(id);
    return it != blas_.end() ? &it->second : nullptr;
}

void RtScene::dropBlas(std::uint64_t id, bool countEvicted) {
    Blas* b = findBlas(id);
    if (b == nullptr) return;
    ++sceneEvents_;
    registry_.removeBlas(id);
    for (const Blas::MaterialSlot& m : b->materials) materials_.release(m.id);
    b->materials.clear();
    b->memoId = 0;
    for (const Blas::Segment& e : b->engineSegments) materials_.release(e.material);
    b->engineSegments.clear();
    blasByKey_.erase(b->key);
    for (std::uint64_t buf : {b->key.vb, b->key.ib}) {
        const auto range = blasByBuffer_.equal_range(buf);
        for (auto it = range.first; it != range.second;) {
            it = it->second == id ? blasByBuffer_.erase(it) : std::next(it);
        }
    }
    // (the RHI objects are destroyed with the frame being recorded: the GPU may still use them)
    if (b->as != nullptr) {
        blasBytes_ -= std::min(blasBytes_, b->as->storageBytes());
        b->as.reset();
    }
    dropProxy(*b);
    if (b->released && released_ > 0) --released_;
    if (b->listIndices != nullptr) {
        blasBytes_ -= std::min(blasBytes_, b->listIndices->desc().size);
        b->listIndices.reset();
    }
    if (b->gpuRow != rtbuild::kNone) gpu_.blasSlots.release(b->gpuRow, dev_.frameValue());  // (frame-ownership.md 14.43)
    if (countEvicted) ++iv_.evicted;
    blas_.erase(id);
}

// ---- GPU resources --------------------------------------------------------------------------------------------------------

bool RtScene::ensureResources() {
    if (tlas_[0].as != nullptr) return true;
    rhi::Device* rd = dev_.rhi();
    bool ok = rd != nullptr && rd->caps().rayQuery;
    const std::uint32_t cap = limits_.maxInstances;
    // the TLAS of each frame slot, sized for the cap (the HLSL ray queries reach it through the bindless acceleration structure array; its slot is the
    // RHI object's, allocated from the renderer's set)
    std::uint64_t tlasBytes = 0;
    for (Tlas& t : tlas_) {
        if (!ok) break;
        rhi::TlasDesc td;
        td.maxInstances = cap;
        td.preferFastBuild = true;  // rebuilt every frame
        td.name = "rt scene tlas";
        t.as = rd->createTlas(td);
        ok = t.as != nullptr;
        t.capacity = cap;
        t.slot = ok ? t.as->tlasSlot() : 0;
        tlasBytes = ok ? t.as->storageBytes() : 0;
    }
    // compaction-size queries of each slot's builds
    if (ok) {
        compactQuery_ = rd->createSizeQuery(kQueriesPerSlot * rhi::kFramesInFlight);
        ok = compactQuery_ != nullptr;
    }
    for (auto& c : compactions_) c.clear();
    if (!ok) {
        spdlog::error("rt: scene: GPU resources failed, the RT scene stays off this session");
        failed_ = true;
        destroyResources();
        return false;
    }
    spdlog::info("rt: scene: TLAS {} instances = {:.1f} MiB x {}, BLAS build scratch from the RHI's shared pool (grows on demand)", cap,
                 static_cast<double>(tlasBytes) / 1048576.0, rhi::kFramesInFlight);
    return true;
}

// (the RHI objects are destroyed with the frame being recorded: the GPU may still use them; a TLAS gives its slot back)
void RtScene::destroyResources() {
    gpuRelease();
    for (Tlas& t : tlas_) t = {};
    compactQuery_.reset();
    for (auto& c : compactions_) c.clear();
    box_ = {};
}

void RtScene::barrier(rhi::CommandList& cl, VkPipelineStageFlags2 srcStage, VkAccessFlags2 srcAccess, VkPipelineStageFlags2 dstStage,
                      VkAccessFlags2 dstAccess) {
    cl.memoryBarrier(srcStage, srcAccess, dstStage, dstAccess);
}

// ---- builds ---------------------------------------------------------------------------------------------------------------

bool RtScene::prepareInputs(Blas& b) {
    const auto fail = [&](Reason r, const std::string& what) {
        if (reasonsLogged_.insert(r).second) spdlog::warn("rt: scene: BLAS skipped (first of its kind): {}", what);
        return false;
    };
    const rt::BlasKey& k = b.key;
    const std::uint32_t isize = k.index32 != 0 ? 4u : 2u;
    const std::uint32_t count = k.strip != 0 ? k.primitives + 2 : k.primitives * 3;
    std::vector<std::uint8_t> idx(static_cast<std::size_t>(count) * isize);
    if (!b.ib->readCpu(k.first * isize, count * isize, idx.data())) {
        return fail(kReasonIndexRange, std::format("index range {} + {} outside the index buffer ({} bytes)", k.first, count, b.ib->size()));
    }
    const auto at = [&](std::uint32_t i) {
        if (isize == 4) {
            std::uint32_t v;
            std::memcpy(&v, idx.data() + static_cast<std::size_t>(i) * 4, 4);
            return v;
        }
        std::uint16_t v;
        std::memcpy(&v, idx.data() + static_cast<std::size_t>(i) * 2, 2);
        return static_cast<std::uint32_t>(v);
    };
    std::uint32_t lo = UINT32_MAX, hi = 0;
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint32_t v = at(i);
        lo = std::min(lo, v);
        hi = std::max(hi, v);
    }
    b.triangles = k.primitives;
    if (k.strip != 0) {
        // the strip as a list: triangle t = (i[t], i[t+1], i[t+2]), every second one with its winding swapped (culling is off
        // for every instance, the winding only orients the geometric normal); degenerate triangles (strip restarts) dropped
        std::vector<std::uint32_t> list;
        list.reserve(static_cast<std::size_t>(k.primitives) * 3);
        for (std::uint32_t t = 0; t < k.primitives; ++t) {
            const std::uint32_t a = at(t), c1 = at(t + 1), c2 = at(t + 2);
            if (a == c1 || c1 == c2 || a == c2) continue;
            list.push_back(a);
            list.push_back((t & 1u) != 0 ? c2 : c1);
            list.push_back((t & 1u) != 0 ? c1 : c2);
        }
        if (list.empty()) return fail(kReasonIndexRange, "a strip of degenerate triangles only");
        b.triangles = static_cast<std::uint32_t>(list.size() / 3);
        const std::size_t bytes = (list.size() * isize + 3) & ~static_cast<std::size_t>(3);  // whole words (the shaders' loads)
        b.listData.assign(bytes, 0);
        for (std::size_t i = 0; i < list.size(); ++i) {
            if (isize == 4) {
                std::memcpy(b.listData.data() + i * 4, &list[i], 4);
            } else {
                const std::uint16_t v = static_cast<std::uint16_t>(list[i]);
                std::memcpy(b.listData.data() + i * 2, &v, 2);
            }
        }
    }
    if (k.baseVertex < 0) {
        // vertex 0 of the BLAS input (stream offset + base vertex) would lie before the buffer
        return fail(kReasonBaseVertex, std::format("negative base vertex {} (min index {})", k.baseVertex, lo));
    }
    const std::uint64_t first = k.vertexOffset + (static_cast<std::uint64_t>(k.baseVertex) + lo) * k.stride;
    const std::uint64_t bytes = static_cast<std::uint64_t>(hi - lo) * k.stride + 12;
    if (first + bytes > b.vb->size()) {
        return fail(kReasonVertexRange, std::format("vertices {}..{} (base {}, stride {}) beyond the vertex buffer ({} bytes)", lo, hi,
                                                    k.baseVertex, k.stride, b.vb->size()));
    }
    std::vector<std::uint8_t> verts(static_cast<std::size_t>(bytes));
    if (!b.vb->readCpu(static_cast<std::uint32_t>(first), static_cast<std::uint32_t>(bytes), verts.data())) {
        return fail(kReasonReadFailed, "vertex read failed");
    }
    rt::Aabb box;
    for (std::uint64_t off = 0; off + 12 <= bytes; off += k.stride) {
        float p[3];
        std::memcpy(p, verts.data() + off, 12);
        if (std::isfinite(p[0]) && std::isfinite(p[1]) && std::isfinite(p[2])) box.add(p);
    }
    b.bounds = box;
    b.maxVertex = hi;
    return true;
}

// RVK_NO_COMPACT (environment): no BLAS compaction (diagnostics)
static bool noCompaction() {
    static const bool v = GetEnvironmentVariableA("RVK_NO_COMPACT", nullptr, 0) != 0;
    return v;
}

void RtScene::processCompactions(rhi::CommandList& cl, std::uint32_t slot) {
    auto& list = compactions_[slot];
    if (list.empty()) return;
    rhi::Device* rd = dev_.rhi();
    std::vector<std::uint64_t> sizes(list.size(), 0);
    // (an entry that is not available reads 0: the slot's earlier submission completed, so none should be missing)
    compactQuery_->read(slot * kQueriesPerSlot, static_cast<std::uint32_t>(list.size()), sizes.data());
    for (std::size_t i = 0; i < list.size(); ++i) {
        const Compaction& c = list[i];
        if (sizes[i] == 0) continue;
        Blas* b = findBlas(c.blas);
        if (b == nullptr || b->serial != c.serial || b->state != BlasState::Built || b->compacted || b->as == nullptr) continue;
        b->compacted = true;
        const std::uint64_t size = sizes[i];
        if (static_cast<double>(size) > 0.9 * static_cast<double>(b->as->storageBytes())) continue;
        std::unique_ptr<rhi::AccelerationStructure> dst = rd->createBlasStorage(size, "rt scene blas (compacted)");
        if (dst == nullptr) continue;
        cl.compactBlas(*dst, *b->as);
        // the old structure goes with the frame being recorded (the copy reads it)
        const std::uint64_t oldBytes = b->as->storageBytes();
        iv_.compactSaved += oldBytes - dst->storageBytes();
        blasBytes_ = blasBytes_ - std::min(blasBytes_, oldBytes) + dst->storageBytes();
        b->as = std::move(dst);
        ++iv_.compacted;
    }
    list.clear();
}

void RtScene::buildPending(rhi::CommandList& cl, std::uint32_t slot) {
    if (pending_.empty()) return;
    rhi::Device* rd = dev_.rhi();
    rt::BuildBudget budget(limits_.buildsPerFrame, limits_.trianglesPerFrame);
    const std::size_t maxBuilds = std::min<std::size_t>(limits_.buildsPerFrame, kQueriesPerSlot);
    // (the builds hold spans into `geoms`: no reallocation)
    std::vector<rhi::TriangleGeometry> geoms;
    std::vector<rhi::BlasBuild> builds;
    geoms.reserve(maxBuilds);
    builds.reserve(maxBuilds);
    std::vector<std::uint64_t> built;
    bool copied = false;  // strip conversions copied into their index buffers: visible to the builds (and the shaders) first
    // WS26 (frame-ownership.md 16.15): a CPU time budget for the input preparation of one frame's builds (the index / vertex reads into zeroed
    // temporaries, ~1 - 2 ms per BLAS: 48 BLAS of a bulk delivery took 50 - 85 ms on the render thread); the rest waits for the next frames.
    // RVK_RT_BUILD_MS=<ms> (default 6, 0 = off = the former per-frame count / triangle budget only)
    static const double timeBudgetMs = [] {
        char b[32];
        return GetEnvironmentVariableA("RVK_RT_BUILD_MS", b, sizeof b) ? std::atof(b) : 6.0;
    }();
    const auto loopStart = std::chrono::steady_clock::now();
    while (!pending_.empty() && built.size() < maxBuilds) {
        Blas* b = findBlas(pending_.front());
        if (b == nullptr || b->state != BlasState::Pending) {
            pending_.pop_front();
            continue;
        }
        if (timeBudgetMs > 0.0 && !built.empty() && msSince(loopStart) > timeBudgetMs) break;
        if (!budget.take(b->key.primitives)) break;
        pending_.pop_front();
        const auto c0 = std::chrono::steady_clock::now();
        const rt::BlasKey& k = b->key;
        const auto failBuild = [&] {
            b->state = BlasState::Failed;
            b->rebuild = false;
            if (b->released && released_ > 0) --released_;
            b->released = false;
            ++iv_.failed;
            registry_.removeBlas(b->id);
        };
        if (!prepareInputs(*b)) {
            failBuild();
            continue;
        }
        const std::uint32_t isize = k.index32 != 0 ? 4u : 2u;
        if (k.strip != 0) {
            // the converted list into a device buffer of its own (through the frame's ring)
            const std::uint64_t bytes = b->listData.size();
            const rhi::RingAlloc up = dev_.ring(bytes, 16);
            if (up.ptr != nullptr) {
                b->listIndices = rd->createBuffer({bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, rhi::Memory::Device,
                                                   "rt scene strip indices"});
            }
            if (up.ptr == nullptr || b->listIndices == nullptr) {
                failBuild();
                continue;
            }
            std::memcpy(up.ptr, b->listData.data(), bytes);
            cl.copyBuffer(*b->listIndices, 0, dev_.game().ringBuffer(up), up.offset, bytes);
            b->listData.clear();
            b->listData.shrink_to_fit();
            blasBytes_ += bytes;
            copied = true;
        }
        rhi::TriangleGeometry g;
        g.vertexAddress = b->vbAddress.plus(static_cast<std::int64_t>(k.vertexOffset) + static_cast<std::int64_t>(k.baseVertex) * k.stride).va;
        g.vertexStride = k.stride;
        g.vertexCount = b->maxVertex + 1;
        g.indexType = k.index32 != 0 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
        g.indexAddress = k.strip != 0 ? b->listIndices->gpuAddress() : b->ibAddress.plus(static_cast<std::int64_t>(k.first) * isize).va;
        g.indexCount = b->triangles * 3;
        g.opaque = true;  // alpha-tested instances: FORCE_NO_OPAQUE on the instance
        rhi::BlasDesc desc;
        desc.geometries = std::span<const rhi::TriangleGeometry>(&g, 1);
        desc.allowCompaction = !noCompaction();  // (not allowUpdate: a BLAS that is both did not compact into a traceable structure on the AMD driver, hlsl-rhi.md 6c)
        desc.name = "rt scene blas";
        std::unique_ptr<rhi::AccelerationStructure> as = rd->createBlas(desc);
        if (as == nullptr) {
            if (reasonsLogged_.insert(kReasonAsCreate).second) spdlog::warn("rt: scene: a BLAS of {} triangles could not be created", b->triangles);
            failBuild();
            continue;
        }
        b->as = std::move(as);
        if (b->released) {
            b->released = false;
            if (released_ > 0) --released_;
        }
        b->rebuild = false;
        geoms.push_back(g);
        builds.push_back({b->as.get(), std::span<const rhi::TriangleGeometry>(&geoms.back(), 1), false});
        b->state = BlasState::Built;
        ++sceneEvents_;
        ++b->serial;
        blasBytes_ += b->as->storageBytes();
        built.push_back(b->id);
        ++iv_.built;
        iv_.builtTriangles += b->triangles;
        iv_.buildCpuMs += msSince(c0);
    }
    if (builds.empty()) return;
    if (copied) {
        cl.memoryBarrier(VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                         VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                         VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
    }
    cl.buildBlases(builds);
    // the builds -> their compacted-size queries (and the TLAS build after them)
    std::vector<rhi::AccelerationStructure*> handles;
    auto& list = compactions_[slot];
    list.clear();
    for (std::uint64_t id : built) {
        const Blas* b = findBlas(id);
        if (b == nullptr) continue;
        list.push_back({id, b->serial, static_cast<std::uint32_t>(handles.size())});
        handles.push_back(b->as.get());
    }
    if (handles.empty() || noCompaction()) {
        list.clear();
        return;
    }
    cl.queryCompactedSizes(*compactQuery_, slot * kQueriesPerSlot, handles);
}

void RtScene::evictOverBudget() {
    const std::uint64_t frame = dev_.frameValue();
    const double now = dev_.secondsSinceCreate();
    // without instances for long: dropped even under the budget
    // (the LRU list is only gathered when the memory is over the budget: the walk ran every frame, frame-ownership.md 14.30)
    const bool over = blasBytes_ > limits_.memoryBudget;
    // WS37: the stale walk (every BLAS of the map, a cache miss each) every 8th frame: the limits are 3600 frames / 60 s, a drop 7 frames later changes nothing
    if (!over && (frame & 7u) != 0 && (ws37Off() & 1u) == 0) return;
    staleScratch_.clear();
    std::vector<std::pair<std::uint64_t, std::uint64_t>> lru;  // last used frame, id: unused built BLASes
    for (const auto& [id, b] : blas_) {
        if (b.refs != 0) continue;
        if (frame > b.lastUsedFrame + limits_.blasUnusedFrames && now > b.lastUsedTime + limits_.blasUnusedSeconds) {
            staleScratch_.push_back(id);
        } else if (over && b.state == BlasState::Built) {
            lru.emplace_back(b.lastUsedFrame, id);
        }
    }
    for (std::uint64_t id : staleScratch_) dropBlas(id, true);
    // over the budget: the least recently used unused ones until 85 % of it
    if (blasBytes_ <= limits_.memoryBudget) return;  // (stale drops only free memory: not over before = not over now)
    std::sort(lru.begin(), lru.end());
    const std::uint64_t target = limits_.memoryBudget / 100 * 85;
    for (const auto& [last, id] : lru) {
        if (blasBytes_ <= target) break;
        dropBlas(id, true);
    }
    if (blasBytes_ > limits_.memoryBudget && reasonsLogged_.insert(0x100).second) {
        spdlog::warn("rt: scene: BLAS memory {:.0f} MiB over the budget of {} MiB with every BLAS in use",
                     static_cast<double>(blasBytes_) / 1048576.0, limits_.memoryBudget >> 20);
    }
}

// ---- characters (M10 P3) -------------------------------------------------------------------------------------------------------

// the capture variant of a vertex shader (d3d9::VariantSlot::Capture): after its clip position, the world position (the
// main view's inverse view-projection; the skinned draws use its camera) and the TEXCOORD0 input go to the push constant
// prevVs's buffer (16-byte header: slots) at the vertex's index-buffer value (gl_VertexIndex - the draw's vertexOffset,
// DrawBlock pad1)
// ---- level of detail (docs/research/rt-lod.md) -----------------------------------------------------------------------------

void RtScene::setLod(float rangeMetres, int bias, float farRangeMetres, float scale) {
    const int b = std::clamp(bias, 0, 3);
    const bool wasOn = lodActive();
    if (b != lodBias_) {
        // another level: every proxy is made again
        for (auto& [id, blas] : blas_) dropProxy(blas);
        proxyJobs_.clear();
    }
    lodBias_ = b;
    lodBaseRange_ = std::max(0.0f, rangeMetres) * 100.0f;
    lodBaseFar_ = std::max(0.0f, farRangeMetres) * 100.0f;
    lodScale_ = std::max(0.0f, scale);
    applyLodEffective();
    if (wasOn != lodActive() || lodActive()) {
        spdlog::info("rt: scene: lod {} (proxy beyond {:.0f} m, bias {}, box beyond {:.0f} m; base {:.0f} / {:.0f} m x scale {:.2f}, budget scale {:.2f})",
                     lodActive() ? "on" : "off", lodRangeUnits_ / 100.0f, b, lodFarUnits_ / 100.0f, rangeMetres, farRangeMetres, scale, budgetScale_);
    }
}

void RtScene::setMemoryBudget(std::uint32_t megabytes) {
    budgetBytes_ = static_cast<std::uint64_t>(megabytes) << 20;
    budgetScale_ = 1.0f;
    limits_.memoryBudget = budgetBytes_ != 0 ? std::min<std::uint64_t>(budgetBytes_, 512ull << 20) : (512ull << 20);
    applyLodEffective();
    spdlog::info("rt: scene: memory limit {}", megabytes != 0 ? std::format("{} MB", megabytes) : std::string("none"));
}

// the effective ranges: base x scale x the budget's scale; scale 0 = off unless a memory limit asks for the ladder (base ranges then)
void RtScene::applyLodEffective() {
    const float s = (lodScale_ > 0.0f ? lodScale_ : (budgetBytes_ != 0 ? 1.0f : 0.0f)) * budgetScale_;
    lodRangeUnits_ = lodBias_ > 0 && s > 0.0f ? lodBaseRange_ * s : 0.0f;
    lodFarUnits_ = s > 0.0f ? lodBaseFar_ * s : 0.0f;
    if (!lodActive()) {
        for (rt::Registry::Instance& in : registry_.instancesMutable()) in.lod = 0;
    }
}

std::uint64_t RtScene::asBytes() const {
    const std::uint64_t tlas = tlas_[0].as != nullptr ? tlas_[0].as->storageBytes() * rhi::kFramesInFlight : 0;
    return blasBytes_ + tlas;
}

// gives up the original AS of BLASes that no instance of this frame traces at full detail (a proxy or the box stands in), largest first,
// until the AS memory is at `target`
void RtScene::releaseOriginals(std::uint64_t target) {
    if (!box_.built) return;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> cand;  // bytes, id
    for (const auto& [id, b] : blas_) {
        if (b.released || b.state != BlasState::Built || b.as == nullptr || nearBlas_.contains(id) || b.animatedOnly || !b.bounds.valid()) continue;
        cand.emplace_back(b.as->storageBytes(), id);
    }
    std::sort(cand.begin(), cand.end(), std::greater<>());
    for (const auto& [bytes, id] : cand) {
        if (asBytes() <= target) break;
        Blas* b = findBlas(id);
        if (b == nullptr) continue;
        blasBytes_ -= std::min(blasBytes_, b->as->storageBytes());
        b->as.reset();  // (destroyed with the frame being recorded: the GPU may still use it)
        b->released = true;
        ++released_;
        ++releasedTotal_;
    }
}

void RtScene::requestRebuild(Blas& b) {
    if (!b.released || b.rebuild) return;
    b.rebuild = true;
    b.state = BlasState::Pending;
    pending_.push_back(b.id);
    ++rebuiltTotal_;
}

// The shared box of rung 2: a unit cube [-1, 1]^3 (8 vertices, 36 u16 indices) and its BLAS, built once.
bool RtScene::ensureBox(rhi::CommandList& cl) {
    if (box_.built) return true;
    if (box_.failed) return false;
    rhi::Device* rd = dev_.rhi();
    static constexpr std::uint16_t kIdx[36] = {0, 2, 1, 1, 2, 3, 4, 5, 6, 5, 7, 6, 0, 1, 4, 1, 5, 4, 2, 6, 3, 3, 6, 7, 0, 4, 2, 2, 4, 6, 1, 3, 5, 3, 7, 5};
    std::uint8_t data[96 + 72];
    float verts[24];
    for (int i = 0; i < 8; ++i) {
        verts[i * 3] = (i & 1) != 0 ? 1.0f : -1.0f;
        verts[i * 3 + 1] = (i & 2) != 0 ? 1.0f : -1.0f;
        verts[i * 3 + 2] = (i & 4) != 0 ? 1.0f : -1.0f;
    }
    std::memcpy(data, verts, 96);
    std::memcpy(data + 96, kIdx, 72);
    const rhi::RingAlloc up = dev_.ring(sizeof(data), 16);
    if (up.ptr == nullptr) return false;
    box_.buffer = rd->createBuffer({sizeof(data), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, rhi::Memory::Device, "rt scene lod box"});
    if (box_.buffer == nullptr) {
        box_.failed = true;
        return false;
    }
    std::memcpy(up.ptr, data, sizeof(data));
    cl.copyBuffer(*box_.buffer, 0, dev_.game().ringBuffer(up), up.offset, sizeof(data));
    cl.memoryBarrier(VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                     VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                     VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
    rhi::TriangleGeometry g;
    g.vertexAddress = box_.buffer->gpuAddress();
    g.vertexStride = 12;
    g.vertexCount = 8;
    g.indexType = VK_INDEX_TYPE_UINT16;
    g.indexAddress = box_.buffer->gpuAddress() + 96;
    g.indexCount = 36;
    g.opaque = true;
    rhi::BlasDesc desc;
    desc.geometries = std::span<const rhi::TriangleGeometry>(&g, 1);
    desc.allowCompaction = false;
    desc.name = "rt scene lod box blas";
    box_.as = rd->createBlas(desc);
    if (box_.as == nullptr) {
        box_.failed = true;
        return false;
    }
    rhi::BlasBuild build{box_.as.get(), std::span<const rhi::TriangleGeometry>(&g, 1), false};
    cl.buildBlases(std::span<const rhi::BlasBuild>(&build, 1));
    box_.built = true;
    return true;
}

// a static triangle mesh worth a proxy: a SpeedTree's cut-out parts and merged per-triangle-material ranges are not
bool RtScene::lodEligible(const Blas& b) const {
    if ((b.state != BlasState::Built && !b.rebuild) || b.animatedOnly || b.triangles < 128 || b.proxy.state == Blas::Proxy::State::Failed) return false;
    if (!b.segments.empty() || !b.engineSegments.empty()) return false;
    const auto kind = static_cast<Kind>(b.kind);
    return kind == Kind::StaticMesh || kind == Kind::InstancedMesh || kind == Kind::SpeedTree;
}

void RtScene::dropProxy(Blas& b) {
    if (b.proxy.state == Blas::Proxy::State::None) return;
    blasBytes_ -= std::min(blasBytes_, b.proxy.bytes);
    proxyBytes_ -= std::min(proxyBytes_, b.proxy.bytes);
    if (b.proxy.state == Blas::Proxy::State::Built && proxiesBuilt_ > 0) --proxiesBuilt_;
    // (the RHI objects are destroyed with the frame being recorded; a running job is waited for by the future)
    b.proxy = {};
}

// Gathers the draw's triangles + positions on this thread (the CPU copies of the buffers) and simplifies them on a worker.
void RtScene::queueProxy(Blas& b) {
    if (b.proxy.state != Blas::Proxy::State::None || proxyJobs_.size() >= 8) return;
    const std::uint64_t frame = dev_.frameValue();
    if (proxyGatherFrame_ != frame) {
        proxyGatherFrame_ = frame;
        proxyGatherTriangles_ = 0;
    }
    if (proxyGatherTriangles_ > 0 && proxyGatherTriangles_ + b.triangles > 200000) return;  // next frame
    const auto t0 = std::chrono::steady_clock::now();
    const rt::BlasKey& k = b.key;
    const std::uint32_t isize = k.index32 != 0 ? 4u : 2u;
    const std::uint32_t count = k.strip != 0 ? k.primitives + 2 : k.primitives * 3;
    const auto fail = [&] {
        b.proxy.state = Blas::Proxy::State::Failed;
        ++proxyJobsFailed_;
    };
    std::vector<std::uint8_t> idx(static_cast<std::size_t>(count) * isize);
    if (b.vb == nullptr || b.ib == nullptr || !b.ib->readCpu(k.first * isize, count * isize, idx.data())) return fail();
    const auto at = [&](std::uint32_t i) {
        std::uint32_t v = 0;
        if (isize == 4) {
            std::memcpy(&v, idx.data() + static_cast<std::size_t>(i) * 4, 4);
        } else {
            std::uint16_t w;
            std::memcpy(&w, idx.data() + static_cast<std::size_t>(i) * 2, 2);
            v = w;
        }
        return v;
    };
    std::vector<std::uint32_t> tri;
    tri.reserve(static_cast<std::size_t>(k.primitives) * 3);
    if (k.strip != 0) {
        for (std::uint32_t t = 0; t < k.primitives; ++t) {
            const std::uint32_t a = at(t), c1 = at(t + 1), c2 = at(t + 2);
            if (a == c1 || c1 == c2 || a == c2) continue;
            tri.push_back(a);
            tri.push_back((t & 1u) != 0 ? c2 : c1);
            tri.push_back((t & 1u) != 0 ? c1 : c2);
        }
    } else {
        for (std::uint32_t i = 0; i < count; ++i) tri.push_back(at(i));
    }
    if (tri.size() < 12 || k.baseVertex < 0) return fail();
    std::uint32_t lo = UINT32_MAX, hi = 0;
    for (std::uint32_t v : tri) {
        lo = std::min(lo, v);
        hi = std::max(hi, v);
    }
    const std::uint64_t first = k.vertexOffset + (static_cast<std::uint64_t>(k.baseVertex) + lo) * k.stride;
    const std::uint64_t bytes = static_cast<std::uint64_t>(hi - lo) * k.stride + 12;
    if (first + bytes > b.vb->size()) return fail();
    std::vector<std::uint8_t> verts(static_cast<std::size_t>(bytes));
    if (!b.vb->readCpu(static_cast<std::uint32_t>(first), static_cast<std::uint32_t>(bytes), verts.data())) return fail();
    const std::uint32_t n = hi - lo + 1;
    std::vector<float> pos(static_cast<std::size_t>(n) * 3);
    for (std::uint32_t i = 0; i < n; ++i) {
        std::memcpy(&pos[static_cast<std::size_t>(i) * 3], verts.data() + static_cast<std::size_t>(i) * k.stride, 12);
        for (int c = 0; c < 3; ++c) {
            float& f = pos[static_cast<std::size_t>(i) * 3 + c];
            if (!std::isfinite(f)) f = 0.0f;
        }
    }
    for (std::uint32_t& v : tri) v -= lo;
    proxyGatherTriangles_ += b.triangles;
    const float ratio = rt::lod::targetRatio(lodBias_);
    b.proxy.state = Blas::Proxy::State::Queued;
    b.proxy.level = static_cast<std::uint32_t>(lodBias_);
    b.proxy.serial = b.serial;
    b.proxy.job = std::async(std::launch::async, [pos = std::move(pos), tri = std::move(tri), n, lo, ratio]() mutable {
        rt::lod::Result r = rt::lod::simplify(pos.data(), n, 12, tri, ratio, 0.03f);
        for (std::uint32_t& v : r.indices) v += lo;
        return r;
    });
    proxyJobs_.push_back(b.id);
    proxyGatherMs_ += msSince(t0);
}

// finished jobs: the index list into a device buffer of its own, a BLAS over the same vertices (no compaction: they are small)
void RtScene::buildProxies(rhi::CommandList& cl) {
    if (proxyJobs_.empty()) return;
    rhi::Device* rd = dev_.rhi();
    std::vector<rhi::TriangleGeometry> geoms;
    std::vector<rhi::BlasBuild> builds;
    constexpr std::size_t kMaxProxyBuilds = 16;
    geoms.reserve(kMaxProxyBuilds);
    builds.reserve(kMaxProxyBuilds);
    bool copied = false;
    std::vector<std::uint64_t> keep;
    for (std::uint64_t id : proxyJobs_) {
        Blas* b = findBlas(id);
        if (b == nullptr || b->proxy.state != Blas::Proxy::State::Queued || !b->proxy.job.valid()) continue;
        if (builds.size() >= kMaxProxyBuilds || b->proxy.job.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
            keep.push_back(id);
            continue;
        }
        const auto t0 = std::chrono::steady_clock::now();
        rt::lod::Result res = b->proxy.job.get();
        const rt::BlasKey& k = b->key;
        const std::uint32_t isize = k.index32 != 0 ? 4u : 2u;
        if (res.indices.empty() || b->state == BlasState::Failed) {
            b->proxy.state = Blas::Proxy::State::Failed;  // the simplifier kept most of the mesh (nothing to gain): the original stays
            ++proxyJobsFailed_;
            continue;
        }
        const std::uint64_t bytes = (static_cast<std::uint64_t>(res.indices.size()) * isize + 3) & ~static_cast<std::uint64_t>(3);
        std::vector<std::uint8_t> data(bytes, 0);
        for (std::size_t i = 0; i < res.indices.size(); ++i) {
            if (isize == 4) {
                std::memcpy(data.data() + i * 4, &res.indices[i], 4);
            } else {
                const std::uint16_t v = static_cast<std::uint16_t>(res.indices[i]);
                std::memcpy(data.data() + i * 2, &v, 2);
            }
        }
        const rhi::RingAlloc up = dev_.ring(bytes, 16);
        std::unique_ptr<rhi::Buffer> buf;
        if (up.ptr != nullptr) {
            buf = rd->createBuffer({bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, rhi::Memory::Device, "rt scene lod indices"});
        }
        if (buf == nullptr) {
            // the ring is full this frame: the Blas is queued again from its next instance (the job's result is lost)
            b->proxy = {};
            continue;
        }
        std::memcpy(up.ptr, data.data(), bytes);
        cl.copyBuffer(*buf, 0, dev_.game().ringBuffer(up), up.offset, bytes);
        copied = true;
        rhi::TriangleGeometry g;
        g.vertexAddress = b->vbAddress.plus(static_cast<std::int64_t>(k.vertexOffset) + static_cast<std::int64_t>(k.baseVertex) * k.stride).va;
        g.vertexStride = k.stride;
        g.vertexCount = b->maxVertex + 1;
        g.indexType = k.index32 != 0 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
        g.indexAddress = buf->gpuAddress();
        g.indexCount = static_cast<std::uint32_t>(res.indices.size());
        g.opaque = true;
        rhi::BlasDesc desc;
        desc.geometries = std::span<const rhi::TriangleGeometry>(&g, 1);
        desc.allowCompaction = false;
        desc.name = "rt scene lod blas";
        std::unique_ptr<rhi::AccelerationStructure> as = rd->createBlas(desc);
        if (as == nullptr) {
            b->proxy.state = Blas::Proxy::State::Failed;
            ++proxyJobsFailed_;
            continue;
        }
        geoms.push_back(g);
        builds.push_back({as.get(), std::span<const rhi::TriangleGeometry>(&geoms.back(), 1), false});
        b->proxy.triangles = static_cast<std::uint32_t>(res.indices.size() / 3);
        b->proxy.bytes = as->storageBytes() + bytes;
        b->proxy.indices = std::move(buf);
        b->proxy.as = std::move(as);
        b->proxy.state = Blas::Proxy::State::Built;
        ++sceneEvents_;
        blasBytes_ += b->proxy.bytes;
        proxyBytes_ += b->proxy.bytes;
        ++proxiesBuilt_;
        proxyTrianglesOriginal_ += b->triangles;
        proxyTrianglesKept_ += b->proxy.triangles;
        ++proxyJobsDone_;
        proxyBuildMs_ += msSince(t0);
    }
    proxyJobs_ = std::move(keep);
    if (builds.empty()) return;
    if (copied) {
        cl.memoryBarrier(VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                         VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                         VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
    }
    cl.buildBlases(builds);
}

bool RtScene::captureOptions(const d3d9::Shader& s, shader::TranslateOptions& o) {
    if (s.stage != shader::Stage::Vertex) return false;
    std::string tc = "float4(0.0, 0.0, 0.0, 0.0)";
    for (const auto& in : s.reflection.vertexInputs) {
        if (in.usage == shader::Usage::TexCoord && in.usageIndex == 0) tc = std::format("v{}", in.location);
    }
    // the previous frame's world position of the vertex (w = 1; 0 = unknown): per-object motion (enh/gbuffer), an extra varying
    o.extraOutputs = std::format("    [[vk::location({})]] float4 rvk_prevWorld : VARY{};", kPrevWorldLocation, kPrevWorldLocation);
    o.prelude = std::format(
        "// the capture buffer (RvkCapture): a 16-byte header (uint4: x slots, yz the previous frame's capture of the draw (0 = none), w its slots), then per slot two\n"
        "// float4: the world position (w = 1) and TEXCOORD0; read / written by address (vertex shader stores)\n"
        "// the operand the shader multiplies with its view-projection: the world position, in any view (TranslateOptions::dotCaptures)\n"
        "static float4 rvk_capW = float4(0.0, 0.0, 0.0, 0.0);\n");
    if (const auto& vp = s.semantics[d3d9::Semantic::ViewProjection]; vp.present()) {
        o.dotCaptures.push_back({static_cast<std::uint32_t>(vp.reg), "rvk_capW"});
    }
    o.epilogue = std::format(
        "    rvk_out.rvk_prevWorld = float4(0.0, 0.0, 0.0, 0.0);\n"
        "    {{\n"
        "        uint2 rvk_capAddr = rvkDrawPrevVs();\n"
        "        if (any(rvk_capAddr != uint2(0u, 0u))) {{\n"
        "            RvkAddr rvk_cap = rvkAddr(rvk_capAddr);\n"
        "            int rvk_slot = int(rvk_in.rvk_vertexId) - int(rvk_draw.alpha.w);\n"
        "            uint4 rvk_info = rvkRwLoad<uint4, 16>(rvk_cap);\n"
        "            uint rvk_slots = rvk_info.x & 0x7FFFFFFFu;\n"
        "            // the main view: the clip position back to the world; a cascade's view (bit 31 of the header's slots): the operand the\n"
        "            // shader multiplied with its view-projection\n"
        "            float4 rvk_w = (rvk_info.x & 0x80000000u) != 0u ? rvk_capW : mul(rvk_pos, rvkLoadFrame(pc.frame).invViewProj);\n"
        "            if (rvk_slot >= 0 && uint(rvk_slot) < rvk_slots && abs(rvk_w.w) > 1e-20) {{\n"
        "                float3 rvk_world = rvk_w.xyz / rvk_w.w;\n"
        "                uint rvk_at = rvk_in.rvk_instanceId * rvk_slots + uint(rvk_slot);  // instanced draws: one run of slots per instance\n"
        "                rvkRwStore<float4, 16>(rvkAddrAdd(rvk_cap, 16u + rvk_at * 32u), float4(rvk_world, 1.0));\n"
        "                rvkRwStore<float4, 16>(rvkAddrAdd(rvk_cap, 16u + rvk_at * 32u + 16u), {});\n"
        "                rvk_out.rvk_prevWorld = float4(rvk_world, 0.0);\n"
        "                if (any(rvk_info.yz != uint2(0u, 0u)) && uint(rvk_slot) < rvk_info.w) {{\n"
        "                    float4 rvk_prev = rvkRawLoad<float4, 16>(rvkAddrAdd(rvkAddr(rvk_info.yz), 16u + uint(rvk_slot) * 32u));\n"
        "                    if (rvk_prev.w == 1.0) rvk_out.rvk_prevWorld = float4(rvk_prev.xyz, 1.0);\n"
        "                }}\n"
        "            }}\n"
        "        }}\n"
        "    }}",
        tc);
    d3d9::Device::boneCompareText(o, s);  // (native.bone_motion=compare only: frame-ownership.md 14.13)
    return true;
}

// a blended main-view draw of a pack entry with transmission > 0 (glass): only while a glass consumer exists (exact off: nothing changes)
bool RtScene::isGlassDraw(const d3d9::ReplaceQuery& q) const {
    if (glassConsumers_.empty() || pack_ == nullptr || q.tag == nullptr || q.tag->material == nullptr) return false;
    const auto hit = pack_->lookupMaterial(q.tag->material);
    return hit.word != 0 && matpack::decodeWord(hit.word).glass;
}

bool RtScene::dynamicSupported() const { return supported() && dev_.game().gameCaps().vertexStores; }

void RtScene::setDynamic(const void* consumer, bool on) {
    struct Sync {
        RtScene& s;
        ~Sync() {
            const bool a = !s.animConsumers_.empty() && s.dynamic_;
            if (a != s.animated_) {
                s.animated_ = a;
                if (!a) s.animatedKeys_.clear();
            }
        }
    } sync{*this};
    if (on) {
        dynamicConsumers_.insert(consumer);
    } else {
        dynamicConsumers_.erase(consumer);
    }
    const bool want = !dynamicConsumers_.empty() && dynamicSupported();
    if (want == dynamic_) return;
    dynamic_ = want;
    if (want) {
        if (!captureRegistered_) {
            dev_.setVariantProvider(d3d9::VariantSlot::Capture, {d3d9::Device::captureTag(), captureOptions});
            captureRegistered_ = true;
        }
        spdlog::info("rt: scene: characters on (skinned solid draws captured each frame)");
    } else {
        dropDynamic(true, 0);
        spdlog::info("rt: scene: characters off");
    }
}

// the capture requests of a new frame: the list of the frame before is kept (a character the cascades did not draw this frame
// is built from its main-view capture of the previous frame). Keyed on the memory epoch, not the frame value (frame-ownership.md 14.40): a mid-frame submit
// (a read-back's flush, the manual frame generation's first present) advances the frame value but not the epoch, and the ring / capture memory of the
// previous epoch stays valid through this one (GameDevice::memoryLive). Before, every such flush dropped the previous frame's trees / characters from the
// next TLAS (the RT shadows' temporal filter showed it for ~20 frames: 14.38).
void RtScene::rollDyn(std::uint64_t frame) {
    if (dynFrame_ == frame) return;
    const rhi::GameDevice& g = dev_.game();
    const std::uint64_t epoch = g.memoryEpoch();
    if (dynFrame_ != 0 && dynEpoch_ == epoch) {
        dynFrame_ = frame;  // the same frame after a mid-frame submit: its captures so far stay this frame's
        return;
    }
    if (dynEpoch_ + 1 == epoch && g.memoryLive(dynEpoch_)) {
        dynPrev_ = std::move(dyn_);
    } else {
        // a frame without RT observations in between, or the memory is gone: the previous captures cannot be used
        if (!dyn_.empty() && dynFrame_ != 0 && ++dynJumpDrops_ <= 8) {
            spdlog::info("rt: scene: frame memory epoch jumped {} -> {} (frame value {} -> {}): the previous frame's {} captured draws are not used{}", dynEpoch_, epoch,
                         dynFrame_, frame, dyn_.size(), dynJumpDrops_ == 8 ? " (last such line)" : "");
        }
        dynPrev_.clear();
    }
    dyn_.clear();
    skinJobs_.clear();
    dynFrame_ = frame;
    dynEpoch_ = epoch;
    dynTrees_ = 0;
    dynTreesCasc_ = 0;
}

void RtScene::setAnimated(const void* consumer, bool on, float rangeUnits, bool cascades) {
    if (on) {
        animConsumers_[consumer] = rangeUnits;
    } else {
        animConsumers_.erase(consumer);
    }
    // every consumer's trees are captured: the range of the one that wants the most (RT shadows and GI ask for their own)
    animRange_ = 0.0f;
    for (const auto& [c, r] : animConsumers_) animRange_ = std::max(animRange_, r);
    const bool want = !animConsumers_.empty() && dynamic_;
    if (want != animated_) spdlog::info("rt: scene: animated SpeedTrees {} (within {:.0f} m)", want ? "on" : "off", animRange_ / 100.0f);
    animated_ = want;
    if (!animated_) animatedKeys_.clear();
    // (`RVK_NO_CASCADE_TREES=1`: the behaviour before rt-shadows.md 15, for A/B pictures)
    static const bool noCascadeTrees = [] {
        char e[8];
        return GetEnvironmentVariableA("RVK_NO_CASCADE_TREES", e, sizeof e) > 0 && e[0] == '1';
    }();
    if (on && cascades && !noCascadeTrees) animCascade_.insert(consumer);
    else animCascade_.erase(consumer);
    const bool casc = animated_ && !animCascade_.empty();
    if (casc != treeCascade_) {
        spdlog::info("rt: scene: animated SpeedTrees from the sun cascades' views {}", casc ? "on" : "off");
        treeMainSeen_.clear();
    }
    treeCascade_ = casc;
    vsVerdict_.clear();
}

// lat/8: the main view's z pre-pass shows the trees before the TLAS is built: an instance the registry already knows (its BLAS built, seen by an earlier solid pass) gets its
// wind job now (observeTree with the pre-pass flag: compute only), so this frame's TLAS refits from this frame's wind. A tree the registry has not met yet is left to the
// solid pass (one frame late once, on arrival).
bool RtScene::treePreActive() const {
    static const bool off = [] {
        char e[8];
        return GetEnvironmentVariableA("RVK_TREE_PRE", e, sizeof e) > 0 && e[0] == '0';
    }();
    return !off && animated_ && treeWind_ == 1 && treeWindReady_;
}

void RtScene::observeTreePre(d3d9::Device& dev, const d3d9::ReplaceQuery& q) {
    ++tw_.preDraws;
    d3d9::Buffer* vb = q.vertexBuffer;
    d3d9::Buffer* ib = q.indexBuffer;
    if (vb == nullptr || ib == nullptr || q.primitives == 0 || q.tag == nullptr || q.decl == nullptr || (q.primitiveType != 4 && q.primitiveType != 5) || vb->ringCopied() ||
        ib->ringCopied() || q.vertexStride < 12) {
        return;
    }
    const auto known = blasByKey_.find(keyOf(q));
    Blas* b = known != blasByKey_.end() ? known->second : nullptr;
    if (b == nullptr || b->state != BlasState::Built) {
        ++tw_.preNoBlas;
        return;
    }
    const auto rowsAt = [&](std::uint32_t reg, rt::Rows& rows) {
        if (q.objectRows != nullptr && !q.instanced && reg == kInstanceDataBase + 1) {
            for (std::uint32_t r = 0; r < 3; ++r) std::memcpy(&rows[r * 4], q.objectRows + 4 * r, sizeof(float) * 4);
            return rt::finite(rows);
        }
        for (std::uint32_t r = 0; r < 3; ++r) std::memcpy(&rows[r * 4], dev.vsConstant(reg + r), sizeof(float) * 4);
        return rt::finite(rows);
    };
    TreeBatch batch;
    if (!q.instanced) {
        rt::Rows rows;
        if (!rowsAt(kInstanceDataBase + 1, rows)) return;
        rt::Registry::Instance* in = registry_.find(rt::instanceKey(b->id, rows));
        if (in == nullptr) return void(++tw_.preMiss);
        observeTree(dev, q, *b, *in, rows, batch, 0, 1);
        return;
    }
    const Layout layout = layoutOf(q.decl);
    if (!layout.positionOk || layout.unsupported || layout.instanceStream < 0) return;
    const std::uint32_t n = std::min(q.instances, kMaxBatch);
    float index[kMaxBatch];
    if (!readInstanceIndex(dev, layout.instanceStream, layout.instanceOffset, n, index)) {
        // (an owned run's stream cannot be read back: the identity ramp every tree batch has, as the solid pass assumes it)
        for (std::uint32_t i = 0; i < n; ++i) index[i] = static_cast<float>(i);
        ++tw_.rampAssumed;
    }
    for (std::uint32_t i = 0; i < n; ++i) {
        if (index[i] != static_cast<float>(i)) continue;  // (the capture / job of instance k is the batch's k-th: only the identity ramp)
        rt::Rows rows;
        if (!rowsAt(kInstanceDataBase + 4 * i + 1, rows)) continue;
        rt::Registry::Instance* in = registry_.find(rt::instanceKey(b->id, rows));
        if (in == nullptr) {
            ++tw_.preMiss;
            continue;
        }
        ++tw_.preInstances;
        observeTree(dev, q, *b, *in, rows, batch, i, n);
    }
}

// An animated SpeedTree (the draw of the main view's solid pass): its vertex shader's capture variant writes the wind-animated
// world positions into the frame's ring; the next frame's AfterDepthPrepass build refits a BLAS of its own from them
// (buildDynamic), and the TLAS takes it instead of the rest-pose instance of the registry (same key)
void RtScene::observeTree(d3d9::Device& dev, const d3d9::ReplaceQuery& q, Blas& b, const rt::Registry::Instance& in, const rt::Rows& rows, TreeBatch& batch,
                          std::uint32_t index, std::uint32_t count) {
    // a sun cascade's draw (rt-shadows.md 15): a tree the main view does not draw (behind the camera) still casts its leaves' shadow into the view; the capture takes the
    // vertex shader's world-position operand (header bit 31). Owned runs (Full) cannot capture: unchanged there
    const bool casc = q.phase.view == View::Shadow;
    const bool replay = dev.ownedReplayActive();
    const bool pre = q.phase.view == View::Main && q.phase.pass == Pass::DepthPrepass;  // (lat/8: the z pre-pass's sighting: compute only, this frame's wind before the TLAS)
    // (S4, shadows.md 10.5: with the wind compute a cascade's draw needs no capture variant, composed or owned: the job reads the vertex buffer, the instance row and the wind
    // constants, which the cascade's draw holds as well. A capture would keep the draw out of the packet cache, so its tree op never got a record and was composed again every
    // frame while the main view did not draw the tree. The owned runs of the cascades take jobs here too)
    const bool cascCompute = casc && treeWind_ == 1 && treeWindReady();
    if (casc && (!treeCascade_ || !animated_ || (replay && !cascCompute))) return;
    ++(casc ? iv_.cascTreeDraws : iv_.treeDraws);
    const auto skip = [&](int why) {
        if (replay) ++tw_.ownedSkip[why];  // (owned runs: why an observed instance got no job)
    };
    if (batch.failed || b.state != BlasState::Built || b.maxVertex == 0 || b.maxVertex >= (1u << 20) || b.triangles == 0 || q.indexBuffer == nullptr) return skip(0);
    const d3d9::scene::CameraBlock& cam = dev.camera().valid ? dev.camera() : dev.lastCamera();
    if (!cam.valid) return skip(1);
    const float dx = rows[3] - cam.position[0], dy = rows[7] - cam.position[1], dz = rows[11] - cam.position[2];
    if (dx * dx + dy * dy + dz * dz > animRange_ * animRange_) {
        ++iv_.treeFar;
        return skip(2);
    }
    const std::uint64_t frame = dev.frameValue();
    rollDyn(frame);
    if (casc) {
        // the cascades draw before the main view: a tree the main view drew last frame is left to it (no second capture); one cascade's capture serves the others
        if (dynTreesCasc_ >= kMaxCascadeTrees || dyn_.size() >= 512) return void(++iv_.cascTreeBudget);
        if (const auto it = treeMainSeen_.find(in.key); it != treeMainSeen_.end() && it->second + 1 >= frame) return void(++iv_.cascTreeMain);
        for (const DynDraw& d : dyn_) {
            if (d.key == in.key) return void(++iv_.cascTreeDup);
        }
    } else {
        if (treeMainSeen_.size() > 16384) treeMainSeen_.clear();
        treeMainSeen_[in.key] = frame;
        if (dynTrees_ >= kMaxAnimatedTrees || dyn_.size() >= 512) return skip(3);
        for (const DynDraw& d : dyn_) {
            if (d.key == in.key && d.main) return skip(4);
        }
        // (the main view wins: a cascade's capture of the same tree this frame is dropped from the frame's list, its draw's capture simply goes unused)
        for (std::size_t i = 0; i < dyn_.size(); ++i) {
            if (dyn_[i].key == in.key && dyn_[i].tree && !dyn_[i].main) {
                dyn_.erase(dyn_.begin() + static_cast<std::ptrdiff_t>(i));
                --dynTreesCasc_;
                break;
            }
        }
    }
    const bool index32 = b.key.index32 != 0;
    const rhi::GpuAddr indices = b.key.strip != 0 ? addrOf(*b.listIndices) : b.ibAddress.plus(static_cast<std::int64_t>(b.key.first) * (index32 ? 4u : 2u));
    if (indices.null()) return skip(5);
    const std::uint32_t slots = b.maxVertex + 1;
    // F4-5 (native.tree_wind): the instance's positions by the compute pass; the capture only for a compare (composed draws: an owned run has no draw to capture)
    // or when the compute cannot take the declaration (composed: the capture as before; owned: the rest pose, counted)
    const TreeLayoutEntry* tl = (!casc || cascCompute) && treeWind_ != 0 && treeWindReady() ? &treeLayout(q) : nullptr;  // (a cascade's draw: the capture variant unless the compute takes it, S4)
    const bool compute = tl != nullptr && tl->ok && index < kMaxBatch && kInstanceDataBase + 4 * index + 3 < kInstanceDataEnd;
    if (tl != nullptr && !compute) ++tw_.refused;
    const bool capture = !replay && !pre && (!compute || treeWind_ == 2);
    if (!compute && !capture) return;
    if (capture) {
        if (batch.base.null()) {
            // the draw's capture buffer: a header + `count` runs of `slots` vertices (an instanced batch's instances, whether or
            // not they are all close enough: instance k always writes run k)
            const rhi::RingAlloc a = dev.game().allocCapture(16 + static_cast<std::uint64_t>(slots) * 32 * count, 16);
            if (a.ptr == nullptr) {
                batch.failed = true;
                return;
            }
            // (compare: bit 31 = the capture stores the operand the vertex shader multiplies with its view-projection, i.e. its exact world position,
            // not the clip position turned back into the world through the inverse matrix (that round trip alone is off by up to ~0.7 units at the jungle))
            const std::uint32_t header[4] = {slots | (compute || casc ? 0x80000000u : 0u), 0, 0, 0};
            std::memcpy(a.ptr, header, 16);
            // (compare: slots the vertex shader does not write must not look written)
            if (compute) std::memset(static_cast<std::uint8_t*>(a.ptr) + 16, 0, static_cast<std::size_t>(slots) * 32 * count);
            batch.base = a.addr();
            batch.baseRw = a.rw();
            batch.slots = slots;
            dev.requestVertexCapture(a, q.instanced, d3d9::Device::CaptureBy::RtTree, d3d9::Device::captureKindOf(q));
        }
        if (batch.slots != slots) return;
    }
    rhi::GpuAddr cap = capture ? batch.base.plus(static_cast<std::int64_t>(index) * slots * 32) : rhi::GpuAddr{};
    rhi::GpuRef requested = capture ? batch.base.ref : rhi::GpuRef{};
    bool usedCompute = false;
    if (compute) {
        const rhi::GpuAddr vb = q.vertexBuffer != nullptr ? q.vertexBuffer->gpuAddress() : rhi::GpuAddr{};
        const std::int64_t at = static_cast<std::int64_t>(q.vertexOffset) + static_cast<std::int64_t>(q.baseVertex) * q.vertexStride;
        const rhi::RingAlloc out = !vb.null() && at >= 0 ? dev.game().allocCapture(16 + static_cast<std::uint64_t>(slots) * 32, 16) : rhi::RingAlloc{};
        const rhi::RingAlloc k = out.ptr != nullptr ? dev.ring(treewind::kConsts * 16u, 16) : rhi::RingAlloc{};
        if (out.ptr == nullptr || k.ptr == nullptr) {
            ++tw_.ringFull;
            if (!capture) return;
        } else {
            if (const std::uint64_t epoch = dev.game().memoryEpoch(); treeJobsEpoch_ != epoch) {  // (epoch: a mid-frame flush keeps the frame's jobs)
                treeJobs_.clear();
                treeJobsEpoch_ = epoch;
            }
            const std::uint32_t header[4] = {slots, 0, 0, 0};
            std::memcpy(out.ptr, header, 16);
            auto* c = static_cast<float*>(k.ptr);
            // c14..c29: what the draw's vertex shader reads: an owned view window (window 1 = c12..c30, served from the view table) holds them for the
            // draw; the register file may hold an older copy then
            const d3d9::OwnedWindows* ow = dev.ownedWindows();
            const d3d9::OwnedWindows::Win* w1 = ow != nullptr ? &ow->w[0][1] : nullptr;
            const bool fromWindow = w1 != nullptr && w1->kind != d3d9::OwnedWindows::Kind::None && w1->image != nullptr &&
                                    shader::abi::kVsWindowFirst[1] <= 14 && w1->covered >= 30 - shader::abi::kVsWindowFirst[1];
            const float* wind = fromWindow ? w1->image + 4 * (14 - shader::abi::kVsWindowFirst[1]) : dev.vsConstant(14);
            if (fromWindow) {
                ++tw_.windFromWindow;
                if (std::memcmp(wind, dev.vsConstant(14), 16u * 16u) != 0) ++tw_.windRegisterStale;
            }
            // lat/8: the z pre-pass's wind constants against the solid pass's (the pose of a pre-pass job must be the pose of the draw)
            if (pre) {
                std::memcpy(preWind_, wind, sizeof(preWind_));
                preWindFrame_ = frame;
            } else if (preWindFrame_ == frame) {
                ++(std::memcmp(preWind_, wind, sizeof(preWind_)) == 0 ? tw_.preWindSame : tw_.preWindDiff);
            }
            // S4: a cascade's wind constants against the main view's of the same frame (the cascades come first: the main view's first draw compares)
            if (casc) {
                std::memcpy(cascWind_, wind, sizeof(cascWind_));
                cascWindFrame_ = frame;
            } else if (cascWindFrame_ == frame) {
                // (c14..c22 = the wind itself; c23..c25 = the leaf cards' facing matrix: the cascade's draw holds the LIGHT's orientation, the main view's the camera's. The job takes the
                // cascade's, i.e. the same pose the cascade's capture variant wrote before: cards that face the light, the shadow the raster draws)
                ++(std::memcmp(cascWind_, wind, 36 * sizeof(float)) == 0 ? tw_.cascWindSame : tw_.cascWindDiff);
                cascWindFrame_ = ~0ull;
            }
            std::memcpy(c, wind, 16u * 16u);                                                       // c14..c29
            std::memcpy(c + 16 * 4, dev.vsConstant(kInstanceDataBase + 4 * index), 4u * 16u);  // the instance's row c32 + 4 i ..
            TreeJob j;
            j.vertices = vb.plus(at).ref;
            j.consts = k.ref;
            j.out = out.rw();
            j.outKey = out.ref;
            if (capture) j.ref = batch.baseRw.plus(16 + static_cast<std::int64_t>(index) * slots * 32);
            j.slots = slots;
            j.stride = q.vertexStride;
            j.cls = tl->cls;
            std::memcpy(j.words, tl->words, sizeof(j.words));
            treeJobs_.push_back(j);
            ++(replay ? tw_.owned : tw_.composed);
            if (casc) ++tw_.cascJobs;
            if (pre) ++tw_.preJobs;
            if (capture) ++tw_.compareJobs;
            g_treeWindJobs.fetch_add(1, std::memory_order_relaxed);
            if (replay) g_treeWindOwned.fetch_add(1, std::memory_order_relaxed);
            // the scene takes the compute's output (a compare keeps the capture as its reference only)
            cap = out.addr();
            requested = out.ref;
            usedCompute = true;
        }
    }
    DynBlas& db = dynBlas_[in.key];
    if (db.id == 0) {
        db.id = nextDynId_++;
        db.updates = static_cast<std::uint32_t>((in.key >> 8) % 30);  // refits / rebuilds of the trees do not all fall in one frame
    }
    DynDraw d{in.key, cap, indices, slots, b.triangles, index32, false, true, b.id, requested};
    d.main = !casc;
    d.compute = usedCompute;
    dyn_.push_back(d);
    ++(casc ? dynTreesCasc_ : dynTrees_);
    if (capture) ++(casc ? iv_.cascTreeCaptured : iv_.treeCaptured);
}

// the vertex layout the skinning pass reads (rt_skin.comp): stream 0: POSITION F3, BLENDWEIGHT0 F4, BLENDINDICES0 UBYTE4, TEXCOORD0 F2; the morph targets
// (POSITION1..3 F3 in streams 1..3, the heads') are added with the vertex shader's weights c31.xyz (14.15 c: before, a draw with active weights kept the vertex shader
// capture, 27 - 72 solid draws per 5 s without a skinning job); `l.offsets` packs the four stream-0 byte offsets
bool RtScene::skinEligible(const d3d9::ReplaceQuery& q, const float* morphWeights, SkinLayout& l) const {
    l = SkinLayout{};
    if (q.decl == nullptr || q.vertexBuffer == nullptr || q.vertexStride == 0 || (q.vertexStride & 3u) != 0 || q.vertexStride > 255 ||
        q.vertexBuffer->ringCopied() || (q.vertexOffset & 3u) != 0) {
        return false;
    }
    int pos = -1, bw = -1, bi = -1, tc = -1;
    int morph[3] = {-1, -1, -1};
    for (const d3d9::VertexElement& e : q.decl->elements()) {
        if (e.stream == d3d9::kDeclEndStream) break;
        if (e.stream != 0) {
            // a morph target: POSITIONk F3 in stream k (the deltas of the normals are not needed: positions only)
            if (e.stream >= 1 && e.stream <= 3 && e.usage == 0 && e.usageIndex == e.stream) {
                if (e.type != 2) return false;
                morph[e.stream - 1] = e.offset;
            }
            continue;
        }
        if (e.usage == 0 && e.usageIndex == 0 && e.type == 2) pos = e.offset;
        else if (e.usage == 0) return false;  // (a morph target in stream 0: not a layout the game uses)
        else if (e.usage == 1 && e.usageIndex == 0 && e.type == 3) bw = e.offset;
        else if (e.usage == 2 && e.usageIndex == 0 && e.type == 5) bi = e.offset;
        else if (e.usage == 5 && e.usageIndex == 0 && e.type == 1) tc = e.offset;
    }
    for (int o : {pos, bw, bi, tc}) {
        if (o < 0 || o > 252 || (o & 3) != 0) return false;
    }
    // (c31 is the morph weights only for a layout with morph streams: other skinned shaders leave it to whatever the register file holds)
    const bool morphLayout = morph[0] >= 0 || morph[1] >= 0 || morph[2] >= 0;
    if (morphLayout && d3d9::Device::nocapOld() &&
        (std::fabs(morphWeights[0]) > 1e-6f || std::fabs(morphWeights[1]) > 1e-6f || std::fabs(morphWeights[2]) > 1e-6f)) {
        return false;  // (RVK_NOCAP_OLD: active morph targets kept the vertex shader capture)
    }
    for (std::uint32_t k = 0; k < 3 && morphLayout; ++k) {
        const bool active = std::fabs(morphWeights[k]) > 1e-6f;
        if (morph[k] < 0) {
            if (active) return false;  // (weights for a target the layout does not have: the vertex shader reads something else)
            continue;
        }
        const d3d9::Buffer* b = q.morphBuffer[k];
        const std::uint32_t st = q.morphStride[k];
        if (b == nullptr || b->ringCopied() || st == 0 || (st & 3u) != 0 || st > 255 || (q.morphOffset[k] & 3u) != 0 || morph[k] > 252 || (morph[k] & 3) != 0) {
            if (active) return false;
            continue;
        }
        l.morphOff[k] = static_cast<std::uint32_t>(morph[k]);
        l.morphMask |= 1u << k;
    }
    l.offsets = static_cast<std::uint32_t>(pos) | (static_cast<std::uint32_t>(bw) << 8) | (static_cast<std::uint32_t>(bi) << 16) |
                (static_cast<std::uint32_t>(tc) << 24);
    return true;
}

void RtScene::observeSkinned(d3d9::Device& dev, const d3d9::ReplaceQuery& q) {
    if (!dynamic_ || q.primitiveType != 4 || q.vertexBuffer == nullptr || q.indexBuffer == nullptr || q.primitives == 0 || q.instanced ||
        q.indexBuffer->ringCopied()) {
        return;
    }
    const std::uint64_t frame = dev.frameValue();
    rollDyn(frame);
    if (dyn_.size() >= 512) return;
    // a cascade's view (the sun's shadow maps are drawn before the main view of the frame, with this frame's pose) or the main view's
    const bool mainView = q.phase.view == View::Main;
    const bool solid = mainView && q.phase.pass == Pass::Solid;
    // the skinning pass takes the draws of the z pre-pass and of the cascades (before the TLAS is built); the solid pass keeps
    // its vertex shader capture (the previous main-view positions: motion vectors, and the fallback for a character the others missed)
    SkinLayout skinLayout;
    const bool skin = skinWanted_ && !solid && skinReady() && skinEligible(q, dev.vsConstant(31), skinLayout);
    if (skinWanted_ && !solid) ++(skin ? iv_.skinDraws : iv_.skinIneligible);
    if (skinWanted_ && !solid && !skin && skinReady_ && q.decl != nullptr && skinLogged_.insert(q.decl->id()).second && skinLogged_.size() <= 8) {
        std::string els;
        for (const d3d9::VertexElement& e : q.decl->elements()) {
            if (e.stream == d3d9::kDeclEndStream) break;
            els += std::format(" [s{} +{} type {} usage {}.{}]", e.stream, e.offset, e.type, e.usage, e.usageIndex);
        }
        spdlog::info("rt: skin: a draw the skinning pass cannot take: stride {}, vertex offset {}, buffer ring-copied {}:{}", q.vertexStride, q.vertexOffset,
                     q.vertexBuffer != nullptr && q.vertexBuffer->ringCopied(), els);
    }
    if (mainView && !solid && !skin) return;  // the pre-pass's draws only feed the skinning pass
    // 14.15 (Full, native.bone_motion=on): a cascade's character draw while the skinning pipeline is still being built (the first second of a session) takes no
    // capture either: the character enters the TLAS with the first skinning job (no capture-variant pipeline per skinned shader for a few frames)
    if (!solid && !skin && skinWanted_ && !skinReady_ && !skinVerify_ && dev.boneMotion() == 1 && !d3d9::Device::nocapOld()) {
        dev.noteCaptureAvoided(d3d9::Device::CaptureBy::RtCascade, d3d9::Device::captureKindOf(q));
        return;
    }
    // verify: only the cascades' draws (the vertex shader capture of the same draw is the reference)
    if (skin && skinVerify_ && mainView) return;
    // the draw: entity x buffers x range (the later passes of a character draw the same range again: the first one counts)
    const d3d9::ResourceRef vr = q.vertexBuffer->ref(), ir = q.indexBuffer->ref();
    std::uint64_t key = 1469598103934665603ull;
    const auto mix = [&](std::uint64_t v) {
        key ^= v;
        key *= 1099511628211ull;
    };
    mix(reinterpret_cast<std::uintptr_t>(q.tag != nullptr ? q.tag->entity : nullptr));
    mix(vr.id);
    mix(vr.generation);
    mix(ir.id);
    mix(ir.generation);
    mix(q.first);
    mix(q.primitives);
    mix(static_cast<std::uint32_t>(q.baseVertex));
    mix(q.vertexOffset);
    for (const DynDraw& d : dyn_) {
        if (d.key == key && d.skin == skin && (skin || d.main == mainView)) return;
    }
    bool solidHasJob = false;
    if (solid && skinWanted_ && skinReady_) {
        // diagnostics: a solid-pass character draw without a skinning job of this frame (the pose of the previous frame is used for it)
        bool has = false;
        for (const DynDraw& d : dyn_) has = has || (d.key == key && d.skin);
        solidHasJob = has;
        ++(has ? iv_.solidWithSkin : iv_.solidNoSkin);
        // (F-VAR2: the skinning pass has this frame's pose of the character, nothing reads its capture: no request, so an owned solid draw stays owned)
        // (14.13: a bone-motion draw's motion needs no capture either: dev.boneMotionDraw)
        if (has && (!characterMotion_ || dev.boneMotionCovered()) && !skinVerify_) {
            ++iv_.solidCaptureSkipped;
            dev.noteCaptureAvoided(d3d9::Device::CaptureBy::RtSolidMotion, d3d9::Device::captureKindOf(q));
            return;
        }
        // 14.15: a solid-pass part without a job of this frame (its first frame: the pre-pass / cascades did not draw it yet) whose motion the bone forms give takes
        // no capture: the TLAS takes it from the next frame's job (one frame without it), as the RT scene does for any part it first sees in a late pass
        if (!has && dev.boneMotionCovered() && dev.boneMotion() == 1 && !skinVerify_ && !d3d9::Device::nocapOld()) {
            dev.noteCaptureAvoided(d3d9::Device::CaptureBy::RtSolidNoJob, d3d9::Device::captureKindOf(q));
            return;
        }
        if (!has && skinLogged_.size() < 12 && skinLogged_.insert(key).second) {
            SkinLayout lo;
            spdlog::info("rt: skin: a solid-pass draw without a skinning job: entity {}, primitives {}, morph weights {:.3f} {:.3f} {:.3f}, eligible {}, maxIndex {}, jobs {}",
                         reinterpret_cast<std::uintptr_t>(q.tag != nullptr ? q.tag->entity : nullptr), q.primitives, dev.vsConstant(31)[0], dev.vsConstant(31)[1],
                         dev.vsConstant(31)[2], skinEligible(q, dev.vsConstant(31), lo), dynBlas_[key].maxIndex, skinJobs_.size());
        }
    }
    DynBlas& b = dynBlas_[key];
    if (b.id == 0) b.id = nextDynId_++;
    d3d9::Buffer* ib = q.indexBuffer;
    const bool index32 = ib->index32();
    const std::uint32_t isize = index32 ? 4u : 2u;
    if (!b.scanned) {
        // the highest index of the range (the capture's slot count; D3D9's minIndex / numVertices are not trusted)
        b.scanned = true;
        std::vector<std::uint8_t> idx(static_cast<std::size_t>(q.primitives) * 3 * isize);
        if (ib->readCpu(q.first * isize, static_cast<std::uint32_t>(idx.size()), idx.data())) {
            std::uint32_t m = 0;
            for (std::size_t i = 0; i < idx.size(); i += isize) {
                std::uint32_t v = 0;
                std::memcpy(&v, idx.data() + i, isize);
                m = std::max(m, v);
            }
            b.maxIndex = m;
        }
    }
    if (b.maxIndex == 0 || b.maxIndex >= (1u << 20)) return;
    const std::uint32_t slots = b.maxIndex + 1;
    ib->gpu(isize);
    const rhi::GpuAddr ibAddress = ib->gpuAddress();
    if (ibAddress.null()) return;
    // the skinning pass reads the draw's static vertex buffer by address
    rhi::GpuAddr vertexAddress;
    if (skin) {
        q.vertexBuffer->gpu(q.vertexStride);
        const rhi::GpuAddr vb = q.vertexBuffer->gpuAddress();
        const std::int64_t at = static_cast<std::int64_t>(q.vertexOffset) + static_cast<std::int64_t>(q.baseVertex) * q.vertexStride;
        if (!vb.null() && at >= 0) vertexAddress = vb.plus(at);
        // 14.15 c: the morph targets' streams (the same base vertex); a target whose stream has no address is left out when its weight is 0, else no skinning job
        for (std::uint32_t k = 0; k < 3 && !vertexAddress.null(); ++k) {
            if ((skinLayout.morphMask >> k & 1u) == 0) continue;
            d3d9::Buffer* mb = q.morphBuffer[k];
            mb->gpu(q.morphStride[k]);
            const rhi::GpuAddr ma = mb->gpuAddress();
            const std::int64_t mat = static_cast<std::int64_t>(q.morphOffset[k]) + static_cast<std::int64_t>(q.baseVertex) * q.morphStride[k];
            if (!ma.null() && mat >= 0) {
                skinLayout.morph[k] = ma.plus(mat).ref;
            } else if (std::fabs(dev.vsConstant(31)[k]) > 1e-6f) {
                vertexAddress = {};
            } else {
                skinLayout.morphMask &= ~(1u << k);
            }
        }
    }
    const bool useSkin = skin && !vertexAddress.null();
    if (mainView && !solid && !useSkin) return;
    const rhi::RingAlloc a = dev.game().allocCapture(16 + static_cast<std::uint64_t>(slots) * 32, 16);
    if (a.ptr == nullptr) return;
    // header: slots, the previous frame's capture of this draw (its vertex shader reads the previous positions: motion)
    // (bit 31 of the slots: a cascade's view, whose vertex shader's world position operand is captured instead of the clip position)
    std::uint32_t header[4] = {slots | ((mainView || useSkin) ? 0u : 0x80000000u), 0, 0, 0};
    if (solid && !useSkin) {
        // native.bone_motion=compare (frame-ownership.md 14.13): the solid-pass capture is the motion source: its vertex shader compares the bone path too (bit 30)
        const std::uint32_t bit = dev.boneCompareBit();
        header[0] |= bit;
        if (bit != 0) ++dev.boneStats.compareDraws;
    }
    if (mainView && !useSkin && !b.lastCapture.null() && b.lastCaptureEpoch + 1 == dev.game().memoryEpoch() && dev.game().memoryLive(b.lastCaptureEpoch)) {
        header[1] = b.lastCapture.low();
        header[2] = b.lastCapture.high();
        header[3] = b.lastSlots;
    }
    std::memcpy(a.ptr, header, 16);
    if (useSkin) {
        SkinJob j;
        j.vertices = vertexAddress.ref;
        j.out = a.rw();
        j.outKey = a.ref;
        j.slots = slots;
        j.stride = q.vertexStride;
        j.offsets = skinLayout.offsets;
        j.morphMask = skinLayout.morphMask;
        for (std::uint32_t k = 0; k < 3; ++k) {
            j.morph[k] = skinLayout.morph[k];
            j.morphOff[k] = skinLayout.morphOff[k];
            j.morphStride[k] = (skinLayout.morphMask >> k & 1u) != 0 ? q.morphStride[k] : 0u;
            j.morphWeight[k] = dev.vsConstant(31)[k];
        }
        // the bone matrices: c32 .. c231 of this draw's vertex shader constants
        const rhi::RingAlloc bones = dev.ring(200u * 16u, 16);
        if (bones.ptr == nullptr) return;
        std::memcpy(bones.ptr, dev.vsConstant(kInstanceDataBase), 200u * 16u);
        j.bones = bones.ref;
        if (skinVerify_) {
            // the vertex shader's own result for the same draw (the cascade view's capture variant), zeroed: slots it did not write have w = 0
            const rhi::RingAlloc ref = dev.game().allocCapture(16 + static_cast<std::uint64_t>(slots) * 32, 16);
            if (ref.ptr != nullptr) {
                std::uint32_t rh[4] = {slots | 0x80000000u, 0, 0, 0};
                std::memcpy(ref.ptr, rh, 16);
                std::memset(static_cast<std::uint8_t*>(ref.ptr) + 16, 0, static_cast<std::size_t>(slots) * 32);
                dev.requestVertexCapture(ref, false, d3d9::Device::CaptureBy::RtSkinVerify, d3d9::Device::captureKindOf(q));
                j.ref = ref.rw();
            }
        }
        skinJobs_.push_back(j);
    } else {
        // (census: a solid-pass draw without a skinning job of this frame, one kept for its motion, or a cascade's draw the skinning pass cannot take)
        const d3d9::Device::CaptureBy by = !solid ? d3d9::Device::CaptureBy::RtCascade : solidHasJob ? d3d9::Device::CaptureBy::RtSolidMotion : d3d9::Device::CaptureBy::RtSolidNoJob;
        dev.requestVertexCapture(a, false, by, d3d9::Device::captureKindOf(q));
    }
    // the draw's material (diffuse + uv map), resolved again when it changes (the solid pass's draws carry it)
    const std::uint64_t sig = RtMaterials::signature(q);
    if (solid && (b.material == 0 || b.sig != sig || frame >= b.resolved + 600)) {
        if (const std::uint32_t id = materials_.resolve(dev, q); id != 0) {
            if (b.material != 0) materials_.release(b.material);
            b.material = id;
            b.sig = sig;
            b.resolved = frame;
        }
    }
    DynDraw d{key, a.addr(), ibAddress.plus(static_cast<std::int64_t>(q.first) * isize), slots, q.primitives, index32, false};
    d.main = mainView && !useSkin;
    d.skin = useSkin;
    dyn_.push_back(d);
}

// the frame's captured characters -> one BLAS each: refit while the topology holds (30 times), else a full build
void RtScene::buildDynamic(rhi::CommandList& cl, std::uint64_t frame) {
    animatedKeys_.clear();
    if (frame % 120 == 0) dropDynamic(false, frame);
    // Per key the newest capture that ran: this frame's (the cascades' views before the main view, all of them at AfterOpaque),
    // else the previous frame's (its main-view solid pass; its ring memory lives one frame more)
    dynUse_.clear();
    if (!dynamic_) return;
    if (dynFrame_ != frame) rollDyn(frame);
    recordSkin(cl);
    // lat/8: the z pre-pass's tree jobs (this frame's wind) run before the refits; the solid pass's (trees the z pass did not show) at AfterOpaque as before
    recordTreeWind(cl);
    {
        std::unordered_set<std::uint64_t> taken;
        for (const DynDraw& d : dyn_) {
            if (taken.contains(d.key)) continue;
            const rhi::GpuRef asked = !d.requested.null() ? d.requested : d.capture.ref;
            if (!dev_.vertexCaptured(asked)) continue;
            taken.insert(d.key);
            dynUse_.push_back(d);
            dynUse_.back().built = false;
            ++iv_.capCurrent;
            if (d.tree) {
                ++iv_.treeCurrent;
                if (d.compute) ++iv_.treeCurrentCompute;
            }
            if (!d.tree) {
                ++iv_.charCurrent;
                if (d.skin) ++iv_.charSkinned;
            }
        }
        for (const DynDraw& d : dynPrev_) {
            if (taken.contains(d.key)) continue;
            const rhi::GpuRef asked = !d.requested.null() ? d.requested : d.capture.ref;
            if (!dev_.vertexCapturedPrev(asked)) continue;
            taken.insert(d.key);
            dynUse_.push_back(d);
            dynUse_.back().built = false;
            ++iv_.capPrevious;
            if (d.tree) {
                ++iv_.treePrevious;
                if (d.compute) ++iv_.treePreviousCompute;
            }
            if (!d.tree) ++iv_.charPrevious;
        }
        // the motion chain (the main view's vertex shader reads the previous main-view capture of the draw)
        for (const DynDraw& d : dyn_) {
            if (!d.main || d.tree) continue;
            const rhi::GpuRef asked = !d.requested.null() ? d.requested : d.capture.ref;
            if (!dev_.vertexCaptured(asked)) continue;
            DynBlas& b = dynBlas_[d.key];
            b.lastCapture = d.capture.ref;
            b.lastSlots = d.slots;
            b.lastCaptureEpoch = dynEpoch_;
        }
        for (const DynDraw& d : dynPrev_) {
            if (!d.main || d.tree) continue;
            DynBlas& b = dynBlas_[d.key];
            if (b.lastCaptureEpoch + 1 >= dynEpoch_ && !b.lastCapture.null()) continue;
            const rhi::GpuRef asked = !d.requested.null() ? d.requested : d.capture.ref;
            if (!dev_.vertexCapturedPrev(asked)) continue;
            b.lastCapture = d.capture.ref;
            b.lastSlots = d.slots;
            b.lastCaptureEpoch = dynEpoch_ - 1;
        }
    }
    if (dynUse_.empty()) return;
    rhi::Device* rd = dev_.rhi();
    // (the builds hold spans into `geoms`: no reallocation)
    std::vector<rhi::TriangleGeometry> geoms;
    std::vector<rhi::BlasBuild> builds;
    std::vector<std::size_t> which;
    std::vector<std::size_t> skippedRefits;
    geoms.reserve(dynUse_.size());
    builds.reserve(dynUse_.size());
    for (std::size_t i = 0; i < dynUse_.size(); ++i) {
        DynDraw& d = dynUse_[i];
        DynBlas& b = dynBlas_[d.key];
        rhi::TriangleGeometry g;
        g.vertexAddress = d.capture.plus(16).va;
        g.vertexStride = 32;
        g.vertexCount = d.slots;
        g.indexType = d.index32 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
        g.indexAddress = d.indices.va;
        g.indexCount = d.triangles * 3;
        g.opaque = true;
        const bool sameShape = b.as != nullptr && b.sizeTriangles == d.triangles && b.sizeSlots == d.slots && b.sizeIndex32 == d.index32;
        const bool update = b.built && sameShape && b.indices == d.indices && b.updates < 30;
        // the wind moves slowly: a tree's BLAS is refitted every other frame (staggered by its key), the BLAS of the frame before
        // stands in (its instance still takes the capture of this frame for the materials' vertex reads); a refit costs the
        // driver about a microsecond of command recording each, 100 trees in range are the bulk of the pass
        // (lat/8, Full with the wind compute: every tree every frame, a stand-in BLAS would be a frame old; the periodic rebuild below stays staggered)
        if (update && d.tree && !treePreActive() && ((frame + (d.key >> 7)) & 1u) != 0) {
            ++iv_.treeStaggered;
            skippedRefits.push_back(i);
            continue;
        }
        if (!sameShape) {
            // the structure is sized by the counts only: created again when they change (the old one goes with the frame being recorded)
            rhi::BlasDesc desc;
            desc.geometries = std::span<const rhi::TriangleGeometry>(&g, 1);
            desc.allowUpdate = true;
            desc.preferFastBuild = true;
            desc.name = "rt scene character";
            b.as = rd->createBlas(desc);
            b.built = false;
            if (b.as == nullptr) continue;
            b.sizeTriangles = d.triangles;
            b.sizeSlots = d.slots;
            b.sizeIndex32 = d.index32;
        }
        if (!update) {
            b.updates = 0;
        } else {
            ++b.updates;
        }
        geoms.push_back(g);
        builds.push_back({b.as.get(), std::span<const rhi::TriangleGeometry>(&geoms.back(), 1), update});
        which.push_back(i);
        b.slots = d.slots;
        b.triangles = d.triangles;
        b.indices = d.indices;
        b.lastFrame = frame;
        (update ? dynRefit_ : dynBuilt_) += 1;
    }
    for (std::size_t i : skippedRefits) {
        dynUse_[i].built = true;
        animatedKeys_.insert(dynUse_[i].key);
    }
    if (builds.empty()) return;
    // the vertex shaders' captures (the cascades' and the solid pass's draws) and the skinning pass's output -> the builds
    barrier(cl, VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
            VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, VK_ACCESS_2_SHADER_READ_BIT);
    {
        d3d9::RegionScope r(dev_, "rt.dynamic builds");
        cl.buildBlases(builds);
    }
    for (std::size_t i : which) {
        dynUse_[i].built = true;
        dynBlas_[dynUse_[i].key].built = true;
        if (dynUse_[i].tree) animatedKeys_.insert(dynUse_[i].key);
    }
}

// ---- characters skinned by compute ----------------------------------------------------------------------------------------------

void RtScene::setGpuSkinning(bool on, bool verify) {
    skinWanted_ = on;
    skinVerify_ = on && verify;
    if (!on) skinJobs_.clear();
}

// the pipeline builds in the background on first use; until it is ready the characters take the vertex shader captures
bool RtScene::skinReady() {
    if (!skinWanted_ || skinFailed_ || !dynamicSupported()) return false;
    if (skinReady_) return true;
    if (!skinStarted_) {
        skinStarted_ = true;
        rhi::Device* rdev = dev_.rhi();
        if (rdev == nullptr) {
            skinFailed_ = true;
            return false;
        }
        skinBuild_ = std::async(std::launch::async, [rdev]() {
            rhi::ComputePipelineDesc d;
            d.cs.spirv = shader::embedded::spirv("rt/rt_skin.comp");
            d.cs.dxil = shader::embedded::dxilOnDemand("rt/rt_skin.comp");
            d.name = "rt.skin";
            return rdev->createComputePipeline(d);
        });
        return false;
    }
    if (!skinBuild_.valid() || skinBuild_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return false;
    skinPipe_ = skinBuild_.get();
    if (!skinPipe_) {
        spdlog::error("rt: skin: the compute pipeline failed: characters keep the vertex shader captures");
        skinFailed_ = true;
        return false;
    }
    skinReady_ = true;
    spdlog::info("rt: skin: characters skinned by compute (bone matrices of the draws' vertex shader constants){}", skinVerify_ ? ", verifying against the capture variant" : "");
    return true;
}

void RtScene::destroySkin() {
    skinJobs_.clear();
    if (skinBuild_.valid()) skinBuild_.get();  // (a pipeline still being built is waited for; the RHI retires it with the device's frames)
    skinPipe_.reset();
    skinErr_.reset();
    skinReady_ = skinStarted_ = false;
}

// one dispatch for all of the frame's jobs (the frame's first skinned draws: z pre-pass and cascades), before the BLAS builds
void RtScene::recordSkin(rhi::CommandList& cl) {
    if (skinJobs_.empty()) return;
    if (!skinReady()) {
        skinJobs_.clear();
        return;
    }
    const std::uint32_t n = static_cast<std::uint32_t>(std::min<std::size_t>(skinJobs_.size(), 512));
    std::uint32_t chunks = 0;
    for (std::uint32_t i = 0; i < n; ++i) chunks += (skinJobs_[i].slots + 63) / 64;
    const rhi::RingAlloc t = dev_.ring(16 + 64ull * n + 48ull * n, 16);  // (4 uint4 per job, then a 3-uint4 morph block per job: rt_skin.comp.hlsl)
    if (t.ptr == nullptr) {
        skinJobs_.clear();
        return;
    }
    rhi::GpuRef errAddress;
    const std::uint32_t slot = dev_.frameSlot();
    if (skinVerify_) {
        if (skinErr_ == nullptr) {
            rhi::Device* rd = dev_.rhi();
            if (rd != nullptr) {
                skinErr_ = rd->createBuffer({16ull * rhi::kFramesInFlight, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, rhi::Memory::Readback, "rt skin verify"});
            }
            if (skinErr_ != nullptr) std::memset(skinErr_->map(), 0, 16ull * rhi::kFramesInFlight);
        }
        if (skinErr_ == nullptr) {
            skinVerify_ = false;
        } else if (skinErr_->map() != nullptr) {
            skinErr_->invalidate();
            auto* e = reinterpret_cast<std::uint32_t*>(static_cast<std::uint8_t*>(skinErr_->map()) + 16ull * slot);
            // this slot's previous frame has completed (Frames::begin waited for it)
            if (e[1] != 0 || e[2] != 0) {
                float maxErr = 0.0f;
                std::memcpy(&maxErr, &e[0], 4);
                skinVerifyCompared_ += e[1];
                skinVerifyMissing_ += e[2];
                skinVerifyMax_ = std::max(skinVerifyMax_, maxErr);
                const double now = dev_.secondsSinceCreate();
                if (now >= skinVerifyAt_ + 1.0) {
                    spdlog::info("rt: skin verify: {} vertices compared with the vertex shader's capture, max error {:.4f} units, {} slots the reference did not write",
                                 skinVerifyCompared_, skinVerifyMax_, skinVerifyMissing_);
                    skinVerifyCompared_ = skinVerifyMissing_ = 0;
                    skinVerifyMax_ = 0.0f;
                    skinVerifyAt_ = now;
                }
            }
            e[0] = e[1] = e[2] = e[3] = 0;
            skinErr_->flush();
            const std::array<std::uint32_t, 2> er = skinErr_->shaderRef(16ull * slot);
            errAddress = rhi::GpuRef::fromWords(er[0], er[1]);
        }
    }
    auto* head = static_cast<std::uint32_t*>(t.ptr);
    head[0] = n;
    head[1] = chunks;
    head[2] = errAddress.low();
    head[3] = errAddress.high();
    std::uint32_t* jobs = head + 4;
    std::uint32_t chunk = 0;
    for (std::uint32_t i = 0; i < n; ++i) {
        const SkinJob& j = skinJobs_[i];
        std::uint32_t* w = jobs + 16ull * i;
        w[0] = j.vertices.low();
        w[1] = j.vertices.high();
        w[2] = j.bones.low();
        w[3] = j.bones.high();
        w[4] = j.out.low();
        w[5] = j.out.high();
        w[6] = j.slots;
        w[7] = j.stride;
        w[8] = chunk;
        w[9] = 0;
        w[10] = j.ref.low();
        w[11] = j.ref.high();
        w[12] = j.offsets;
        w[13] = w[14] = w[15] = 0;
        // 14.15 c: the morph targets (rt_skin.comp.hlsl: the job's morph block after the job table)
        w[9] = j.morphMask;
        if (j.morphMask != 0) {
            const std::uint64_t at = 16 + 64ull * n + 48ull * i;
            std::uint32_t* m = static_cast<std::uint32_t*>(t.ptr) + at / 4;
            m[0] = j.morph[0].low();
            m[1] = j.morph[0].high();
            m[2] = j.morph[1].low();
            m[3] = j.morph[1].high();
            m[4] = j.morph[2].low();
            m[5] = j.morph[2].high();
            m[6] = j.morphStride[0] | (j.morphStride[1] << 8) | (j.morphStride[2] << 16);
            m[7] = j.morphOff[0] | (j.morphOff[1] << 8) | (j.morphOff[2] << 16);
            std::memcpy(&m[8], j.morphWeight, 3 * sizeof(float));
            m[11] = 0;
            const rhi::GpuRef mr = t.ref.plus(static_cast<std::int64_t>(at));
            w[13] = mr.low();
            w[14] = mr.high();
        }
        chunk += (j.slots + 63) / 64;
        skinVerticesTotal_ += j.slots;
        if (j.morphMask != 0) ++skinMorphTotal_;
    }
    {
        d3d9::RegionScope r(dev_, "rt.skin");
        // a reference capture written by a cascade's vertex shader (verify) before the compute reads it
        barrier(cl, VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
        dev_.game().captureAccess(cl, true);  // (D3D12: the capture pool in its write state)
        cl.bindPipeline(*skinPipe_);
        abi::SkinPush push{};
        push.h.frame = 0;
        push.table[0] = t.ref.low();
        push.table[1] = t.ref.high();
        cl.setPushConstants(&push, sizeof(push));
        cl.dispatch(chunks, 1, 1);
        dev_.game().captureAccess(cl, false);
    }
    for (std::uint32_t i = 0; i < n; ++i) dev_.markVertexCaptured(skinJobs_[i].outKey);
    skinJobsTotal_ += n;
    skinJobs_.clear();
    const double now = dev_.secondsSinceCreate();
    if (now >= skinLogAt_ + 5.0) {
        skinLogAt_ = now;
        spdlog::info("rt: skin: {} draws / {} vertices skinned by compute so far ({} this frame; {} draws with morph targets so far)", skinJobsTotal_, skinVerticesTotal_, n,
                     skinMorphTotal_);
    }
}

// ---- F4-5: SpeedTrees in the wind by compute (native.tree_wind, docs/research/frame-ownership.md 14.17) ----------------------------------------------------

TreeWindState treeWindState() { return {g_treeWindArmed.load(std::memory_order_relaxed), g_treeWindRequested.load(std::memory_order_relaxed), g_treeWindJobs.load(std::memory_order_relaxed), g_treeWindOwned.load(std::memory_order_relaxed)}; }

void RtScene::setTreeWind(int mode) {
    mode = std::clamp(mode, 0, 2);
    if (mode == treeWind_) return;
    static constexpr const char* kName[3] = {"off", "on", "compare"};
    spdlog::info("rt: tree wind: {} (the animated SpeedTrees' positions {})", kName[mode], mode == 0 ? "from the vertex shader capture" : mode == 1 ? "by compute, no capture" : "by compute, compared with the capture of the composed draws");
    treeWind_ = mode;
    if (mode == 0) {
        treeJobs_.clear();
        g_treeWindArmed = false;
    } else if (treeWindReady_) {
        g_treeWindArmed = true;
    }
}

// the pipeline builds in the background on first use; until it is ready the animated trees take the vertex shader captures (and stay composed)
bool RtScene::treeWindReady() {
    if (treeWind_ == 0 || treeWindFailed_) return false;
    if (treeWindReady_) return true;
    if (!treeWindStarted_) {
        treeWindStarted_ = true;
        g_treeWindRequested = true;
        rhi::Device* rdev = dev_.rhi();
        if (rdev == nullptr) {
            treeWindFailed_ = true;
            return false;
        }
        treeWindBuild_ = std::async(std::launch::async, [rdev]() {
            rhi::ComputePipelineDesc d;
            d.cs.spirv = shader::embedded::spirv("rt/rt_tree_wind.comp");
            d.cs.dxil = shader::embedded::dxilOnDemand("rt/rt_tree_wind.comp");
            d.name = "rt.tree_wind";
            return rdev->createComputePipeline(d);
        });
        return false;
    }
    if (!treeWindBuild_.valid() || treeWindBuild_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return false;
    treeWindPipe_ = treeWindBuild_.get();
    if (!treeWindPipe_) {
        spdlog::error("rt: tree wind: the compute pipeline failed: the animated SpeedTrees keep the vertex shader captures");
        treeWindFailed_ = true;
        return false;
    }
    treeWindReady_ = true;
    g_treeWindArmed = treeWind_ != 0;
    spdlog::info("rt: tree wind: compute pipeline ready");
    return true;
}

void RtScene::destroyTreeWind() {
    treeJobs_.clear();
    if (treeWindBuild_.valid()) treeWindBuild_.get();
    treeWindPipe_.reset();
    treeWindErr_.reset();
    treeWindReady_ = treeWindStarted_ = treeWindFailed_ = false;
    g_treeWindArmed = false;
    g_treeWindRequested = false;
}

const RtScene::TreeLayoutEntry& RtScene::treeLayout(const d3d9::ReplaceQuery& q) {
    static const TreeLayoutEntry kNone{};
    if (q.decl == nullptr || q.tag == nullptr) return kNone;
    // (the z pre-pass tags carry more than the op in the high bits, e.g. 4915201 = 0x4B0001: the op is the low half)
    const std::uint32_t od = q.tag->opDesc & 0xFFFFu;
    const std::uint32_t op = od > 1 ? 2u : od;
    const std::uint64_t key = q.decl->id() * 4 + op;
    auto [it, fresh] = treeLayouts_.try_emplace(key);
    if (!fresh) return it->second;
    std::vector<treewind::Element> els;
    std::string d;
    for (const d3d9::VertexElement& e : q.decl->elements()) {
        if (e.stream == d3d9::kDeclEndStream) break;
        els.push_back({e.stream, e.offset, e.type, e.usage, e.usageIndex});
        d += std::format(" {}{}@{}+{}:t{}", e.usage, e.usageIndex, e.stream, e.offset, e.type);
    }
    const treewind::Layout l = treewind::layoutOf(els, od);
    TreeLayoutEntry& t = it->second;
    t.ok = l.ok && q.vertexStride >= 12 && q.vertexStride % 4 == 0 && q.vertexOffset % 4 == 0;
    t.cls = l.cls;
    std::memcpy(t.words, l.words, sizeof(t.words));
    // (every word's offset must be 4-byte aligned: the compute reads words)
    for (std::uint32_t w : t.words) {
        if (w != treewind::kAbsent && (w & 3u) != 0) t.ok = false;
    }
    static constexpr const char* kCls[3] = {"wind only (branches / fronds)", "leaf mesh", "leaf cards"};
    spdlog::info("rt: tree wind: declaration [{} ] (stride {}, op {}) -> {}", d, q.vertexStride, q.tag->opDesc,
                 t.ok ? kCls[t.cls] : std::format("NOT taken ({})", l.why != nullptr ? l.why : "stride / offset alignment"));
    if (treeLayouts_.size() > 4096) treeLayouts_.clear();  // (declarations live with the device: a bound, not a cache policy)
    return t;
}

// one dispatch for the frame's tree jobs (every observation of the main view's solid pass, composed draws and owned runs), at AfterOpaque: the same frame the
// capture would have run in, so the next frame's refit (buildDynamic: the previous frame's captures) takes the outputs unchanged
void RtScene::recordTreeWind(rhi::CommandList& cl) {
    if (treeJobs_.empty()) return;
    if (treeJobsEpoch_ != dev_.game().memoryEpoch() || treeWind_ == 0 || !treeWindReady()) {
        tw_.dropped += treeJobs_.size();
        treeJobs_.clear();
        return;
    }
    const std::uint32_t n = static_cast<std::uint32_t>(std::min<std::size_t>(treeJobs_.size(), 1024));
    std::uint32_t chunks = 0;
    for (std::uint32_t i = 0; i < n; ++i) chunks += (treeJobs_[i].slots + 63) / 64;
    const rhi::RingAlloc t = dev_.ring(treewind::kHeadBytes + treewind::kJobWords * 4ull * n, 16);
    if (t.ptr == nullptr || chunks == 0) {
        tw_.ringFull += treeJobs_.size();
        treeJobs_.clear();
        return;
    }
    bool compare = false;
    for (std::uint32_t i = 0; i < n && !compare; ++i) compare = !treeJobs_[i].ref.null();
    rhi::GpuRef errAddress;
    if (treeWind_ == 2) {
        const std::uint32_t slot = dev_.frameSlot();
        if (treeWindErr_ == nullptr) {
            if (rhi::Device* rd = dev_.rhi(); rd != nullptr) {
                treeWindErr_ = rd->createBuffer({treewind::kErrBytes * rhi::kFramesInFlight, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, rhi::Memory::Readback, "rt tree wind compare"});
            }
            if (treeWindErr_ != nullptr && treeWindErr_->map() != nullptr) std::memset(treeWindErr_->map(), 0, treewind::kErrBytes * rhi::kFramesInFlight);
        }
        if (treeWindErr_ != nullptr && treeWindErr_->map() != nullptr) {
            treeWindErr_->invalidate();
            auto* e = reinterpret_cast<std::uint32_t*>(static_cast<std::uint8_t*>(treeWindErr_->map()) + treewind::kErrBytes * slot);
            // this slot's previous frame has completed (Frames::begin waited for it)
            float maxErr = 0.0f;
            std::memcpy(&maxErr, &e[0], 4);
            tw_.maxErr = std::max(tw_.maxErr, maxErr);
            tw_.compared += e[1];
            tw_.missing += e[2];
            tw_.over01 += e[3];
            tw_.over1 += e[4];
            for (int c = 0; c < 3; ++c) {
                float m = 0.0f;
                std::memcpy(&m, &e[5 + c], 4);
                tw_.clsMax[c] = std::max(tw_.clsMax[c], m);
            }
            std::memset(e, 0, treewind::kErrBytes);
            treeWindErr_->flush();
            if (compare) {
                const std::array<std::uint32_t, 2> er = treeWindErr_->shaderRef(treewind::kErrBytes * slot);
                errAddress = rhi::GpuRef::fromWords(er[0], er[1]);
            }
        }
    }
    auto* head = static_cast<std::uint32_t*>(t.ptr);
    head[0] = n;
    head[1] = chunks;
    head[2] = errAddress.low();
    head[3] = errAddress.high();
    std::uint32_t* jobs = head + 4;
    std::uint32_t chunk = 0;
    for (std::uint32_t i = 0; i < n; ++i) {
        const TreeJob& j = treeJobs_[i];
        std::uint32_t* w = jobs + static_cast<std::size_t>(treewind::kJobWords) * i;
        w[0] = j.vertices.low();
        w[1] = j.vertices.high();
        w[2] = j.consts.low();
        w[3] = j.consts.high();
        w[4] = j.out.low();
        w[5] = j.out.high();
        w[6] = j.slots;
        w[7] = j.stride;
        w[8] = chunk;
        w[9] = j.cls;
        w[10] = j.ref.low();
        w[11] = j.ref.high();
        std::memcpy(w + 12, j.words, sizeof(j.words));
        chunk += (j.slots + 63) / 64;
        tw_.vertices += j.slots;
    }
    {
        d3d9::RegionScope r(dev_, "rt.tree_wind");
        // compare: the reference captures were written by the solid pass's vertex shaders before the compute reads them
        barrier(cl, VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
        dev_.game().captureAccess(cl, true);  // (D3D12: the capture pool in its write state)
        cl.bindPipeline(*treeWindPipe_);
        abi::SkinPush push{};
        push.h.frame = 0;
        push.table[0] = t.ref.low();
        push.table[1] = t.ref.high();
        cl.setPushConstants(&push, sizeof(push));
        cl.dispatch(chunks, 1, 1);
        dev_.game().captureAccess(cl, false);
        // the outputs -> a scene built at AfterOpaque of this frame (no z pre-pass) / the next frame's refits (their own barrier covers compute writes too)
        barrier(cl, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
    }
    for (std::uint32_t i = 0; i < n; ++i) dev_.markVertexCaptured(treeJobs_[i].outKey);
    tw_.jobs += n;
    tw_.dropped += treeJobs_.size() - n;
    ++tw_.dispatches;
    treeJobs_.clear();
}

// characters not seen for 2 s (all: off / deactivated): BLAS + material released
void RtScene::dropDynamic(bool all, std::uint64_t frame) {
    for (auto it = dynBlas_.begin(); it != dynBlas_.end();) {
        DynBlas& b = it->second;
        if (!all && b.lastFrame + 120 >= frame) {
            ++it;
            continue;
        }
        if (b.material != 0) materials_.release(b.material);
        it = dynBlas_.erase(it);  // (its structure goes with the frame being recorded)
    }
    if (all) {
        dyn_.clear();
        dynPrev_.clear();
        dynUse_.clear();
    }
}

// ---- the pass ----------------------------------------------------------------------------------------------------------------

void RtScene::record(d3d9::PassContext& ctx) {
    if (ctx.mainView != 1 || !active_ || failed_) return;
    if (builtFrame_ == dev_.frameValue()) return;  // built at the z pre-pass already
    builtFrame_ = dev_.frameValue();
    if (!ensureResources()) return;
    const auto t0 = std::chrono::steady_clock::now();
    d3d9::Device& frames = dev_;
    const std::uint32_t slot = frames.frameSlot();
    const std::uint64_t frame = dev_.frameValue();
    const double now = dev_.secondsSinceCreate();
    RhiScope rs(dev_, ctx.cmd);
    if (!rs) return;
    rhi::CommandList& cl = rs.cl();
    // (the barriers before every build and after it, also the one that protects the scratch pool and the TLAS of this slot from earlier
    // submissions' builds and ray queries, are the RHI's: CommandList::buildBlases / buildTlasAt)

    // the camera of this frame's main view
    const auto& cam = dev_.camera().valid ? dev_.camera() : dev_.lastCamera();
    const float camera[3] = {cam.position[0], cam.position[1], cam.position[2]};
    tableMaintain(frame);
    registry_.age(camera, frame, now, limits_, [this](std::uint64_t id) -> const rt::Aabb* {
        const Blas* b = findBlas(id);
        return b != nullptr && b->bounds.valid() ? &b->bounds : nullptr;
    });
    evictOverBudget();
    if (budgetBytes_ != 0 && frame % 16 == 0) {
        // the memory limit (rt.memory_budget): over it the ladder tightens and far originals are given up; well under it it relaxes again
        const std::uint64_t total = asBytes();
        if (total > budgetBytes_) {
            budgetScale_ = std::max(0.08f, budgetScale_ * 0.85f);
            applyLodEffective();
            releaseOriginals(budgetBytes_ / 10 * 9);
        } else if (total < budgetBytes_ / 10 * 8 && budgetScale_ < 1.0f) {
            budgetScale_ = std::min(1.0f, budgetScale_ * 1.05f);
            applyLodEffective();
        }
    }
    if (frame % 300 == 0) {
        std::erase_if(blendedKeys_, [&](const auto& e) { return e.second + kOpaqueRecent < frame; });
        std::erase_if(layers_, [&](auto& e) {
            if (e.second.seen + kOpaqueRecent >= frame) return false;
            if (e.second.material != 0) materials_.release(e.second.material);
            return true;
        });
    }
    const double msPre = msSince(t0);  // (14.22: the slow pass line names its parts)
    {
        d3d9::RegionScope r(dev_, "rt.compact");
        processCompactions(cl, slot);
    }
    const double msCompact = msSince(t0) - msPre;
    {
        d3d9::RegionScope r(dev_, "rt.blas builds");
        buildPending(cl, slot);
    }
    const double msBuilds = msSince(t0) - msPre - msCompact;
    if ((lodRangeUnits_ > 0.0f && lodBias_ > 0) || !proxyJobs_.empty()) {
        d3d9::RegionScope r(dev_, "rt.lod proxies");
        buildProxies(cl);
    }
    {
        d3d9::RegionScope r(dev_, "rt.dynamic");
        buildDynamic(cl, frame);
    }
    const double msDynamic = msSince(t0) - msPre - msCompact - msBuilds;

    const double msLod0 = msSince(t0);
    // characters built this frame (setDynamic) after the world's instances
    std::uint32_t dynCount = 0;
    for (const DynDraw& d : dynUse_) dynCount += d.built ? 1u : 0u;
    dynCount = std::min(dynCount, tlas_[slot].capacity / 8);
    // the instances and their geometry records (one geometry per BLAS: record index = instanceCustomIndex)
    const auto& list = registry_.instances();
    if (frame % 16 == 0) {
        // the registry's ghosts of volatile ranges (the TLAS skips them anyway): dropped
        registry_.removeIf([&](const rt::Registry::Instance& in) {
            const Blas* b = blasOf(in);
            return b != nullptr && !in.pinned && b->volatileUntil >= frame && in.lastFrame + 4 * kVolatileKeep < frame;
        });
    }
    // level of detail (docs/research/rt-lod.md): each instance's rung (0 the engine's draw, 1 the proxy, 2 the box) with hysteresis,
    // from its distance; only static opaque instances of a built BLAS whose per-triangle materials are not needed move off rung 0
    const bool lodOn = lodActive() && cam.valid;
    nearBlas_.clear();
    const float proxyRange = lodRangeUnits_ > 0.0f && lodBias_ > 0 ? lodRangeUnits_ : 0.0f;
    if (lodOn) {
        const float nearest = std::min(proxyRange > 0.0f ? proxyRange : 3.0e38f, lodFarUnits_ > 0.0f ? lodFarUnits_ : 3.0e38f) * 0.8f;
        for (rt::Registry::Instance& in : registry_.instancesMutable()) {
            if (!in.sphereValid) {
                in.lod = 0;
                nearBlas_.insert(in.blas);
                continue;
            }
            const float dx = in.sphere.c[0] - camera[0], dy = in.sphere.c[1] - camera[1], dz = in.sphere.c[2] - camera[2];
            const float d = std::max(0.0f, std::sqrt(dx * dx + dy * dy + dz * dz) - in.sphere.r);
            if (in.lod == 0 && d < nearest) {
                nearBlas_.insert(in.blas);
                if (released_ != 0) {
                    if (Blas* rb = blasOf(in); rb != nullptr && rb->released) requestRebuild(*rb);
                }
                continue;
            }
            Blas* b = blasOf(in);
            if (b == nullptr || !lodEligible(*b) || (in.flags & abi::kRtRecordAlphaTested) != 0) {
                in.lod = 0;
                nearBlas_.insert(in.blas);
                continue;
            }
            const RtMaterial* m = in.material != 0 ? materials_.get(in.material) : nullptr;
            if (m == nullptr || m->dead) m = bestMaterial(*b);
            if (m != nullptr && m->masked) {
                in.lod = 0;
                nearBlas_.insert(in.blas);
                continue;
            }
            // a box only for bounded objects (a cliff, the terrain or a level mesh is no box)
            const bool boxOk = lodFarUnits_ > 0.0f && b->bounds.valid() && in.sphere.r <= kBoxMaxRadius && b->triangles >= kBoxMinTriangles;
            in.lod = static_cast<std::uint8_t>(rt::lod::rungFor(in.lod, d, proxyRange, boxOk ? lodFarUnits_ : 0.0f));
            if (in.lod == 2 && !boxOk) in.lod = proxyRange > 0.0f ? 1 : 0;
            if (in.lod == 0) {
                nearBlas_.insert(in.blas);
                if (b->released) requestRebuild(*b);
            }
        }
    }
    if (!lodOn && released_ != 0) {
        // the ladder is off (or no camera): every released original comes back
        for (auto& [id, rb] : blas_) {
            if (rb.released) requestRebuild(rb);
        }
    }
    const std::vector<std::uint32_t> chosen = rt::selectForTlas(list, camera, tlas_[slot].capacity - dynCount, [this, frame, &camera](const rt::Registry::Instance& in) {
        const Blas* b = blasOf(in);
        // an object the cascades draw at another level of detail than the main view: the main view's
        if (b == nullptr || (b->state != BlasState::Built && !b->rebuild) || registry_.supersededBy(in, viewBit(View::Main))) return false;
        if (b->animatedOnly) return false;
        // far away and tiny: not part of the scene (rung 2 only)
        if (in.lod == 2 && in.sphereValid) {
            const float dx = in.sphere.c[0] - camera[0], dy = in.sphere.c[1] - camera[1], dz = in.sphere.c[2] - camera[2];
            if (rt::lod::tooSmall(in.sphere.r, std::sqrt(dx * dx + dy * dy + dz * dz))) {
                ++lastSkippedTiny_;
                return false;
            }
        }
        // an animated SpeedTree stands in for its rest-pose instance (the wind: observeTree)
        if (!animatedKeys_.empty() && animatedKeys_.contains(in.key)) return false;
        // volatile ranges (churning instances): only what was seen in the last frames, the stale ones are ghosts of earlier places
        if (b->volatileUntil >= frame && !in.pinned && in.lastFrame + kVolatileKeep < frame) return false;
        // an instance known only through an overlay material (caustics, a blended untextured wet-sand strip) lies on another
        // surface: left out (its coplanar hits would speckle the base)
        if (in.material != 0) {
            for (const Blas::MaterialSlot& m : b->materials) {
                if (m.id == in.material) return !m.overlay;
            }
        }
        // no own material: the BLAS's best, unless it has only overlays
        return b->materials.empty() || std::any_of(b->materials.begin(), b->materials.end(), [](const auto& m) { return !m.overlay; });
    });
    const std::uint32_t worldCount = std::min<std::uint32_t>(static_cast<std::uint32_t>(chosen.size()), tlas_[slot].capacity - dynCount);
    const std::uint32_t n = worldCount + dynCount;
    const double msSelect = msSince(t0);
    // frame-ownership.md 14.43 (native.rt_gpu_build): the instances + records written by a compute pass from the persistent tables; the CPU path below stays the
    // reference (check / digest / debug-content frames compose it too) and the A/B arm
    bool gpu = false;
    if (gpuOn_) {
        gpu_.inputSlots.tick(frame);
        gpu_.blasSlots.tick(frame);
        gpu_.matSlots.tick(frame);
        gpu = gpu_.ready(dev_, tlas_[slot].capacity);
        if (!gpu) ++gpu_.stats.notReady;
        gpu_.collect(dev_);
        if (frame % 64 == 0) gpuAgeMaterials(frame);
        g_gpuDiffering.store(gpu_.totalDiffering, std::memory_order_relaxed);
        g_gpuCompared.store(gpu_.stats.compares, std::memory_order_relaxed);
    }
    if (!gpu) ++gpu_.stats.cpuFrames;
    const bool gpuCheck = gpu && gpuscene::periodic(frame, kRecordCheck);
    const bool digestFrame = (f81On_ || f81TlasAlways_) && (gpuscene::periodic(frame, kRecordCheck) || gpuscene::periodic(frame + 1, kRecordCheck));
    // the contents for diagnostics (rt.debug's probes) while a debug view is on
    std::vector<Entry>* content = nullptr;
    if (keepContents_) {
        if (contents_.size() >= 4) contents_.pop_front();
        contents_.emplace_back(frame, std::vector<Entry>{});
        content = &contents_.back().second;
        content->reserve(n);
    }
    // compose the CPU path's instance + record (the CPU arm, and in the GPU arm the reference of check / digest / debug frames)
    const bool ref = !gpu || digestFrame || gpuCheck || content != nullptr;
    const bool useRows = gpu && !ref;  // material fields from the table's rows (stamp-checked), not evaluated again
    rhi::RingAlloc ia{}, ra{};
    VkAccelerationStructureInstanceKHR* insts = nullptr;
    abi::RtGeometryRecord* recs = nullptr;
    if (!gpu) {
        ia = frames.ring(std::max<std::uint64_t>(n, 1) * sizeof(VkAccelerationStructureInstanceKHR), 16);
        ra = frames.ring(std::max<std::uint64_t>(n, 1) * sizeof(abi::RtGeometryRecord), 16);
        if (ia.ptr == nullptr || ra.ptr == nullptr) {
            dev_.setRtScene({});
            return;
        }
        insts = static_cast<VkAccelerationStructureInstanceKHR*>(ia.ptr);
        recs = static_cast<abi::RtGeometryRecord*>(ra.ptr);
    } else {
        gpuEntries_.clear();
        gpuLiterals_.clear();
        gpuEntries_.reserve(n);
        if (ref) {
            refInst_.clear();
            refRec_.clear();
            refInst_.reserve(n);
            refRec_.reserve(n);
        }
    }
    fieldsMemo_.clear();
    digestSrc_.clear();
    const auto tw0 = std::chrono::steady_clock::now();
    std::uint64_t triangles = 0;
    std::uint64_t textured = 0, untextured = 0, cutOut = 0, segmented = 0, speedTrees = 0, glassCount = 0;
    std::vector<abi::RtMaterialSegment> segs;              // the frame's segment table
    std::vector<std::pair<std::uint32_t, std::uint32_t>> segRecords;  // record -> its first segment
    // level of detail: instances beyond the range are traced through their BLAS's proxy; the stats snapshot by distance band
    const bool snap = std::chrono::steady_clock::now() - lastLog_ >= std::chrono::seconds(5);
    std::unordered_map<std::uint64_t, std::uint8_t> nearestBand;
    std::uint64_t characterTriangles = 0;
    std::uint64_t animatedTreeTriangles = 0;
    if (snap) {
        for (BandStat& s : bands_) s = {};
        bandsValid_ = true;
    }
    // the material fields of `m` (id `id`) this frame: the table row's (GPU arm off the reference frames) or evaluated (memo per frame)
    const auto fieldsFor = [&](std::uint32_t id, const RtMaterial* m) -> const MaterialFields& {
        if (useRows) {
            if (const GpuMat* g = gpuMaterial(id, m, frame, false)) return g->f;
        }
        return fieldsOf(m);
    };
    auto& mutableList = registry_.instancesMutable();
    for (std::uint32_t k = 0; k < worldCount; ++k) {
        if ((ws37Off() & 2u) == 0 && k + 6 < worldCount) {
            // WS37: the instances come in selection order (scattered in the registry): the next ones' records, and the input row of the one after
            prefetchLine(&mutableList[chosen[k + 6]]);
            if (gpu && k + 3 < worldCount) {
                const std::uint32_t gs = mutableList[chosen[k + 3]].gpuSlot;
                if (gs != rtbuild::kNone) prefetchLine(&gpu_.inputs.shadow()[gs]);
            }
        }
        rt::Registry::Instance& in = mutableList[chosen[k]];
        Blas& b = *blasOf(in);
        // the material (M9 P2): the bindless slots of this frame (a texture that died is gone from the entry)
        std::uint32_t matId = in.material;
        const RtMaterial* m = in.material != 0 ? materials_.get(in.material) : nullptr;
        if (m == nullptr || m->dead) {
            matId = bestMaterialId(b);
            m = matId != 0 ? materials_.get(matId) : nullptr;
        }
        if (m == nullptr) matId = 0;
        // GPU arm: the material's row (validated against its stamp once per frame; on reference frames also against a fresh evaluation)
        const GpuMat* gm = gpu ? gpuMaterial(matId, m, frame, ref) : nullptr;
        const MaterialFields& mf = useRows && gm != nullptr ? gm->f : fieldsOf(m);
        const std::uint32_t albedoTex = mf.albedoTex;
        const std::uint32_t opacityTex = mf.opacityTex;
        // alpha-tested (the draw's alpha test, fronds, a masked material) and something to test against: non-opaque
        const bool wantsCut = (in.flags & abi::kRtRecordAlphaTested) != 0 || (m != nullptr && m->masked);
        const bool alpha = wantsCut && m != nullptr && opacityTex != 0 && (m->uvSet & abi::kRtUvOpacityOpaque) == 0;
        (albedoTex != 0 ? textured : untextured) += 1;
        speedTrees += (in.flags & abi::kRtRecordSpeedTree) != 0 ? 1 : 0;
        cutOut += alpha ? 1 : 0;
        const bool glass = (in.flags & abi::kRtRecordGlass) != 0 && !glassConsumers_.empty();
        glassCount += glass ? 1 : 0;
        // a range without a main-view material of its own (a cascade's merged level-mesh range): per-triangle materials from
        // the main view's sub-ranges inside it
        std::uint32_t segCount = 0;
        const bool strong = std::any_of(b.materials.begin(), b.materials.end(), [](const auto& ms) { return ms.rank >= 3 && !ms.overlay; });
        if (!strong && b.key.primitives >= 64 && b.key.strip == 0) {
            if (b.segmentsFrame == 0 || frame >= b.segmentsFrame + 60) {
                refreshSegments(b);
                b.segmentsFrame = frame;
            }
            if (!b.segments.empty()) {
                segRecords.emplace_back(k, static_cast<std::uint32_t>(segs.size()));
                const std::uint32_t recAlpha = recordAlpha(in.flags, in.data, m) & 0xFFFFu;
                for (const Blas::Segment& seg : b.segments) {
                    const Blas* sub = seg.blas != 0 ? findBlas(seg.blas) : nullptr;
                    std::uint32_t smId = sub != nullptr ? bestMaterialId(*sub) : seg.material;
                    const RtMaterial* sm = smId != 0 ? materials_.get(smId) : nullptr;
                    if (sm == nullptr) smId = 0;
                    const MaterialFields& sf = fieldsFor(smId, sm);
                    abi::RtMaterialSegment e{};
                    e.firstPrimitive = seg.firstPrimitive;
                    e.primitiveCount = seg.primitiveCount;
                    e.albedoTex = sf.albedoTex;
                    e.albedoSampler = sf.albedoSampler;
                    e.alpha = recAlpha | (sf.packLod << abi::kRtAlphaPackLodShift);
                    e.uvSet = sf.uvSet;
                    e.packWord = sf.packWord;
                    std::memcpy(e.uvMap, sf.uvMap, sizeof(e.uvMap));
                    segs.push_back(e);
                }
                segCount = static_cast<std::uint32_t>(b.segments.size());
                ++segmented;
            }
        }
        // the distance of the instance's bounding sphere from the camera (world units)
        float distance = 0.0f;
        if (in.sphereValid && cam.valid) {
            const float dx = in.sphere.c[0] - camera[0], dy = in.sphere.c[1] - camera[1], dz = in.sphere.c[2] - camera[2];
            distance = std::max(0.0f, std::sqrt(dx * dx + dy * dy + dz * dz) - in.sphere.r);
        } else if (cam.valid) {
            const float dx = in.rows[3] - camera[0], dy = in.rows[7] - camera[1], dz = in.rows[11] - camera[2];
            distance = std::sqrt(dx * dx + dy * dy + dz * dz);
        }
        std::uint32_t instTriangles = b.triangles;
        bool proxied = false, boxed = false;
        float boxRows[12]{};
        const bool noOriginal = b.as == nullptr;
        if (lodOn && (in.lod != 0 || noOriginal)) {
            std::uint8_t rung = in.lod;
            if (noOriginal) rung = rung == 1 && b.proxy.state == Blas::Proxy::State::Built ? 1 : 2;  // coming back / released: whatever stands in
            if ((alpha || segCount != 0) && !noOriginal) {
                in.lod = 0;  // (cut-outs and per-triangle materials index the original's triangles)
            } else if (rung == 1) {
                if (b.proxy.state == Blas::Proxy::State::None) queueProxy(b);
                if (b.proxy.state == Blas::Proxy::State::Built && b.proxy.level == static_cast<std::uint32_t>(lodBias_)) {
                    instTriangles = b.proxy.triangles;
                    proxied = true;
                }
            } else if (ensureBox(cl)) {
                // the object's oriented bounding box: the unit cube scaled to the object-space AABB (shrunk a little; a tree's thin
                // hull: its longest axis is up) under the instance's rows: A' = A diag(h), t' = A c + t
                const rt::Aabb& bb = b.bounds;
                float c[3], h[3];
                int tall = 0;
                for (int a2 = 0; a2 < 3; ++a2) {
                    c[a2] = 0.5f * (bb.min[a2] + bb.max[a2]);
                    h[a2] = 0.5f * (bb.max[a2] - bb.min[a2]) * kBoxShrink;
                    if (bb.max[a2] - bb.min[a2] > bb.max[tall] - bb.min[tall]) tall = a2;
                }
                if ((in.flags & abi::kRtRecordSpeedTree) != 0) {
                    for (int a2 = 0; a2 < 3; ++a2) h[a2] *= a2 == tall ? 1.0f : kTreeThin;
                }
                for (int row = 0; row < 3; ++row) {
                    const float* A = &in.rows[row * 4];
                    for (int col = 0; col < 3; ++col) boxRows[row * 4 + col] = A[col] * h[col];
                    boxRows[row * 4 + 3] = A[0] * c[0] + A[1] * c[1] + A[2] * c[2] + A[3];
                }
                instTriangles = 12;
                boxed = true;
            }
        }
        // the GPU arm's entry: the instance's input slot (its BLAS row, material row, flags, box rows) + this frame's choices
        std::uint32_t inputSlot = rtbuild::kNone;
        if (gpu && gm != nullptr) {
            const std::uint32_t row = gpuBlasRow(b, frame);
            if (row != rtbuild::kNone) inputSlot = gpuInput(in, row, gm->slot, boxed ? boxRows : nullptr);
        }
        const bool cpuCompose = ref || inputSlot == rtbuild::kNone;
        VkAccelerationStructureInstanceKHR vi{};
        abi::RtGeometryRecord r{};
        if (cpuCompose) {
            std::memcpy(vi.transform.matrix, in.rows.data(), sizeof(vi.transform.matrix));
            vi.instanceCustomIndex = k;
            vi.mask = glass ? abi::kRtMaskGlass : alpha ? abi::kRtMaskAlphaTested : abi::kRtMaskOpaque;
            vi.instanceShaderBindingTableRecordOffset = 0;
            vi.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR |
                       (alpha ? VK_GEOMETRY_INSTANCE_FORCE_NO_OPAQUE_BIT_KHR : VK_GEOMETRY_INSTANCE_FORCE_OPAQUE_BIT_KHR);
            vi.accelerationStructureReference = b.as != nullptr ? b.as->address() : 0;  // (released: replaced below by the proxy or the box)
            const rt::BlasKey& key = b.key;
            split(b.vbAddress.plus(static_cast<std::int64_t>(key.vertexOffset) + static_cast<std::int64_t>(key.baseVertex) * key.stride).ref, r.vertices);
            split(key.strip != 0 ? addrOf(*b.listIndices).ref : b.ibAddress.plus(static_cast<std::int64_t>(key.first) * (key.index32 != 0 ? 4u : 2u)).ref,
                  r.indices);
            r.stride = key.stride;
            r.flags = (in.flags & ~abi::kRtRecordAlphaTested) | (alpha ? abi::kRtRecordAlphaTested : 0u) |
                      (((in.data >> 16) & 0xFFu) << abi::kRtRecordKindShift);
            r.normal = b.layout.normal;
            r.texcoord0 = b.layout.texcoord0;
            r.texcoord1 = b.layout.texcoord1;
            r.texcoord6 = b.layout.texcoord6;
            r.color0 = b.layout.color0;
            r.instanceId = in.id;
            r.alpha = recordAlpha(in.flags, in.data, m) | (mf.packLod << abi::kRtAlphaPackLodShift);
            r.albedoTex = mf.albedoTex;
            r.albedoSampler = mf.albedoSampler;
            r.packWord = mf.packWord;
            r.uvSet = mf.uvSet;
            std::memcpy(r.uvMap, mf.uvMap, sizeof(r.uvMap));
            if (segCount != 0) {
                r.segmentCount = segCount;
                r.flags |= abi::kRtRecordSegmented;
            }
            if (proxied) {
                vi.accelerationStructureReference = b.proxy.as->address();
                split(addrOf(*b.proxy.indices).ref, r.indices);
            } else if (boxed) {
                std::memcpy(vi.transform.matrix, boxRows, sizeof(vi.transform.matrix));
                vi.accelerationStructureReference = box_.as->address();
                const rhi::GpuAddr base = addrOf(*box_.buffer);
                split(base.ref, r.vertices);
                split(base.plus(96).ref, r.indices);
                r.stride = 12;
                r.flags &= ~(abi::kRtRecordIndex32 | abi::kRtRecordAlphaTested | abi::kRtRecordSpeedTree | abi::kRtRecordInstanced);
                r.normal = r.texcoord0 = r.texcoord1 = r.texcoord6 = r.color0 = abi::kRtAttribAbsent;
                r.albedoTex = 0;
                r.alpha = 8u;
                r.uvSet = abi::kRtUvNoTexture | abi::kRtUvOpacityOpaque;
                std::memset(r.uvMap, 0, sizeof(r.uvMap));
                const std::uint32_t colour = rtbuild::kBoxColour;  // a neutral stone / earth grey-brown (the box has no texture coordinates)
                std::memcpy(&r.uvMap[0][3], &colour, 4);
            }
        }
        if (!gpu) {
            // (written once, at the end: the ring is write-combined upload memory, never read back)
            insts[k] = vi;
            recs[k] = r;
        } else {
            rtbuild::Entry e{};
            if (inputSlot != rtbuild::kNone) {
                e.input = inputSlot;
                e.mode = (proxied ? 1u : boxed ? 2u : 0u) | (alpha ? rtbuild::kModeAlpha : 0u) | (glass ? rtbuild::kModeGlass : 0u) | (segCount << rtbuild::kModeSegShift);
            } else {
                // (a table is full / the material row could not be had: this instance as a literal pair)
                e.input = rtbuild::kEntryLiteral | static_cast<std::uint32_t>(gpuLiterals_.size());
                gpuLiterals_.push_back({vi, r});
                ++gpu_.stats.refusedFull;
            }
            gpuEntries_.push_back(e);
            if (ref) {
                refInst_.push_back(vi);
                refRec_.push_back(r);
            }
        }
        if (digestFrame) digestSrc_.push_back({vi, r, in.blas, in.lod});
        triangles += instTriangles;
        if (snap) {
            const std::size_t band = rt::lod::bandOf(distance / 100.0f);
            BandStat& s = bands_[band];
            const std::uint32_t kind = (in.data >> 16) & 0xFFu;
            const std::size_t cat = kind == static_cast<std::uint32_t>(Kind::StaticMesh) || kind == static_cast<std::uint32_t>(Kind::InstancedMesh) ? 0
                                    : kind == static_cast<std::uint32_t>(Kind::SpeedTree)                                                         ? 1
                                                                                                                                                  : 2;
            ++s.instances;
            s.triangles += instTriangles;
            s.trianglesOriginal += b.triangles;
            s.proxied += proxied ? 1 : 0;
            s.boxed += boxed ? 1 : 0;
            s.byKind[cat] += instTriangles;
            auto [it, fresh] = nearestBand.try_emplace(in.blas, static_cast<std::uint8_t>(band));
            if (!fresh) it->second = std::min<std::uint8_t>(it->second, static_cast<std::uint8_t>(band));
        }
        if (content != nullptr) content->push_back({in.blas, in.id, r.flags, in.material, {in.rows[3], in.rows[7], in.rows[11]}});
    }
    if (digestFrame) {
        // F8-1: the world instances as the GPU gets them (the check frame's against the frame before; from the CPU copies, not the ring)
        std::vector<F81Digest> digest;
        digest.reserve(digestSrc_.size());
        // what is compared: the transform, mask + instance flags, the BLAS (its id and level-of-detail rung: a compaction / rebuild moves the address, not the
        // content), the geometry record without its buffer addresses (they follow the BLAS) and without the kind bits 8-15 of its flags (the latest sighting's
        // draw kind, diagnostics only: no shader reads them; an instance two kinds of draw see flips between them with F8-0's relearn frames in either path)
        for (DigestSrc& src : digestSrc_) {
            const VkAccelerationStructureInstanceKHR& vi = src.vi;
            abi::RtGeometryRecord& r = src.r;
            std::memset(r.vertices, 0, sizeof(r.vertices));
            std::memset(r.indices, 0, sizeof(r.indices));
            r.flags &= ~(0xFFu << abi::kRtRecordKindShift);
            std::uint64_t h = 0x9E3779B97F4A7C15ull;
            const auto fold = [&h](const void* p, std::size_t n) {
                const auto* b = static_cast<const std::uint8_t*>(p);
                for (std::size_t i = 0; i < n; ++i) h = (h ^ b[i]) * 0x100000001B3ull;
            };
            fold(vi.transform.matrix, sizeof(vi.transform.matrix));
            const std::uint32_t maskFlags = vi.mask | (vi.flags << 8);
            fold(&maskFlags, 4);
            fold(&src.blas, 8);
            fold(&src.lod, 1);
            std::memset(r.segments, 0, sizeof(r.segments));  // (the segment table's ring address moves every frame)
            fold(&r, sizeof(r));
            F81Digest e;
            e.id = r.instanceId;
            e.hash = h;
            e.as = src.blas;
            e.mask = maskFlags;
            e.flags = r.flags;
            e.albedo = r.albedoTex;
            e.alpha = r.alpha;
            e.t[0] = vi.transform.matrix[0][3];
            e.t[1] = vi.transform.matrix[1][3];
            e.t[2] = vi.transform.matrix[2][3];
            digest.push_back(e);
        }
        std::sort(digest.begin(), digest.end());
        f81TlasDigest(digest, camera);
    }
    if (snap) {
        for (const auto& [id, band] : nearestBand) {
            const Blas* sb = findBlas(id);
            if (sb == nullptr) continue;
            bands_[band].blases += 1;
            bands_[band].blasBytes += (sb->as != nullptr ? sb->as->storageBytes() : 0) + (sb->listIndices != nullptr ? sb->listIndices->desc().size : 0) + sb->proxy.bytes;
        }
    }

    // the characters: world-space vertices (identity transform), no normals, the draw's diffuse material
    // `used`: the instances written (an animated tree or character can drop out below: its registry instance or BLAS is gone, so
    // fewer than the n counted above). The TLAS must be built from exactly these: the ring's tail would hold the instances of
    // earlier frames, with references to acceleration structures that may be destroyed by now (a GPU hang in the TLAS build).
    std::uint32_t used = worldCount;
    // (a dynamic pair: the CPU arm's ring, the GPU arm's literal list)
    const auto putDynamic = [&](std::uint32_t k, const VkAccelerationStructureInstanceKHR& vi, const abi::RtGeometryRecord& r) {
        if (!gpu) {
            insts[k] = vi;
            recs[k] = r;
            return;
        }
        gpuEntries_.push_back({rtbuild::kEntryLiteral | static_cast<std::uint32_t>(gpuLiterals_.size()), 0u, {0u, 0u}});
        gpuLiterals_.push_back({vi, r});
        if (ref) {
            refInst_.push_back(vi);
            refRec_.push_back(r);
        }
    };
    {
        std::uint32_t k = worldCount;
        std::uint32_t treesNow = 0;
        for (const DynDraw& d : dynUse_) {
            if (k >= n) break;
            if (!d.built) continue;
            const auto it = dynBlas_.find(d.key);
            if (it == dynBlas_.end() || !it->second.built) continue;
            const DynBlas& b = it->second;
            VkAccelerationStructureInstanceKHR vi{};
            vi.transform.matrix[0][0] = vi.transform.matrix[1][1] = vi.transform.matrix[2][2] = 1.0f;
            vi.instanceCustomIndex = k;
            vi.mask = abi::kRtMaskDynamic;
            vi.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR | VK_GEOMETRY_INSTANCE_FORCE_OPAQUE_BIT_KHR;
            vi.accelerationStructureReference = b.as->address();
            if (d.tree) {
                // an animated SpeedTree: the rest-pose instance's record (its material, alpha test, flags) with the captured
                // world-space vertices; a world instance for the masks (not a character)
                const Blas* sb = findBlas(d.blas);
                const rt::Registry::Instance* in = registry_.find(d.key);
                if (sb == nullptr || in == nullptr) continue;
                std::uint32_t mId = in->material;
                const RtMaterial* m = in->material != 0 ? materials_.get(in->material) : nullptr;
                if (m == nullptr || m->dead) {
                    mId = bestMaterialId(*sb);
                    m = mId != 0 ? materials_.get(mId) : nullptr;
                }
                if (m == nullptr) mId = 0;
                const MaterialFields& mf = fieldsFor(mId, m);
                const bool wantsCut = (in->flags & abi::kRtRecordAlphaTested) != 0 || (m != nullptr && m->masked);
                const bool alpha = wantsCut && m != nullptr && mf.opacityTex != 0 && (m->uvSet & abi::kRtUvOpacityOpaque) == 0;
                vi.mask = alpha ? abi::kRtMaskAlphaTested : abi::kRtMaskOpaque;
                vi.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR |
                           (alpha ? VK_GEOMETRY_INSTANCE_FORCE_NO_OPAQUE_BIT_KHR : VK_GEOMETRY_INSTANCE_FORCE_OPAQUE_BIT_KHR);
                abi::RtGeometryRecord r{};
                split(d.capture.plus(16).ref, r.vertices);
                split(d.indices.ref, r.indices);
                r.stride = 32;
                r.flags = (in->flags & ~abi::kRtRecordAlphaTested) | (alpha ? abi::kRtRecordAlphaTested : 0u) | (((in->data >> 16) & 0xFFu) << abi::kRtRecordKindShift);
                r.normal = abi::kRtAttribAbsent;
                r.texcoord0 = 16u | (1u << 16);  // FLOAT2 at 16: the capture's TEXCOORD0
                r.texcoord1 = r.texcoord0;
                r.texcoord6 = abi::kRtAttribAbsent;
                r.color0 = abi::kRtAttribAbsent;
                r.instanceId = in->id;
                r.alpha = recordAlpha(in->flags, in->data, m);
                r.albedoTex = mf.albedoTex;
                r.albedoSampler = mf.albedoSampler;
                r.uvSet = mf.uvSet;
                std::memcpy(r.uvMap, mf.uvMap, sizeof(r.uvMap));
                putDynamic(k, vi, r);
                triangles += d.triangles;
                animatedTreeTriangles += d.triangles;
                ++treesNow;
                if (content != nullptr) content->push_back({d.blas, in->id, r.flags, in->material, {in->rows[3], in->rows[7], in->rows[11]}});
                ++k;
                continue;
            }
            abi::RtGeometryRecord r{};
            split(d.capture.plus(16).ref, r.vertices);
            split(d.indices.ref, r.indices);
            r.stride = 32;
            r.flags = (d.index32 ? abi::kRtRecordIndex32 : 0u) | abi::kRtRecordDynamic | (static_cast<std::uint32_t>(Kind::Skinned) << abi::kRtRecordKindShift) |
                      (1u << abi::kRtRecordViewShift);
            r.normal = abi::kRtAttribAbsent;
            r.texcoord0 = 16u | (1u << 16);  // FLOAT2 at 16: the capture's TEXCOORD0
            r.texcoord1 = r.texcoord0;
            r.texcoord6 = abi::kRtAttribAbsent;
            r.color0 = abi::kRtAttribAbsent;
            r.instanceId = b.id;
            r.alpha = 8u;
            const RtMaterial* m = b.material != 0 ? materials_.get(b.material) : nullptr;
            const bool live = m != nullptr && !m->dead;
            const MaterialFields& mf = fieldsFor(live ? b.material : 0u, live ? m : nullptr);
            r.albedoTex = mf.albedoTex;
            r.albedoSampler = mf.albedoSampler;
            r.uvSet = mf.uvSet | abi::kRtUvOpacityOpaque;
            std::memcpy(r.uvMap, mf.uvMap, sizeof(r.uvMap));
            putDynamic(k, vi, r);
            triangles += d.triangles;
            characterTriangles += d.triangles;
            if (content != nullptr) content->push_back({0, b.id, r.flags, b.material, {0.0f, 0.0f, 0.0f}});
            ++k;
        }
        iv_.dynamic = k - worldCount;
        iv_.animatedTrees = treesNow;
        used = k;
    }

    // the segment table (after the records: their addresses)
    if (!segs.empty()) {
        const rhi::RingAlloc sa = frames.ring(segs.size() * sizeof(abi::RtMaterialSegment), 16);
        if (sa.ptr != nullptr) std::memcpy(sa.ptr, segs.data(), segs.size() * sizeof(abi::RtMaterialSegment));
        for (const auto& [rec, first] : segRecords) {
            std::uint32_t ref2[2] = {0u, 0u};
            if (sa.ptr != nullptr) split(sa.ref.plus(static_cast<std::int64_t>(first) * sizeof(abi::RtMaterialSegment)), ref2);
            const auto patch = [&](abi::RtGeometryRecord& r) {
                if (sa.ptr != nullptr) {
                    r.segments[0] = ref2[0];
                    r.segments[1] = ref2[1];
                } else {
                    r.segmentCount = 0;
                    r.flags &= ~abi::kRtRecordSegmented;
                }
            };
            if (!gpu) {
                patch(recs[rec]);
                continue;
            }
            rtbuild::Entry& e = gpuEntries_[rec];
            if ((e.input & rtbuild::kEntryLiteral) != 0) {
                patch(gpuLiterals_[e.input & ~rtbuild::kEntryLiteral].r);
            } else if (sa.ptr != nullptr) {
                e.seg[0] = ref2[0];
                e.seg[1] = ref2[1];
            } else {
                e.mode &= (1u << rtbuild::kModeSegShift) - 1u;
            }
            if (ref) patch(refRec_[rec]);
        }
    }
    iv_.segmented = segmented;
    iv_.speedTree = speedTrees;
    iv_.segments = segs.size();

    Tlas& t = tlas_[slot];
    rhi::GpuRef recordsRef = ra.ref;
    double msWrite = 0.0;
    if (gpu) {
        // the tables' uploads, then the dispatch; a failed upload (ring full) or dispatch: this frame by the CPU twin from the tables' CPU copies
        bool ok = gpu_.upload(dev_, cl, frame);
        if (!ok) ++gpu_.stats.uploadFailed;
        rtbuild::Header h{};
        h.count = used;
        h.literals = static_cast<std::uint32_t>(gpuLiterals_.size());
        const rhi::RingAlloc ea = frames.ring(std::max<std::uint64_t>(used, 1) * sizeof(rtbuild::Entry), 16);
        const rhi::RingAlloc la = frames.ring(std::max<std::uint64_t>(gpuLiterals_.size(), 1) * sizeof(rtbuild::Literal), 16);
        ok = ok && ea.ptr != nullptr && la.ptr != nullptr && gpuEntries_.size() == used;
        if (box_.as != nullptr && box_.buffer != nullptr) {
            const std::uint64_t ba = box_.as->address();
            h.boxAs[0] = static_cast<std::uint32_t>(ba);
            h.boxAs[1] = static_cast<std::uint32_t>(ba >> 32);
            const rhi::GpuAddr base = addrOf(*box_.buffer);
            split(base.ref, h.boxVertices);
            split(base.plus(96).ref, h.boxIndices);
        }
        if (ok) {
            if (used != 0) std::memcpy(ea.ptr, gpuEntries_.data(), static_cast<std::size_t>(used) * sizeof(rtbuild::Entry));
            if (!gpuLiterals_.empty()) std::memcpy(la.ptr, gpuLiterals_.data(), gpuLiterals_.size() * sizeof(rtbuild::Literal));
            split(ea.ref, h.entries);
            split(la.ref, h.literal);
            d3d9::RegionScope r(dev_, "rt.instance build");
            ok = gpu_.dispatch(dev_, cl, slot, h);
            if (ok) g_gpuBuilt.store(gpu_.totalInstances, std::memory_order_relaxed);
        }
        if (ok) {
            const auto rr = gpu_.outRecords(slot)->shaderRef(0);
            recordsRef = rhi::GpuRef::fromWords(rr[0], rr[1]);
            gpu_.stats.cpuMs += msSince(tw0);
            msWrite = msSince(t0);
            {
                d3d9::RegionScope r(dev_, "rt.tlas build");
                cl.buildTlas(*t.as, *gpu_.outInstances(slot), 0, used);  // (ends with the barrier to the ray queries of this submission)
            }
            if (gpuCheck && ref && refInst_.size() == used) gpu_.queueCompare(dev_, cl, slot, std::move(refInst_), std::move(refRec_));
        } else {
            // the CPU twin into the ring (the tables' CPU copies are what the GPU would have read)
            ++gpu_.stats.fallbackFrames;
            ia = frames.ring(std::max<std::uint64_t>(used, 1) * sizeof(VkAccelerationStructureInstanceKHR), 16);
            ra = frames.ring(std::max<std::uint64_t>(used, 1) * sizeof(abi::RtGeometryRecord), 16);
            if (ia.ptr == nullptr || ra.ptr == nullptr || gpuEntries_.size() != used) {
                dev_.setRtScene({});
                return;
            }
            h.inputCap = rtbuild::GpuBuild::kInputCap;
            h.blasCap = rtbuild::GpuBuild::kBlasCap;
            h.matCap = rtbuild::GpuBuild::kMatCap;
            auto* fi = static_cast<VkAccelerationStructureInstanceKHR*>(ia.ptr);
            auto* fr = static_cast<abi::RtGeometryRecord*>(ra.ptr);
            for (std::uint32_t k = 0; k < used; ++k) {
                VkAccelerationStructureInstanceKHR vi;
                abi::RtGeometryRecord r;
                rtbuild::compose(h, k, gpuEntries_[k], gpu_.inputs.shadow().data(), gpu_.blas.shadow().data(), gpu_.materials.shadow().data(), gpuLiterals_.data(), vi, r);
                fi[k] = vi;
                fr[k] = r;
            }
            recordsRef = ra.ref;
            msWrite = msSince(t0);
            d3d9::RegionScope r(dev_, "rt.tlas build");
            cl.buildTlasAt(*t.as, ia.gpuVa, used);
        }
    } else {
        gpu_.stats.cpuMsCpuArm += msSince(tw0);
        msWrite = msSince(t0);
        d3d9::RegionScope r(dev_, "rt.tlas build");
        cl.buildTlasAt(*t.as, ia.gpuVa, used);  // (ends with the barrier to the ray queries of this submission)
    }
    if (used < n) {
        // (see `used`) counted for the log; before this was fixed the TLAS was built over n instances, the tail of them stale
        // ring memory: VK_ERROR_DEVICE_LOST after a teleport with shadows.rt on (docs/research/rt-shadows.md 9)
        ++iv_.holeFrames;
        iv_.holes += n - used;
    }
    dev_.setRtScene({t.as->address(), recordsRef, t.slot, used, used, frame});

    lastInstances_ = used;
    lastTriangles_ = triangles;
    lastCharTriangles_ = characterTriangles;
    lastAnimTreeTriangles_ = animatedTreeTriangles;
    iv_.textured = textured;
    iv_.untextured = untextured;
    iv_.cutOut = cutOut;
    glassInstances_ = glassCount;
    ++iv_.frames;
    const double passMs = msSince(t0);
    iv_.passCpuMs += passMs;
    // F8-1 census: the pass's parts (upkeep / compactions + BLAS builds + proxies + characters / LOD rungs + selection / instance + record writing / TLAS)
    recMs_[0] += msPre;
    recMs_[1] += msDynamic + msCompact + msBuilds;
    recMs_[2] += msLod0 - (msPre + msCompact + msBuilds + msDynamic);
    recMs_[3] += msSelect - msLod0;
    recMs_[4] += msWrite - msSelect;
    recMs_[5] += passMs - msWrite;
    if (passMs > 50.0) {
        spdlog::info("rt: scene: slow pass: {:.1f} ms CPU ({} BLAS built this interval, {} instances; upkeep {:.1f}, compactions {:.1f}, BLAS builds {:.1f}, characters / trees {:.1f}, "
                     "instances + TLAS {:.1f} ms)",
                     passMs, iv_.built, n, msPre, msCompact, msBuilds, msDynamic, passMs - msPre - msCompact - msBuilds - msDynamic);
    }
    logStats(false);
}

void RtScene::logStats(bool force) {
    const auto now = std::chrono::steady_clock::now();
    const bool due = now - lastLog_ >= std::chrono::seconds(5);
    const bool statusDue = iv_.frames % 30 == 1;
    if (!due && !force && !statusDue) return;  // the counts below walk every BLAS: only when they are shown
    std::size_t built = 0, pendingCount = 0, failed = 0;
    for (const auto& [id, b] : blas_) {
        built += b.state == BlasState::Built ? 1 : 0;
        pendingCount += b.state == BlasState::Pending ? 1 : 0;
        failed += b.state == BlasState::Failed ? 1 : 0;
    }
    const double tlasMiB = tlas_[0].as != nullptr ? static_cast<double>(tlas_[0].as->storageBytes() * rhi::kFramesInFlight) / 1048576.0 : 0.0;
    const double blasMiB = static_cast<double>(blasBytes_) / 1048576.0;
    const double scratchMiB = dev_.rhi() != nullptr ? static_cast<double>(dev_.rhi()->buildScratchBytes()) / 1048576.0 : 0.0;
    if (iv_.frames % 30 == 1 || due || force) {
        dev_.setStatus("rt.scene", std::format("RT scene: {} instances, {} BLAS, {:.1f}M triangles, {:.0f} MiB", lastInstances_, built,
                                               static_cast<double>(lastTriangles_) / 1e6, blasMiB + tlasMiB + scratchMiB));
    }
    if (!due && !force) return;
    const double f = std::max<double>(1.0, static_cast<double>(iv_.frames));
    const auto& c = registry_.counters();
    spdlog::info("rt: scene: instances {} in the TLAS (registry {}: added {}, replaced {}, aged {}, far {}, capped {}, dropped {}), "
                 "blas {} (+built {} / {}k triangles, pending {}, failed {}, compacted {} saving {:.1f} MiB, evicted {}), triangles {}, "
                 "AS memory {:.1f} MiB (BLAS {:.1f}, TLAS {:.1f}, scratch {:.1f}); per frame: observe {:.3f} ms ({:.0f} draws, {:.0f} "
                 "skipped, {:.0f} instance sightings), build CPU {:.3f} ms, pass CPU {:.3f} ms, GPU {}",
                 lastInstances_, registry_.size(), c.added, c.replaced, c.aged, c.tooFar, c.capped, c.dropped, built, iv_.built,
                 iv_.builtTriangles / 1000, pendingCount, failed, iv_.compacted, static_cast<double>(iv_.compactSaved) / 1048576.0, iv_.evicted,
                 lastTriangles_, blasMiB + tlasMiB + scratchMiB, blasMiB, tlasMiB, scratchMiB, iv_.observeMs / f,
                 static_cast<double>(iv_.observed) / f, static_cast<double>(iv_.skipped) / f, static_cast<double>(iv_.sightings) / f, iv_.buildCpuMs / f, iv_.passCpuMs / f,
                 std::string("-PerfFrame: pass rt.scene"));
    logTable(f);
    logOrdered(f);
    logRecords(f);
    if (gpuOn_ || gpu_.created()) gpu_.log(f);  // (frame-ownership.md 14.43)
    if (dev_.perfEnabled()) {
        // F8-1 census (frame-ownership.md 14.30): who calls observe() and what it costs, per frame
        static constexpr const char* kK[5] = {"static", "instanced", "SpeedTree", "skinned", "other"};
        static constexpr const char* kV[4] = {"main z", "main solid", "main alpha", "shadow"};
        std::string line;
        for (int k = 0; k < 5; ++k) {
            for (int v = 0; v < 4; ++v) {
                for (int o = 0; o < 2; ++o) {
                    const ObsCensus& c = census_[k][v][o];
                    if (c.calls == 0) continue;
                    line += std::format(" [{} {} {}: {:.0f} calls, {:.3f} ms, {:.0f} sightings]", kK[k], kV[v], o ? "owned" : "composed", static_cast<double>(c.calls) / f, c.ms / f,
                                        static_cast<double>(c.sightings) / f);
                }
            }
        }
        spdlog::info("rt: scene census (5 s, per frame): observe{}; observeOwned {:.3f} ms (incl. its observe calls); pass: upkeep {:.3f}, builds / compactions / characters {:.3f}, "
                     "LOD rungs {:.3f}, selection {:.3f}, instances + records {:.3f}, TLAS {:.3f} ms",
                     line, bulkMs_ / f, recMs_[0] / f, recMs_[1] / f, recMs_[2] / f, recMs_[3] / f, recMs_[4] / f, recMs_[5] / f);
    }
    std::memset(census_, 0, sizeof(census_));
    bulkMs_ = 0.0;
    std::fill(std::begin(recMs_), std::end(recMs_), 0.0);
    const RtMaterials::Counters mc = materials_.takeCounters();
    spdlog::info("rt: scene: materials {} (per frame: {:.1f} resolves, {:.3f} ms; interval: {} uv evaluations, graph {} (pool image {}) / bytecode s9 {} / "
                 "no texture {}, approximate {}, failed {}, active shader != material's {}); records: textured {}, untextured {}, cut-out {}, segmented {} ({} segments; "
                 "engine sub-mesh segments {}, merged ranges resolved {}, batch sub-mesh materials {}), SpeedTree {}",
                 materials_.size(), static_cast<double>(mc.resolves) / f, mc.ms / f, mc.evaluations, mc.graph, mc.pool, mc.heuristic, mc.noTexture,
                 mc.approx, mc.failed, mc.shaderMismatch, iv_.textured, iv_.untextured, iv_.cutOut, iv_.segmented, iv_.segments,
                 iv_.engineSegments, iv_.engineMerged, iv_.batchMaterials, iv_.speedTree);
    if (bandsValid_) {
        // the last frame's TLAS by distance band (docs/research/rt-lod.md): instances, triangles traced (original in brackets when a
        // proxy stands in), by kind (meshes / SpeedTree branches / other), the BLAS storage whose nearest instance lies in the band
        std::string line;
        std::uint64_t totalTri = 0, totalOrig = 0;
        for (std::size_t i = 0; i < rt::lod::kBands; ++i) {
            const BandStat& s = bands_[i];
            totalTri += s.triangles;
            totalOrig += s.trianglesOriginal;
            line += std::format(" | {}: {} inst, {}k tri{} (mesh {}k, tree {}k, other {}k), {} proxied, {} boxed, {} BLAS {:.1f} MiB", rt::lod::bandName(i), s.instances,
                                s.triangles / 1000, s.trianglesOriginal != s.triangles ? std::format(" [{}k]", s.trianglesOriginal / 1000) : std::string(),
                                s.byKind[0] / 1000, s.byKind[1] / 1000, s.byKind[2] / 1000, s.proxied, s.boxed, s.blases, static_cast<double>(s.blasBytes) / 1048576.0);
        }
        spdlog::info("rt: scene: lod bands (proxy {:.0f} m, bias {}, box {:.0f} m){} | tiny skipped {} per frame | memory limit {} MB (scale {:.2f}, {} originals released, {} released / {} rebuilt in total, AS {:.1f} MiB) | total {}k tri [{}k], characters {}k tri, animated trees {}k tri | proxies: {} built "
                     "({} MiB, {} triangles of {} kept, {} jobs failed / nothing to gain, gather {:.1f} ms, build {:.1f} ms in total, {} queued)",
                     lodRangeUnits_ / 100.0f, lodBias_, lodFarUnits_ / 100.0f, line, lastSkippedTiny_ / std::max<std::uint64_t>(1, iv_.frames), budgetBytes_ >> 20, budgetScale_, released_, releasedTotal_, rebuiltTotal_, static_cast<double>(asBytes()) / 1048576.0, totalTri / 1000, totalOrig / 1000, lastCharTriangles_ / 1000, lastAnimTreeTriangles_ / 1000,
                     proxiesBuilt_, proxyBytes_ >> 20, proxyTrianglesKept_, proxyTrianglesOriginal_, proxyJobsFailed_, proxyGatherMs_, proxyBuildMs_, proxyJobs_.size());
        bandsValid_ = false;
        lastSkippedTiny_ = 0;
    }
    if (dynamic_) {
        spdlog::info("rt: scene: characters {} + animated SpeedTrees {} in the last TLAS ({} tracked, interval: {} BLAS builds, {} refits; "
                     "volatile ranges {}; tree draws {} ({} beyond the range, {} captured); BLAS refits from this frame's capture {} / the previous frame's {}; characters: {} from this frame's pose ({} skinned by compute) / {} from the previous frame's (skinning pass: {} draws taken, {} not eligible; solid-pass draws {} with / {} without a job, {} without a capture request); capture variant needs vertexPipelineStoresAndAtomics: {})",
                     iv_.dynamic - iv_.animatedTrees, iv_.animatedTrees, dynBlas_.size(), dynBuilt_, dynRefit_, iv_.volatileBlas, iv_.treeDraws, iv_.treeFar, iv_.treeCaptured, iv_.capCurrent, iv_.capPrevious,
                     iv_.charCurrent, iv_.charSkinned, iv_.charPrevious, iv_.skinDraws, iv_.skinIneligible, iv_.solidWithSkin, iv_.solidNoSkin, iv_.solidCaptureSkipped, dev_.game().gameCaps().vertexStores ? "yes" : "no");
        spdlog::info("rt: scene: tree BLAS refits (interval, trees only): {} from this frame's pose ({} by compute) / {} from the previous frame's ({} by compute); refits skipped by the stagger {}",
                     iv_.treeCurrent, iv_.treeCurrentCompute, iv_.treePrevious, iv_.treePreviousCompute, iv_.treeStaggered);
        if (treeCascade_) {
            spdlog::info("rt: scene: cascade trees (interval): {} draws seen in the sun cascades' views, {} captured, {} left to the main view, {} already captured by another cascade, {} over budget",
                         iv_.cascTreeDraws, iv_.cascTreeCaptured, iv_.cascTreeMain, iv_.cascTreeDup, iv_.cascTreeBudget);
        }
        dynBuilt_ = dynRefit_ = 0;
    }
    if (treeWind_ != 0 || tw_.jobs != 0) {
        // F4-5 (native.tree_wind): the animated trees' positions by compute (owned runs / composed draws), the compare with the capture (compare mode, composed draws)
        std::string cmp;
        if (treeWind_ == 2) {
            cmp = std::format("; compare with the vertex shader capture: {} jobs, {} vertices compared, max error {:.5f} units (branches / fronds {:.5f}, leaf meshes {:.5f}, leaf cards {:.5f}), "
                              "{} over 0.1, {} over 1, {} slots the capture did not write; wind registers from the draw's view window {} (register file differed {})",
                              tw_.compareJobs, tw_.compared, tw_.maxErr, tw_.clsMax[0], tw_.clsMax[1], tw_.clsMax[2], tw_.over01, tw_.over1, tw_.missing, tw_.windFromWindow,
                              tw_.windRegisterStale);
        }
        spdlog::info("rt: tree wind pre-pass (5 s): {} z draws seen ({} instances found in the registry, {} not yet known, {} without a built BLAS), {} jobs from them (the rest of the jobs: solid pass), "
                     "wind constants of the pre-pass vs the solid pass's draws: {} equal / {} differing; sun cascades: {} jobs (no capture variant), wind constants of the cascades vs the main view's of the same frame: {} equal / {} differing",
                     tw_.preDraws, tw_.preInstances, tw_.preMiss, tw_.preNoBlas, tw_.preJobs, tw_.preWindSame, tw_.preWindDiff, tw_.cascJobs, tw_.cascWindSame, tw_.cascWindDiff);
        spdlog::info("rt: tree wind (5 s): {}, {} tree instances by compute ({} from owned runs, {} from composed draws), {} vertices, {} dispatches, captures requested {}, "
                     "declarations refused {}, ring full {}, dropped {}; tree batches with the identity instance stream assumed {} (readable but not 0, 1, 2, ...: {}); "
                     "owned-run instances without a job: BLAS not built {}, no camera {}, beyond the range {}, cap {}, already taken {}, no indices {}{}",
                     treeWind_ == 0 ? "off" : treeWindReady_ ? (treeWind_ == 2 ? "compare" : "on") : "on (pipeline pending)", tw_.jobs, tw_.owned, tw_.composed, tw_.vertices,
                     tw_.dispatches, iv_.treeCaptured, tw_.refused, tw_.ringFull, tw_.dropped, tw_.rampAssumed, tw_.rampMismatch, tw_.ownedSkip[0], tw_.ownedSkip[1], tw_.ownedSkip[2], tw_.ownedSkip[3], tw_.ownedSkip[4], tw_.ownedSkip[5], cmp);
        tw_ = {};
    }
    if (iv_.holes > 0) {
        spdlog::info("rt: scene: TLAS built over fewer instances than counted in {} frames of the interval ({} dynamic instances dropped out: their registry instance or BLAS was gone)",
                     iv_.holeFrames, iv_.holes);
    }
    treeSetClose(dev_);
    if (!treeSets_[0].empty() || !treeSets_[1].empty()) {
        std::uint64_t frames[2] = {0, 0}, shared = 0;
        for (int k = 0; k < 2; ++k) {
            for (const auto& [id, n] : treeSets_[k]) {
                frames[k] += n;
                if (k == 1 && treeSets_[0].contains(id)) ++shared;
            }
        }
        spdlog::info("rt: scene: SpeedTree sightings (main solid pass, per frame): composed frames {} ({} distinct sets), owned frames {} ({} distinct sets), sets seen in both {} (a still camera: 1 / 1 / 1)", frames[0],
                     treeSets_[0].size(), frames[1], treeSets_[1].size(), shared);
        treeSets_[0].clear();
        treeSets_[1].clear();
    }
    iv_ = {};
    lastLog_ = now;
}

}  // namespace rvk::enh
