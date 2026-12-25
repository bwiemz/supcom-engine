// An army's influence map (M207b): Moho's CInfluenceMap, by its rules from
// the decompile (docs/plans/2026-09-25-m207b-influence-map-design.md).

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include "sim/influence_map.hpp"

#include <bit>
#include <map>
#include <optional>
#include <vector>

using namespace osc;
using Catch::Matchers::WithinAbs;
using osc::sim::CellRect;
using osc::sim::InfluenceMap;
using osc::sim::ThreatLayer;
using osc::sim::ThreatSource;
using osc::sim::ThreatType;

namespace {

sim::EntityId unit(u32 moho) {
    return sim::EntityId::of(moho, 1);
}

/// A tank: 10 surface threat, driving on land.
ThreatSource tank() {
    ThreatSource s;
    s.surface = 10;
    s.mobile = true;
    return s;
}

/// A structure: 4 surface and 1 economy threat.
ThreatSource structure() {
    ThreatSource s;
    s.surface = 4;
    s.economy = 1;
    return s;
}

/// The map's army 0 (the owner, allied with army 2) updating, with every
/// enemy unit on land and detailed as given.
void update(InfluenceMap& map, bool detailed = true, ThreatLayer layer = ThreatLayer::Land) {
    map.update(
        [](i32 army) { return army == 0 || army == 2; },
        [&](sim::EntityId) { return std::optional<InfluenceMap::UnitState>({layer, detailed}); });
}

f32 cell(const InfluenceMap& map, f32 x, f32 z, ThreatType type, i32 army = -1) {
    const i32 c = map.cell_of({x, 0, z});
    return map.cell_threat(c % map.width(), c / map.width(), type, army);
}

} // namespace

TEST_CASE("An influence map's cells are sized to the map, as Moho's", "[influence]") {
    const InfluenceMap small(256, 256, 2); // 5 km
    CHECK(small.grid_size() == 32);
    CHECK((small.width() == 8 && small.height() == 8));
    const InfluenceMap mid(512, 512, 2); // 10 km: 16 across from here up
    CHECK(mid.grid_size() == 32);
    CHECK(mid.width() == 16);
    const InfluenceMap big(1024, 512, 2);
    CHECK(big.grid_size() == 64);
    CHECK((big.width() == 16 && big.height() == 8));

    // A position's cell, clamped to the grid; a cell's centre.
    CHECK(mid.cell_of({40, 0, 70}) == 1 + 2 * 16);
    CHECK(mid.cell_of({-5, 0, 9000}) == 15 * 16);
    CHECK(mid.cell_centre(1, 2).x == 48.0f);
    CHECK(mid.cell_centre(1, 2).z == 80.0f);
}

TEST_CASE("A unit's threat holds for 10 updates, then fades; a structure's stays", "[influence]") {
    InfluenceMap map(512, 512, 3);
    map.report(unit(1), 1, {40, 0, 40}, tank());
    map.report(unit(2), 1, {100, 0, 100}, structure());
    update(map);
    CHECK_THAT(cell(map, 40, 40, ThreatType::Overall), WithinAbs(10.0, 1e-5));
    CHECK_THAT(cell(map, 100, 100, ThreatType::Overall), WithinAbs(5.0, 1e-5));

    // Unseen from here: 8 more updates at full strength, then 0.02 less each.
    for (int i = 0; i < 8; ++i) update(map);
    CHECK(map.strength(unit(1)) == 1.0f);
    update(map); // the tenth
    CHECK_THAT(map.strength(unit(1)), WithinAbs(0.98, 1e-6));
    update(map);
    CHECK_THAT(map.strength(unit(1)), WithinAbs(0.96, 1e-6));
    CHECK_THAT(cell(map, 40, 40, ThreatType::Overall), WithinAbs(9.6, 1e-4));

    // Seen again, it is at full strength for another 10.
    map.report(unit(1), 1, {41, 0, 41}, tank());
    update(map);
    CHECK(map.strength(unit(1)) == 1.0f);

    // Left unseen, it goes after 49 more fading updates; the structure stays.
    for (int i = 0; i < 70; ++i) update(map);
    CHECK_FALSE(map.has_entry(unit(1)));
    CHECK(cell(map, 40, 40, ThreatType::Overall) == 0.0f);
    CHECK(map.strength(unit(2)) == 1.0f);
    CHECK_THAT(cell(map, 100, 100, ThreatType::Overall), WithinAbs(5.0, 1e-5));
}

