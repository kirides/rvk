// F2c-3 owned static draws (docs/research/frame-ownership.md 7.16, setting native.owned_static): see static_ops.h.
//
// ownedViewBegin  the main view begins (frame tap): the frame kind (a check frame / its warm-up frame run the old path), the prerequisites
// ownedSelect     per op of the raw z / solid list: the op's record is valid (eligibility, stamps, view stamp, audit) -> the op leaves the engine's list
// ownedTake       the ops that left (sorted by the tap with the engine's comparator)
// ownedPass       BeginZPass / DoBeginRenderSolid returned: every owned op is drawn from its record (Device::replayOwned: the DrawBlock derived, every register
//                 window from the tables, no register file), its side effects run; an op that cannot be drawn that way is composed right there instead
//                 (opEnter: what the engine's slot would have done, at the same place of the frame)

#include <windows.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <format>
#include <unordered_set>

#include <spdlog/spdlog.h>

#include "core/f2c4_measure.h"
#include "core/ws37.h"
#include "d3d9/defs.h"
#include "engine/memread.h"
#include "engine/scene_table.h"
#include "engine/symbols.h"
#include "gpuscene/illumination_table.h"
#include "gpuscene/lighting_images.h"
#include "gpuscene/material_table.h"
#include "gpuscene/object_table.h"
#include "gpuscene/view_table.h"
#include "gpuscene/window_tables.h"
#include "hal/vulkan/hal_vulkan.h"
#include "gpuscene/verify.h"
#include "native/owned_timers.h"
#include "native/static_ops.h"

namespace rvk::native {

namespace {

using engine::readAt;
using U8 = const std::uint8_t;
using Clock = std::chrono::steady_clock;

template <class T>
inline T get(const void* p, std::size_t off, T fallback = T{}) {
    T v = fallback;
    return readAt(p, off, v) ? v : fallback;
}
inline U8* ptr(const void* p, std::size_t off) { return get<U8*>(p, off, nullptr); }

// (the same mix as static_ops_records.cpp: the materials stamp is compared with the record's)
inline std::uint64_t mix(std::uint64_t h, std::uint64_t v) {
    h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
    return h * 0xff51afd7ed558ccdull;
}
inline std::uint64_t ns(Clock::time_point a, Clock::time_point b) { return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(b - a).count()); }

using BindLightmapsFn = int (*)(const void* self, int mode);

// why an owned op was composed late (OwnedStats::fallback)
enum Fallback : int { kFbView = 0, kFbMaterials, kFbObject, kFbRefused, kFbNoRecord, kFbNoView, kFbLost, kFbAudit, kFbCount };
constexpr const char* kFallbackNames[] = {"view windows", "material stamp / poll", "object window", "a draw refused", "record gone", "view not composed", "not composable (lost this frame)", "read log changed"};
static_assert(std::size(kFallbackNames) == kFbCount);

// F15-1 (frame-ownership.md 14.20): the ROOT reason of a composed-late op. The first block follows the Fallback codes; a refused draw is split by the refusal site and,
// for the derivation's codes, by what was not ready (the scene forms / pipelines still being built when the record was composed, a variant module that arrived since)
enum Late : int {
    kLateOther = 0, kLateMaterials, kLateView, kLateObject, kLateNoRecord, kLateNoView, kLateLost, kLateAudit,
    kLateModule, kLateNotAllowed, kLateTableFull, kLateObserver, kLateFlush,
    kLatePending, kLateNoForm, kLateArrived, kLateDecision, kLateTexture, kLateEnv, kLateScene, kLateCount
};
constexpr const char* kLateNames[] = {"other", "material stamp / poll", "view windows", "object window", "record gone", "view not composed", "lost", "read log changed",
                                      "shader module changed", "replay not allowed", "record table full", "observer capture", "flush failed",
                                      "forms pending at the record's composition", "no v2 form", "variant module arrived since", "variant decision moved", "texture not sampleable",
                                      "phase / env / binding / jitter / view", "scene off / scope / windows / guard"};
static_assert(std::size(kLateNames) == kLateCount);
static_assert(kLateCount <= 20);  // (StaticOps::OwnedStats::kLate)

// a derivation's refusal code (Device::replayOwned / ownedDerive) -> Late
int lateOfCode(const d3d9::Device& dev, const d3d9::Device::CachedDraw& c, int rc) {
    switch (rc) {
        case 1: case 11: return kLateModule;
        case 3: return kLateNotAllowed;
        case 4: {
            const int site = dev.lastVariantSite();
            if (site == 1 && dev.lastVariantPending()) return kLatePending;
            if (site == 3 || site == 5) return kLateArrived;
            return kLateDecision;
        }
        case 7: return kLateTexture;
        case 16: return c.v.scenePending ? kLatePending : kLateNoForm;
        case 2: case 5: case 6: case 8: case 17: case 18: case 19: return kLateEnv;
        default: return kLateScene;
    }
}

}  // namespace

void StaticOps::OwnedStats::add(const OwnedStats& o) {
    views += o.views; owned += o.owned; drawnOps += o.drawnOps; draws += o.draws; lateOps += o.lateOps; lateDraws += o.lateDraws; undrawn += o.undrawn;
    checkViews += o.checkViews; warmupViews += o.warmupViews; gatedViews += o.gatedViews; leanFrames += o.leanFrames; seen += o.seen;
    for (std::size_t i = 0; i < kGateCount; ++i) gated[i] += o.gated[i];
    for (std::size_t i = 0; i < orec::kExclCount; ++i) leftExcl[i] += o.leftExcl[i];
    for (std::size_t i = 0; i < orec::kStampFields; ++i) leftStamp[i] += o.leftStamp[i];
    leftNoRecord += o.leftNoRecord; leftView += o.leftView; leftAudit += o.leftAudit; leftNotOwnable += o.leftNotOwnable; leftScene += o.leftScene; leftOrdered += o.leftOrdered;
    for (std::size_t i = 0; i < kFallback; ++i) fallback[i] += o.fallback[i];
    for (std::size_t i = 0; i < kLate; ++i) late[i] += o.late[i];
    touches += o.touches; lightmaps += o.lightmaps; stream3 += o.stream3;
    compactNs += o.compactNs; selectNs += o.selectNs; buildNs += o.buildNs; submitNs += o.submitNs; sideNs += o.sideNs; matNs += o.matNs; prepNs += o.prepNs;
}

void StaticOps::setOwnedStatic(bool on, int check) {
    check = std::max(check, 0);
    if (!on) ownedTripped_ = false;
    if (on && ownedTripped_) on = false;  // (a check frame found a difference: off until the setting is switched off and on again)
    if (on == ownedStatic_ && check == ownedCheck_) return;
    if (on != ownedStatic_) spdlog::info("native: owned static {} (check frames every {})", on ? "on" : "off", check);
    ownedStatic_ = on;
    ownedCheck_ = check;
    if (!on) {
        for (auto& v : ownedOps_) v.clear();
        ownedView_ = {};
    }
}

void StaticOps::ownedAutoOff(std::uint64_t differing) {
    if (!ownedStatic_) return;
    ownedStatic_ = false;
    ownedTripped_ = true;
    for (auto& v : ownedOps_) v.clear();
    ownedView_ = {};
    spdlog::error("native: owned static turned off: {} draws DIFFERING on the check frames (the record-derived draw is not the composed one)", differing);
}

std::uint32_t StaticOps::ownedSlotOfKey(std::uint64_t viewKey, bool solid) {
    if (viewKey == 0) return solid ? shader::abi::kViewSlotMainSolid : shader::abi::kViewSlotMainZ;
    if (viewKey < kKeyTerrain) return shader::abi::kViewSlotCascade0 + static_cast<std::uint32_t>(viewKey - 1);
    if (viewKey == kKeyTerrain) return kSlotTerrain;  // F3-4: the terrain map
    return kSlotAtlas0 + static_cast<std::uint32_t>(viewKey - kKeyAtlas0);  // F3-4: atlas cell (key - kKeyAtlas0); keys stop at kKeyAtlas0 + kAtlasCells
}

// the SpeedTree templates' view slot of a key (F4-4: the cascades 8..11; F3-4: the terrain map 47, atlas cell i 48 + i)
std::uint32_t StaticOps::treeSlotOfKey(std::uint64_t viewKey, bool solid) {
    if (viewKey == 0) return solid ? 15u : 14u;
    if (viewKey < kKeyTerrain) return 8u + static_cast<std::uint32_t>(viewKey - 1);
    if (viewKey == kKeyTerrain) return kSlotTreeTerrain;
    return kSlotTreeAtlas0 + static_cast<std::uint32_t>(viewKey - kKeyAtlas0);
}
static_assert(StaticOps::kSlotAtlas0 + StaticOps::kAtlasCells <= StaticOps::kSlotTreeTerrain && StaticOps::kSlotTreeAtlas0 + StaticOps::kAtlasCells <= gpuscene::ViewTable::kCapacity,
              "F3-4: the shadow views' view slots must fit the view table");

bool StaticOps::ownedViewBegin(void* /*db*/, void* desc) { return ownedBegin(desc, ViewKind::Main, -1); }

// F3-1 (7.36): a cascade view; F3-4 (14.29): the terrain map / an atlas cell. Nothing happens (not even the event drain: the main view's begin does it) while the setting is off
bool StaticOps::ownedShadowViewBegin(void* /*db*/, ViewKind kind, std::int32_t cascade, std::int32_t cell) {
    if (!ownedShadows_ || ownedShadowsTripped_ || !ownedStatic_ || !ownedPersistent_) return false;
    if (!ownedShadowKind(kind)) return false;
    if (ownedKeyOf(kind, cascade, cell) == 0) {
        if (kind == ViewKind::PointAtlas) ++atlasBeyond_;
        return false;
    }
    return ownedBegin(nullptr, kind, cascade, cell);
}

bool StaticOps::cascadeViewsLeanNext() const {
    if (!ownedShadows_ || ownedShadowsTripped_ || !ownedStatic_ || !ownedPersistent_) return false;
    const std::uint64_t frame = dev_.stats().frames;
    const std::uint64_t serial = frame != shadowFrameSeen_ ? shadowFrameSerial_ + 1 : shadowFrameSerial_;  // (ownedBegin's kindFrame of this frame's cascade views)
    return sc::leanFrameKind(serial, ownedCheck_) == sc::LeanFrame::Lean;
}

void StaticOps::dropLightViewRecords() {
    if (recs_) {
        for (auto it = recs_->map.begin(); it != recs_->map.end();) {
            if (it->first.view >= kKeyTerrain) it = recs_->map.erase(it);
            else ++it;
        }
    }
    treeDropLightViews();
}

void StaticOps::setOwnedShadowViews(bool on) {
    if (on == ownedShadowViews_) return;
    ownedShadowViews_ = on;
    spdlog::info("native: owned shadow views (terrain map, point-light atlas cells) {}", on ? "on" : "off");
    if (!on) dropLightViewRecords();
}

void StaticOps::setOwnedShadows(bool on) {
    if (!on) ownedShadowsTripped_ = false;
    if (on && ownedShadowsTripped_) on = false;
    if (on == ownedShadows_) return;
    ownedShadows_ = on;
    spdlog::info("native: owned shadows {}", on ? "on" : "off");
    if (!on) {
        treeDropShadow();
        if (tro_) tro_->shadowTripped = false;
    }
    if (!on && recs_) {
        // the cascades' records are dropped (their persistent slots go back); the main view's stay
        for (auto it = recs_->map.begin(); it != recs_->map.end();) {
            if (it->first.view != 0) it = recs_->map.erase(it);
            else ++it;
        }
    }
}

void StaticOps::ownedShadowsOff(const char* why, std::uint64_t n) {
    if (!ownedShadows_) return;
    ownedShadows_ = false;
    ownedShadowsTripped_ = true;
    treeDropShadow();
    if (ownedCur_ != ViewKind::Main) {
        ownedOps_[0].clear();
        ownedView_ = {};
    }
    if (recs_) {
        for (auto it = recs_->map.begin(); it != recs_->map.end();) {
            if (it->first.view != 0) it = recs_->map.erase(it);
            else ++it;
        }
    }
    spdlog::error("native: owned shadows turned off: {} {}", n, why);
}

