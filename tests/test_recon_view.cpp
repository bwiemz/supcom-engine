#include <catch2/catch_test_macros.hpp>

#include "renderer/recon_view.hpp"
#include "sim/world_snapshot.hpp"

#include <cmath>
#include <cstdint>
#include <random>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

using namespace osc;
using renderer::ReconView;
using renderer::Sight;

namespace {

/// Army 0's senses in these tests.
enum class VisFlag : u8 { None = 0, Vision = 1, Radar = 2, Sonar = 4, Omni = 8 };

sim::EntityId eid(u32 moho) {
    return sim::EntityId::of(moho, 1);
}

/// A 256 x 256 world of three armies (0 the player's), whose snapshot the
/// tests edit between ticks.
struct World {
    sim::WorldSnapshot snap;
    /// Army 0's circles of sense (radius 12) this tick.
    std::vector<std::pair<sim::Vector3, VisFlag>> circles;

    World() {
        snap.sight.army = 0;
        snap.sight.vision_cell = 2;
        snap.sight.vision_width = snap.sight.vision_height = 128;
        snap.sight.water_cell = 4;
        snap.sight.water_width = snap.sight.water_height = 64;
        snap.sight.water.assign(64 * 64, 0);
        snap.armies.resize(3);
        for (auto& a : snap.armies) a.valid = true;
    }

    /// Whether army 0 has `flag` at (x, z).
    bool senses(f32 x, f32 z, VisFlag flag) const {
        for (const auto& [at, f] : circles)
            if (f == flag && std::hypot(x - at.x, z - at.z) <= 12.0f) return true;
        return false;
    }

    sim::EntityRecord& add(u32 id, i32 army, f32 x, f32 z) {
        sim::EntityRecord e;
        e.id = eid(id);
        e.army = army;
        e.position = {x, 0, z};
        snap.entities.push_back(e);
        return snap.entities.back();
    }
    sim::EntityRecord& unit(u32 id, i32 army, f32 x, f32 z, bool mobile) {
        sim::EntityRecord& e = add(id, army, x, z);
        e.is_unit = true;
        e.is_mobile = mobile;
        return e;
    }
    sim::EntityRecord* find(u32 id) {
        for (auto& e : snap.entities) {
            if (e.id == eid(id)) {
                return &e;
            }
        }
        return nullptr;
    }

    /// Army 0's senses about (x, z) this tick: nothing else.
    void sense(f32 x, f32 z, VisFlag flag) {
        circles.clear();
        if (flag != VisFlag::None) paint(x, z, flag);
    }
    /// And another circle.
    void paint(f32 x, f32 z, VisFlag flag) { circles.push_back({{x, 0, z}, flag}); }

    /// Units' recon masks from the circles, as the sim leaves them with
    /// nothing to counter (no cloak, stealth or water); off, a test sets its
    /// own.
    bool derive_masks = true;

    /// The next tick, as `recon` sees it (with the FlushIntelInRects since
    /// the last).
    void tick(ReconView& recon, std::span<const sim::IntelFlushRecord> flushes = {}) {
        ++snap.tick;
        // Army 0's sight: its vision circles' cells
        auto& sight = snap.sight;
        sight.vision.assign(static_cast<size_t>(sight.vision_width) * sight.vision_height, 0);
        for (u32 gz = 0; gz < sight.vision_height; ++gz)
            for (u32 gx = 0; gx < sight.vision_width; ++gx)
                if (senses((static_cast<f32>(gx) + 0.5f) * 2, (static_cast<f32>(gz) + 0.5f) * 2,
                           VisFlag::Vision))
                    sight.vision[gz * sight.vision_width + gx] = 1;
        if (derive_masks)
            for (auto& e : snap.entities) {
                if (!e.is_unit) continue;
                e.los_now = e.detected = 0;
                const f32 x = e.position.x;
                const f32 z = e.position.z;
                if (senses(x, z, VisFlag::Vision)) e.los_now |= 1u;
                if (senses(x, z, VisFlag::Vision) || senses(x, z, VisFlag::Radar) ||
                    senses(x, z, VisFlag::Sonar) || senses(x, z, VisFlag::Omni))
                    e.detected |= 1u;
            }
        recon.update(sim::FrameView(&snap, &snap, 1.0f), flushes);
    }
};

} // namespace

