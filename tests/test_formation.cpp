// Formations as Moho's CFormationInstance lays them out (faf-re CAiFormationInstance.cpp).

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "blueprints/blueprint_store.hpp"
#include "blueprints/footprint.hpp"
#include "core/moho_sort.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/session_manager.hpp"
#include "lua/sim_bindings.hpp"
#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "sim/air_combat.hpp"
#include "sim/army_brain.hpp"
#include "sim/formation.hpp"
#include "sim/saved_game.hpp"
#include "sim/sim_callback_queue.hpp"
#include "sim/sim_snapshot.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "sim/unit_command.hpp"
#include "sim/weapon.hpp"
#include "support/tick_until.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
#include <lualib.h>
}

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <vector>

using osc::f32;
using osc::i32;
using osc::u32;
using osc::sim::CommandType;
using osc::sim::EntityId;
using osc::sim::FormationMember;
using osc::sim::FormationPlan;
using osc::sim::FormationSlot;
using osc::sim::Quaternion;
using osc::sim::Unit;
using osc::sim::UnitCommand;
using osc::sim::Vector3;
using osc::test::tick_until;

namespace {

/// A Lua state whose units are tables {bp = id} and whose categories are blueprint ids
struct Scripts {
    lua_State* L = lua_open();

    explicit Scripts(const std::string& formations) {
        luaopen_base(L);
        luaopen_table(L);
        luaopen_math(L);
        lua_settop(L, 0);
        run("asked = 0\n"
            "function EntityCategoryContains(cat, unit) asked = asked + 1 return cat[unit.bp] end\n"
            "local formations = {" +
            formations + "}\nfunction import() return formations end");
    }
    ~Scripts() { lua_close(L); }
    Scripts(const Scripts&) = delete;
    Scripts& operator=(const Scripts&) = delete;

    void run(const std::string& code) const {
        REQUIRE(luaL_loadbuffer(L, code.data(), code.size(), "formations") == 0);
        REQUIRE(lua_pcall(L, 0, 0, 0) == 0);
    }
    double number(const char* name) const {
        lua_getglobal(L, name);
        const double v = lua_tonumber(L, -1);
        lua_pop(L, 1);
        return v;
    }
    FormationPlan plan(const std::vector<FormationMember>& units, const char* script,
                       std::optional<f32> facing = std::nullopt) const {
        i32 max_size = 0;
        return osc::sim::plan_formation(
            L, units,
            [](lua_State* s, const FormationMember& u) {
                lua_newtable(s);
                lua_pushstring(s, "bp");
                lua_pushlstring(s, u.blueprint_id.data(), u.blueprint_id.size());
                lua_rawset(s, -3);
            },
            script, facing, max_size);
    }
};

FormationMember member(u32 id, const char* bp, f32 x, f32 z, i32 size = 1, bool air = false) {
    FormationMember m;
    m.id = EntityId::of(id, 1);
    m.army = 0;
    m.position = {x, 0.0f, z};
    m.size = size;
    m.air = air;
    m.blueprint_id = bp;
    return m;
}

std::array<f32, 2> slot_of(const FormationPlan& plan, u32 id) {
    for (const FormationSlot& s : plan.slots) {
        if (s.unit_id == EntityId::of(id, 1)) {
            return {s.x, s.z};
        }
    }
    return {-1000.0f, -1000.0f};
}

} // namespace

TEST_CASE("A group's formation gives each unit the place retail gives it", "[formation]") {
    // Two moves of one game: the units' positions and orientations as they start, and the
    // cells of retail's navigators' goals (GetNavigator():GetGoalPos()) a tick on.
    struct Row {
        u32 id;
        const char* bp;
        std::array<u32, 2> at;
        std::array<u32, 4> wxyz;
        std::array<int, 2> cell;
    };
    struct Order {
        const char* slots;
        std::array<u32, 2> target;
        std::array<u32, 4> wxyz;
        std::vector<Row> units;
    };
    const auto order = GENERATE(
        Order{"{-0.5, 0, bot, 0, true}, {0.5, 0, bot, 0, true}, {-1.5, 0, bot, 0, true}, "
              "{1.5, 0, bot, 0, true}, {-2.5, 0, engineer, 0, true}",
              {0x42cb725f, 0x43078d74},
              {0x3f553a6e, 0x80000000, 0xbf0daaea, 0},
              {{0x0b, "bot", {0x4318bcef, 0x42e343c8}, {0x3f01c47f, 0, 0xbf5cac2d, 0}, {99, 131}},
               {0x0d, "bot", {0x4314c124, 0x42e7308f}, {0x3f12069e, 0, 0xbf52447f, 0}, {103, 139}},
               {0x10, "bot", {0x4316bb39, 0x42e5300f}, {0x3f0efe75, 0, 0xbf545750, 0}, {101, 134}},
               {0x12, "bot", {0x4318a47f, 0x42e91cb6}, {0x3f102275, 0, 0xbf539188, 0}, {102, 136}},
               {0x13,
                "engineer",
                {0x4318d0e6, 0x42e15f71},
                {0xbefddc2e, 0xbca74877, 0x3f5e3f86, 0xbbe4f090},
                {98, 128}}}},
        Order{"{-0.5, 0, tank, 0, true}, {0.5, 0, tank, 0, true}, {-1.5, 0, tank, 0, true}, "
              "{1.5, 0, flak, 0, true}, {-2.5, 0, flak, 0, true}, {2.5, 0, engineer, 0, true}",
              {0x429a5bcd, 0x42edaba6},
              {0x3f30a461, 0, 0x3f394b10, 0},
              {{0x06,
                "engineer",
                {0x42a18522, 0x42daf190},
                {0x3f3e69ce, 0x3cb0e9a6, 0xbf2ae251, 0xbcdb0ed4},
                {76, 111}},
               {0x09,
                "tank",
                {0x4298b5be, 0x42f6fb16},
                {0x3f3a77f7, 0x3d3fbba0, 0x3f2e941e, 0xbd401e47},
                {77, 117}},
               {0x0b,
                "tank",
                {0x42ba96bf, 0x42eb0624},
                {0x3f2eddd1, 0x3d21680d, 0x3f395468, 0x3db47670},
                {77, 120}},
               {0x10,
                "flak",
                {0x42397721, 0x42f15a32},
                {0x3ea2e9bb, 0x3d898bcc, 0x3f72143b, 0xbbdc9764},
                {76, 114}},
               {0x11,
                "flak",
                {0x42311e05, 0x42f59bbd},
                {0x3e9dc54a, 0x3d762419, 0x3f730d8d, 0xbba7ad9b},
                {77, 126}},
               {0x12,
                "tank",
                {0x4239527b, 0x42f55ad0},
                {0x3ebe1bb7, 0x3d7ff3fd, 0x3f6d2218, 0xbc63cd84},
                {77, 123}}}});
    const Scripts scripts("Attack = function() local bot, tank, flak, engineer = "
                          "{bot = true}, {tank = true}, {flak = true}, {engineer = true} return {" +
                          std::string(order.slots) + "} end");
    const auto turned = [](const std::array<u32, 4>& wxyz) {
        return Quaternion{std::bit_cast<f32>(wxyz[1]), std::bit_cast<f32>(wxyz[2]),
                          std::bit_cast<f32>(wxyz[3]), std::bit_cast<f32>(wxyz[0])};
    };
    std::vector<FormationMember> units;
    for (const Row& row : order.units) {
        units.push_back(
            member(row.id, row.bp, std::bit_cast<f32>(row.at[0]), std::bit_cast<f32>(row.at[1])));
        units.back().orientation = turned(row.wxyz);
    }
    const FormationPlan plan =
        scripts.plan(units, "Attack", osc::sim::quat_yaw(turned(order.wxyz)));
    CHECK(plan.left_over.empty());
    for (const Row& row : order.units) {
        INFO("unit " << row.id);
        const auto [x, z] = slot_of(plan, row.id);
        CHECK(std::lrint(x + std::bit_cast<f32>(order.target[0]) - 0.5f) == row.cell[0]);
        CHECK(std::lrint(z + std::bit_cast<f32>(order.target[1]) - 0.5f) == row.cell[1]);
    }
}