bool StaticOps::ownedBegin(void* desc, ViewKind vkind, std::int32_t cascade, std::int32_t cell) {
    ownedCur_ = vkind;
    ownedShadowCheck_ = false;
    ownedViewKey_ = ownedKeyOf(vkind, cascade, cell);
    OwnedStats& W = ownedStats();
    depDrain();  // F2e-1: the engine's events since the last view mark their records (before any stamp is looked at)
    for (auto& v : ownedOps_) {
        W.undrawn += v.size();  // (ops of an earlier view whose pass never began: lost for that frame)
        v.clear();
    }
    ownedView_ = {};
    if (vkind == ViewKind::Main) ownedGateOpenMain_ = false;
    if (!ownedStatic_) return false;
    ++W.views;
    ++late1s_.views[vkind == ViewKind::Main ? 0 : 1];
    lateSecondReport();
    if (f2c4::enabled() && vkind == ViewKind::Main) {
        f2c4::beginFrame(dev_.stats().frames);
        ++f2c4::counters().views;
        ++f2c4::counters().curViews;
    }
    std::string obsWhy;
    int gate = -1;
    {
        using G = OwnedGate;
        G g = G::Count;
        if (!(ownedRecords_ && recs_)) g = G::Records;
        else if (!(sceneDraws_ && dev_.sceneDrawsActive())) g = G::SceneDraws;
        else if (!(ownedWindows_ && gpuscene::windowtables().active())) g = G::Windows;
        else if (!ownedObjects_) g = G::ObjectsOff;
        else if (!gpuscene::objecttable().ready()) g = G::ObjectsPending;
        else if (!gpuscene::lightingimages().active()) g = G::LightingOff;
        else if (!gpuscene::lightingimages().ready()) g = G::LightingPending;
        else if (!gpuscene::materialtable().active()) g = G::MaterialTable;
        else if (!tableLit_) g = G::TableLighting;
        else if (!dev_.ownedObserversOk(&obsWhy)) g = G::Observer;
        else if (verified_ <= 0) g = G::NotVerified;
        if (g != G::Count) gate = static_cast<int>(g);
    }
    const bool ready = gate < 0;
    if (vkind == ViewKind::Main) ownedGateOpenMain_ = ready;
    {
        // the gate's state per view kind, logged once per change (with how many views the previous state lasted)
        const std::size_t k = vkind == ViewKind::Main ? 0 : 1;
        if (gate == static_cast<int>(OwnedGate::Observer) && obsWhy != ownedGateObs_) {
            ownedGateObs_ = obsWhy;
            ownedGateCur_[k] = -3;  // (another observer: a change)
        }
        if (gate != ownedGateCur_[k]) {
            const char* kindName = k == 0 ? "main views" : "cascade views";
            if (gate >= 0) {
                spdlog::info("native: owned static: {} gated: {} (after {} views in the previous state)", kindName, gate == static_cast<int>(OwnedGate::Observer) ? obsWhy : std::string(kGateNames[gate]),
                             ownedGateSince_[k]);
            } else if (ownedGateCur_[k] != -2) {
                spdlog::info("native: owned static: {} gate open (after {} gated views)", kindName, ownedGateSince_[k]);
            }
            ownedGateCur_[k] = gate;
            ownedGateSince_[k] = 0;
        }
        ++ownedGateSince_[k];
    }
    if (!ready) {
        ++W.gatedViews;
        ++W.gated[static_cast<std::size_t>(gate)];
        if (ownedLogged_ < 4) {
            ++ownedLogged_;
            spdlog::info("native: owned static: not this view (records {}, scene draws {} / {}, windows {}, objects {} / {}, lighting images {} / {}, material table {}, table lighting {}, observers ok {}, static ops verified {})",
                         ownedRecords_ && recs_, sceneDraws_, dev_.sceneDrawsActive(), ownedWindows_ && gpuscene::windowtables().active(), ownedObjects_, gpuscene::objecttable().ready(),
                         gpuscene::lightingimages().active(), gpuscene::lightingimages().ready(), gpuscene::materialtable().active(), tableLit_, dev_.ownedObserversOk(), verified_);
        }
        return false;
    }
    const std::uint64_t frame = dev_.stats().frames;
    std::uint64_t kindFrame = frame;
    if (vkind != ViewKind::Main) {
        if (frame != shadowFrameSeen_) {
            shadowFrameSeen_ = frame;
            ++shadowFrameSerial_;
        }
        kindFrame = shadowFrameSerial_;
    }
    const sc::LeanFrame kind = sc::leanFrameKind(kindFrame, ownedCheck_);
    ownedShadowCheck_ = vkind != ViewKind::Main && kind == sc::LeanFrame::Check;
    if (kind == sc::LeanFrame::Check) {
        ++W.checkViews;
        return false;
    }
    if (kind == sc::LeanFrame::Warmup) {
        ++W.warmupViews;
        return false;
    }
    OwnedView& V = ownedView_;
    V.active = true;
    V.frame = frame;
    U8* depthImage = ptr(desc, 8);
    V.zColor = depthImage != nullptr && ptr(depthImage, 0x60) != nullptr;
    return true;
}

std::string StaticOps::ownedGateText(const OwnedStats& w) const {
    std::string out;
    for (std::size_t i = 0; i < kGateCount; ++i) {
        if (w.gated[i] == 0) continue;
        const std::string name = i == static_cast<std::size_t>(OwnedGate::Observer) && !ownedGateObs_.empty() ? ownedGateObs_ : std::string(kGateNames[i]);
        out += std::format("{}{} {}", out.empty() ? "" : ", ", name, w.gated[i]);
    }
    return out;
}

bool StaticOps::ownedListOk(void* db, List list) {
    if (!ownedView_.active) return false;
    if (ownedCur_ != ViewKind::Main) return list == List::ZPass;  // (ExecuteShadowMap runs its z list unconditionally: the shadow database's caps say no z pre-pass)
    std::uint8_t caps = 0;
    if (list == List::ZPass) return readAt(db, 0x1590, caps) && caps != 0;  // (the z pre-pass runs: BeginZPass brackets the list)
    return readAt(db, 0x15a0, caps) && caps == 0;                          // (DoBeginRenderSolid is called)
}

bool StaticOps::ownedSelect(const Op& op) {
    OwnedStats& W = ownedStats();
    ++W.seen;
    if (f2c4::enabled() && ownedCur_ == ViewKind::Main) {
        // F2c-4-0 item 4: the context's LOD resource (ctx + 0x28) and the set of its ops' descs of this frame
        f2c4::Counters::Ctx& e = f2c4::counters().ctxCur[op.raw.context];
        e.res = get<U8*>(op.raw.context, 0x28, nullptr);
        e.descSet += f2c4::mix64(op.raw.desc, static_cast<std::uint64_t>(op.list) + 1);
        ++e.ops;
    }
    struct T {
        std::uint64_t& ns;
        Clock::time_point t0 = tnow();
        ~T() { ns += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(tnow() - t0).count()); }
    } selTimer{W.selectNs};
    const orec::Key key{op.raw.context, op.raw.desc, static_cast<std::uint8_t>(op.list), ownedViewKey_};
    orec::OpRecord* const recp = recs_->lookup(key, !gpuscene::checksOff());
    if (recp == nullptr) {
        // (not a candidate: the first reason it is not eligible, for the counters)
        const orec::Excl ex = recExclusion(op);
        if (ex != orec::Excl::Count) ++W.leftExcl[static_cast<std::size_t>(ex)];
        else ++W.leftNoRecord;
        return false;
    }
    const orec::OpRecord& rec = *recp;
    rec.lastSeen = dev_.stats().frames;
    if (rec.ordered) {
        ++W.leftOrdered;  // F9 (native.owned_ordered): an order-dependent op stays in the list; its slot draws it from its records at its place (orderedPlace)
        return false;
    }
    if (rec.actor) {
        // F6-1: an actor record is owned only while the setting is on (its draws need the persistent path); its stamp is read in full every frame
        if (!ownedActorsOn()) return false;
        ++actorW_.seenByView[ownedCur_ != ViewKind::Main ? 2 : op.list == List::Solid ? 1 : 0];
    }
    // a record exists only for an eligible op; of recExclusion's reasons the stamps hold the overlay flags, the fade, the light list, the shader's class / sort id /
    // depth bias; what they do not: the hierarchy flag of the context and the table lighting
    if (op.list == List::Solid && !tableLit_) {
        ++W.leftExcl[static_cast<std::size_t>(orec::Excl::NotTableLit)];
        return false;
    }
    if (!orec::hierarchyOwned() && get<std::int32_t>(op.raw.context, 0x34) > 0) {
        ++W.leftExcl[static_cast<std::size_t>(orec::Excl::Hierarchy)];
        return false;
    }
    if (!rec.ownable) {
        ++W.leftNotOwnable;
        return false;
    }
    // F2e-1 (7.30): a record no engine event touched is valid on its polled inputs alone (depFast); a marked one, or the 1 in 16 of the rolling scrub, runs the full stamp
    const bool events = depEvents() && !rec.actor && !rec.instances;  // (F2f: an instance list changes without an engine event: its full stamp every frame)
    int fast = -2;
    if (events) fast = depFast(op, rec);
    if (fast >= 0) {
        ++W.leftStamp[static_cast<std::size_t>(fast)];
        return false;
    }
    const bool scrub = events && fast == -1 && (W.seen & 15u) == 0 && !gpuscene::checksOff();
    if (events && fast == -1 && !scrub) {
        ++depW_.fast;
    } else {
        if (scrub) ++depW_.scrubbed;
        else if (events) ++depW_.slow;
        orec::Stamp st;
        if (!recStamp(op, st)) {
            ++W.leftNoRecord;
            return false;
        }
        orec::Stamp a = rec.stamp;
        a.view = a.materials = 0;
        int d = orec::firstDifference(a, st);
        if (d == 4 && rec.actor && actorPickSwap(*recp, st.lightmaps)) {  // (F6-2: an actor's morph pick seen before: its draws swapped in)
            a = rec.stamp;
            a.view = a.materials = 0;
            d = orec::firstDifference(a, st);
        }
        if (d >= 0) {
            // (a scrub finding with no mark = nothing announced it: an EVENT MISS; the polled-class fields never get here from the fast path)
            if (scrub) depEventMiss(op, rec, d, "rolling scrub");
            ++W.leftStamp[static_cast<std::size_t>(d)];
            return false;
        }
        if (events && !scrub) {
            ++depW_.slowClean;
            depVerified(rec);
        }
    }
    if (const int live = recLiveWhy(rec); live >= 0) {
        ++W.leftStamp[live == static_cast<int>(orec::kStampFields) + 4 ? 3 : 2];  // (illumination slot gone / a pending load completed: the engine draws it, the composition rebuilds the record)
        return false;
    }
    OwnedView& V = ownedView_;
    if (!V.adminKnown) {
        V.admin = ptr(rec.anchors[7], 0x220);  // (the shader's material admin: the view's; its pass-dependent bytes are stamped at the pass: ownedPass)
        V.adminKnown = true;
    }
    for (const orec::DrawRec& r : rec.draws) {
        if (!r.scene || r.cd == nullptr || !r.cd->valid) {
            ++W.leftScene;
            return false;
        }
    }
    if (rec.actor) {
        ++actorW_.byView[ownedCur_ != ViewKind::Main ? 2 : op.list == List::Solid ? 1 : 0];
        ++actorW_.cenOwned[ownedCur_ == ViewKind::Main ? 0 : ownedCur_ == ViewKind::Cascade ? 1 : 2][op.list == List::Solid ? 1 : 0];
    }
    return true;
}

void StaticOps::ownedTake(List list, std::vector<Op>&& ops, std::uint64_t compactNs) {
    ownedStats().owned += ops.size();
    ownedStats().compactNs += compactNs;
    ownedOps_[list == List::Solid ? 1 : 0].swap(ops);
}