TEST_CASE("ReconView: an observer, or a world without fog, sees everything", "[renderer][recon]") {
    World w;
    w.unit(1, 1, 100, 100, true);
    w.add(2, 1, 100, 100).is_projectile = true;

    ReconView recon;
    recon.set_focus_army(-1);
    w.tick(recon);
    CHECK(recon.sees_everything());
    CHECK(recon.sight(*w.find(1)) == Sight::Seen);
    CHECK(recon.sight(*w.find(2)) == Sight::Seen);

    recon.set_focus_army(0);
    w.tick(recon);
    CHECK_FALSE(recon.sees_everything());
    CHECK(recon.sight(*w.find(1)) == Sight::Hidden);

    w.snap.sight.everywhere = true;
    w.tick(recon);
    CHECK(recon.sees_everything());
    CHECK(recon.sight(*w.find(1)) == Sight::Seen);
}

TEST_CASE("ReconView: its own and its allies' units, props and wrecks show anywhere",
          "[renderer][recon]") {
    World w;
    w.snap.armies[0].allies = 1u << 1;
    w.unit(1, 0, 100, 100, true);          // its own
    w.unit(2, 1, 100, 100, true);          // an ally's
    w.unit(3, 2, 100, 100, true);          // an enemy's
    w.add(4, -1, 100, 100).is_prop = true; // a tree
    w.add(5, 1, 100, 100).is_projectile = true;

    ReconView recon;
    recon.set_focus_army(0);
    w.tick(recon);
    CHECK(recon.sight(*w.find(1)) == Sight::Seen);
    CHECK(recon.sight(*w.find(2)) == Sight::Seen);
    CHECK(recon.sight(*w.find(3)) == Sight::Hidden);
    CHECK(recon.sight(*w.find(4)) == Sight::Seen);
    CHECK(recon.sight(*w.find(5)) == Sight::Seen);

    // An alliance broken: the former ally's unit is judged by intel.
    w.snap.armies[0].allies = 0;
    w.tick(recon);
    CHECK(recon.sight(*w.find(2)) == Sight::Hidden);
    CHECK(recon.sight(*w.find(5)) == Sight::Hidden);
}

TEST_CASE("ReconView: an enemy mobile unit shows in sight, as a blip when detected",
          "[renderer][recon]") {
    World w;
    const sim::EntityRecord& tank = w.unit(1, 1, 100, 100, true);
    ReconView recon;
    recon.set_focus_army(0);

    w.tick(recon);
    CHECK(recon.sight(tank) == Sight::Hidden);

    // Radar alone: a blip, never seen.
    w.sense(100, 100, VisFlag::Radar);
    w.tick(recon);
    CHECK(recon.sight(tank) == Sight::Blip);
    CHECK(recon.frozen_pose(eid(1)) == nullptr);

    // In sight: itself.
    w.sense(100, 100, VisFlag::Vision);
    w.tick(recon);
    CHECK(recon.sight(tank) == Sight::Seen);

    // Out of sight, still on radar: a blip it has seen.
    w.sense(100, 100, VisFlag::Radar);
    w.tick(recon);
    CHECK(recon.sight(tank) == Sight::SeenBlip);

    // Lost to every sense, then found again: never seen, as far as the blip
    // knows.
    w.sense(100, 100, VisFlag::None);
    w.tick(recon);
    CHECK(recon.sight(tank) == Sight::Hidden);
    w.sense(100, 100, VisFlag::Radar);
    w.tick(recon);
    CHECK(recon.sight(tank) == Sight::Blip);

    // Sonar and omni detect as radar does.
    w.sense(100, 100, VisFlag::Sonar);
    w.tick(recon);
    CHECK(recon.sight(tank) == Sight::Blip);
    w.sense(100, 100, VisFlag::Omni);
    w.tick(recon);
    CHECK(recon.sight(tank) == Sight::Blip);

    // Senses elsewhere don't count.
    w.sense(200, 200, VisFlag::Vision);
    w.tick(recon);
    CHECK(recon.sight(tank) == Sight::Hidden);
}