TEST_CASE("A group's fliers take a formation of their own, spread by the group's largest unit",
          "[formation]") {
    const Scripts scripts(R"(Row = function(units)
        groups = (groups or 0) * 10 + table.getn(units)
        first = units[0] and (first or 0) + 1
        local slots = {}
        for i = 1, table.getn(units) do
            slots[i] = {i - 1, 0, {tank = true, plane = true}, 0, true}
        end
        return slots
    end)");
    const FormationPlan plan = scripts.plan(
        {member(1, "tank", 10, 10), member(2, "plane", 11, 10, 3, true), member(3, "tank", 14, 10),
         member(4, "plane", 15, 10, 3, true), member(5, "plane", 19, 10, 3, true)},
        "Row");
    CHECK(scripts.number("groups") == 23);
    CHECK(scripts.number("first") == 2);
    CHECK(slot_of(plan, 1) == std::array<f32, 2>{0, 0});
    CHECK(slot_of(plan, 3) == std::array<f32, 2>{5, 0});
    CHECK(slot_of(plan, 2) == std::array<f32, 2>{0, 0});
    CHECK(slot_of(plan, 4) == std::array<f32, 2>{5, 0});
    CHECK(slot_of(plan, 5) == std::array<f32, 2>{10, 0});
}

TEST_CASE("A formation's slots turn to its facing, and keep to the script's with none",
          "[formation]") {
    const Scripts scripts("One = function() return {{1, 2, {tank = true}, 0, true}} end");
    const std::vector<FormationMember> units{member(1, "tank", 10, 10), member(2, "tank", 12, 10)};
    const FormationPlan plain = scripts.plan(units, "One");
    CHECK(slot_of(plain, 1) == std::array<f32, 2>{3, 6});
    CHECK(plain.left_over == std::vector<EntityId>{EntityId::of(2, 1)});
    const FormationPlan east = scripts.plan(units, "One", 1.57079637f);
    REQUIRE(east.slots.size() == 1);
    CHECK(east.slots.front().x == Catch::Approx(6.0f));
    CHECK(east.slots.front().z == Catch::Approx(-3.0f));
}

TEST_CASE("A slot short of its five fields holds no unit", "[formation]") {
    const Scripts scripts("Short = function() local all = {tank = true} "
                          "return {{0, 0}, {1, 0, all, 0, true}} end");
    const FormationPlan plan =
        scripts.plan({member(1, "tank", 10, 10), member(2, "tank", 12, 10)}, "Short");
    REQUIRE(plan.slots.size() == 1);
    CHECK(plan.slots.front().x == 3.0f);
}