TEST_CASE("A unit that crosses into another cell moves its entry", "[influence]") {
    InfluenceMap map(512, 512, 2);
    map.report(unit(1), 1, {40, 0, 40}, tank());
    update(map);
    map.report(unit(1), 1, {200, 0, 40}, tank());
    update(map);
    CHECK(cell(map, 40, 40, ThreatType::Overall) == 0.0f);
    CHECK_THAT(cell(map, 200, 40, ThreatType::Overall), WithinAbs(10.0, 1e-5));
    CHECK(map.entry_count() == 1);
    map.remove(unit(1));
    CHECK(map.entry_count() == 0);
}

TEST_CASE("Threat is laned by what the unit is and how well it was seen", "[influence]") {
    InfluenceMap map(512, 512, 3);
    ThreatSource mex = structure();
    mex.mass_extractor = true;
    ThreatSource plane;
    plane.air = 3;
    plane.mobile = true;
    plane.flies = true;
    ThreatSource acu = tank();
    acu.commander = true;
    map.report(unit(1), 1, {40, 0, 40}, tank());      // cell A
    map.report(unit(2), 1, {40, 0, 40}, structure()); // cell A
    map.report(unit(3), 1, {40, 0, 40}, mex);         // cell A
    map.report(unit(4), 1, {40, 0, 40}, plane);       // cell A
    map.report(unit(5), 1, {200, 0, 200}, acu);       // cell B
    update(map, true);
    CHECK_THAT(cell(map, 40, 40, ThreatType::Overall), WithinAbs(10 + 5 + 5 + 3, 1e-4));
    CHECK_THAT(cell(map, 40, 40, ThreatType::Structures), WithinAbs(10.0, 1e-5));
    CHECK_THAT(cell(map, 40, 40, ThreatType::StructuresNotMex), WithinAbs(5.0, 1e-5));
    CHECK_THAT(cell(map, 40, 40, ThreatType::Land), WithinAbs(10.0, 1e-5));
    CHECK_THAT(cell(map, 40, 40, ThreatType::Air), WithinAbs(3.0, 1e-5));
    CHECK_THAT(cell(map, 40, 40, ThreatType::AntiSurface), WithinAbs(18.0, 1e-5));
    CHECK_THAT(cell(map, 40, 40, ThreatType::AntiAir), WithinAbs(3.0, 1e-5));
    CHECK_THAT(cell(map, 40, 40, ThreatType::Economy), WithinAbs(2.0, 1e-5));
    CHECK(cell(map, 40, 40, ThreatType::Unknown) == 0.0f);
    CHECK_THAT(cell(map, 200, 200, ThreatType::Commander), WithinAbs(10.0, 1e-5));
    CHECK(cell(map, 200, 200, ThreatType::Artillery) == 0.0f); // Moho's lookup misses

    // At sea it counts as naval.
    InfluenceMap sea(512, 512, 2);
    sea.report(unit(1), 1, {40, 0, 40}, tank());
    update(sea, true, ThreatLayer::Naval);
    CHECK_THAT(cell(sea, 40, 40, ThreatType::Naval), WithinAbs(10.0, 1e-5));
    CHECK(cell(sea, 40, 40, ThreatType::Land) == 0.0f);

    // Never seen closely, a unit's threat is Unknown, not AntiSurface.
    InfluenceMap blip(512, 512, 2);
    blip.report(unit(1), 1, {40, 0, 40}, tank());
    update(blip, false);
    CHECK_THAT(cell(blip, 40, 40, ThreatType::Unknown), WithinAbs(10.0, 1e-5));
    CHECK(cell(blip, 40, 40, ThreatType::AntiSurface) == 0.0f);
    // Once seen closely, it stays detailed.
    update(blip, true);
    update(blip, false);
    CHECK_THAT(cell(blip, 40, 40, ThreatType::AntiSurface), WithinAbs(10.0, 1e-5));
}