TEST_CASE("ReconView: an enemy structure, once seen, is remembered as it was",
          "[renderer][recon]") {
    World w;
    sim::EntityRecord& pd = w.unit(1, 1, 100, 100, false);
    pd.bone_count = 1;
    pd.bone_offset = 0;
    pd.fraction_complete = 0.5f;
    sim::BoneMatrix seen{};
    seen[12] = 1.0f; // the pose it was seen in
    w.snap.bones.push_back(seen);

    ReconView recon;
    recon.set_focus_army(0);
    w.sense(100, 100, VisFlag::Radar);
    w.tick(recon);
    CHECK(recon.sight(pd) == Sight::Blip);

    w.sense(100, 100, VisFlag::Vision);
    w.tick(recon);
    CHECK(recon.sight(pd) == Sight::Seen);
    CHECK(recon.frozen_pose(eid(1)) == nullptr); // live while in sight
    CHECK(recon.frozen_fraction(eid(1), 0.7f) == 0.7f);

    // Out of sight, it turns and builds on; the player's army sees it as it
    // was, with or without a sense on it.
    w.snap.bones[0][12] = 2.0f;
    pd.fraction_complete = 0.9f;
    w.sense(100, 100, VisFlag::Radar);
    w.tick(recon);
    CHECK(recon.sight(pd) == Sight::Remembered);
    REQUIRE(recon.frozen_pose(eid(1)) != nullptr);
    CHECK((*recon.frozen_pose(eid(1)))[0][12] == 1.0f);
    CHECK(recon.frozen_fraction(eid(1), pd.fraction_complete) == 0.5f);

    w.sense(100, 100, VisFlag::None);
    w.tick(recon);
    CHECK(recon.sight(pd) == Sight::Remembered);

    // Seen again: live again.
    w.sense(100, 100, VisFlag::Vision);
    w.tick(recon);
    CHECK(recon.sight(pd) == Sight::Seen);
    CHECK(recon.frozen_pose(eid(1)) == nullptr);
}

TEST_CASE("ReconView: a unit is judged by the sim's recon of it, not the cells",
          "[renderer][recon]") {
    // The sim counts what a unit's cell can't show: a cloak defeats vision,
    // stealth radar, the water radar or sonar (M215d). A unit in a lit cell
    // the sim says isn't in sight isn't; one it says is detected is a blip.
    World w;
    w.derive_masks = false;
    sim::EntityRecord& cloaked = w.unit(1, 1, 100, 100, true);
    ReconView recon;
    recon.set_focus_army(0);
    w.sense(100, 100, VisFlag::Vision);
    cloaked.los_now = 0;
    cloaked.detected = 0;
    w.tick(recon);
    CHECK(recon.sight(cloaked) == Sight::Hidden);
    cloaked.detected = 1u; // omni, say, or sonar under water
    w.tick(recon);
    CHECK(recon.sight(cloaked) == Sight::Blip);
    cloaked.los_now = 1u;
    w.tick(recon);
    CHECK(recon.sight(cloaked) == Sight::Seen);
    // Another army's bits are not the player's.
    cloaked.los_now = 1u << 2;
    cloaked.detected = 1u << 2;
    w.tick(recon);
    CHECK(recon.sight(cloaked) == Sight::Hidden);
}

TEST_CASE("ReconView: an enemy projectile shows only in sight", "[renderer][recon]") {
    World w;
    w.add(1, 1, 100, 100).is_projectile = true;
    ReconView recon;
    recon.set_focus_army(0);

    w.tick(recon);
    CHECK(recon.sight(*w.find(1)) == Sight::Hidden);
    w.sense(100, 100, VisFlag::Radar);
    w.tick(recon);
    CHECK(recon.sight(*w.find(1)) == Sight::Hidden);
    w.sense(100, 100, VisFlag::Vision);
    w.tick(recon);
    CHECK(recon.sight(*w.find(1)) == Sight::Seen);
}