TEST_CASE("A large group's units take the slots a look at every one of them gives", "[formation]") {
    constexpr int kUnits = 250;
    constexpr int kSlots = 240;
    const Scripts scripts(R"(Block = function(units)
        local tank = {tank = true, heavy = true}
        local gun = {gun = true}
        local both = {tank = true, heavy = true, gun = true}
        local all = {tank = true, heavy = true, gun = true, scout = true}
        local cats = {tank, gun, both, all}
        local slots = {}
        for i = 1, table.getn(units) - 10 do
            slots[i] = {math.mod(i - 1, 20) - 10, -math.floor((i - 1) / 20),
                        cats[math.mod(i - 1, 4) + 1], 0, true}
        end
        return slots
    end)");
    const auto takes = [](int slot, int bp) {
        switch (slot % 4) {
        case 0: return bp < 2;
        case 1: return bp == 2;
        case 2: return bp < 3;
        default: return true;
        }
    };
    const f32 apart = GENERATE(1.0f, 0.02f);

    constexpr std::array<const char*, 4> kBlueprints{"tank", "heavy", "gun", "scout"};
    std::vector<FormationMember> units;
    u32 seed = 0x12345678u;
    const auto next = [&] {
        seed = seed * 1664525u + 1013904223u;
        return static_cast<f32>((seed >> 8) & 0xFFFFu) / 65535.0f;
    };
    for (int i = 0; i < kUnits; ++i) {
        // The first twenty in pairs either side of a line: ties
        const int out = i / 2 + 1;
        const f32 x = i < 20 ? static_cast<f32>(i % 2 == 0 ? -out : out) : next() * 120.0f - 60.0f;
        const f32 z = i < 20 ? 0.0f : next() * 120.0f - 60.0f;
        units.push_back(member(static_cast<u32>(i + 1), kBlueprints[static_cast<size_t>(i % 4)],
                               100.0f + x * apart, 100.0f + z * apart, i % 7 == 0 ? 2 : 1));
    }

    struct Spot {
        f32 x, z, order;
        int slot;
    };
    std::vector<Spot> spots;
    f32 sum_x = 0;
    f32 sum_z = 0;
    for (int i = 0; i < kSlots; ++i) {
        const int row = i / 20;
        const auto x = static_cast<f32>(i % 20 - 10);
        const auto z = -static_cast<f32>(row);
        const f32 dz = z - 76.0f; // the block's width, 19 slots 4 apart
        spots.push_back({x * 4.0f, z * 4.0f, (x + 10.0f) * (x + 10.0f) + dz * dz, i});
        sum_x += x * 4.0f;
        sum_z += z * 4.0f;
    }
    osc::moho_sort::sort(spots.data(), spots.data() + spots.size(),
                         [](const Spot& a, const Spot& b) { return a.order > b.order; });
    f32 mean_x = 0;
    f32 mean_z = 0;
    for (const FormationMember& u : units) {
        mean_x += u.position.x;
        mean_z += u.position.z;
    }
    mean_x *= 1.0f / static_cast<f32>(kUnits);
    mean_z *= 1.0f / static_cast<f32>(kUnits);
    std::vector<const Spot*> taken(units.size(), nullptr);
    for (const Spot& spot : spots) {
        const f32 x = (mean_x + spot.x) - sum_x * (1.0f / static_cast<f32>(kSlots));
        const f32 z = (mean_z + spot.z) - sum_z * (1.0f / static_cast<f32>(kSlots));
        size_t best = units.size();
        f32 nearest = std::numeric_limits<f32>::infinity();
        for (size_t i = 0; i < units.size(); ++i) {
            if (taken[i] || !takes(spot.slot, static_cast<int>(i % 4))) {
                continue;
            }
            const f32 dx = x - (mean_x + (units[i].position.x - mean_x));
            const f32 dz = z - ((units[i].position.z - mean_z) + mean_z);
            const f32 far = std::sqrt(dz * dz + dx * dx);
            if (far < nearest) {
                best = i;
                nearest = far;
            }
        }
        if (best < units.size()) {
            taken[best] = &spot;
        }
    }

    const FormationPlan plan = scripts.plan(units, "Block");
    CHECK(plan.slots.size() + plan.left_over.size() == units.size());
    for (size_t i = 0; i < units.size(); ++i) {
        INFO("unit " << i);
        const auto at = slot_of(plan, static_cast<u32>(i + 1));
        CHECK(at[0] == (taken[i] ? taken[i]->x : -1000.0f));
        CHECK(at[1] == (taken[i] ? taken[i]->z : -1000.0f));
    }
    CHECK(scripts.number("asked") <= 16);
    CHECK(lua_gettop(scripts.L) == 0);
}

namespace {

/// Tanks of one army on a flat map, and /lua/formations.lua with three formations: Row, a slot a
/// unit side by side, the first two apart about the middle; Rows, Row's slots weighted 0, 1, 2 and
/// on; Single, one slot.
struct World {
    osc::lua::LuaState state;
    osc::blueprints::BlueprintStore store{state.raw()};
    osc::sim::SimState sim{state.raw(), &store};

    World() {
        osc::sim::GameSetup game;
        game.scenario = "/maps/test/test_scenario.lua";
        game.seed = 3;
        osc::blueprints::NamedFootprint land;
        land.name = "Vehicle1x1";
        land.size_x = 1;
        land.size_z = 1;
        land.caps = osc::blueprints::occupancy::kLand;
        land.max_water_depth = 0.05f;
        land.max_slope = 0.75f;
        store.add_footprint_class(land);
        osc::lua::register_moho_bindings(state, sim);
        osc::lua::register_sim_bindings(state, sim);
        std::vector<osc::u16> heights(static_cast<size_t>(129) * 129, 1280);
        osc::map::Heightmap hm(128, 128, 1.0f / 128.0f, std::move(heights));
        sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
        sim.build_pathfinding_grid();
        sim.add_army("ARMY_1", "ARMY_1");
        sim.set_game_setup(game);
        sim.set_moho_pathing(true);
        sim.set_victory_condition("sandbox");
        lua_State* L = state.raw();
        run("return {BlueprintId = 'tank', Categories = {'LAND', 'MOBILE'},"
            " Defense = {MaxHealth = 100}, SizeX = 0.7, SizeY = 0.5, SizeZ = 0.9,"
            " Footprint = {SizeX = 1, SizeZ = 1}, General = {CommandCaps = {RULEUCC_Move = true,"
            " RULEUCC_Patrol = true}},"
            " Physics = {MotionType = 'RULEUMT_Land', MaxSpeed = 4, MaxAcceleration = 4,"
            "  MaxBrake = 4, TurnRate = 180, TurnRadius = 0}}");
        store.register_blueprint(L, osc::blueprints::BlueprintType::Unit, lua_gettop(L));
        store.expose_to_lua(L);
        run("Plain = setmetatable({}, {__index = moho.unit_methods}) Plain.__index = Plain "
            "function EntityCategoryContains() return true end "
            "local formations = {"
            " Row = function(units) local slots = {} for i = 1, table.getn(units) do"
            "  slots[i] = {2 * i - 3, 0, {}, 0, true} end return slots end,"
            " Rows = function(units) local slots = {} for i = 1, table.getn(units) do"
            "  slots[i] = {2 * i - 3, 0, {}, i - 1, true} end return slots end,"
            " Single = function() return {{0, 0, {}, 0, true}} end} "
            "function import() return formations end");
        lua_pushstring(L, "__osc_unit_script_classes");
        lua_newtable(L);
        lua_pushstring(L, "tank");
        lua_getglobal(L, "Plain");
        lua_rawset(L, -3);
        lua_rawset(L, LUA_REGISTRYINDEX);
        lua_settop(L, 0);
    }