TEST_CASE("A unit's threat is summed economy, sub, surface, air", "[influence]") {
    // CInfluenceMap::Update's order; air first, these four sum to 50.7000008
    ThreatSource s;
    s.air = 11.1f;
    s.surface = 4.2f;
    s.sub = 9.8f;
    s.economy = 25.6f;
    InfluenceMap map(512, 512, 2);
    map.report(unit(1), 1, {40, 0, 40}, s);
    update(map);
    CHECK(cell(map, 40, 40, ThreatType::Overall) == 50.7000046f);
    CHECK(cell(map, 40, 40, ThreatType::Structures) == 50.7000046f);

    // Tenths are rounded; quarters sum alike in any order
    s.air = 11.25f;
    s.surface = 4.25f;
    s.sub = 9.75f;
    s.economy = 25.5f;
    InfluenceMap exact(512, 512, 2);
    exact.report(unit(1), 1, {40, 0, 40}, s);
    update(exact);
    CHECK(cell(exact, 40, 40, ThreatType::Overall) == 50.75f);
}

TEST_CASE("A jammer's fake the army knows fake adds nothing, and goes", "[influence]") {
    // Moho's Update: a blip with RECON_KnownFake drops to strength 0; it
    // adds nothing now and is erased at the next update.
    InfluenceMap map(512, 512, 2);
    const auto fake = [&](bool known) {
        map.update([](i32 army) { return army == 0; },
                   [&](sim::EntityId) {
                       return std::optional<InfluenceMap::UnitState>(
                           {ThreatLayer::Land, false, known});
                   });
    };
    map.report(unit(1), 1, {40, 0, 40}, tank());
    fake(false);
    CHECK_THAT(cell(map, 40, 40, ThreatType::Unknown), WithinAbs(10.0, 1e-5));
    fake(true);
    CHECK(cell(map, 40, 40, ThreatType::Overall) == 0.0f);
    CHECK(map.has_entry(unit(1)));
    fake(true);
    CHECK_FALSE(map.has_entry(unit(1)));

    // Fed again before the next update (as its army still holds it), it
    // stays and adds nothing for as long as the army knows it fake.
    map.report(unit(1), 1, {40, 0, 40}, tank());
    fake(true);
    map.report(unit(1), 1, {40, 0, 40}, tank());
    fake(true);
    CHECK(map.has_entry(unit(1)));
    CHECK(cell(map, 40, 40, ThreatType::Overall) == 0.0f);
}

TEST_CASE("An ally's units and the owner's own add no threat", "[influence]") {
    // CInfluenceMap::Update goes to the next entry past an allied one's decay
    InfluenceMap map(512, 512, 3);
    map.report(unit(1), 2, {40, 0, 40}, tank()); // army 2 is allied with the owner
    map.report(unit(2), 0, {40, 0, 40}, structure());
    update(map, true);
    for (int type = 0; type <= static_cast<int>(ThreatType::Unknown); ++type) {
        CAPTURE(type);
        CHECK(cell(map, 40, 40, static_cast<ThreatType>(type)) == 0.0f);
    }

    map.report(unit(3), 1, {40, 0, 40}, tank());
    update(map, true);
    CHECK(cell(map, 40, 40, ThreatType::Overall) == 10.0f);
    CHECK(cell(map, 40, 40, ThreatType::Land) == 10.0f);
    CHECK(cell(map, 40, 40, ThreatType::Overall, 1) == 10.0f);
    CHECK(cell(map, 40, 40, ThreatType::Overall, 2) == 0.0f);

    for (int i = 0; i < 8; ++i) {
        update(map);
    }
    CHECK_THAT(map.strength(unit(1)), WithinAbs(0.98, 1e-6));
    CHECK(map.strength(unit(2)) == 1.0f);
}