TEST_CASE("ReconView: memory is per army, per entity, per tick", "[renderer][recon]") {
    World w;
    w.unit(1, 1, 100, 100, false);
    ReconView recon;
    recon.set_focus_army(0);
    w.sense(100, 100, VisFlag::Vision);
    w.tick(recon);
    w.sense(100, 100, VisFlag::None);
    w.tick(recon);
    CHECK(recon.sight(*w.find(1)) == Sight::Remembered);

    // A tick already seen isn't judged again.
    w.sense(100, 100, VisFlag::Radar);
    recon.update(sim::FrameView(&w.snap, &w.snap, 0.5f));
    CHECK(recon.sight(*w.find(1)) == Sight::Remembered);

    // Another army's view starts from nothing (army 2 senses nothing).
    recon.set_focus_army(2);
    w.tick(recon);
    CHECK(recon.sight(*w.find(1)) == Sight::Hidden);
    recon.set_focus_army(0);
    w.sense(100, 100, VisFlag::None);
    w.tick(recon);
    CHECK(recon.sight(*w.find(1)) == Sight::Hidden);

    // An entity gone from the world while its spot is in sight is
    // forgotten; one with its id later is new.
    w.sense(100, 100, VisFlag::Vision);
    w.tick(recon);
    w.snap.entities.clear();
    w.tick(recon);
    CHECK(recon.ghosts().empty());
    w.unit(1, 1, 100, 100, false);
    w.sense(100, 100, VisFlag::None);
    w.tick(recon);
    CHECK(recon.sight(*w.find(1)) == Sight::Hidden);
}

TEST_CASE("ReconView: a structure gone unseen is maybe dead, until its spot is seen",
          "[renderer][recon]") {
    World w;
    sim::EntityRecord& pd = w.unit(7, 1, 100, 100, false);
    pd.blueprint_id = osc::InternedString("ueb2101");
    pd.bone_count = 1;
    w.snap.bones.push_back(sim::BoneMatrix{});
    w.unit(8, 1, 200, 200, true); // a tank: mobile, never a ghost
    ReconView recon;
    recon.set_focus_army(0);
    w.paint(200, 200, VisFlag::Vision);
    w.paint(100, 100, VisFlag::Vision);
    w.tick(recon);
    w.sense(0, 0, VisFlag::None);
    w.tick(recon);
    CHECK(recon.sight(*w.find(7)) == Sight::Remembered);

    // Both die out of sight: the structure stays, as last seen; the tank is
    // gone.
    w.snap.entities.clear();
    w.tick(recon);
    REQUIRE(recon.ghosts().size() == 1);
    const sim::EntityRecord& ghost = recon.ghosts().front();
    CHECK(ghost.id == eid(7));
    CHECK(ghost.blueprint_id == "ueb2101");
    CHECK(recon.maybe_dead(eid(7)));
    CHECK_FALSE(recon.maybe_dead(eid(8)));
    CHECK(recon.sight(ghost) == Sight::Remembered);
    CHECK(recon.frozen_pose(eid(7)) != nullptr);

    // Radar there isn't sight: still maybe dead.
    w.sense(100, 100, VisFlag::Radar);
    w.tick(recon);
    CHECK(recon.ghosts().size() == 1);

    // Seen, the spot is empty: forgotten.
    w.sense(100, 100, VisFlag::Vision);
    w.tick(recon);
    CHECK(recon.ghosts().empty());
    CHECK_FALSE(recon.maybe_dead(eid(7)));

    // A new focus forgets them too.
    w.unit(9, 1, 100, 100, false);
    w.tick(recon);
    w.snap.entities.clear();
    w.sense(0, 0, VisFlag::None);
    w.tick(recon);
    CHECK(recon.ghosts().size() == 1);
    recon.set_focus_army(2);
    CHECK(recon.ghosts().empty());
}