    void run(const std::string& code) {
        const auto r = state.do_string(code);
        if (!r) {
            FAIL(r.error().message);
        }
    }

    Unit& tank(f32 x, f32 z) {
        run("CreateUnit('tank', 1, " + std::to_string(x) + ", 10, " + std::to_string(z) + ")");
        Unit* made = nullptr;
        sim.entity_registry().for_each_unit([&](osc::sim::Entity& e) {
            if (e.position().x == x && e.position().z == z) {
                made = static_cast<Unit*>(&e);
            }
        });
        REQUIRE(made);
        return *made;
    }

    void name(const char* global, const Unit& u) {
        lua_rawgeti(state.raw(), LUA_REGISTRYINDEX, u.lua_table_ref());
        lua_setglobal(state.raw(), global);
    }

    /// Lua's `platoon`, a new one of the army's brain
    void make_platoon() {
        lua_State* L = state.raw();
        lua_newtable(L);
        lua_pushstring(L, "_c_object");
        lua_pushlightuserdata(L, sim.get_army(0));
        lua_rawset(L, -3);
        lua_pushvalue(L, -1);
        sim.get_army(0)->set_lua_table_ref(luaL_ref(L, LUA_REGISTRYINDEX));
        lua_setglobal(L, "brain");
        run("brain = setmetatable(brain, {__index = moho.aibrain_methods}) "
            "platoon = brain:MakePlatoon('', '')");
    }

    static UnitCommand move(f32 x, f32 z, const char* formation = "Row") {
        UnitCommand c;
        c.type = CommandType::Move;
        c.target_pos = {x, 10.0f, z};
        c.formation = formation;
        return c;
    }

    void order(const std::vector<const Unit*>& units, const UnitCommand& c, bool clear = true) {
        std::vector<EntityId> ids;
        ids.reserve(units.size());
        for (const Unit* u : units) {
            ids.push_back(u->entity_id());
        }
        sim.set_human_input_active(true);
        sim.route_player_command(ids, c, clear);
        sim.set_human_input_active(false);
    }

    void ticks(int n) {
        for (int i = 0; i < n; ++i) {
            sim.tick();
        }
    }

    std::array<f32, 2> goal(const Unit& u) {
        REQUIRE_FALSE(u.command_queue().empty());
        const Vector3& at = osc::sim::order_position(u.command_queue().front());
        return {at.x, at.z};
    }
};

using Goal = std::array<f32, 2>;

} // namespace

TEST_CASE("A formation is laid out as the first of its units starts the order, not as it is given",
          "[formation][orders]") {
    World w;
    Unit& a = w.tank(20.5f, 20.5f);
    Unit& b = w.tank(28.5f, 20.5f);
    w.order({&a}, World::move(34.5f, 26.5f, ""));
    w.order({&b}, World::move(20.5f, 32.5f, ""));
    w.order({&a, &b}, World::move(60.5f, 60.5f), false);
    w.ticks(2);
    REQUIRE(a.command_queue().size() == 2);
    CHECK(a.command_queue()[1].target_pos.x == 60.5f);
    CHECK(b.command_queue()[1].target_pos.x == 60.5f);
    tick_until([&] { w.sim.tick(); }, "both start the group's move", 200,
               [&] { return a.command_queue().size() == 1 && b.command_queue().size() == 1; });
    w.ticks(1);
    CHECK(w.goal(a) == Goal{63.5f, 60.5f});
    CHECK(w.goal(b) == Goal{57.5f, 60.5f});
    CHECK(a.command_queue().front().speed_cap == 4.0f);
}

TEST_CASE("A move with a formation the group doesn't move in gives each unit its slot at its pace",
          "[formation][orders]") {
    World w;
    Unit& a = w.tank(20.5f, 20.5f);
    Unit& b = w.tank(28.5f, 20.5f);
    UnitCommand c = World::move(60.5f, 60.5f);
    c.form_move = false;
    w.order({&a, &b}, c);
    w.ticks(2);
    CHECK(w.goal(a) == Goal{57.5f, 60.5f});
    CHECK(w.goal(b) == Goal{63.5f, 60.5f});
    CHECK(a.command_queue().front().speed_cap == 0.0f);
    CHECK_FALSE(a.command_queue().front().formed);
}

TEST_CASE("A unit its formation has no slot for stays where it is", "[formation][orders]") {
    World w;
    Unit& a = w.tank(20.5f, 20.5f);
    Unit& b = w.tank(28.5f, 26.5f);
    w.order({&a, &b}, World::move(60.5f, 20.5f, "Single"));
    w.ticks(2);
    REQUIRE_FALSE(a.command_queue().empty());
    tick_until([&] { w.sim.tick(); }, "the orders end", 400,
               [&] { return a.command_queue().empty() && b.command_queue().empty(); });
    CHECK(std::abs(a.position().x - 60.5f) < 1.0f);
    CHECK(std::abs(b.position().x - 28.5f) < 0.5f);
}

TEST_CASE("A slot a unit stands on goes to the next cell free", "[formation][orders]") {
    World w;
    Unit& a = w.tank(20.5f, 20.5f);
    Unit& b = w.tank(28.5f, 20.5f);
    w.tank(63.5f, 60.5f);
    w.order({&a, &b}, World::move(60.5f, 60.5f));
    w.ticks(2);
    CHECK(w.goal(a) == Goal{57.5f, 60.5f});
    const auto [x, z] = w.goal(b);
    CHECK(std::max(std::abs(x - 63.5f), std::abs(z - 60.5f)) >= 1.0f);
    CHECK(std::max(std::abs(x - 63.5f), std::abs(z - 60.5f)) <= 2.0f);
}