TEST_CASE("A script's threat fades by its rate, and shows as Overall after an update",
          "[influence]") {
    InfluenceMap map(512, 512, 2);
    map.assign_threat({40, 0, 40}, ThreatType::Overall, 50, 0.1f);
    CHECK_THAT(cell(map, 40, 40, ThreatType::Unknown), WithinAbs(50.0, 1e-5));
    CHECK(cell(map, 40, 40, ThreatType::Overall) == 0.0f); // not summed until an update
    CHECK(cell(map, 40, 40, ThreatType::OverallNotAssigned) == 0.0f);
    update(map);
    CHECK_THAT(cell(map, 40, 40, ThreatType::Overall), WithinAbs(45.0, 1e-4));
    for (int i = 0; i < 9; ++i) update(map);
    CHECK(cell(map, 40, 40, ThreatType::Overall) == 0.0f); // gone after 1/rate
    // A negative rate is Moho's default, 0.01.
    map.assign_threat({40, 0, 40}, ThreatType::Land, 100, -1);
    update(map);
    CHECK_THAT(cell(map, 40, 40, ThreatType::Land), WithinAbs(99.0, 1e-4));
}

TEST_CASE("Threat queries answer in cells, as Moho's", "[influence]") {
    InfluenceMap map(512, 512, 2);               // 32-unit cells
    map.report(unit(1), 1, {40, 0, 40}, tank()); // cell (1, 1)
    map.report(unit(2), 1, {104, 0, 40}, tank());      // cell (3, 1)
    map.report(unit(3), 1, {40, 0, 200}, structure()); // cell (1, 6)
    update(map);

    // A square of rings about the cell.
    CHECK_THAT(map.threat_rect(1, 1, 0, nullptr, ThreatType::Overall, -1), WithinAbs(10, 1e-5));
    CHECK_THAT(map.threat_rect(2, 1, 1, nullptr, ThreatType::Overall, -1), WithinAbs(20, 1e-5));
    // Clipped to the playable area when on the map.
    const CellRect playable{2, 0, 15, 15};
    CHECK_THAT(map.threat_rect(2, 1, 1, &playable, ThreatType::Overall, -1), WithinAbs(10, 1e-5));

    // The cells with threat about a position, at their centres, highest first.
    const auto rows = map.threats_around({40, 0, 40}, 5, nullptr, ThreatType::Overall, -1);
    REQUIRE(rows.size() == 3);
    CHECK((rows[0].x == 48.0f && rows[0].z == 48.0f && rows[0].threat == 10.0f));
    CHECK((rows[1].x == 112.0f && rows[1].z == 48.0f));
    CHECK((rows[2].x == 48.0f && rows[2].z == 208.0f && rows[2].threat == 5.0f));

    // Along a line: each cell once, summed.
    CHECK_THAT(map.threat_between({40, 0, 40}, {104, 0, 40}, nullptr, ThreatType::Overall, -1),
               WithinAbs(20, 1e-5));
    CHECK_THAT(map.threat_between({40, 0, 40}, {40, 0, 200}, nullptr, ThreatType::Overall, -1),
               WithinAbs(15, 1e-5));

    // The cell of most threat; with none, the cell nearest the start.
    const auto best = map.highest_threat(0, nullptr, ThreatType::Overall, -1, {0, 0, 0});
    CHECK((best.x == 48.0f && best.z == 48.0f && best.threat == 10.0f));
    const auto square = map.highest_threat(1, nullptr, ThreatType::Overall, -1, {0, 0, 0});
    // Cells (2, 0), (2, 1) and (2, 2) each take in both tanks: the nearest
    // to the start wins.
    CHECK((square.x == 80.0f && square.z == 16.0f && square.threat == 20.0f));
    const InfluenceMap empty(512, 512, 2);
    const auto none = empty.highest_threat(0, nullptr, ThreatType::Overall, -1, {300, 0, 90});
    CHECK((none.x == 304.0f && none.z == 80.0f && none.threat == 0.0f));
}

