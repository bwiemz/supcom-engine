// The open-addressed tables' growth rule (core/open_table.hpp), and the tables that follow it.

#include <catch2/catch_test_macros.hpp>

#include "core/open_table.hpp"
#include "sim/category_set.hpp"
#include "sim/entity_registry.hpp"
#include "sim/influence_map.hpp"
#include "sim/unit.hpp"

#include <bit>
#include <cstddef>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <utility>
#include <vector>

using osc::open_table_full;
using osc::open_table_slots;

TEST_CASE("An open-addressed table always has room to probe, and to grow into", "[open_table]") {
    for (std::size_t live = 0; live < 5000; ++live) {
        const std::size_t slots = open_table_slots(live);
        CAPTURE(live, slots);
        REQUIRE(std::has_single_bit(slots));
        REQUIRE(slots >= 16);
        REQUIRE_FALSE(open_table_full(live, slots)); // rebuilt, it takes the next entry
        REQUIRE((live + 1) * 16 <= slots * 9);
        if (slots > 16)
            REQUIRE((live + 1) * 16 > (slots / 2) * 9); // and is no larger than it need be
    }
    for (std::size_t slots = 16; slots <= (std::size_t{1} << 20); slots *= 2) {
        std::size_t used = 0;
        while (!open_table_full(used, slots)) ++used;
        CHECK(used * 3 < slots * 2); // free slots end every probe
        CHECK(used > slots / 2);
    }
    CHECK(open_table_slots(0, 64) == 64);
}

TEST_CASE("The registry finds every entity through thousands of arrivals and departures",
          "[open_table][registry]") {
    osc::sim::EntityRegistry registry;
    std::map<osc::u32, const osc::sim::Entity*> model;
    std::vector<osc::sim::EntityId> ids;
    // NOLINTNEXTLINE(bugprone-random-generator-seed): the same run each time
    std::mt19937 rng(5);
    for (int step = 0; step < 12000; ++step) {
        const bool grow = ids.empty() || rng() % 100 < (step < 6000 ? 70u : 35u);
        if (grow) {
            auto entity = std::make_unique<osc::sim::Entity>();
            const osc::sim::Entity* raw = entity.get();
            const osc::sim::EntityId id = registry.register_entity(std::move(entity));
            REQUIRE(model.emplace(id.moho(), raw).second);
            ids.push_back(id);
        } else {
            const std::size_t at = rng() % ids.size();
            const osc::sim::EntityId id = ids[at];
            ids[at] = ids.back();
            ids.pop_back();
            registry.unregister_entity(id);
            model.erase(id.moho());
            REQUIRE(registry.find(id) == nullptr);
        }
        if (step % 500 != 499) continue;
        for (const osc::sim::EntityId id : ids) REQUIRE(registry.find(id) == model.at(id.moho()));
    }
}

TEST_CASE("An influence map's refresh does what its report would, or nothing", "[open_table][ai]") {
    using osc::sim::EntityId;
    using osc::sim::InfluenceMap;
    using osc::sim::Vector3;
    InfluenceMap reported(256, 256, 2);
    InfluenceMap refreshed(256, 256, 2);
    std::vector<EntityId> ids;
    {
        osc::sim::EntityRegistry registry;
        for (int i = 0; i < 700; ++i)
            ids.push_back(registry.register_entity(std::make_unique<osc::sim::Entity>()));
    }
    osc::sim::ThreatSource source;
    const auto stand = [](std::size_t i, int step) {
        // two in three never leave their cell
        const float away = i % 3 == 0 ? 40.0f * static_cast<float>(step) : 0.0f;
        return Vector3{static_cast<float>((i * 7) % 200) + away, 0.0f,
                       static_cast<float>((i * 13) % 250)};
    };
    CHECK_FALSE(refreshed.refresh(ids[0], stand(0, 0))); // nothing there to refresh
    CHECK_FALSE(refreshed.has_entry(ids[0]));
    int only_refreshed = 0;
    for (int step = 0; step < 3; ++step) {
        for (std::size_t i = 0; i < ids.size(); ++i) {
            const Vector3 at = stand(i, step);
            reported.report(ids[i], 1, at, source);
            if (refreshed.refresh(ids[i], at)) ++only_refreshed;
            else refreshed.report(ids[i], 1, at, source);
        }
        for (InfluenceMap* map : {&reported, &refreshed}) {
            map->update([](osc::i32) { return false; },
                        [](EntityId) { return std::optional<InfluenceMap::UnitState>{}; });
        }
        REQUIRE(refreshed.entry_count() == reported.entry_count());
        for (const EntityId id : ids) {
            REQUIRE(refreshed.has_entry(id) == reported.has_entry(id));
            REQUIRE(refreshed.strength(id) == reported.strength(id));
        }
    }
    CHECK(only_refreshed > 700);
}

TEST_CASE("Copies of a unit's categories share their bits until one changes", "[category]") {
    osc::sim::CategoryBits land;
    for (const osc::u32 id : {3u, 64u, 200u}) land.set(id);
    osc::sim::CategoryBits copy = land;
    CHECK(copy.shares_with(land));
    copy.set(64); // there already
    CHECK(copy.shares_with(land));
    copy.set(65);
    CHECK_FALSE(copy.shares_with(land));
    CHECK(copy.test(65));
    CHECK_FALSE(land.test(65));

    // Two units of one kind, each given its categories by itself
    osc::sim::CategoryBits other;
    for (const osc::u32 id : {200u, 3u, 64u}) other.set(id);
    CHECK_FALSE(other.shares_with(land));
    land.share();
    other.share();
    CHECK(other.shares_with(land));
    other.set(7);
    CHECK_FALSE(land.test(7));
    CHECK(other.test(200));
    osc::sim::CategoryBits none;
    none.share();
    CHECK_FALSE(none.test(0));
}

TEST_CASE("A quiet economy is one that a tick would leave as it is, until it is touched",
          "[economy]") {
    osc::sim::EconomyCell cell;
    cell.note_step();
    CHECK_FALSE(cell.quiet()); // none at all
    cell.set(std::make_unique<osc::sim::UnitEconomy>());
    CHECK_FALSE(cell.quiet()); // not stepped yet
    cell.note_step();
    CHECK(cell.quiet());
    CHECK_FALSE(cell.quiet_active());
    const auto& read = std::as_const(cell);
    CHECK(read->production_mass == 0.0);
    CHECK(cell.quiet()); // reading leaves it so
    cell->production_active = true;
    CHECK_FALSE(cell.quiet());
    cell.note_step();
    CHECK(cell.quiet());
    CHECK(cell.quiet_active());
    cell->production_mass = 2.0;
    cell.note_step();
    CHECK_FALSE(cell.quiet());
    cell->production_mass = 0.0;
    cell->spent_energy = 1.0; // the last tick's still shows
    cell.note_step();
    CHECK_FALSE(cell.quiet());
    cell->spent_energy = 0.0;
    cell.note_step();
    CHECK(cell.quiet());
}