TEST_CASE("Moving a formation's order moves its places with it", "[formation][orders]") {
    World w;
    Unit& a = w.tank(20.5f, 20.5f);
    Unit& b = w.tank(28.5f, 20.5f);
    w.order({&a, &b}, World::move(60.5f, 60.5f));
    w.ticks(4);
    osc::sim::SimCallbackEntry cb;
    cb.func_name = osc::sim::kSetCommandTargetCallback;
    cb.args["Command"] = static_cast<double>(a.command_queue().front().command_id);
    cb.args["X"] = 80.5;
    cb.args["Y"] = 0.0;
    cb.args["Z"] = 30.5;
    cb.unit_ids = {a.entity_id(), b.entity_id()};
    w.sim.submit_callback(cb);
    w.ticks(2);
    CHECK(a.command_queue().front().target_pos.x == 80.5f);
    CHECK(b.command_queue().front().target_pos.x == 80.5f);
    CHECK(w.goal(a) == Goal{77.5f, 30.5f});
    CHECK(w.goal(b) == Goal{83.5f, 30.5f});
    CHECK(a.navigator().goal().x == 77.5f);
}

TEST_CASE("A group told again to go where it is going keeps its order", "[formation][orders]") {
    World w;
    Unit& a = w.tank(20.5f, 20.5f);
    Unit& b = w.tank(28.5f, 20.5f);
    w.order({&a, &b}, World::move(60.5f, 60.5f));
    w.ticks(4);
    const u32 order = a.command_queue().front().command_id;
    w.order({&a, &b}, World::move(60.5f, 60.5f));
    w.ticks(4);
    CHECK(a.command_queue().front().command_id == order);
    CHECK(b.command_queue().front().command_id == order);
}

TEST_CASE("The last unit with a formation's order goes to its target", "[formation][orders]") {
    World w;
    Unit& a = w.tank(20.5f, 20.5f);
    Unit& b = w.tank(28.5f, 20.5f);
    w.order({&a}, World::move(24.5f, 20.5f, ""));
    w.order({&a, &b}, World::move(60.5f, 60.5f), false);
    w.ticks(2);
    CHECK(w.goal(b) == Goal{63.5f, 60.5f});
    w.order({&b}, World::move(28.5f, 28.5f, ""));
    tick_until([&] { w.sim.tick(); }, "the other starts it", 200,
               [&] { return a.command_queue().size() == 1; });
    w.ticks(1);
    CHECK(w.goal(a) == Goal{60.5f, 60.5f});
}

TEST_CASE("A formation patrol's points are its formation's places", "[formation][patrol]") {
    World w;
    Unit& a = w.tank(20.5f, 20.5f);
    Unit& b = w.tank(28.5f, 20.5f);
    w.name("a", a);
    w.name("b", b);
    if (GENERATE(false, true)) {
        w.make_platoon();
        w.run("brain:AssignUnitsToPlatoon(platoon, {a, b}, 'Attack', 'Row') "
              "platoon:Patrol({60.5, 10, 60.5}) platoon:Patrol({60.5, 10, 30.5})");
    } else {
        w.run("IssueFormPatrol({a, b}, {60.5, 10, 60.5}, 'Row', 0) "
              "IssueFormPatrol({a, b}, {60.5, 10, 30.5}, 'Row', 0)");
    }
    w.ticks(2);
    for (const Unit* u : {&a, &b}) {
        REQUIRE(u->command_queue().size() == 2);
        CHECK(osc::sim::moho_command_number(u->command_queue().front()) == 18);
    }
    CHECK(w.goal(a) == Goal{57.5f, 60.5f});
    CHECK(w.goal(b) == Goal{63.5f, 60.5f});
    CHECK(b.navigator().goal().x == 63.5f);
}

namespace {

UnitCommand guard_at(f32 x, f32 z, const char* formation = "Row") {
    UnitCommand c = World::move(x, z, formation);
    c.type = CommandType::Guard;
    return c;
}

std::array<Unit*, 2> guards(World& w) {
    const std::array<Unit*, 2> made{&w.tank(56.5f, 40.5f), &w.tank(64.5f, 40.5f)};
    for (Unit* u : made) {
        u->add_command_cap("RULEUCC_Guard");
    }
    return made;
}

/// In CUnitGuardTask's goal: the two cells from `at`'s each way
bool in_goal(const Unit& u, Goal at) {
    const auto cell = [](f32 v) { return std::lrint(v - 0.5f); };
    const long dx = cell(u.position().x) - cell(at[0]);
    const long dz = cell(u.position().z) - cell(at[1]);
    return dx >= 0 && dx <= 1 && dz >= 0 && dz <= 1;
}

constexpr f32 kGuardPace = 0.85f * (0.85f * 4.0f);

void arm(Unit& u) {
    auto gun = std::make_unique<osc::sim::Weapon>();
    gun->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
    gun->max_range = 8.0f;
    gun->target_check_period = 1;
    u.add_weapon(std::move(gun));
    u.set_guard_scan_radius(12.0f);
    u.set_guard_return_radius(30.0f);
}

} // namespace

TEST_CASE("A group guarding a point with a formation stands at its places about it",
          "[formation][guard]") {
    World w;
    const auto [a, b] = guards(w);
    w.order({a, b}, guard_at(60.5f, 60.5f));
    w.ticks(2);
    CHECK(w.goal(*a) == Goal{57.5f, 60.5f});
    CHECK(w.goal(*b) == Goal{63.5f, 60.5f});
    for (const Unit* u : {a, b}) {
        const UnitCommand& order = u->command_queue().front();
        CHECK(order.target_pos.x == 60.5f);
        CHECK_FALSE(order.formed);
        CHECK(order.speed_cap == kGuardPace);
        CHECK(osc::sim::moho_command_number(order) == 15);
    }
    CHECK(a->navigator().goal().x == 57.5f);
    CHECK(b->navigator().goal().x == 63.5f);
    w.ticks(150);
    CHECK(in_goal(*a, {57.5f, 60.5f}));
    CHECK(in_goal(*b, {63.5f, 60.5f}));
    CHECK_FALSE(a->navigator().is_moving());
}

