// A transport's unload order (M206g): all its cargo, or, from
// IssueTransportUnloadSpecific, the cargo chosen when the order was given
// (Moho's UNITCOMMAND_TransportUnloadSpecificUnits); the rest stays aboard.

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "sim/command_codec.hpp"
#include "sim/command_scheduler.hpp"
#include "sim/manipulator.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "sim/unit_command.hpp"

extern "C" {
#include <lua.h>
#include <lualib.h>
}

#include <memory>
#include <string>
#include <vector>

using osc::sim::CommandType;
using osc::sim::EntityId;
using osc::sim::SimState;
using osc::sim::Unit;
using osc::sim::UnitCommand;

namespace {

/// A transport carrying two units, over open ground (no terrain), in a sim
/// with a bare Lua state: no scripts, so no hooks.
struct Ferry {
    lua_State* L = lua_open();
    SimState sim{L, nullptr};
    EntityId transport{};
    EntityId first{};
    EntityId second{};

    Ferry() {
        luaopen_base(L);
        transport = spawn();
        first = spawn();
        second = spawn();
        unit(transport).set_transport_capacity(4);
        unit(first).attach_to_transport(&unit(transport), sim.entity_registry(), L);
        unit(second).attach_to_transport(&unit(transport), sim.entity_registry(), L);
    }
    ~Ferry() { lua_close(L); }
    Ferry(const Ferry&) = delete;
    Ferry& operator=(const Ferry&) = delete;

    EntityId spawn() {
        auto u = std::make_unique<Unit>();
        u->set_army(0);
        return sim.entity_registry().register_entity(std::move(u));
    }
    Unit& unit(EntityId id) { return *static_cast<Unit*>(sim.entity_registry().find(id)); }

    /// Unload `away` east of where the transport stands (0: within reach at once).
    void unload(std::vector<EntityId> ids, osc::f32 away = 0.0f) {
        UnitCommand cmd;
        cmd.type = CommandType::TransportUnload;
        cmd.target_pos = unit(transport).position();
        cmd.target_pos.x += away;
        cmd.unload_ids = std::move(ids);
        unit(transport).push_command(cmd, false);
    }
};

} // namespace

TEST_CASE("A specific unload drops only its cargo", "[transport]") {
    Ferry f;
    REQUIRE(f.unit(f.transport).cargo_ids() == std::vector<EntityId>{f.first, f.second});
    f.unload({f.second});
    f.sim.tick();
    CHECK_FALSE(f.unit(f.second).transport_id());
    CHECK(f.unit(f.first).transport_id() == f.transport);
    CHECK(f.unit(f.transport).cargo_ids() == std::vector<EntityId>{f.first});
    CHECK(f.unit(f.transport).command_queue().empty());
}

TEST_CASE("An unload without a cargo list drops all of it", "[transport]") {
    Ferry f;
    f.unload({});
    f.sim.tick();
    CHECK_FALSE(f.unit(f.first).transport_id());
    CHECK_FALSE(f.unit(f.second).transport_id());
    CHECK(f.unit(f.transport).cargo_ids().empty());
}

TEST_CASE("A specific unload whose cargo no transport carries as it starts drops all of it",
          "[transport]") {
    const std::string how = GENERATE("never aboard", "destroyed", "detached");
    CAPTURE(how);
    Ferry f;
    EntityId named = f.second;
    if (how == "never aboard") {
        named = f.spawn();
    } else if (how == "destroyed") {
        f.sim.entity_registry().destroy(f.unit(f.second));
    } else {
        f.unit(f.transport).detach_cargo({f.second}, f.sim.entity_registry(), f.L);
    }
    f.unload({named});
    f.sim.tick();
    CHECK_FALSE(f.unit(f.first).transport_id());
    CHECK(f.unit(f.transport).command_queue().empty());
}

TEST_CASE("A specific unload whose cargo another transport carries ends at once", "[transport]") {
    Ferry f;
    const EntityId other = f.spawn();
    const EntityId theirs = f.spawn();
    f.unit(other).set_transport_capacity(4);
    f.unit(theirs).attach_to_transport(&f.unit(other), f.sim.entity_registry(), f.L);
    f.unload({theirs});
    f.sim.tick();
    CHECK(f.unit(f.transport).command_queue().empty());
    CHECK(f.unit(f.transport).cargo_ids() == std::vector<EntityId>{f.first, f.second});
}

TEST_CASE("An unload goes on to its point when its cargo is lost on the way", "[transport]") {
    const bool specific = GENERATE(false, true);
    const std::string how = GENERATE("destroyed", "detached");
    CAPTURE(specific, how);
    Ferry f;
    f.unload(specific ? std::vector<EntityId>{f.second} : std::vector<EntityId>{}, 20.0f);
    f.sim.tick();
    REQUIRE(f.unit(f.transport).command_queue().size() == 1);
    const std::vector<EntityId> lost =
        specific ? std::vector<EntityId>{f.second} : std::vector<EntityId>{f.first, f.second};
    for (const EntityId id : lost) {
        if (how == "destroyed") {
            f.sim.entity_registry().destroy(f.unit(id));
        } else {
            f.unit(f.transport).detach_cargo({id}, f.sim.entity_registry(), f.L);
        }
    }
    f.sim.tick();
    CHECK(f.unit(f.transport).command_queue().size() == 1);
}

TEST_CASE("A specific unload's cargo survives the codec", "[transport][replay]") {
    osc::sim::ScheduledCommand c;
    c.command.type = CommandType::TransportUnload;
    c.command.unload_ids = {EntityId::of(7, 1), EntityId::of(9, 1)};
    c.unit_ids = {EntityId::of(3, 1)};
    std::vector<osc::u8> bytes;
    osc::sim::ByteWriter w(bytes);
    osc::sim::write_command(w, c);

    osc::sim::ByteReader r(bytes);
    osc::sim::ScheduledCommand back;
    REQUIRE(osc::sim::read_command(r, back));
    CHECK(back.command.unload_ids == std::vector<EntityId>{EntityId::of(7, 1), EntityId::of(9, 1)});
    CHECK(back.unit_ids == std::vector<EntityId>{EntityId::of(3, 1)});
}

TEST_CASE("The orders checksum sees which cargo an unload drops", "[transport][sync]") {
    Ferry a, b;
    a.unload({a.first});
    b.unload({b.second});
    CHECK(a.sim.checksum_parts().orders != b.sim.checksum_parts().orders);
    // Without a list, an order hashes as it did before the list existed.
    Ferry c, d;
    c.unload({});
    d.unload({});
    CHECK(c.sim.checksum_parts().orders == d.sim.checksum_parts().orders);
}