// the record's read log against the engine's memory, at the pass (some of what the composition read is the pass's own state: the admin's pass type)
bool StaticOps::ownedAuditOk(const Op& op, const orec::OpRecord& rec) {
    if (rec.reads.empty() || ret::validate(rec.reads.data(), rec.reads.size())) return true;
    if (ownedLogged_ < 16) {
        ++ownedLogged_;
        for (const ret::ReadRec& r : rec.reads) {
            if (ret::validate(&r, 1)) continue;
            std::size_t cls = orec::kAuditCount - 1;
            for (std::size_t a = 0; a < 8; ++a) {
                const auto base = reinterpret_cast<std::uintptr_t>(rec.anchors[a]);
                const auto at = reinterpret_cast<std::uintptr_t>(r.addr);
                if (rec.anchors[a] != nullptr && at >= base && at < base + 0x600) {
                    cls = a;
                    break;
                }
            }
            std::uint64_t now = 0;
            if (r.kind == 0 && r.size <= 8) readAt(r.addr, 0, now);
            spdlog::info("native: owned static: the read log of {} says changed ({} read of {} bytes at {}, in the {} +{:#x}, was {:#x}, now {:#x})", describe(op), r.kind == 1 ? "block" : "word", r.size,
                         static_cast<const void*>(r.addr), orec::kAuditNames[cls], cls < 8 ? reinterpret_cast<std::uintptr_t>(r.addr) - reinterpret_cast<std::uintptr_t>(rec.anchors[cls]) : 0, r.value, now);
            break;
        }
    }
    return false;
}

// the materials' records polled (the composition's poll, once per frame) and their structure versions equal the record's stamp
bool StaticOps::ownedMaterialsOk(const orec::OpRecord& rec) {
    gpuscene::MaterialTable& mt = gpuscene::materialtable();
    const std::uint64_t frame = dev_.stats().frames + 1;
    std::uint64_t h = 0;
    const auto tm = tnow();
    struct Guard {
        std::uint64_t& ns;
        Clock::time_point t0;
        ~Guard() { ns += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(tnow() - t0).count()); }
    } guard{ownedStats().matNs, tm};
    for (const std::uint32_t slot : rec.matSlots) {
        if (slot >= gpuscene::MaterialTable::kCapacity) return false;
        if (slot >= ownedPolled_.size()) ownedPolled_.resize(gpuscene::MaterialTable::kCapacity, 0);
        if (ownedPolled_[slot] != frame) {
            if (!mt.pollOwned(slot, &StaticOps::materialTexture, this)) return false;
            ownedPolled_[slot] = frame;
        }
        h = mix(mix(h, slot), mt.structVersion(slot));
    }
    return h == rec.stamp.materials;
}

// the engine slot's non-drawing side effects of the op (the lean commit's order): BindLightmaps(1), the resource touches, stream 3
void StaticOps::ownedSideEffects(const orec::OpRecord& rec) {
    OwnedStats& W = ownedStats();
    struct Guard {
        std::uint64_t& ns;
        Clock::time_point t0 = tnow();
        ~Guard() { ns += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(tnow() - t0).count()); }
    } guard{W.sideNs};
    if (rec.bindLightmaps && rec.lightmapRes != nullptr) {
        bindLightmaps(static_cast<U8*>(rec.lightmapRes));  // (our copy of the admin's lightmap slots)
        reinterpret_cast<BindLightmapsFn>(engine::sym().meshBindLightmaps)(rec.lightmapRes, 1);
        ++W.lightmaps;
    }
    for (const void* res : rec.touches) {
        touchNow(res);
        ++W.touches;
    }
    for (const orec::OpRecord::Stream3& x : rec.stream3Prims) {
        static_cast<hal::vulkan::HalPrimitive*>(x.primitive)->EnableStream(3, x.on);
        ++W.stream3;
    }
    if (rec.instances) instanceSideEffects(rec);  // F2f: eCRenderContextMesh::Render's render-instance sort
}

// one op from its record: false = not drawn (why: a Fallback code), anything queued before the refusal stays (opaque draws: a repeat changes nothing)
bool StaticOps::ownedDrawOp(const Op& op, const orec::OpRecord& rec, const d3d9::OwnedWindows& viewWin, bool viewWinOk, int& why) {
    OwnedStats& W = ownedStats();
    if (!viewWinOk) {
        why = kFbView;
        return false;
    }
    if (!ownedMaterialsOk(rec)) {
        why = kFbMaterials;
        return false;
    }
    U8* ctx = static_cast<U8*>(op.raw.context);
    U8* entity = ptr(ctx, 0x10);
    // the object record: the entity's matrix as the signals hold it (the draw's composed rows would be these), the fade 1 of a z draw / the op's
    // (7.27: off the check frames a record current by the scene table's signals is served without reading the entity's matrix)
    d3d9::OwnedWindows::Win objWin;
    if (entity == nullptr || rec.instances) {  // (F2f: an instance op is drawn by the persistent path only)
        why = kFbObject;
        return false;
    }
    if (gpuscene::verifyFrame() || !gpuscene::objecttable().serveFast(entity, 0x1eu, op.list == List::ZPass ? 1.0f : op.raw.fade, objWin)) {
        float world[16];
        if (!engine::safeRead(entity + 0x60, world, sizeof(world))) {
            why = kFbObject;
            return false;
        }
        float composed[gpuscene::kObjectRegs][4] = {};
        composed[1][3] = op.list == List::ZPass ? 1.0f : op.raw.fade;
        {
            float rows[3][4];
            gpuscene::objectWorldRows(world, rows);
            std::memcpy(composed[2], rows, sizeof(rows));
        }
        if (gpuscene::objecttable().serve(entity, composed, 0x1eu, objWin) != gpuscene::ObjectWhy::Served) {
            why = kFbObject;
            return false;
        }
    }
    gpuscene::LightingImages& li = gpuscene::lightingimages();
    gpuscene::IllumTable& illum = gpuscene::illumtable();
    d3d9::draws::Tag& tag = dev_.drawTag();
    const d3d9::draws::Tag baseTag = tag;
    for (std::size_t k = 0; k < rec.draws.size(); ++k) {
        const orec::DrawRec& r = rec.draws[k];
        const d3d9::Device::CachedDraw& cd = *r.cd;
        d3d9::Device::DeriveIn in;
        for (std::size_t i = 0; i < 4; ++i) {
            in.streams[i] = const_cast<d3d9::Buffer*>(static_cast<const d3d9::Buffer*>(r.streams[i]));
            in.strides[i] = r.strides[i];
        }
        in.indices = const_cast<d3d9::Buffer*>(static_cast<const d3d9::Buffer*>(r.indices));
        for (std::uint32_t m = r.texMask; m != 0; m &= m - 1) {
            const std::uint32_t st = static_cast<std::uint32_t>(std::countr_zero(m));
            in.tex[st] = const_cast<d3d9::Texture*>(static_cast<const d3d9::Texture*>(r.tex[st]));
            for (std::uint32_t i = 0; i < 7; ++i) in.ss[st][i] = r.ss[st][i];
        }
        in.alphaFunc = r.alphaTestState != 0 ? r.alphaFunc : 8u;
        {
            // WS33: a fading masked shader's alpha reference from the op's fade now (the record holds maskRef)
            std::uint32_t ref;
            float mv;
            orec::liveMask(r, op.list == List::ZPass ? 1.0f : op.raw.fade, ref, mv);
            in.alphaRef = static_cast<float>(ref & 0xffu);
            in.psC5[3] = r.maskSet ? mv : 0.0f;
        }
        in.psC5[0] = mirror_.adminPs[5][0];
        in.psC5[1] = mirror_.adminPs[5][1];
        in.psC5[2] = mirror_.adminPs[5][2];
        gpuscene::ComposeParams p;
        p.tableLit = r.lightTableLit;
        p.holdsAll = r.lightHoldsAll;
        p.n = r.lightN;
        p.firstLight = r.lightFirst;
        if (cd.v.needsAmbient() && r.illumSlot != gpuscene::kNoSlot) {
            // the ambient test of the GI / pack variant decision, from the record's illumination (once per lighting state and frame)
            const auto& amb = cd.ps->semantics[d3d9::Semantic::AmbientLight];
            if (amb.present() && amb.count >= 7 && amb.reg >= 14 && amb.reg + 7 <= 14 + 24) {
                const std::uint64_t key = mix(mix(mix(mix(r.illumSlot, (p.tableLit ? 1u : 0u) | (p.holdsAll ? 2u : 0u)), p.n), p.firstLight), amb.reg);
                if (const bool* hit = ownedAmbient_.get(key)) {
                    in.ambientLit = *hit;
                } else {
                    float L[24][4]{};
                    bool lit = false;
                    if (illum.compose(r.illumSlot, p, L)) {
                        for (std::int32_t i = 0; i < 7 && !lit; ++i) {
                            const float* c = L[amb.reg - 14 + i];
                            lit = c[0] != 0.0f || c[1] != 0.0f || c[2] != 0.0f || c[3] != 0.0f;
                        }
                    }
                    ownedAmbient_.put(key, lit);
                    in.ambientLit = lit;
                }
            }
        }
        // the windows: the view's, the material record's, the object record's, the lighting entry's
        d3d9::OwnedWindows dw;
        dw.w[0][0] = viewWin.w[0][0];
        dw.w[1][0] = viewWin.w[1][0];
        dw.w[0][1] = r.vs1Offered ? viewWin.w[0][1] : d3d9::OwnedWindows::Win{};
        {
            // (once per material slot and pass: the record's windows do not depend on the draw)
            auto mc = ownedCache_.mat.find(r.matSlot);
            if (mc == ownedCache_.mat.end()) {
                d3d9::OwnedWindows mw;
                gpuscene::materialtable().fillWindows(r.matSlot, r.vsSet.data(), r.psSet.data(), mw, true);
                mc = ownedCache_.mat.emplace(r.matSlot, mw).first;
            }
            dw.w[0][3] = mc->second.w[0][3];
            dw.w[1][2] = mc->second.w[1][2];
        }
        if (r.vs1Offered) dw.w[0][2] = objWin;
        if (li.active() && r.illumSlot != gpuscene::kNoSlot) {
            const std::uint64_t lkey = mix(mix(mix(r.illumSlot, (p.tableLit ? 1u : 0u) | (p.holdsAll ? 2u : 0u)), p.n), p.firstLight);
            std::uint32_t entry;
            if (const std::uint32_t* lc = ownedCache_.light.get(lkey)) {
                entry = *lc;
            } else {
                entry = li.entryFor(r.illumSlot, p);
                ownedCache_.light.put(lkey, entry);
            }
            if (entry != gpuscene::kNoEntry && li.ready()) {
                d3d9::OwnedWindows::Win& lw = dw.w[1][3];
                lw.kind = d3d9::OwnedWindows::Kind::Lighting;
                lw.base = li.windowBase(entry);
                lw.covered = gpuscene::kLightingRegs;
                lw.lightEntry = entry;
            }
        }
        // the device state the draw is validated against: its shaders, the tag the observers / replacers / the pack's word look at
        if (dev_.vertexShader() != cd.vs) dev_.setVertexShaderRef(d3d9::ShaderRef(const_cast<d3d9::Shader*>(cd.vs)));
        if (dev_.pixelShader() != cd.ps) dev_.setPixelShaderRef(d3d9::ShaderRef(const_cast<d3d9::Shader*>(cd.ps)));
        tag = baseTag;
        tag.subMesh = r.tagSubMesh;
        tag.material = r.tagMaterial;
        tag.meshResource = r.tagMeshResource;
        tag.water = static_cast<d3d9::draws::Water>(r.tagWater);
        tag.materialName = r.tagMaterialName;
        const auto ts = tnow();
        const int rc = dev_.replayOwned(cd, in, dw);
        W.submitNs += ns(ts, tnow());
        if (rc != 0) {
            why = kFbRefused;
            lateDetail_ = lateOfCode(dev_, cd, rc);
            markStale(rec, lateDetail_);
            tag = baseTag;
            return false;
        }
    }
    tag = baseTag;
    return true;
}