TEST_CASE("A group guarding a point in formation goes at its slowest unit's pace",
          "[formation][guard]") {
    World w;
    lua_State* L = w.state.raw();
    w.run("return {BlueprintId = 'scout', Categories = {'LAND', 'MOBILE'},"
          " Defense = {MaxHealth = 100}, SizeX = 0.7, SizeY = 0.5, SizeZ = 0.9,"
          " Footprint = {SizeX = 1, SizeZ = 1}, General = {CommandCaps = {RULEUCC_Guard = true}},"
          " Physics = {MotionType = 'RULEUMT_Land', MaxSpeed = 6, MaxAcceleration = 6,"
          "  MaxBrake = 6, TurnRate = 180, TurnRadius = 0}}");
    w.store.register_blueprint(L, osc::blueprints::BlueprintType::Unit, lua_gettop(L));
    w.store.expose_to_lua(L);
    lua_pushstring(L, "__osc_unit_script_classes");
    lua_rawget(L, LUA_REGISTRYINDEX);
    lua_pushstring(L, "scout");
    lua_getglobal(L, "Plain");
    lua_rawset(L, -3);
    lua_settop(L, 0);
    Unit& tank = w.tank(56.5f, 20.5f);
    tank.add_command_cap("RULEUCC_Guard");
    w.run("CreateUnit('scout', 1, 64.5, 10, 20.5)");
    Unit* scout = nullptr;
    w.sim.entity_registry().for_each_unit([&](osc::sim::Entity& e) {
        if (static_cast<Unit&>(e).blueprint_id() == "scout") {
            scout = static_cast<Unit*>(&e);
        }
    });
    REQUIRE(scout);
    w.order({&tank, scout}, guard_at(60.5f, 60.5f));
    w.ticks(40);
    for (const Unit* u : {&tank, scout}) {
        CHECK(u->command_queue().front().speed_cap == kGuardPace);
        const Vector3 from = u->position();
        w.ticks(1);
        CHECK(std::hypot(u->position().x - from.x, u->position().z - from.z) ==
              Catch::Approx(kGuardPace * 0.1f).margin(1e-3));
    }
}

TEST_CASE("A guard of a point by one unit, or with no formation, heads for the point's cell",
          "[formation][guard]") {
    World w;
    const auto [a, b] = guards(w);
    std::vector<const Unit*> group{a};
    UnitCommand order = guard_at(60.2f, 60.9f);
    SECTION("one unit") {}
    SECTION("no formation") {
        group.push_back(b);
        order.formation.clear();
    }
    w.order(group, order);
    w.ticks(2);
    for (const Unit* u : group) {
        CHECK(u->command_queue().front().speed_cap == 0);
        CHECK(u->navigator().goal().x == 60.5f);
        CHECK(u->navigator().goal().z == 60.5f);
    }
}

TEST_CASE("A unit guarding a point stops in the point's cell", "[formation][guard]") {
    World w;
    const auto [a, b] = guards(w);
    w.order({a}, guard_at(60.2f, 60.9f));
    w.ticks(150);
    INFO(a->position().x << ", " << a->position().z);
    CHECK(in_goal(*a, {60.5f, 60.5f}));
    CHECK_FALSE(a->navigator().is_moving());
}

TEST_CASE("A guard of a unit takes no formation", "[formation][guard]") {
    World w;
    const auto [a, b] = guards(w);
    const Unit& ward = w.tank(60.5f, 60.5f);
    UnitCommand c = guard_at(60.5f, 60.5f);
    c.target_id = ward.entity_id();
    w.order({a, b}, c);
    w.ticks(2);
    for (const Unit* u : {a, b}) {
        const UnitCommand& order = u->command_queue().front();
        REQUIRE(order.type == CommandType::Guard);
        CHECK(w.sim.formation_of(order) == nullptr);
        CHECK_FALSE(order.goal_prepared);
    }
}

TEST_CASE("Moving a formation's guard point moves its places", "[formation][guard]") {
    World w;
    const auto [a, b] = guards(w);
    w.order({a, b}, guard_at(60.5f, 60.5f));
    w.ticks(100);
    REQUIRE(in_goal(*a, {57.5f, 60.5f}));
    osc::sim::SimCallbackEntry cb;
    cb.func_name = osc::sim::kSetCommandTargetCallback;
    cb.args["Command"] = static_cast<double>(a->command_queue().front().command_id);
    cb.args["X"] = 80.5;
    cb.args["Y"] = 0.0;
    cb.args["Z"] = 30.5;
    cb.unit_ids = {a->entity_id(), b->entity_id()};
    w.sim.submit_callback(cb);
    w.ticks(8);
    CHECK(w.goal(*a) == Goal{77.5f, 30.5f});
    CHECK(w.goal(*b) == Goal{83.5f, 30.5f});
    CHECK(b->navigator().goal().x == 83.5f);
}

TEST_CASE("The last unit guarding a point in formation goes into the point's cell at its pace",
          "[formation][guard]") {
    World w;
    const auto [a, b] = guards(w);
    w.order({a, b}, guard_at(60.2f, 60.9f));
    w.ticks(100);
    REQUIRE(in_goal(*a, {57.5f, 60.5f}));
    w.order({b}, World::move(90.5f, 90.5f, ""));
    w.ticks(8);
    CHECK(a->navigator().goal().x == 60.5f);
    CHECK(a->navigator().goal().z == 60.5f);
    CHECK(a->command_queue().front().speed_cap == kGuardPace);
    w.ticks(60);
    CHECK(in_goal(*a, {60.5f, 60.5f}));
    CHECK_FALSE(a->navigator().is_moving());
}