TEST_CASE("ReconView: a FlushIntelInRect forgets what it took from the player's army",
          "[renderer][recon]") {
    World w;
    w.unit(1, 1, 100, 100, false); // a structure the flush takes from army 0
    w.unit(2, 1, 140, 100, false); // one it took from army 1 alone
    w.unit(3, 1, 200, 200, false); // one that dies unseen, in the rect
    w.unit(4, 1, 240, 100, false); // one outside it
    ReconView recon;
    recon.set_focus_army(0);
    for (const auto& [x, z] :
         {std::pair{100.0f, 100.0f}, {140.0f, 100.0f}, {200.0f, 200.0f}, {240.0f, 100.0f}})
        w.paint(x, z, VisFlag::Vision);
    w.tick(recon);
    w.sense(0, 0, VisFlag::None);
    w.tick(recon);
    std::erase_if(w.snap.entities, [](const sim::EntityRecord& e) { return e.id == eid(3); });
    w.tick(recon);
    REQUIRE(recon.ghosts().size() == 1);
    CHECK(recon.sight(*w.find(1)) == Sight::Remembered);

    const sim::IntelFlushRecord flush{90, 90, 210, 210, {{eid(1), 1u << 0}, {eid(2), 1u << 1}}};
    w.tick(recon, {&flush, 1});
    CHECK(recon.sight(*w.find(1)) == Sight::Hidden);
    CHECK(recon.frozen_pose(eid(1)) == nullptr);
    CHECK(recon.sight(*w.find(2)) == Sight::Remembered);
    CHECK(recon.sight(*w.find(4)) == Sight::Remembered);
    CHECK(recon.ghosts().empty());
    CHECK_FALSE(recon.maybe_dead(eid(3)));

    // Seen again, it is remembered again.
    w.sense(100, 100, VisFlag::Vision);
    w.tick(recon);
    w.sense(0, 0, VisFlag::None);
    w.tick(recon);
    CHECK(recon.sight(*w.find(1)) == Sight::Remembered);
}

TEST_CASE("ReconView: a jammer's fakes its army senses show as blips", "[renderer][recon]") {
    World w;
    sim::EntityRecord& frigate = w.unit(7, 1, 100, 100, true);
    frigate.blueprint_id = osc::InternedString("ues0103");
    w.snap.fake_blips = {{eid(7), 0, 2, {110, 0, 95}}, {eid(7), 1, 0, {90, 0, 90}}};
    ReconView recon;
    recon.set_focus_army(0);
    w.tick(recon);
    REQUIRE(recon.fakes().size() == 1); // army 0's alone
    const sim::EntityRecord& fake = recon.fakes().front();
    CHECK(sim::is_fake_blip(fake.id));
    CHECK(fake.blueprint_id == "ues0103"); // its jammer's, for the blip's class
    CHECK(fake.position.x == 110.0f);
    CHECK(recon.sight(fake) == Sight::Blip);
    recon.set_focus_army(1);
    w.tick(recon);
    CHECK(recon.fakes().size() == 1);
    CHECK(recon.fakes().front().position.x == 90.0f);
    recon.set_focus_army(-1); // an observer sees what is real
    w.tick(recon);
    CHECK(recon.fakes().empty());
}

TEST_CASE("ReconView: effects show where the player's army sees", "[renderer][recon]") {
    World w;
    w.snap.armies[0].allies = 1u << 1;
    ReconView recon;
    recon.set_focus_army(0);
    w.sense(100, 100, VisFlag::Vision);
    w.tick(recon);
    const sim::FrameView view(&w.snap, &w.snap, 1.0f);
    // Its own and an ally's anywhere; another army's, or none's, in sight.
    CHECK(recon.sees_at(view, 0, 200, 200));
    CHECK(recon.sees_at(view, 1, 200, 200));
    CHECK_FALSE(recon.sees_at(view, 2, 200, 200));
    CHECK_FALSE(recon.sees_at(view, -1, 200, 200));
    CHECK(recon.sees_at(view, 2, 100, 100));
    // Radar isn't sight.
    w.sense(200, 200, VisFlag::Radar);
    w.tick(recon);
    CHECK_FALSE(recon.sees_at(view, 2, 200, 200));
    // A beam, where either end is in sight.
    w.sense(100, 100, VisFlag::Vision);
    w.tick(recon);
    CHECK(recon.sees_beam(view, {100, 0, 100}, {200, 0, 200}));
    CHECK(recon.sees_beam(view, {200, 0, 200}, {100, 0, 100}));
    CHECK_FALSE(recon.sees_beam(view, {200, 0, 200}, {220, 0, 200}));
    // An observer sees all.
    recon.set_focus_army(-1);
    w.tick(recon);
    CHECK(recon.sees_at(view, 2, 200, 200));
    CHECK(recon.sees_beam(view, {200, 0, 200}, {220, 0, 200}));
}