std::uint32_t StaticOps::ownedPass(bool solid) {
    std::vector<Op>& ops = ownedOps_[solid ? 1 : 0];
    if (ops.empty()) return 0;
    OwnedStats& W = ownedStats();
    PersistStats& PS = persistStats();
    const bool mainView = ownedCur_ == ViewKind::Main;
    if (!inView_ || viewKind_ != ownedCur_) {
        W.undrawn += ops.size();
        ops.clear();
        return 0;
    }
    const auto t0 = tnow();
    const std::uint64_t submit0 = W.submitNs, side0 = W.sideNs, mat0 = W.matNs;
    if (ownedDelta_) ++deltaPassesW_;
    ret::gLog = nullptr;
    finishOp();
    leanAbort();
    // the view as the first op's composition would have made it
    bool viewOk = view_.valid;
    if (!viewOk && ownedView_.admin != nullptr) viewOk = composeView(ownedView_.admin);
    const auto tPrep = tnow();
    g_passPhaseNs[0] += ns(t0, tPrep);
    ++opSerial_;  // (the sampler snapshot of the polls is read afresh)
    // the view's stamp as the admin is now (the pass's state: the admin's type / mode bytes differ between the z and the solid pass)
    const std::uint64_t viewStamp = viewOk ? recViewStamp() : 0;
    d3d9::OwnedWindows viewWin;
    bool viewWinOk = false;
    const std::size_t opsInPass = ops.size();
    if (viewOk) {
        initMirror();
        std::memcpy(mirror_.adminVs[0], view_.vp, 64);  // (no depth-bias material is owned: c0..c3 = the view-projection)
        // scene ABI v2 (7.19): the view goes into the view table's fixed slot of the pass (0 z, 1 solid) and the draws read it from there; without the table (or when the
        // slot was set otherwise this frame) the v1 view block of the window tables is used as before
        gpuscene::ViewTable& vt = gpuscene::viewtable();
        if (vt.active() && vt.ready() && dev_.sceneViewsReady()) {
            float posFix[4];
            dev_.viewPosFix(posFix);
            if (f2c4::enabled() && mainView) {
                // item 1: a view block that differs from the same pass's earlier one of this frame (a second main view with another camera / viewport)
                f2c4::Counters& m = f2c4::counters();
                std::uint64_t h = 0;
                const auto add = [&](const float* f, std::size_t n) {
                    for (std::size_t i = 0; i < n; ++i) h = f2c4::mix64(h, std::bit_cast<std::uint32_t>(f[i]));
                };
                add(mirror_.adminVs[0], 12 * 4);
                add(mirror_.adminVs[12], 19 * 4);
                add(mirror_.adminPs[0], 5 * 4);
                add(posFix, 4);
                add(mirror_.adminPs[5], 3);
                const std::size_t k = solid ? 1 : 0;
                ++m.passViews[k];
                if (m.lastHashFrame[k] == dev_.stats().frames && m.lastHash[k] != h) ++m.viewDiffers[k];
                m.lastHash[k] = h;
                m.lastHashFrame[k] = dev_.stats().frames;
            }
            const std::uint32_t slot = ownedSlotOfKey(ownedViewKey_, solid);
            gpuscene::ViewTable::Regs regs;
            regs.vs0 = mirror_.adminVs;
            regs.vs1 = mirror_.adminVs + 12;
            regs.ps0 = mirror_.adminPs;
            regs.posFix = posFix;
            regs.c5 = mirror_.adminPs[5];
            viewWinOk = vt.set(slot, regs) && vt.fillWindows(slot, viewWin);
            if (!viewWinOk) viewWin.clear();
        }
        if (!viewWinOk) viewWinOk = gpuscene::windowtables().fillViews(dev_, viewWin, mirror_.adminVs + 12, 0x7ffffu, mirror_.adminVs, mirror_.adminPs);
    }
    const auto tView = tnow();
    g_passPhaseNs[1] += ns(tPrep, tView);
    // the device state to give back: shaders, tag, the register file (loaded for the observers that read material constants)
    static float savedVs[d3d9::kVsFloatConsts][4], savedPs[d3d9::kPsFloatConsts][4];
    std::memcpy(savedVs, dev_.vsConstants(), sizeof(savedVs));
    std::memcpy(savedPs, dev_.psConstants(), sizeof(savedPs));
    const std::uint64_t loadedBefore = dev_.ownedReplayStats.registersLoaded;
    const d3d9::ShaderRef vsSaved = dev_.vertexShaderRef(), psSaved = dev_.pixelShaderRef();
    d3d9::draws::Tag& tag = dev_.drawTag();
    const d3d9::draws::Tag savedTag = tag;
    W.prepNs += ns(tPrep, tnow());
    const auto tSave = tnow();
    g_passPhaseNs[2] += ns(tView, tSave);
    ownedAmbient_.clear();
    ownedCache_.mat.clear();
    ownedCache_.light.clear();
    ++ownedPassSerial_;
    std::uint32_t drawn = 0;
    dev_.setSceneIssue(true);
    // F2c-4a: persistent draws (frame-ownership.md 7.21): the pass's env epoch, the reserved ref list / argument blocks, the rolling scrub's stride
    bool persistent = false;
    std::uint32_t persistBound = 0;
    std::uint64_t epoch = 0;
    std::uint32_t scrubStride = 0, scrubPhase = 0, viewSlotP = 0;
    ownedItems_.clear();
    ownedItemOp_.clear();
    ownedRecPtrs_.assign(ops.size(), nullptr);
    {
        std::uint32_t bound = 0;
        for (std::size_t i = 0; i < ops.size(); ++i) {
            if (!recs_) break;
            const Op& o = ops[i];
            const orec::OpRecord* const rp = recs_->lookup(orec::Key{o.raw.context, o.raw.desc, static_cast<std::uint8_t>(o.list), ownedViewKey_}, !gpuscene::checksOff());
            if (rp != nullptr) {
                ownedRecPtrs_[i] = rp;
                bound += static_cast<std::uint32_t>(rp->draws.size());
            }
        }
        if (ownedPersistent_ && viewWinOk && viewWin.viewSlot != d3d9::OwnedWindows::kNoView && gpuscene::drawrecords().ready() && bound != 0) {
            bool ok = dev_.ownedBeginScope();
            if (ok) epoch = dev_.ownedEnvEpoch(solid, viewWin.viewSlot, ok);
            if (ok) {
                if (dev_.ownedReserve(bound, ownedArena_)) {
                    persistent = true;
                    persistBound = bound;
                    viewSlotP = viewWin.viewSlot;
                    const std::uint64_t perFrame = 16;  // (the rolling scrub: draws re-derived and compared with their slot per frame)
                    scrubStride = gpuscene::checksOff() ? 0u : static_cast<std::uint32_t>(std::max<std::uint64_t>(16, (bound + perFrame / 2 - 1) / (perFrame / 2)));  // (at most one draw in 16, 8 per pass in the big ones; native.owned_check = 0: none)
                    scrubPhase = scrubStride != 0 ? static_cast<std::uint32_t>((++persistScrubTick_ * 7919u) % scrubStride) : 0u;
                    ++PS.passes;
                    persistPassDraw_ = 0;
                    dev_.ownedBulkBegin(solid, mainView);  // F2c-4b: the bulk observers' list of this pass (a cascade's pass: the per-draw observers' loop)
                    const std::size_t kk = std::min<std::size_t>(viewSlotP, std::size(persistEnvLast_) - 1);
                    if (epoch != persistEnvLast_[kk]) {
                        ++PS.envChanges;
                        persistEnvLast_[kk] = epoch;
                    }
                } else {
                    ++PS.arenaFailed;
                }
            }
        }
    }
    const auto tLoop = tnow();
    g_passPhaseNs[3] += ns(tSave, tLoop);
    // an owned op composed where the engine's slot would have run it (the record is rebuilt from this composition)
    const auto composeLate = [&](Op& op, int why) {
        ++W.fallback[why];
        {
            // F15-1: the root reason (a refused draw: what its refusal site recorded)
            static constexpr int kOfFb[kFbCount] = {kLateView, kLateMaterials, kLateObject, kLateOther, kLateNoRecord, kLateNoView, kLateLost, kLateAudit};
            const int lw = why == kFbRefused ? lateDetail_ : kOfFb[why];
            ++W.late[lw];
            ++late1s_.why[lw];
            ++late1s_.ops[mainView ? 0 : 1];
            lateDetail_ = kLateOther;
        }
        dev_.setSceneIssue(false);
        if (op.lazy && opResolveFn_ != nullptr) opResolveFn_(opResolveSelf_, op);
        tag = savedTag;
        tag.source = op.kind == OpKind::Animation ? d3d9::draws::Source::Skinned : d3d9::draws::Source::Mesh;
        tag.context = op.raw.context;
        tag.entity = op.entity != nullptr ? op.entity : ptr(op.raw.context, 0x10);
        tag.opDesc = op.raw.desc;
        tag.subMesh = tag.material = tag.meshResource = nullptr;
        tag.water = d3d9::draws::Water::None;
        tag.materialName = nullptr;
        opEnter(op);
        if (op_ == &op) {
            ++W.lateOps;
            W.lateDraws += drawCount_;
            drawn += static_cast<std::uint32_t>(drawCount_);
        } else {
            ++W.fallback[kFbLost];
        }
        finishOp();
        dev_.setSceneIssue(true);
    };
    // persistent frames: the items collected so far are queued (one indirect draw per bucket) before an op is composed late: a composition rebuilds / may drop op
    // records, which the pending items point into (and the late op's texture transition makes the next ops' derivations succeed, as in the per-draw path). A failed
    // flush queued nothing: the ops that contributed are composed instead
    std::uint32_t flushedDraws = 0;
    const auto flushItems = [&] {
        if (persistent && mainView) {
            // F2c-4b: the bulk observers see the draws collected so far (before an op is composed late: its record may be dropped)
            const auto tb = tnow();
            dev_.ownedBulkFlush(false);
            PS.bulkNs += ns(tb, tnow());
        }
        if (!persistent || ownedItems_.empty()) return;
        const auto tf = tnow();
        const bool ok = dev_.ownedFlush(ownedItems_, ownedArena_, viewSlotP, gpuscene::drawrecords().recordsRef(), gpuscene::drawrecords().recordsShadow(), gpuscene::DrawRecordTable::kCapacity);
        PS.flushNs += ns(tf, tnow());
        PS.items += ownedItems_.size();
        flushedDraws += static_cast<std::uint32_t>(ownedItems_.size());
        std::vector<std::uint32_t> failed;
        if (!ok) {
            ++PS.flushFailed;
            std::uint32_t last = ~0u;
            for (const std::uint32_t oi : ownedItemOp_) {
                if (oi == last) continue;
                last = oi;
                failed.push_back(oi);
            }
        }
        ownedItems_.clear();
        ownedItemOp_.clear();
        // (the next flush of this pass needs a block of its own: the queued indirect draws still read this one)
        if (flushedDraws < persistBound) {
            if (!dev_.ownedReserve(persistBound - flushedDraws, ownedArena_)) {
                ++PS.arenaFailed;
                persistent = false;  // (the rest of the pass: the per-draw path)
            }
        }
        for (const std::uint32_t oi : failed) {
            lateDetail_ = kLateFlush;
            composeLate(ops[oi], kFbRefused);
        }
    };
    for (std::size_t opIndex = 0; opIndex < ops.size(); ++opIndex) {
        Op& op = ops[opIndex];
        if ((ws37Off() & 4u) == 0) {
            // WS37: the ops' records are scattered heap objects (record -> draws array -> each draw's retained CachedDraw): three stages ahead, one level each
            if (opIndex + 9 < ops.size()) prefetchLine(ownedRecPtrs_[opIndex + 9]);
            if (opIndex + 6 < ops.size()) {
                if (const orec::OpRecord* nr = ownedRecPtrs_[opIndex + 6]) prefetchLine(nr->draws.data());
            }
            if (opIndex + 3 < ops.size()) {
                if (const orec::OpRecord* nr = ownedRecPtrs_[opIndex + 3]) {
                    const std::size_t nd = std::min<std::size_t>(nr->draws.size(), 3);
                    for (std::size_t j = 0; j < nd; ++j) {
                        const char* cd = reinterpret_cast<const char*>(nr->draws[j].cd.get());
                        prefetchLine(cd);
                        prefetchLine(cd + 64);
                        prefetchLine(cd + 128);
                    }
                }
            }
        }
        const orec::OpRecord* recPtr = ownedRecPtrs_[opIndex];
        tag = savedTag;
        tag.source = op.kind == OpKind::Animation ? d3d9::draws::Source::Skinned : d3d9::draws::Source::Mesh;
        tag.context = op.raw.context;
        tag.entity = op.entity != nullptr ? op.entity : ptr(op.raw.context, 0x10);
        tag.opDesc = op.raw.desc;
        tag.subMesh = tag.material = tag.meshResource = nullptr;
        tag.water = d3d9::draws::Water::None;
        tag.materialName = nullptr;
        int why = kFbNoRecord;
        bool done = false;
        if (recPtr != nullptr) {
            if (!viewOk) {
                why = kFbNoView;
            } else if (recPtr->stamp.view != viewStamp) {
                why = kFbView;
            } else {
                const orec::OpRecord& rec = *recPtr;
                if (dev_.earlyForms_ && ownedMaterialsOk(rec)) {  // (the record's textures are its materials' current ones: polls are once per frame)
                    // F15-1 (frame-ownership.md 14.20): a texture of the op's draws that is not ready for sampling (a render target the engine drew into this frame, still in its
                    // attachment layout) is made ready here, as the late composition's prepareTextures would at this same place (after the queued items), instead of refusing
                    // the draw and composing the op
                    bool need = false;
                    for (const orec::DrawRec& r : rec.draws) {
                        for (std::uint32_t m = r.texMask; m != 0 && !need; m &= m - 1) need = dev_.ownedTextureNeedsPrep(static_cast<const d3d9::Texture*>(r.tex[std::countr_zero(m)]));
                        if (need) break;
                    }
                    if (need) {
                        flushItems();
                        for (const orec::DrawRec& r : rec.draws) {
                            for (std::uint32_t m = r.texMask; m != 0; m &= m - 1) dev_.ownedPrepTexture(const_cast<d3d9::Texture*>(static_cast<const d3d9::Texture*>(r.tex[std::countr_zero(m)])));
                        }
                    }
                }
                const std::size_t itemsBefore = ownedItems_.size();
                if (persistent) {
                    done = ownedDrawOpPersistent(op, rec, viewWin, viewSlotP, epoch, scrubStride, scrubPhase, why);
                    if (done) ownedItemOp_.resize(ownedItems_.size(), static_cast<std::uint32_t>(opIndex));
                    else ownedItems_.resize(itemsBefore);
                } else {
                    done = ownedDrawOp(op, rec, viewWin, viewWinOk, why);
                }
                if (done) {
                    ownedSideEffects(rec);
                    ++W.drawnOps;
                    W.draws += rec.draws.size();
                    drawn += static_cast<std::uint32_t>(rec.draws.size());
                }
            }
        }
        if (!done) {
            flushItems();
            composeLate(op, why);
        }
    }
    flushItems();
    const auto tLoopEnd = tnow();
    g_passPhaseNs[4] += ns(tLoop, tLoopEnd);
    if (persistent && mainView) {
        const auto tb = tnow();
        dev_.ownedBulkFlush(true);  // F2c-4b: the end of the pass (the left list)
        PS.bulkNs += ns(tb, tnow());
    }
    ownedItems_.clear();
    ownedItemOp_.clear();
    dev_.setSceneIssue(false);
    tag = savedTag;
    dev_.setVertexShaderRef(vsSaved);
    dev_.setPixelShaderRef(psSaved);
    if (dev_.ownedReplayStats.registersLoaded != loadedBefore) {
        dev_.setVertexShaderConstantF(0, savedVs[0], d3d9::kVsFloatConsts);
        dev_.setPixelShaderConstantF(0, savedPs[0], d3d9::kPsFloatConsts);
    }
    finishOp();
    ops.clear();
    if (f2c4::enabled() && mainView) {
        f2c4::Counters& m = f2c4::counters();
        const std::size_t k = solid ? 1 : 0;
        m.maxDrawsPerPass[k] = std::max<std::uint64_t>(m.maxDrawsPerPass[k], drawn);
        m.maxOpsPerPass[k] = std::max<std::uint64_t>(m.maxOpsPerPass[k], opsInPass);
    }
    g_passPhaseNs[5] += ns(tLoopEnd, tnow());
    ++g_passPhaseCount[0];
    g_passPhaseCount[1] += persistent ? 1 : 0;
    g_passPhaseCount[2] += opsInPass;
    const std::uint64_t total = ns(t0, tnow());
    const std::uint64_t sub = (W.submitNs - submit0) + (W.sideNs - side0) + (W.matNs - mat0);
    W.buildNs += total > sub ? total - sub : 0;
    return drawn;
}