TEST_CASE("A formation's guard fights about the point, and goes back to its place",
          "[formation][guard]") {
    World w;
    w.sim.add_army("ARMY_2", "ARMY_2");
    w.sim.set_fog_of_war("none");
    const auto [a, b] = guards(w);
    w.order({a, b}, guard_at(60.5f, 60.5f));
    w.ticks(100);
    REQUIRE(in_goal(*b, {63.5f, 60.5f}));
    arm(*b);
    w.run("CreateUnit('tank', 2, 73.5, 10, 60.5)");
    Unit* enemy = nullptr;
    w.sim.entity_registry().for_each_unit([&](osc::sim::Entity& e) {
        if (e.army() == 1) {
            enemy = static_cast<Unit*>(&e);
        }
    });
    REQUIRE(enemy);
    tick_until([&] { w.sim.tick(); }, "the guard takes it on", 30,
               [&] { return b->command_queue().front().type == CommandType::Attack; });
    CHECK(b->command_queue().front().leash_anchor_pos.x == 60.5f);
    b->set_position({80.5f, 10.0f, 60.5f});
    w.sim.entity_registry().destroy(*enemy);
    tick_until([&] { w.sim.tick(); }, "the guard heads home", 30,
               [&] {
                   return b->command_queue().front().type == CommandType::Guard &&
                          b->navigator().is_moving();
               });
    CHECK(b->navigator().goal().x == 63.5f);
    tick_until([&] { w.sim.tick(); }, "the guard is home", 200,
               [&] { return in_goal(*b, {63.5f, 60.5f}); });
}

TEST_CASE("Gunships guarding a point in formation fly to their places", "[formation][guard][air]") {
    World w;
    lua_State* L = w.state.raw();
    w.run("return {BlueprintId = 'gunship', Categories = {'AIR', 'MOBILE'},"
          " Defense = {MaxHealth = 100}, SizeX = 1, SizeY = 1, SizeZ = 1,"
          " Footprint = {SizeX = 1, SizeZ = 1}, General = {CommandCaps = {RULEUCC_Guard = true}},"
          " Air = {CanFly = true, Winged = false, MaxAirspeed = 10, StartTurnDistance = 5,"
          " KTurn = 1, KTurnDamping = 1.5, KLift = 3, KLiftDamping = 2, KMove = 1.5,"
          " KMoveDamping = 2, KRoll = 2, KRollDamping = 2},"
          " Physics = {MotionType = 'RULEUMT_Air', MaxSpeed = 10, Elevation = 8}}");
    w.store.register_blueprint(L, osc::blueprints::BlueprintType::Unit, lua_gettop(L));
    w.store.expose_to_lua(L);
    lua_pushstring(L, "__osc_unit_script_classes");
    lua_rawget(L, LUA_REGISTRYINDEX);
    lua_pushstring(L, "gunship");
    lua_getglobal(L, "Plain");
    lua_rawset(L, -3);
    lua_settop(L, 0);
    w.run("CreateUnit('gunship', 1, 56.5, 18, 40.5) CreateUnit('gunship', 1, 64.5, 18, 40.5)");
    std::vector<const Unit*> flight;
    w.sim.entity_registry().for_each_unit([&](osc::sim::Entity& e) {
        auto& u = static_cast<Unit&>(e);
        u.set_layer("Air");
        flight.push_back(&u);
    });
    REQUIRE(flight.size() == 2);
    w.order(flight, guard_at(60.5f, 60.5f));
    std::vector<f32> at;
    w.ticks(300);
    for (const Unit* u : flight) {
        INFO(u->position().x << ", " << u->position().z);
        REQUIRE(osc::sim::flies_winged_on_guard(*u));
        CHECK(std::abs(u->position().z - 60.5f) < 1.0f);
        at.push_back(u->position().x);
    }
    std::sort(at.begin(), at.end());
    CHECK(std::abs(at[0] - 57.5f) < 1.0f);
    CHECK(std::abs(at[1] - 63.5f) < 1.0f);
}

TEST_CASE("A REBUILDER in a guarding formation keeps the place of its queue's guards",
          "[formation][guard][rebuilder]") {
    World w;
    const auto [a, b] = guards(w);
    b->add_category("REBUILDER");
    w.order({a, b}, guard_at(60.5f, 60.5f));
    w.ticks(8);
    CHECK(w.goal(*a) == Goal{57.5f, 60.5f});
    CHECK(w.goal(*b) == Goal{60.5f, 60.5f});
    CHECK(b->navigator().goal().x == 60.5f);
}

TEST_CASE("Each squad of a platoon takes a formation of its own", "[formation][platoon]") {
    World w;
    const std::array<Unit*, 4> units{&w.tank(20.5f, 20.5f), &w.tank(28.5f, 20.5f),
                                     &w.tank(20.5f, 40.5f), &w.tank(28.5f, 40.5f)};
    for (size_t i = 0; i < units.size(); ++i) {
        w.name(("u" + std::to_string(i)).c_str(), *units[i]);
    }
    w.make_platoon();
    w.run("brain:AssignUnitsToPlatoon(platoon, {u0, u1}, 'Attack', 'Row') "
          "brain:AssignUnitsToPlatoon(platoon, {u2, u3}, 'Support', 'Single') "
          "orders = table.getn(platoon:MoveToLocation({60.5, 10, 60.5}, false))");
    w.ticks(2);
    lua_getglobal(w.state.raw(), "orders");
    CHECK(lua_tonumber(w.state.raw(), -1) == 2);
    lua_pop(w.state.raw(), 1);
    CHECK(w.goal(*units[0]) == Goal{57.5f, 60.5f});
    CHECK(w.goal(*units[1]) == Goal{63.5f, 60.5f});
    CHECK(units[2]->command_queue().front().command_id !=
          units[0]->command_queue().front().command_id);
}

namespace {

/// The ticks each unit ends Thinking between taking its goal and asking its way
std::vector<int> path_waits(World& w, const std::vector<Unit*>& units) {
    using State = osc::sim::path::PathNavigator::State;
    std::vector<int> waits(units.size(), 0);
    std::vector<bool> asked(units.size(), false);
    tick_until(
        [&] {
            w.sim.tick();
            for (size_t i = 0; i < units.size(); ++i) {
                const State state = units[i]->navigator().moho_path().state();
                if (asked[i] || state == State::Idle) {
                    continue;
                }
                if (state == State::Thinking) {
                    ++waits[i];
                } else {
                    asked[i] = true;
                }
            }
        },
        "each asks its way", 100,
        [&] { return std::all_of(asked.begin(), asked.end(), [](bool a) { return a; }); });
    return waits;
}

} // namespace