// Shields and beams aren't judged as units are: the overlay places them and
// asks sees_at where they are (M215b).
TEST_CASE("ReconView: shields and beams aren't judged by sight", "[renderer][recon]") {
    World w;
    w.add(1, 1, 100, 100).is_shield = true;
    w.add(2, 1, 100, 100).is_collision_beam = true;
    ReconView recon;
    recon.set_focus_army(0);
    w.tick(recon);
    CHECK(recon.sight(*w.find(1)) == Sight::Seen);
    CHECK(recon.sight(*w.find(2)) == Sight::Seen);
}

TEST_CASE("ReconView: the unidentified colour's channels", "[renderer][recon]") {
    ReconView recon;
    recon.set_unidentified_color(0xFF336699u);
    const auto [r, g, b] = recon.unidentified_rgb();
    CHECK(r == 0x33 / 255.0f);
    CHECK(g == 0x66 / 255.0f);
    CHECK(b == 0x99 / 255.0f);
}

TEST_CASE("ReconView: remembered structures handle unposed (bone_count == 0) transitions cleanly",
          "[renderer][recon]") {
    World w;
    sim::EntityRecord& pgen = w.unit(1, 1, 100, 100, false);
    pgen.bone_count = 0;
    pgen.skeleton_bones = 4;

    ReconView recon;
    recon.set_focus_army(0);

    // Seen at rest (bone_count == 0): remembered pose is empty (rest pose).
    w.sense(100, 100, VisFlag::Vision);
    w.tick(recon);
    CHECK(recon.sight(pgen) == Sight::Seen);

    // Out of sight, it starts animating (bone_count == 2): frozen_pose stays null (rest pose),
    // never picking up the unseen live animation.
    pgen.bone_count = 2;
    pgen.bone_offset = 0;
    sim::BoneMatrix turned{};
    turned[12] = 5.0f;
    w.snap.bones = {turned, turned};
    w.sense(0, 0, VisFlag::None);
    w.tick(recon);
    CHECK(recon.sight(pgen) == Sight::Remembered);
    CHECK(recon.frozen_pose(eid(1)) == nullptr);

    // Seen again while animated, then out of sight it returns to rest (bone_count == 0):
    // frozen_pose keeps the 2-bone animated pose as last seen.
    w.sense(100, 100, VisFlag::Vision);
    w.tick(recon);
    CHECK(recon.sight(pgen) == Sight::Seen);

    pgen.bone_count = 0;
    w.snap.bones.clear();
    w.sense(0, 0, VisFlag::None);
    w.tick(recon);
    CHECK(recon.sight(pgen) == Sight::Remembered);
    REQUIRE(recon.frozen_pose(eid(1)) != nullptr);
    REQUIRE(recon.frozen_pose(eid(1))->size() == 2);
    CHECK((*recon.frozen_pose(eid(1)))[0][12] == 5.0f);
}