// ---- F2c-4a persistent owned draws (frame-ownership.md 7.21, native.owned_persistent) ---------------------------------------------------------------------------

void StaticOps::PersistStats::add(const PersistStats& o) {
    ops += o.ops; draws += o.draws; reused += o.reused; derived += o.derived; derivedChanged += o.derivedChanged; tableFull += o.tableFull; refused += o.refused;
    observerRefused += o.observerRefused; injected += o.injected; scrubbed += o.scrubbed; scrubMiss += o.scrubMiss; checkCompared += o.checkCompared; checkSkipped += o.checkSkipped;
    checkMiss += o.checkMiss; passes += o.passes; envChanges += o.envChanges; flushFailed += o.flushFailed; arenaFailed += o.arenaFailed;
    sigNs += o.sigNs; deriveNs += o.deriveNs; observeNs += o.observeNs; flushNs += o.flushNs; windowNs += o.windowNs; items += o.items; bulkNs += o.bulkNs;
}

void StaticOps::setOwnedPersistent(bool on) {
    if (on == ownedPersistent_) return;
    ownedPersistent_ = on;
    gpuscene::drawrecords().setActive(on);
    if (on) {
        char v[16] = {};
        if (GetEnvironmentVariableA("RVK_F2C4A_INJECT", v, sizeof(v)) != 0) persistInjectEvery_ = static_cast<std::uint64_t>(std::strtoull(v, nullptr, 10));
        if (persistInjectEvery_ != 0) spdlog::warn("native: owned persistent: FAULT INJECTION on (RVK_F2C4A_INJECT={}): every {}th dependency change is not noticed", persistInjectEvery_, persistInjectEvery_);
    } else if (recs_) {
        for (auto& kv : recs_->map) {
            for (orec::DrawRec& d : kv.second->draws) d.persist.valid = false;
        }
    }
    spdlog::info("native: owned persistent {}", on ? "on" : "off");
}

// the ambient test of the GI / pack variant decision of a draw, from its record's illumination (once per lighting state and pass)
bool StaticOps::ownedAmbientLit(const orec::DrawRec& r, const gpuscene::ComposeParams& p) {
    const d3d9::Device::CachedDraw& cd = *r.cd;
    if (!(cd.v.needsAmbient() && r.illumSlot != gpuscene::kNoSlot)) return false;
    const auto& amb = cd.ps->semantics[d3d9::Semantic::AmbientLight];
    if (!(amb.present() && amb.count >= 7 && amb.reg >= 14 && amb.reg + 7 <= 14 + 24)) return false;
    const std::uint64_t key = mix(mix(mix(mix(r.illumSlot, (p.tableLit ? 1u : 0u) | (p.holdsAll ? 2u : 0u)), p.n), p.firstLight), amb.reg);
    if (const bool* hit = ownedAmbient_.get(key)) return *hit;
    float L[24][4]{};
    bool lit = false;
    int cwhy = 0;
    const bool composed = gpuscene::illumtable().compose(r.illumSlot, p, L, &cwhy);
    if (composed) {
        for (std::int32_t i = 0; i < 7 && !lit; ++i) {
            const float* c = L[amb.reg - 14 + i];
            lit = c[0] != 0.0f || c[1] != 0.0f || c[2] != 0.0f || c[3] != 0.0f;
        }
    }
    static int ambLogged = 0;
    if (!lit && cd.v.gbufWanted && ambLogged < 12) {
        ++ambLogged;
        spdlog::info("native: owned ambient test false for a G-buffer draw: illum slot {}, compose {} (why {}), params tableLit {} holdsAll {} n {} first {}, amb reg {}, L[amb] {:.3f} {:.3f} {:.3f} {:.3f}, ps {:x}", r.illumSlot,
                     composed, cwhy, p.tableLit, p.holdsAll, p.n, p.firstLight, amb.reg, L[amb.reg - 14][0], L[amb.reg - 14][1], L[amb.reg - 14][2], L[amb.reg - 14][3], cd.ps->hash);
    }
    ownedAmbient_.put(key, lit);
    return lit;
}

void StaticOps::ownedMakeIn(const orec::DrawRec& r, bool ambientLit, d3d9::Device::DeriveIn& in, float fade) {
    for (std::size_t i = 0; i < 4; ++i) {
        in.streams[i] = const_cast<d3d9::Buffer*>(static_cast<const d3d9::Buffer*>(r.streams[i]));
        in.strides[i] = r.strides[i];
    }
    in.indices = const_cast<d3d9::Buffer*>(static_cast<const d3d9::Buffer*>(r.indices));
    for (std::uint32_t m = r.texMask; m != 0; m &= m - 1) {
        const std::uint32_t st = static_cast<std::uint32_t>(std::countr_zero(m));
        in.tex[st] = const_cast<d3d9::Texture*>(static_cast<const d3d9::Texture*>(r.tex[st]));
        for (std::uint32_t i = 0; i < 7; ++i) in.ss[st][i] = r.ss[st][i];
    }
    in.alphaFunc = r.alphaTestState != 0 ? r.alphaFunc : 8u;
    std::uint32_t ref;
    float mv;
    orec::liveMask(r, fade, ref, mv);  // (WS33)
    in.alphaRef = static_cast<float>(ref & 0xffu);
    in.psC5[0] = mirror_.adminPs[5][0];
    in.psC5[1] = mirror_.adminPs[5][1];
    in.psC5[2] = mirror_.adminPs[5][2];
    in.psC5[3] = r.maskSet ? mv : 0.0f;
    in.ambientLit = ambientLit;
}