TEST_CASE("Threat types are named as Moho's", "[influence]") {
    ThreatType t = ThreatType::Overall;
    CHECK(sim::threat_type_from_name("AntiSurface", t));
    CHECK(t == ThreatType::AntiSurface);
    CHECK(sim::threat_type_from_name("StructuresNotMex", t));
    CHECK(t == ThreatType::StructuresNotMex);
    CHECK_FALSE(sim::threat_type_from_name("antisurface", t)); // case matters
    CHECK_FALSE(sim::threat_type_from_name("Surface", t));
}

TEST_CASE("Flat InfluenceMap preserves ascending EntityId order, churn integrity, and bit-exact "
          "float sums",
          "[influence]") {
    InfluenceMap map(512, 512, 4);

    // Deterministic LCG for scrambled EntityIds, positions, and threat sources.
    u64 rng = 0x123456789abcdef0ull;
    const auto next_u32 = [&] {
        rng = rng * 6364136223846793005ull + 1442695040888963407ull;
        return static_cast<u32>(rng >> 32);
    };

    // Track expected live entries in a reference std::map to verify order & exact float sums.
    struct RefEntry {
        i32 army = 0;
        i32 cell = 0;
        f32 surface = 0.0f;
        f32 air = 0.0f;
        f32 economy = 0.0f;
    };
    std::map<sim::EntityId, RefEntry> expected;

    // 1. Insert 300 scrambled units across cells and armies (triggers FlatEntryIndex growth).
    std::vector<sim::EntityId> ids;
    for (u32 i = 0; i < 300; ++i) {
        const u32 moho = (next_u32() % 4000) + 1;
        const sim::EntityId id = sim::EntityId::of(moho, (i % 7) + 1);
        ids.push_back(id);
        const i32 army = static_cast<i32>(next_u32() % 3) + 1;
        const f32 x = static_cast<f32>(next_u32() % 512);
        const f32 z = static_cast<f32>(next_u32() % 512);
        ThreatSource src;
        src.surface = static_cast<f32>((next_u32() % 97) + 1) * 0.37f;
        src.air = static_cast<f32>(next_u32() % 41) * 0.23f;
        src.economy = static_cast<f32>(next_u32() % 19) * 0.17f;
        src.mobile = (next_u32() & 1u) != 0;
        src.flies = src.mobile && ((next_u32() & 3u) == 0);
        map.report(id, army, {x, 0.0f, z}, src);
        expected[id] = {army, map.cell_of({x, 0.0f, z}), src.surface, src.air, src.economy};
    }

    // 2. Heavy churn: move half across cells, remove a third, re-insert new ones (tests tombstones
    //    and in-place tombstone reclaim in FlatEntryIndex + sorted shifts in FlatCellEntries).
    for (size_t i = 0; i < ids.size(); i += 3) {
        map.remove(ids[i]);
        expected.erase(ids[i]);
    }
    for (size_t i = 1; i < ids.size(); i += 2) {
        const sim::EntityId id = ids[i];
        if (!expected.count(id)) continue;
        const f32 x = static_cast<f32>(next_u32() % 512);
        const f32 z = static_cast<f32>(next_u32() % 512);
        auto& ref = expected[id];
        ThreatSource src;
        src.surface = ref.surface;
        src.air = ref.air;
        src.economy = ref.economy;
        src.mobile = true;
        map.report(id, ref.army, {x, 0.0f, z}, src);
        ref.cell = map.cell_of({x, 0.0f, z});
    }
    for (u32 i = 0; i < 120; ++i) {
        const sim::EntityId id = sim::EntityId::of(5000 + (i * 37) % 120, 1);
        const i32 army = static_cast<i32>(i % 3) + 1;
        const f32 x = static_cast<f32>((i * 53) % 512);
        const f32 z = static_cast<f32>((i * 71) % 512);
        ThreatSource src;
        src.surface = static_cast<f32>((i % 31) + 1) * 0.71f;
        src.air = static_cast<f32>(i % 13) * 0.19f;
        src.economy = static_cast<f32>(i % 7) * 0.11f;
        src.mobile = true;
        map.report(id, army, {x, 0.0f, z}, src);
        expected[id] = {army, map.cell_of({x, 0.0f, z}), src.surface, src.air, src.economy};
    }

    REQUIRE(map.entry_count() == expected.size());

    // 3. for_each_entry MUST iterate in strict global ascending EntityId order (checksum
    // invariant).
    std::vector<sim::EntityId> visited;
    map.for_each_entry([&](const InfluenceMap::EntryView& v) { visited.push_back(v.id); });
    REQUIRE(visited.size() == expected.size());
    size_t idx = 0;
    for (const auto& [id, ref] : expected) {
        CHECK(visited[idx++] == id);
        CHECK(map.has_entry(id));
        CHECK(map.strength(id) == 1.0f);
    }

    // 4. Update and verify bit-identical float32 summation order per (cell, army).
    map.update([](i32 army) { return army == 0; },
               [](sim::EntityId) {
                   return std::optional<InfluenceMap::UnitState>({ThreatLayer::Land, true, false});
               });

    const int cells = map.width() * map.height();
    std::vector<std::array<f32, 4>> ref_overall(static_cast<size_t>(cells), {0, 0, 0, 0});
    std::vector<std::array<f32, 4>> ref_antisurf(static_cast<size_t>(cells), {0, 0, 0, 0});
    // Reference iterates expected (std::map) in ascending EntityId order, matching
    // std::map<EntityId, Entry>.
    for (const auto& [id, ref] : expected) {
        const f32 total = ((ref.economy * 1.0f + 0.0f) + ref.surface * 1.0f) + ref.air * 1.0f;
        ref_overall[static_cast<size_t>(ref.cell)][static_cast<size_t>(ref.army)] += total;
        ref_antisurf[static_cast<size_t>(ref.cell)][static_cast<size_t>(ref.army)] +=
            ref.surface * 1.0f;
    }
    for (i32 z = 0; z < map.height(); ++z) {
        for (i32 x = 0; x < map.width(); ++x) {
            const size_t c =
                static_cast<size_t>(x) + static_cast<size_t>(z) * static_cast<size_t>(map.width());
            for (i32 a = 1; a <= 3; ++a) {
                CHECK(std::bit_cast<u32>(map.cell_threat(x, z, ThreatType::Overall, a)) ==
                      std::bit_cast<u32>(ref_overall[c][static_cast<size_t>(a)]));
                CHECK(std::bit_cast<u32>(map.cell_threat(x, z, ThreatType::AntiSurface, a)) ==
                      std::bit_cast<u32>(ref_antisurf[c][static_cast<size_t>(a)]));
            }
        }
    }

    // 5. Fade all mobile entries out through update() compaction.
    for (int step = 0; step < 65; ++step) {
        map.update([](i32 army) { return army == 0; },
                   [](sim::EntityId) {
                       return std::optional<InfluenceMap::UnitState>(
                           {ThreatLayer::Land, true, false});
                   });
    }
    size_t remaining = 0;
    map.for_each_entry([&](const InfluenceMap::EntryView& v) {
        CHECK_FALSE(v.mobile);
        ++remaining;
    });
    CHECK(remaining == map.entry_count());
}