TEST_CASE("ReconView: sorted vector merge and cursor match reference map under heavy churn",
          "[renderer][recon]") {
    // Reference oracle preserving original unordered_map behavior for enemy units & projectiles.
    struct RefMem {
        bool ever_seen = false;
        bool in_sight = false;
        bool detected = false;
        bool is_mobile = true;
        bool maybe_dead = false;
        sim::EntityRecord snapshot;
        std::vector<sim::BoneMatrix> pose;
        f32 fraction = 1.0f;
    };

    World w;
    ReconView recon;
    recon.set_focus_army(0);
    std::unordered_map<sim::EntityId, RefMem> oracle;
    std::unordered_map<sim::EntityId, bool> oracle_proj;

    // NOLINTNEXTLINE(bugprone-random-generator-seed)
    std::mt19937 rng(42);
    u32 next_moho = 10;

    // Seed static props (must be ignored by ReconView::update and always return Seen).
    auto static_table = std::make_shared<sim::StaticPropTable>();
    for (u32 i = 1; i <= 5; ++i) {
        sim::EntityRecord p;
        p.id = eid(i);
        p.army = -1;
        p.is_prop = true;
        p.position = {static_cast<f32>(i * 10), 0, 10};
        static_table->entities.push_back(p);
    }
    w.snap.static_props = static_table;

    for (int step = 0; step < 30; ++step) {
        // Randomly spawn/remove enemy units (both mobile and structures) and projectiles.
        if (w.snap.entities.size() > 8) {
            const size_t drop = rng() % w.snap.entities.size();
            w.snap.entities.erase(w.snap.entities.begin() + static_cast<std::ptrdiff_t>(drop));
        }
        for (int k = 0; k < 3; ++k) {
            const bool is_proj = (rng() % 4 == 0);
            const f32 x = static_cast<f32>(20 + (rng() % 200));
            const f32 z = static_cast<f32>(20 + (rng() % 200));
            const i32 army = (rng() % 5 == 0) ? 0 : 1;
            if (is_proj) {
                w.add(next_moho++, army, x, z).is_projectile = true;
            } else {
                auto& u = w.unit(next_moho++, army, x, z, (rng() % 2) == 0);
                u.fraction_complete = 0.25f + 0.25f * static_cast<f32>(step % 4);
            }
        }

        // Toggle between kind-indexed sorted snapshots and out-of-order hand-built snapshots.
        const bool sorted_indexed = (step % 3 != 2);
        if (sorted_indexed) {
            std::sort(
                w.snap.entities.begin(), w.snap.entities.end(),
                [](const sim::EntityRecord& a, const sim::EntityRecord& b) { return a.id < b.id; });
            w.snap.unit_indices.clear();
            w.snap.projectile_indices.clear();
            for (u32 i = 0; i < w.snap.entities.size(); ++i) {
                if (w.snap.entities[i].is_unit) {
                    w.snap.unit_indices.push_back(i);
                } else if (w.snap.entities[i].is_projectile) {
                    w.snap.projectile_indices.push_back(i);
                }
            }
            w.snap.kind_indices_built = true;
            w.snap.kind_indexed_count = w.snap.entities.size();
        } else {
            std::shuffle(w.snap.entities.begin(), w.snap.entities.end(), rng);
            w.snap.kind_indices_built = false;
            w.snap.kind_indexed_count = 0;
        }

        // Move vision/radar circles around.
        w.circles.clear();
        w.paint(static_cast<f32>(40 + (step * 17) % 180), static_cast<f32>(40 + (step * 23) % 180),
                VisFlag::Vision);
        w.paint(static_cast<f32>(60 + (step * 31) % 160), static_cast<f32>(80 + (step * 13) % 160),
                VisFlag::Radar);

        // Optional FlushIntelInRect every 7th step.
        std::vector<sim::IntelFlushRecord> flushes;
        if (step % 7 == 5) {
            sim::IntelFlushRecord f;
            f.x0 = 40;
            f.z0 = 40;
            f.x1 = 160;
            f.z1 = 160;
            for (const auto& [id, m] : oracle) {
                if (!m.maybe_dead && m.snapshot.position.x >= f.x0 &&
                    m.snapshot.position.x <= f.x1 && m.snapshot.position.z >= f.z0 &&
                    m.snapshot.position.z <= f.z1) {
                    f.forgotten.push_back({id, 1u});
                }
            }
            flushes.push_back(std::move(f));
        }

        // Run ReconView tick.
        w.tick(recon, flushes);

        // Advance oracle in lockstep.
        for (const auto& f : flushes) {
            for (const auto& [id, mask] : f.forgotten) {
                if ((mask & 1u) != 0) oracle.erase(id);
            }
            for (auto it = oracle.begin(); it != oracle.end();) {
                const auto& pos = it->second.snapshot.position;
                if (it->second.maybe_dead && pos.x >= f.x0 && pos.x <= f.x1 && pos.z >= f.z0 &&
                    pos.z <= f.z1) {
                    it = oracle.erase(it);
                } else {
                    ++it;
                }
            }
        }
        std::unordered_map<sim::EntityId, const sim::EntityRecord*> live_units;
        oracle_proj.clear();
        for (const auto& e : w.snap.entities) {
            if (e.army == 0) continue;
            if (e.is_unit) {
                live_units[e.id] = &e;
            } else if (e.is_projectile) {
                oracle_proj[e.id] = w.snap.sight.sees(e.position.x, e.position.y, e.position.z);
            }
        }
        for (auto it = oracle.begin(); it != oracle.end();) {
            if (live_units.contains(it->first)) {
                ++it;
                continue;
            }
            const auto& m = it->second;
            const bool keep = !m.is_mobile && m.ever_seen &&
                              !w.snap.sight.sees(m.snapshot.position.x, m.snapshot.position.y,
                                                 m.snapshot.position.z);
            if (!keep) {
                it = oracle.erase(it);
            } else {
                it->second.maybe_dead = true;
                it->second.in_sight = false;
                it->second.detected = false;
                ++it;
            }
        }
        for (const auto& [id, e] : live_units) {
            const bool los = (e->los_now & 1u) != 0;
            const bool det = (e->detected & 1u) != 0;
            auto& m = oracle[id];
            m.maybe_dead = false;
            m.is_mobile = e->is_mobile;
            m.in_sight = los;
            m.detected = det;
            if (los) {
                m.ever_seen = true;
                m.snapshot = *e;
                m.fraction = e->fraction_complete;
            } else if (e->is_mobile && !det) {
                m.ever_seen = false;
            }
        }

        // Compare every entity's sight (ascending, reverse, and random query order to stress
        // cursor!).
        const auto oracle_sight = [&](const sim::EntityRecord& e) -> Sight {
            if (e.army == 0 || (!e.is_unit && !e.is_projectile)) return Sight::Seen;
            if (e.is_projectile) {
                auto it = oracle_proj.find(e.id);
                return (it != oracle_proj.end() && it->second) ? Sight::Seen : Sight::Hidden;
            }
            auto it = oracle.find(e.id);
            if (it == oracle.end()) return Sight::Hidden;
            const auto& m = it->second;
            if (m.in_sight) return Sight::Seen;
            if (!m.is_mobile && m.ever_seen) return Sight::Remembered;
            if (m.detected) return m.ever_seen ? Sight::SeenBlip : Sight::Blip;
            return Sight::Hidden;
        };

        for (const auto& p : static_table->entities) {
            CHECK(recon.sight(p) == Sight::Seen);
        }
        for (const auto& e : w.snap.entities) {
            CHECK(recon.sight(e) == oracle_sight(e));
            // Repeated lookup for same ID (cursor pinned at hit).
            CHECK(recon.sight(e) == oracle_sight(e));
            CHECK(recon.maybe_dead(e.id) == false);
        }
        // Reverse order lookup (forces binary search fallback).
        for (size_t i = w.snap.entities.size(); i-- > 0;) {
            CHECK(recon.sight(w.snap.entities[i]) == oracle_sight(w.snap.entities[i]));
        }
        // Ghosts match oracle maybe_dead set.
        size_t oracle_ghosts = 0;
        for (const auto& [id, m] : oracle) {
            if (m.maybe_dead) {
                ++oracle_ghosts;
                CHECK(recon.maybe_dead(id));
            }
        }
        CHECK(recon.ghosts().size() == oracle_ghosts);
        for (const auto& g : recon.ghosts()) {
            CHECK(recon.sight(g) == Sight::Remembered);
            CHECK(oracle.contains(g.id));
            CHECK(oracle.at(g.id).maybe_dead);
        }
    }
}