// the draw's eight windows: the view's (per pass), the material record's, the object record's, the lighting entry's. `cached` = the per-pass memos (the owned path);
// else everything afresh (the check frames)
void StaticOps::ownedBuildWindows(const orec::DrawRec& r, const d3d9::OwnedWindows& viewWin, const d3d9::OwnedWindows::Win& objWin, const gpuscene::ComposeParams& p, bool cached, d3d9::OwnedWindows& dw) {
    using Win = d3d9::OwnedWindows::Win;
    dw.viewSlot = viewWin.viewSlot;
    dw.w[0][0] = viewWin.w[0][0];
    dw.w[1][0] = viewWin.w[1][0];
    dw.w[0][1] = r.vs1Offered ? viewWin.w[0][1] : Win{};
    dw.w[1][1] = Win{};
    if (cached && r.matSlot < gpuscene::MaterialTable::kCapacity) {
        if (ownedMatWin_.empty()) ownedMatWin_.resize(gpuscene::MaterialTable::kCapacity);
        MatWinEntry& e = ownedMatWin_[r.matSlot];
        if (e.pass != ownedPassSerial_) {
            d3d9::OwnedWindows mw;
            gpuscene::materialtable().fillWindows(r.matSlot, r.vsSet.data(), r.psSet.data(), mw, true);
            e.v3 = mw.w[0][3];
            e.p2 = mw.w[1][2];
            e.pass = ownedPassSerial_;
        }
        dw.w[0][3] = e.v3;
        dw.w[1][2] = e.p2;
    } else {
        d3d9::OwnedWindows mw;
        gpuscene::materialtable().fillWindows(r.matSlot, r.vsSet.data(), r.psSet.data(), mw, true);
        dw.w[0][3] = mw.w[0][3];
        dw.w[1][2] = mw.w[1][2];
    }
    dw.w[0][2] = r.vs1Offered ? objWin : Win{};
    dw.w[1][3] = Win{};
    gpuscene::LightingImages& li = gpuscene::lightingimages();
    if (li.active() && r.illumSlot != gpuscene::kNoSlot) {
        std::uint32_t entry;
        if (cached) {
            const std::uint64_t lkey = mix(mix(mix(r.illumSlot, (p.tableLit ? 1u : 0u) | (p.holdsAll ? 2u : 0u)), p.n), p.firstLight);
            if (const std::uint32_t* lc = ownedCache_.light.get(lkey)) {
                entry = *lc;
            } else {
                entry = li.entryFor(r.illumSlot, p);
                ownedCache_.light.put(lkey, entry);
            }
        } else {
            entry = li.entryFor(r.illumSlot, p);
        }
        if (entry != gpuscene::kNoEntry && li.ready()) {
            Win& lw = dw.w[1][3];
            lw.kind = d3d9::OwnedWindows::Kind::Lighting;
            lw.base = li.windowBase(entry);
            lw.covered = gpuscene::kLightingRegs;
            lw.lightEntry = entry;
        }
    }
}

namespace {
inline gpuscene::ComposeParams paramsOf(const orec::DrawRec& r) {
    gpuscene::ComposeParams p;
    p.tableLit = r.lightTableLit;
    p.holdsAll = r.lightHoldsAll;
    p.n = r.lightN;
    p.firstLight = r.lightFirst;
    return p;
}
}  // namespace

// MISS: the persistent content of a draw differs from a fresh derivation although the reuse conditions held. The first few are logged with the differing fields
void StaticOps::ownedMissReport(const char* where, const Op* op, const orec::DrawRec& r, const d3d9::Device::OwnedPersist& fresh, std::uint32_t slot) {
    if (persistMissLogged_ >= 12) return;
    ++persistMissLogged_;
    gpuscene::DrawRecordTable& tab = gpuscene::drawrecords();
    const shader::abi::DrawRecord& a = tab.record(slot);
    const shader::abi::DrawRecord& b = fresh.rec;
    std::string what;
    const auto add = [&](const std::string& s) { what += (what.empty() ? "" : "; ") + s; };
    for (std::uint32_t w = 0; w < shader::abi::kConstWindows; ++w) {
        if (a.vsWin[w] != b.vsWin[w]) add(std::format("VS window {} {:#x} vs {:#x}", w, a.vsWin[w], b.vsWin[w]));
        if (a.psWin[w] != b.psWin[w]) add(std::format("PS window {} {:#x} vs {:#x}", w, a.psWin[w], b.psWin[w]));
    }
    if (a.draw != b.draw) add("block address");
    if (a.flags != b.flags) add(std::format("flags {:#x} vs {:#x}", a.flags, b.flags));
    if (a.c5w != b.c5w) add(std::format("c5.w {:#x} vs {:#x}", a.c5w, b.c5w));
    const shader::abi::DrawBlock& x = tab.block(slot);
    const shader::abi::DrawBlock& y = fresh.blk;
    for (std::uint32_t i = 0; i < shader::abi::kSamplerSlots; ++i) {
        if (x.tex[i] != y.tex[i]) add(std::format("tex[{}] {} vs {}", i, x.tex[i], y.tex[i]));
        if (x.smp[i] != y.smp[i]) add(std::format("smp[{}] {} vs {}", i, x.smp[i], y.smp[i]));
    }
    if (x.alphaFunc != y.alphaFunc || x.alphaRef != y.alphaRef) add(std::format("alpha {} {} vs {} {}", x.alphaFunc, x.alphaRef, y.alphaFunc, y.alphaRef));
    if (x.pad[0] != y.pad[0] || x.pad[1] != y.pad[1]) add(std::format("pad ({}, {}) vs ({}, {})", x.pad[0], x.pad[1], y.pad[0], y.pad[1]));
    if (const shader::abi::VertexFetch* fs = tab.fetchShadow(); fs != nullptr && std::memcmp(&fs[slot], &fresh.fetch, sizeof(fresh.fetch)) != 0) {
        add(std::format("vertex fetch (valid {:#x} vs {:#x}, base vertex {} vs {})", fs[slot].valid, fresh.fetch.valid, fs[slot].baseVertex, fresh.fetch.baseVertex));
    }
    spdlog::error("native: owned persistent: MISS ({}): the persistent draw of {} (slot {}, material '{}') differs from a fresh derivation although nothing it was derived from moved: {}", where,
                  op != nullptr ? describe(*op) : std::string("an op"), slot, r.tagMaterialName != nullptr ? r.tagMaterialName : "", what.empty() ? "(bytes)" : what);
}

// WS9 (frame-ownership.md 14.51): `RVK_WS9_STALE_OFF=1` = the old behaviour (a record the owned path refused as out of date is remade only on a check frame)
bool StaticOps::rebuildStaleOff() {
    static const bool off = [] {
        char v[8] = {};
        return GetEnvironmentVariableA("RVK_WS9_STALE_OFF", v, sizeof(v)) != 0 && v[0] != '0';
    }();
    return off;
}

// WS9: a refusal whose root reason a fresh composition removes marks the record (its late composition remakes it: recEnter). Not the texture / env / table reasons:
// remaking the record changes nothing there
void StaticOps::markStale(const orec::OpRecord& rec, int late) {
    if (late != kLatePending && late != kLateModule && late != kLateArrived && late != kLateDecision) return;
    if (!rec.stale) ++staleMarked_;
    rec.stale = true;
}

// one op from its persistent draw records: false = not drawn (why: a Fallback code); the draws it queued stay in ownedItems_ (the caller drops them)
bool StaticOps::ownedDrawOpPersistent(const Op& op, const orec::OpRecord& rec, const d3d9::OwnedWindows& viewWin, std::uint32_t viewSlot, std::uint64_t epoch, std::uint32_t scrubStride,
                                      std::uint32_t scrubPhase, int& why) {
    PersistStats& S = persistStats();
    const bool timers = f2c4::enabled();
    if (!ownedMaterialsOk(rec)) {
        why = kFbMaterials;
        return false;
    }
    ++S.ops;
    U8* ctx = static_cast<U8*>(op.raw.context);
    U8* entity = ptr(ctx, 0x10);
    // the object record: the entity's matrix as the signals hold it (the draw's composed rows would be these), the fade 1 of a z draw / the op's
    // (7.27: off the check frames a record current by the scene table's signals is served without reading the entity's matrix)
    d3d9::OwnedWindows::Win objWin;
    if (entity == nullptr) {
        why = kFbObject;
        return false;
    }
    if (rec.actor) {
        // F6-1: the actor part's bone image (once per frame and key: written by the first view that draws the part)
        if (!ownedActorWindow(op, rec, objWin, why)) {
            ++actorW_.refusedWindow;
            return false;
        }
        ++actorW_.drawn;
    } else if (rec.instances) {
        // F2f: every draw's window 2 is its own instance row image (below)
        ++instW_.ownedOps;
    } else if (gpuscene::verifyFrame() || !gpuscene::objecttable().serveFast(entity, 0x1eu, op.list == List::ZPass ? 1.0f : op.raw.fade, objWin)) {
        float world[16];
        if (!engine::safeRead(entity + 0x60, world, sizeof(world))) {
            why = kFbObject;
            return false;
        }
        float composed[gpuscene::kObjectRegs][4] = {};
        composed[1][3] = op.list == List::ZPass ? 1.0f : op.raw.fade;
        {
            float rows[3][4];
            gpuscene::objectWorldRows(world, rows);
            std::memcpy(composed[2], rows, sizeof(rows));
        }
        if (gpuscene::objecttable().serve(entity, composed, 0x1eu, objWin) != gpuscene::ObjectWhy::Served) {
            why = kFbObject;
            return false;
        }
    }
    gpuscene::DrawRecordTable& tab = gpuscene::drawrecords();
    d3d9::draws::Tag& tag = dev_.drawTag();
    const d3d9::draws::Tag baseTag = tag;
    const auto restoreTag = [&] { tag = baseTag; };
    for (std::size_t k = 0; k < rec.draws.size(); ++k) {
        const orec::DrawRec& r = rec.draws[k];
        const d3d9::Device::CachedDraw& cd = *r.cd;
        orec::Persist& P = r.persist;
        ++S.draws;
        auto t0 = timers ? tnow() : Clock::time_point{};
        const auto lap = [&](std::uint64_t& acc) {
            if (!timers) return;
            const auto now = tnow();
            acc += ns(t0, now);
            t0 = now;
        };
        const gpuscene::ComposeParams p = paramsOf(r);
        const bool amb = ownedAmbientLit(r, p);
        d3d9::OwnedWindows::Win rowWin;
        if (rec.instances && !gpuscene::rowtable().windowFor(r.row.slot, r.row.bits, rowWin)) {
            ++S.refused;
            restoreTag();
            why = kFbObject;
            return false;
        }
        ownedBuildWindows(r, viewWin, rec.instances ? rowWin : objWin, p, true, P.ow);
        if (rec.instances) ++instW_.ownedDraws;
        // the device state the draw is derived under: its shaders, the tag the observers / replacers / the pack's word look at
        if (dev_.vertexShader() != cd.vs) dev_.setVertexShaderRef(d3d9::ShaderRef(const_cast<d3d9::Shader*>(cd.vs)));
        if (dev_.pixelShader() != cd.ps) dev_.setPixelShaderRef(d3d9::ShaderRef(const_cast<d3d9::Shader*>(cd.ps)));
        tag = baseTag;
        tag.subMesh = r.tagSubMesh;
        tag.material = r.tagMaterial;
        tag.meshResource = r.tagMeshResource;
        tag.water = static_cast<d3d9::draws::Water>(r.tagWater);
        tag.materialName = r.tagMaterialName;
        lap(S.windowNs);
        bool allowed = false;
        const float liveFade = op.list == List::ZPass ? 1.0f : op.raw.fade;
        std::uint64_t sig = dev_.ownedDrawSig(cd, r.streams, r.strides, r.indices, r.tex, amb, P.ow, allowed);
        // WS33: a fading masked shader's alpha reference moves with the op's fade (an integer: few distinct values): a change derives the draw again
        if (r.maskFading) sig = mix(sig, 0x3a5f00d000000000ull | (orec::maskRefLive(r, liveFade) & 0xffu));
        lap(S.sigNs);
        if (!allowed) {
            ++S.refused;
            restoreTag();
            why = kFbRefused;
            lateDetail_ = (cd.vs != nullptr && cd.ps != nullptr && cd.vs->module == cd.vsModule && cd.ps->module == cd.fsModule) ? kLateNotAllowed : kLateModule;
            markStale(rec, lateDetail_);
            return false;
        }
        bool reuse = P.valid && P.handle.has() && tab.live(P.handle.slot) && P.epoch == epoch && P.sig == sig && P.viewSlot == viewSlot;
        const bool scrub = reuse && scrubStride != 0 && (persistPassDraw_++ % scrubStride) == scrubPhase;
        if (!reuse || scrub) {
            if (!P.handle.has()) {
                const std::uint32_t slot = tab.alloc();
                if (slot == gpuscene::kNoSlot) {
                    ++S.tableFull;
                    restoreTag();
                    why = kFbRefused;
                    lateDetail_ = kLateTableFull;
                    return false;
                }
                P.handle.slot = slot;
            }
            d3d9::Device::DeriveIn in;
            ownedMakeIn(r, amb, in, liveFade);
            d3d9::Device::OwnedPersist out;
            const int rc = dev_.ownedDerive(cd, in, P.ow, tab.blockRef(P.handle.slot), tab.zeroRef(), true, out);
            lap(S.deriveNs);
            if (rc != 0) {
                P.valid = false;
                ++S.refused;
                restoreTag();
                why = kFbRefused;
                lateDetail_ = lateOfCode(dev_, cd, rc);
                markStale(rec, lateDetail_);
                return false;
            }
            if (scrub) {
                ++S.scrubbed;
                if (!tab.holds(P.handle.slot, out.rec, out.blk, &out.fetch)) {
                    ++S.scrubMiss;
                    ownedMissReport("rolling scrub", &op, r, out, P.handle.slot);
                }
            } else {
                ++S.derived;
            }
            // FAULT INJECTION (RVK_F2C4A_INJECT=n): every n-th change of a slot's content that a moved dependency makes necessary is not made (the slot keeps its stale content and
            // looks up to date from now on): the check frames / the scrub must find it (MISS)
            bool skipWrite = false;
            if (!scrub && P.valid && persistInjectEvery_ != 0 &&
                !tab.holds(P.handle.slot, out.rec, out.blk, &out.fetch) &&
                ++persistInjectSeen_ % persistInjectEvery_ == 0) {
                skipWrite = true;
                ++S.injected;
            }
            if (!skipWrite && tab.write(P.handle.slot, out.rec, out.blk, &out.fetch) && !scrub) ++S.derivedChanged;
            P.valid = true;
            P.epoch = epoch;
            P.sig = sig;
            P.bucket = out.bucketKey;
            P.viewSlot = viewSlot;
            P.envIndex = persistEnvIndex_;  // (F9 / F14: an ordered segment's env index)
        } else {
            ++S.reused;
        }
        d3d9::Device::OwnedObsInfo obs;
        obs.id = P.handle.slot;
        obs.sig = P.sig;
        obs.epoch = P.epoch;
        obs.changed = !reuse;
        if (!dev_.ownedObserve(cd, P.ow, obs)) {
            ++S.observerRefused;
            restoreTag();
            why = kFbRefused;
            lateDetail_ = kLateObserver;
            return false;
        }
        lap(S.observeNs);
        ownedItems_.push_back({&cd, P.bucket, P.handle.slot});
    }
    restoreTag();
    return true;
}