TEST_CASE("A formation's units ask their ways 10 ticks a row of its slots apart, but for a wait "
          "for a ferry",
          "[formation][orders]") {
    // CAiPathNavigator::BeginThinking, CAiFormationInstance::GetPriority
    struct Case {
        const char* what;
        CommandType type;
        bool form_move;
        const char* formation;
        std::vector<int> waits;
    };
    const Case c = GENERATE(values<Case>({
        {"a formation move", CommandType::Move, true, "Rows", {0, 9, 19}},
        {"a move given a formation", CommandType::Move, false, "Rows", {0, 9, 19}},
        {"an attack-move in formation", CommandType::AggressiveMove, true, "Rows", {0, 9, 19}},
        {"a formation patrol", CommandType::Patrol, true, "Rows", {0, 9, 19}},
        {"a guard of a point in formation", CommandType::Guard, true, "Rows", {0, 9, 19}},
        {"a move in one row", CommandType::Move, true, "Row", {0, 0, 0}},
        {"a move with no formation", CommandType::Move, true, "", {0, 0, 0}},
        {"a wait for a ferry in formation", CommandType::WaitForFerry, true, "Rows", {0, 0, 0}},
    }));
    CAPTURE(c.what);
    World w;
    const std::vector<Unit*> units{&w.tank(20.5f, 20.5f), &w.tank(26.5f, 20.5f),
                                   &w.tank(32.5f, 20.5f)};
    for (Unit* u : units) {
        u->add_command_cap("RULEUCC_Guard");
        u->add_command_cap("RULEUCC_CallTransport");
    }
    UnitCommand order = World::move(60.5f, 60.5f, c.formation);
    order.type = c.type;
    order.form_move = c.form_move;
    if (c.type == CommandType::WaitForFerry) {
        Unit& beacon = w.tank(60.5f, 60.5f);
        beacon.add_category("FERRYBEACON");
        order.target_id = beacon.entity_id();
    }
    w.order({units[0], units[1], units[2]}, order);
    CHECK(path_waits(w, units) == c.waits);
}

TEST_CASE("A game saved with a formation under way goes on as the original",
          "[formation][snapshot]") {
    const char* formation = GENERATE("Row", "Rows");
    CAPTURE(formation);
    const auto scene = [](World& w) {
        return std::array<Unit*, 3>{&w.tank(20.5f, 20.5f), &w.tank(28.5f, 20.5f),
                                    &w.tank(36.5f, 20.5f)};
    };
    World a;
    const auto units = scene(a);
    a.sim.set_recording(true);
    a.ticks(1);
    // The third starts the move after the save, into the place the plan kept for it.
    a.order({units[2]}, World::move(36.5f, 30.5f, ""));
    a.order({units[0], units[1], units[2]}, World::move(60.5f, 60.5f, formation), false);
    a.ticks(5);
    REQUIRE(units[2]->command_queue().size() == 2);
    const osc::sim::SavedGame save = osc::sim::save_game(a.sim, "formation");
    REQUIRE_FALSE(save.snapshot.empty());

    World b;
    scene(b);
    const std::string err = osc::sim::load_snapshot(b.sim, save.snapshot);
    INFO(err);
    REQUIRE(err.empty());
    CHECK(b.sim.compute_sync_checksum() == a.sim.compute_sync_checksum());
    for (int t = 0; t < 300; ++t) {
        a.sim.tick();
        b.sim.tick();
        INFO("tick " << t);
        REQUIRE(b.sim.compute_sync_checksum() == a.sim.compute_sync_checksum());
    }
    CHECK(units[2]->command_queue().empty());
    CHECK(std::abs(units[2]->position().x - 69.5f) < 1.0f);
}

TEST_CASE("A unit pushed after a load keeps to the pace of the formation it came with",
          "[formation][snapshot]") {
    const auto scene = [](World& w) {
        const std::array<Unit*, 3> units{&w.tank(20.5f, 20.5f), &w.tank(28.5f, 20.5f),
                                         &w.tank(60.5f, 30.5f)};
        units[0]->set_max_speed(1.0f);
        units[1]->set_max_speed(12.0f);
        return units;
    };
    World a;
    const auto units = scene(a);
    a.sim.set_recording(true);
    a.ticks(1);
    a.order({units[0], units[1]}, World::move(28.5f, 30.5f));
    a.ticks(2);
    REQUIRE(units[1]->command_queue().front().speed_cap == 1.0f);
    Vector3 stood = units[1]->position();
    tick_until([&] { stood = units[1]->position(), a.sim.tick(); },
               "the fast one arrives and stops", 600,
               [&] {
                   return units[1]->command_queue().empty() && units[1]->position().x == stood.x &&
                          units[1]->position().z == stood.z;
               });
    const osc::sim::SavedGame save = osc::sim::save_game(a.sim, "formation");
    REQUIRE_FALSE(save.snapshot.empty());

    World b;
    scene(b);
    const std::string err = osc::sim::load_snapshot(b.sim, save.snapshot);
    INFO(err);
    REQUIRE(err.empty());

    const auto* restored =
        static_cast<const Unit*>(b.sim.entity_registry().find(units[1]->entity_id()));
    REQUIRE(restored);
    for (World* w : {&a, &b}) {
        w->sim.entity_registry()
            .find(units[2]->entity_id())
            ->set_position({stood.x + 0.5f, stood.y, stood.z});
        w->order({units[2]}, World::move(stood.x - 20.0f, stood.z, ""));
    }
    for (int t = 0; t < 300; ++t) {
        a.sim.tick();
        b.sim.tick();
        INFO("tick " << t);
        REQUIRE(restored->position().x == units[1]->position().x);
        REQUIRE(restored->position().z == units[1]->position().z);
    }
    CHECK(units[1]->position().x < stood.x - 0.1f);
}
