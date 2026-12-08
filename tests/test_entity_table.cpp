#include <catch2/catch_test_macros.hpp>

#include "sim/entity.hpp"
#include "sim/entity_table.hpp"

#include <map>
#include <memory>
#include <utility>
#include <vector>

using osc::u32;
using osc::u64;
using osc::sim::Entity;
using osc::sim::EntityId;
using osc::sim::EntityTable;

TEST_CASE("The entity table finds what it holds, through removals and regrowth", "[sim][ids]") {
    EntityTable table;
    CHECK(table.find(EntityId::of(1, 1)) == nullptr);
    CHECK(table.find(EntityId()) == nullptr);
    CHECK(table.take(EntityId::of(1, 1)) == nullptr);

    // A reference of what should be there, churned as a battle does: made in bursts, some of the
    // oldest removed, Moho ids taken again under the next generation.
    std::map<u64, Entity*> held;
    u32 serial = 0;
    u32 generation = 1;
    std::vector<EntityId> live;
    for (int round = 0; round < 200; ++round) {
        for (int k = 0; k < 40; ++k) {
            const EntityId id = EntityId::of(0x100000u | (serial++ % 3000u), generation);
            if (held.contains(id.key())) continue;
            auto e = std::make_unique<Entity>();
            held[id.key()] = e.get();
            table.insert(id, std::move(e));
            live.push_back(id);
        }
        for (int k = 0; k < 35 && !live.empty(); ++k) {
            const EntityId id = live[static_cast<size_t>(k * 7 + round) % live.size()];
            std::unique_ptr<Entity> e = table.take(id);
            REQUIRE(e);
            CHECK(e.get() == held[id.key()]);
            held.erase(id.key());
            std::erase(live, id);
            CHECK(table.take(id) == nullptr);
            CHECK(table.find(id) == nullptr);
        }
        if (serial % 3000u < 40u) ++generation;
        REQUIRE(table.size() == held.size());
        for (const auto& [key, e] : held) REQUIRE(table.find(EntityId(key)) == e);
    }
    // An id of a removed one, at another generation, finds nothing.
    CHECK(table.find(EntityId::of(0x100000u, generation + 5)) == nullptr);

    table.clear();
    CHECK(table.size() == 0);
    for (const auto& [key, e] : held) CHECK(table.find(EntityId(key)) == nullptr);
    table.insert(EntityId::of(7, 1), std::make_unique<Entity>());
    CHECK(table.find(EntityId::of(7, 1)) != nullptr);
}

namespace {
// An entity whose destructor looks in the table that holds it.
struct Lookup : Entity {
    const EntityTable* table = nullptr;
    EntityId other;
    Entity** found = nullptr;
    size_t* size = nullptr;
    Lookup(const EntityTable& t, EntityId o, Entity** f, size_t* s)
        : table(&t), other(o), found(f), size(s) {}
    Lookup(const Lookup&) = delete;
    Lookup& operator=(const Lookup&) = delete;
    Lookup(Lookup&&) = delete;
    Lookup& operator=(Lookup&&) = delete;
    ~Lookup() override {
        *found = table->find(other);
        *size = table->size();
    }
};
} // namespace

TEST_CASE("An entity the table destroys finds the table as it is left", "[sim][ids]") {
    EntityTable table;
    const EntityId a = EntityId::of(1, 1);
    const EntityId b = EntityId::of(2, 1);
    Entity unset; // what `found` holds until a destructor writes it
    Entity* found = &unset;
    size_t size = 99;

    // Cleared: the table is empty before any entity goes.
    table.insert(a, std::make_unique<Lookup>(table, b, &found, &size));
    table.insert(b, std::make_unique<Entity>());
    table.clear();
    CHECK(found == nullptr);
    CHECK(size == 0);

    // A second entity under an id replaces the first, which finds the second in its place.
    auto first = std::make_unique<Lookup>(table, a, &found, &size);
    table.insert(a, std::move(first));
    auto second = std::make_unique<Entity>();
    Entity* const second_ptr = second.get();
    table.insert(a, std::move(second));
    CHECK(found == second_ptr);
    CHECK(size == 1);
    CHECK(table.find(a) == second_ptr);
    CHECK(table.take(a).get() == second_ptr);
    CHECK(table.find(a) == nullptr);
}

TEST_CASE("A table moved from is left empty, and takes entities again", "[sim][ids]") {
    EntityTable from;
    for (u32 n = 1; n <= 20; ++n) from.insert(EntityId::of(n, 1), std::make_unique<Entity>());
    EntityTable to(std::move(from));
    CHECK(to.size() == 20);
    CHECK(to.find(EntityId::of(20, 1)) != nullptr);
    // The test is of the moved-from state, which EntityTable defines as empty.
    // NOLINTNEXTLINE(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
    CHECK(from.size() == 0);
    CHECK(from.find(EntityId::of(20, 1)) == nullptr);
    from.insert(EntityId::of(5, 2), std::make_unique<Entity>());
    CHECK(from.size() == 1);
    CHECK(from.find(EntityId::of(5, 2)) != nullptr);

    EntityTable assigned;
    assigned.insert(EntityId::of(9, 9), std::make_unique<Entity>());
    assigned = std::move(to);
    CHECK(assigned.size() == 20);
    CHECK(assigned.find(EntityId::of(9, 9)) == nullptr);
    CHECK(assigned.find(EntityId::of(1, 1)) != nullptr);
    // NOLINTNEXTLINE(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
    CHECK(to.size() == 0);
}