// check frames (recDraw): would the owned path reuse this draw's slot now? then its content must be what the composition's derivation gives
void StaticOps::ownedMissCheck(const orec::OpRecord& rec, std::size_t k, const d3d9::Device::DeriveIn& in, const d3d9::Device::SceneView& derived) {
    if (!ownedPersistent_ || !ownedStatic_ || k >= rec.draws.size()) return;  // (owned_static tripped by a MISS: the slots are not used any more)
    const orec::DrawRec& r = rec.draws[k];
    orec::Persist& P = r.persist;
    PersistStats& S = persistOfKind(kindOfKey(rec.key.view));
    if (!P.valid || !P.handle.has()) return;  // (no persistent derivation of this draw yet)
    gpuscene::DrawRecordTable& tab = gpuscene::drawrecords();
    gpuscene::ViewTable& vt = gpuscene::viewtable();
    const bool solid = rec.key.list == static_cast<std::uint8_t>(List::Solid);
    const std::uint32_t viewSlot = rec.ordered ? P.viewSlot : ownedSlotOfKey(rec.key.view, solid);  // (F9 / F14: the slot the ordered draw was derived for)
    d3d9::OwnedWindows viewWin;
    d3d9::OwnedWindows::Win objWin;
    if (!tab.ready() || !tab.live(P.handle.slot) || !vt.ready() || !vt.fillWindows(viewSlot, viewWin) || (r.vs1Offered && !ownedObjWindow(rec, r, objWin))) {
        ++S.checkSkipped;
        return;
    }
    const gpuscene::ComposeParams p = paramsOf(r);
    d3d9::OwnedWindows dw;
    ownedBuildWindows(r, viewWin, objWin, p, false, dw);
    bool allowed = false;
    std::uint64_t sig = dev_.ownedDrawSig(*r.cd, r.streams, r.strides, r.indices, r.tex, in.ambientLit, dw, allowed);
    if (r.maskFading) sig = mix(sig, 0x3a5f00d000000000ull | (static_cast<std::uint32_t>(in.alphaRef) & 0xffu));  // (WS33: in = the composition's live reference)
    const bool envSame = P.envIndex >= 0 ? dev_.ownedEnvSameAt(static_cast<std::size_t>(P.envIndex), true, viewSlot, P.epoch) : dev_.ownedEnvSame(solid, viewSlot, P.epoch);
    if (!allowed || P.sig != sig || !envSame) {
        ++S.checkSkipped;  // (the owned path would derive this draw again)
        return;
    }
    d3d9::Device::OwnedPersist fresh;
    if (dev_.ownedBuild(*r.cd, derived, dw, tab.blockRef(P.handle.slot), tab.zeroRef(), fresh) != 0) {
        ++S.checkSkipped;
        return;
    }
    ++S.checkCompared;
    if (!tab.holds(P.handle.slot, fresh.rec, fresh.blk, &fresh.fetch)) {
        ++S.checkMiss;
        ownedMissReport("check frame", op_, r, fresh, P.handle.slot);
    }
}

void StaticOps::ownedAutoOffMiss(std::uint64_t miss) {
    if (!ownedStatic_) return;
    ownedStatic_ = false;
    ownedTripped_ = true;
    for (auto& v : ownedOps_) v.clear();
    ownedView_ = {};
    spdlog::error("native: owned static turned off: {} MISS (a persistent draw judged valid differs from a fresh derivation: a dependency change was not noticed)", miss);
}

// F15-1 (frame-ownership.md 14.20): the composed-late census per second (the warm-up profile): logged only for seconds that composed an owned op late, with the seconds since the
// first owned view of the session
void StaticOps::lateSecondReport() {
    const auto now = Clock::now();
    if (lateStart_ == Clock::time_point{}) {
        lateStart_ = late1sAt_ = now;
        return;
    }
    if (now - late1sAt_ < std::chrono::seconds(1)) return;
    const LateSecond& L = late1s_;
    if (L.ops[0] + L.ops[1] != 0) {
        std::string why;
        for (std::size_t i = 0; i < kLateCount; ++i) {
            if (L.why[i] != 0) why += std::format("{}{} {}", why.empty() ? "" : ", ", kLateNames[i], L.why[i]);
        }
        std::size_t queued = 0;
        std::uint64_t built = 0, failed = 0;
        dev_.variantQueue(queued, built, failed);
        spdlog::info("native: composed late (1 s) t+{:.0f} s: main {} ops in {} views ({:.1f} / view), cascades {} ops in {} views; {}; variant queue {} (built {}, failed {} run total), variant workers allowed {} (engine base {:.1f} ms, target {:.1f})",
                     std::chrono::duration<double>(now - lateStart_).count(), L.ops[0], L.views[0], L.views[0] != 0 ? static_cast<double>(L.ops[0]) / static_cast<double>(L.views[0]) : 0.0,
                     L.ops[1], L.views[1], why, queued, built, failed, dev_.variantWorkersAllowed(), dev_.variantTuneBase(), dev_.variantTuneTarget());
    }
    late1s_ = {};
    late1sAt_ = now;
}

void StaticOps::ownedReport() {
    actorReport();  // F6-1
    orderedReport();  // F9 / F14 (before the window's view count is reset)
    if (f2c4::enabled() && ownedStatic_) {
        // item 6: the distinct buckets of every live record (every 5 s: a walk over the record map)
        f2c4::Counters& m = f2c4::counters();
        std::unordered_set<std::uint64_t> keys;
        std::uint64_t records = 0, draws = 0;
        if (recs_) {
            for (const auto& kv : recs_->map) {
                ++records;
                for (const orec::DrawRec& r : kv.second->draws) {
                    if (r.cd == nullptr || !r.cd->valid) continue;
                    ++draws;
                    keys.insert(dev_.f2c4BucketKey(*r.cd));
                }
            }
        }
        m.liveRecords = records;
        m.liveDraws = draws;
        m.liveBuckets = keys.size();
        f2c4::report();
    }
    if (ownedPersistent_ || persistW_.passes != 0 || persistW_.checkCompared != 0) {
        PersistStats& q = persistW_;
        persistT_.add(q);
        const double nv = static_cast<double>(std::max<std::uint64_t>(1, ownedW_.views));
        static d3d9::Device::OwnedPersistStats lastDs;
        const d3d9::Device::OwnedPersistStats& ds = dev_.ownedPersistStats;
        const gpuscene::DrawRecordTable& tab = gpuscene::drawrecords();
        const std::uint64_t miss = q.scrubMiss + q.checkMiss;
        spdlog::info("native: owned persistent (5 s): {} passes ({} env epoch changes, {} reserve failures, {} flush failures), {} ops / {} draws: reused {} ({:.1f} %), derived {} ({} rewrote the slot), refused {} "
                     "(table full {}, an observer wanted a capture {}); rolling scrub {} draws, MISS {}; check frames: {} compared, {} skipped (the owned path would derive them), MISS {}; injected {}; "
                     "buckets {} / indirect packets {} / items {} (device total {}); slots {} live (peak {}), table writes {} changed / {} unchanged; CPU per main view: windows {:.1f} us, signature {:.1f} us, derive {:.1f} us, "
                     "observers {:.1f} us, flush {:.1f} us{}",
                     q.passes, q.envChanges, q.arenaFailed, q.flushFailed, q.ops, q.draws, q.reused, q.draws != 0 ? 100.0 * static_cast<double>(q.reused) / static_cast<double>(q.draws) : 0.0, q.derived + q.scrubbed,
                     q.derivedChanged, q.refused, q.tableFull, q.observerRefused, q.scrubbed, q.scrubMiss, q.checkCompared, q.checkSkipped, q.checkMiss, q.injected, ds.buckets - lastDs.buckets, ds.packets - lastDs.packets, ds.items - lastDs.items,
                     persistT_.items, tab.liveCount(), tab.peak(), tab.stats().writes, tab.stats().same, static_cast<double>(q.windowNs) / nv / 1000.0, static_cast<double>(q.sigNs) / nv / 1000.0,
                     static_cast<double>(q.deriveNs) / nv / 1000.0, static_cast<double>(q.observeNs) / nv / 1000.0, static_cast<double>(q.flushNs) / nv / 1000.0,
                     f2c4::enabled() ? "" : " (fine timers need RVK_F2C4_MEASURE=1)");
        {
            // F2c-4b: the bulk observers' pass lists (frame-ownership.md 7.23)
            static d3d9::Device::OwnedBulkStats lastBs;
            const d3d9::Device::OwnedBulkStats& bs = dev_.ownedBulkStats;
            if (bs.flushes != lastBs.flushes || bs.perDrawCovered != lastBs.perDrawCovered) {
                spdlog::info("native: owned bulk observers (5 s): {} flushes, {} records ({} entered, {} left), per-draw pre-filter covered {}, late capture requests {}; CPU per main view: bulk observers {:.1f} us{}",
                             bs.flushes - lastBs.flushes, bs.records - lastBs.records, bs.entered - lastBs.entered, bs.left - lastBs.left, bs.perDrawCovered - lastBs.perDrawCovered,
                             bs.lateCapture - lastBs.lateCapture, static_cast<double>(q.bulkNs) / nv / 1000.0, dev_.ownedBulkOn() ? "" : " (bulk off: RVK_F2C4B_PERDRAW)");
            }
            lastBs = bs;
        }
        q = {};
        lastDs = ds;
        if (miss != 0) ownedAutoOffMiss(miss);
    }
    ownedShadowReport();
    if (!ownedStatic_ && ownedW_.views == 0) return;
    OwnedStats& w = ownedW_;
    ownedT_.add(w);
    const d3d9::Device::OwnedReplayStats& d = dev_.ownedReplayStats;
    const d3d9::Device::OwnedReplayStats& l = ownedDevLast_;
    const std::uint64_t frames = std::max<std::uint64_t>(1, w.views);
    const auto list = [](const std::uint64_t* v, const char* const* names, std::size_t n) {
        std::string out;
        for (std::size_t i = 0; i < n; ++i) {
            if (v[i] != 0) out += std::format("{}{} {}", out.empty() ? "" : ", ", names[i], v[i]);
        }
        return out.empty() ? std::string("none") : out;
    };
    std::string refused;
    static constexpr const char* kWhy[] = {"-", "stale module", "phase", "consumers", "variant", "env", "binding", "texture", "jitter", "scene form", "scene off", "shaders", "no scope", "observer capture", "window not served", "guard", "no v2 pipeline / table", "view slot range", "view windows not the slot's", "view block differs"};
    for (std::size_t i = 1; i < std::size(kWhy); ++i) {
        if (d.why[i] != l.why[i]) refused += std::format("{}{} {}", refused.empty() ? "" : ", ", kWhy[i], d.why[i] - l.why[i]);
    }
    std::string left = list(w.leftExcl, orec::kExclNames, orec::kExclCount);
    {
        std::string stamp = list(w.leftStamp, orec::kStampNames, orec::kStampFields);
        if (stamp != "none") left += "; stamp: " + stamp;
        if (w.leftNoRecord != 0) left += std::format("; no record {}", w.leftNoRecord);
        if (w.leftNotOwnable != 0) left += std::format("; not ownable {}", w.leftNotOwnable);
        if (w.leftView != 0) left += std::format("; view stamp {}", w.leftView);
        if (w.leftScene != 0) left += std::format("; not a scene draw {}", w.leftScene);
        if (w.leftAudit != 0) left += std::format("; read log {}", w.leftAudit);
        if (w.leftOrdered != 0) left += std::format("; ordered (drawn from records at their place, counted as owned when drawn) {}", w.leftOrdered);
    }
    const auto gateList = [this](const OwnedStats& s) { const std::string g = ownedGateText(s); return g.empty() ? g : std::format(": {}", g); };
    const double nv = static_cast<double>(frames);
    static std::uint64_t texPrepLastStore = 0;
    const std::uint64_t texPrepLast = texPrepLastStore;
    texPrepLastStore = dev_.ownedTexturePreps_;
    spdlog::info(
        "native: owned static (5 s): {} main views ({} compacted, {} check frames, {} warm-up, {} gated off{}), ops looked at {}, owned {} ({:.1f} %), drawn from records {} ops / {} draws, composed late {} ops / {} draws "
        "(fallbacks: {}; root reasons: {}; textures made ready instead {}), undrawn {}; left to the engine path: {}; replay refusals: {}; scene indirect calls {}; check frames DIFFERING {} draws; side effects: {} touches, {} lightmap binds, {} stream 3; "
        "CPU per main view: compaction {:.1f} us (of it the stamp / record checks {:.1f}), view + windows setup {:.1f} us, material polls + stamps {:.1f} us, build {:.1f} us (the rest: derivation inputs, windows, object records), side effects {:.1f} us, submit {:.1f} us (replayOwned incl. observers); records out of date (run): {} marked, {} remade",
        w.views, w.views - w.checkViews - w.warmupViews - w.gatedViews, w.checkViews, w.warmupViews, w.gatedViews, gateList(w), w.seen, w.owned, w.seen != 0 ? 100.0 * static_cast<double>(w.owned) / static_cast<double>(w.seen) : 0.0, w.drawnOps,
        w.draws, w.lateOps, w.lateDraws, list(w.fallback, kFallbackNames, kFbCount), list(w.late, kLateNames, kLateCount), dev_.ownedTexturePreps_ - texPrepLast, w.undrawn, left, refused.empty() ? "none" : refused, dev_.sceneStats().indirectCalls - ownedIndirectLast_,
        recs_ ? recs_->total.differing : 0, w.touches, w.lightmaps, w.stream3, static_cast<double>(w.compactNs) / nv / 1000.0, static_cast<double>(w.selectNs) / nv / 1000.0, static_cast<double>(w.prepNs) / nv / 1000.0, static_cast<double>(w.matNs) / nv / 1000.0,
        static_cast<double>(w.buildNs) / nv / 1000.0, static_cast<double>(w.sideNs) / nv / 1000.0, static_cast<double>(w.submitNs) / nv / 1000.0, staleMarked_, staleRebuilds_);
    ownedIndirectLast_ = dev_.sceneStats().indirectCalls;
    ownedDevLast_ = d;
    w = {};
}