TEST_CASE("ReconView: frozen pose skips unchanged copies and captures single-float changes",
          "[renderer][recon]") {
    World w;
    sim::EntityRecord& turret = w.unit(1, 1, 100, 100, false);
    turret.bone_count = 2;
    turret.bone_offset = 0;
    sim::BoneMatrix b0{};
    sim::BoneMatrix b1{};
    b0[0] = 1.0f;
    b1[12] = 3.0f;
    w.snap.bones = {b0, b1};

    ReconView recon;
    recon.set_focus_army(0);
    w.sense(100, 100, VisFlag::Vision);
    w.tick(recon);
    // Second tick in sight with identical pose (hits memcmp unchanged fast path).
    w.tick(recon);

    // Mutate one float while in sight -> must update remembered pose.
    w.snap.bones[1][12] = 7.5f;
    w.tick(recon);

    // Leave sight -> frozen_pose holds the updated float.
    w.sense(0, 0, VisFlag::None);
    w.tick(recon);
    REQUIRE(recon.frozen_pose(eid(1)) != nullptr);
    REQUIRE(recon.frozen_pose(eid(1))->size() == 2);
    CHECK((*recon.frozen_pose(eid(1)))[0][0] == 1.0f);
    CHECK((*recon.frozen_pose(eid(1)))[1][12] == 7.5f);
}