// F3-1 (7.36): the cascades' owned ops, 5 s; F3-4 (14.29): the terrain map's and the atlas cells' in lines of their own
void StaticOps::ownedShadowReport() {
    ownedShadowReportOne(ViewKind::Cascade, ownedShadowW_, ownedShadowT_, persistShadowW_, persistShadowT_);
    for (const ViewKind k : {ViewKind::Terrain, ViewKind::PointAtlas}) {
        const std::size_t i = lightIndex(k);
        ownedShadowReportOne(k, ownedLightW_[i], ownedLightT_[i], persistLightW_[i], persistLightT_[i]);
    }
    if (atlasBeyond_ != 0) spdlog::info("native: owned shadows [point-light atlas] (5 s): {} cells beyond the {} cells with a view slot (composed)", atlasBeyond_, kAtlasCells);
    atlasBeyond_ = 0;
    std::uint64_t miss = 0;
    for (const PersistStats* q : {&persistShadowW_, &persistLightW_[0], &persistLightW_[1]}) miss += q->scrubMiss + q->checkMiss;
    if (recs_) {
        // the shadow views' records age out: a cascade / cell sees other ops as the camera moves, a record that was not looked at for 1,200 frames gives its slots back
        // WS32 (frame-ownership.md 16.23): the main view's records age out the same way. They never did: walking, the records of everything passed stayed (up to 30,000, then the map
        // was cleared whole) and held the draw record table's 16,384 slots (live 11,000 -> 16,384 within a minute of the route, then every later op was composed for want of a slot: FULL
        // refusals 650,000 per 5 s in dense places). RVK_REC_AGE=<frames> (default 1200; 0 = the main view's records never age: the former behaviour)
        static const std::uint64_t mainAge = [] {
            char v[24];  // (the Win32 environment, not the CRT's getenv copy)
            return GetEnvironmentVariableA("RVK_REC_AGE", v, sizeof(v)) != 0 ? static_cast<std::uint64_t>(std::strtoull(v, nullptr, 10)) : std::uint64_t{1200};
        }();
        const std::uint64_t now = dev_.stats().frames;
        std::uint64_t swept = 0, sweptMain = 0;
        for (auto it = recs_->map.begin(); it != recs_->map.end();) {
            const bool main = it->first.view == 0;
            if ((main ? mainAge != 0 : true) && it->second->lastSeen + (main ? mainAge : 1200) < now && it->second->builtFrame + (main ? mainAge : 1200) < now) {
                it = recs_->map.erase(it);
                ++swept;
                sweptMain += main ? 1 : 0;
            } else {
                ++it;
            }
        }
        if (swept != 0) spdlog::info("native: owned shadows: {} records not seen for their age dropped ({} of the main view, {} shadow views)", swept, sweptMain, swept - sweptMain);
    }
    ownedShadowW_ = {};
    persistShadowW_ = {};
    for (std::size_t i = 0; i < 2; ++i) {
        ownedLightW_[i] = {};
        persistLightW_[i] = {};
    }
    if (miss != 0) ownedShadowsOff("MISS (a shadow view's persistent draw judged valid differs from a fresh derivation)", miss);
}

void StaticOps::ownedShadowReportOne(ViewKind kind, OwnedStats& w, OwnedStats& t, PersistStats& q, PersistStats& qt) {
    const bool cascades = kind == ViewKind::Cascade;
    if (w.views == 0 && q.passes == 0 && q.checkCompared == 0 && !(cascades && recs_ && recs_->shadowWindow.opsAll != 0)) return;
    t.add(w);
    qt.add(q);
    const auto list = [](const std::uint64_t* v, const char* const* names, std::size_t n) {
        std::string out;
        for (std::size_t i = 0; i < n; ++i) {
            if (v[i] != 0) out += std::format("{}{} {}", out.empty() ? "" : ", ", names[i], v[i]);
        }
        return out.empty() ? std::string("none") : out;
    };
    std::string left = list(w.leftExcl, orec::kExclNames, orec::kExclCount);
    {
        std::string stamp = list(w.leftStamp, orec::kStampNames, orec::kStampFields);
        if (stamp != "none") left += "; stamp: " + stamp;
        if (w.leftNoRecord != 0) left += std::format("; no record {}", w.leftNoRecord);
        if (w.leftNotOwnable != 0) left += std::format("; not ownable {}", w.leftNotOwnable);
        if (w.leftScene != 0) left += std::format("; not a scene draw {}", w.leftScene);
    }
    std::uint64_t shadowRecs = 0, shadowDraws = 0;
    if (recs_) {
        for (const auto& kv : recs_->map) {
            if (kv.first.view == 0 || kindOfKey(kv.first.view) != kind) continue;
            ++shadowRecs;
            shadowDraws += kv.second->draws.size();
        }
    }
    const auto gateList = [this](const OwnedStats& s) { const std::string g = ownedGateText(s); return g.empty() ? g : std::format(": {}", g); };
    const double nv = static_cast<double>(std::max<std::uint64_t>(1, w.views));
    const char* head = cascades ? "native: owned shadows (5 s)" : kind == ViewKind::Terrain ? "native: owned shadows [terrain map] (5 s)" : "native: owned shadows [point-light atlas] (5 s)";
    const char* what = cascades ? "cascade" : kind == ViewKind::Terrain ? "terrain map" : "atlas cell";
    spdlog::info("{}: {} {} views ({} compacted, {} check frames, {} warm-up, {} gated off{}), ops looked at {}, owned {} ({:.1f} %), drawn from records {} ops / {} draws, composed late {} ops / {} draws "
                 "(fallbacks: {}; root reasons: {}), undrawn {}; left to the engine path: {}; persistent: {} passes ({} env epoch changes, {} flush failures, {} reserve failures), {} draws: reused {} ({:.1f} %), derived {} ({} rewrote the slot), refused {} "
                 "(table full {}, observer {}), rolling scrub {} draws MISS {}; check frames: {} compared, {} skipped, MISS {}; {} {} records / {} draws; CPU per {} view: compaction {:.1f} us, view + windows {:.1f} us, "
                 "material polls {:.1f} us, build {:.1f} us, side effects {:.1f} us, submit {:.1f} us, flush {:.1f} us",
                 head, w.views, what, w.views - w.checkViews - w.warmupViews - w.gatedViews, w.checkViews, w.warmupViews, w.gatedViews, gateList(w), w.seen, w.owned, w.seen != 0 ? 100.0 * static_cast<double>(w.owned) / static_cast<double>(w.seen) : 0.0, w.drawnOps,
                 w.draws, w.lateOps, w.lateDraws, list(w.fallback, kFallbackNames, kFbCount), list(w.late, kLateNames, kLateCount), w.undrawn, left, q.passes, q.envChanges, q.flushFailed, q.arenaFailed, q.draws, q.reused,
                 q.draws != 0 ? 100.0 * static_cast<double>(q.reused) / static_cast<double>(q.draws) : 0.0, q.derived + q.scrubbed, q.derivedChanged, q.refused, q.tableFull, q.observerRefused, q.scrubbed, q.scrubMiss,
                 q.checkCompared, q.checkSkipped, q.checkMiss, shadowRecs, what, shadowDraws, what, static_cast<double>(w.compactNs) / nv / 1000.0, static_cast<double>(w.prepNs) / nv / 1000.0, static_cast<double>(w.matNs) / nv / 1000.0,
                 static_cast<double>(w.buildNs) / nv / 1000.0, static_cast<double>(w.sideNs) / nv / 1000.0, static_cast<double>(w.submitNs) / nv / 1000.0, static_cast<double>(q.flushNs) / nv / 1000.0);
}
}  // namespace rvk::native
