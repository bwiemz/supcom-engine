#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "sim/manipulator.hpp"
#include "sim/prop.hpp"
#include "sim/script_class.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "sim/unit_command.hpp"
#include "support/tick_until.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
#include <lualib.h>
}

#include <cmath>
#include <memory>
#include <optional>
#include <string>
#include <vector>

using osc::sim::CommandType;
using osc::sim::Prop;
using osc::sim::SimState;
using osc::sim::Unit;
using osc::sim::UnitCommand;
using osc::test::tick_until;

namespace {

struct WreckSite {
    lua_State* L = lua_open();
    SimState sim{L, nullptr};
    Unit* engineer = nullptr;
    osc::sim::EntityId built_id{};

    explicit WreckSite(const char* extra_blueprints = "") {
        luaopen_base(L);
        luaopen_table(L);
        lua_settop(L, 0);
        const std::string code = std::string(R"(
            local function extractor(id)
                return {
                    BlueprintId = id,
                    Footprint = { SizeX = 2, SizeZ = 2 },
                    Economy = { BuildTime = 100, BuildCostMass = 36, BuildCostEnergy = 360,
                                RebuildBonusIds = { id } },
                }
            end
            __blueprints = { ueb1103 = extractor('ueb1103'), uab1103 = extractor('uab1103') }
            __blueprints.uel0105 = {
                BlueprintId = 'uel0105',
                Economy = { BuildableCategory = { 'ueb1103', 'uab1103', 'site' } },
            }
            Engineer = {
                CheckBuildRestriction = function(self, bp) return true end,
                GetRebuildBonus = function(self, bp) return 0.5 end,
                GetReclaimCosts = function(self, target) return 1, 0, 30 end,
            }
            Engineer.__index = Engineer
        )") + extra_blueprints;
        REQUIRE(luaL_loadbuffer(L, code.c_str(), code.size(), "stub") == 0);
        REQUIRE(lua_pcall(L, 0, 0, 0) == 0);

        lua_pushstring(L, "__osc_create_building_unit");
        lua_pushlightuserdata(L, this);
        lua_pushcclosure(L, &WreckSite::create_building_unit, 1);
        lua_rawset(L, LUA_REGISTRYINDEX);

        auto u = std::make_unique<Unit>();
        u->set_blueprint_id("uel0105");
        u->set_position({11.0f, 0.0f, 5.0f});
        u->set_build_rate(10.0f);
        u->set_max_build_distance(10.0f);
        engineer = u.get();
        sim.entity_registry().register_entity(std::move(u));
        bind(*engineer, "Engineer");
    }
    ~WreckSite() { lua_close(L); }
    WreckSite(const WreckSite&) = delete;
    WreckSite& operator=(const WreckSite&) = delete;

    static int create_building_unit(lua_State* L) {
        auto* self = static_cast<WreckSite*>(lua_touserdata(L, lua_upvalueindex(1)));
        auto u = std::make_unique<Unit>();
        u->set_blueprint_id(lua_tostring(L, 1));
        u->set_unit_id(lua_tostring(L, 1));
        u->set_position({static_cast<osc::f32>(lua_tonumber(L, 3)), 0.0f,
                         static_cast<osc::f32>(lua_tonumber(L, 5))});
        u->set_max_health(100.0f);
        u->set_health(0.0f);
        u->set_fraction_complete(0.0f);
        u->set_is_being_built(true);
        Unit* raw = u.get();
        self->sim.entity_registry().register_entity(std::move(u));
        self->bind(*raw, nullptr);
        self->built_id = raw->entity_id();
        osc::sim::push_entity_key(L, raw->entity_id());
        lua_rawgeti(L, LUA_REGISTRYINDEX, raw->lua_table_ref());
        return 2;
    }

    void bind(osc::sim::Entity& e, const char* cls) {
        lua_newtable(L);
        lua_pushstring(L, "_c_object");
        lua_pushlightuserdata(L, &e);
        lua_rawset(L, -3);
        if (cls) {
            lua_getglobal(L, cls);
            lua_setmetatable(L, -2);
        }
        e.set_lua_table_ref(luaL_ref(L, LUA_REGISTRYINDEX));
    }

    osc::sim::EntityId prop(osc::f32 x, osc::f32 z, const char* associated, bool reclaimable,
                            bool obstructs = false) {
        auto p = std::make_unique<Prop>();
        p->set_position({x, 0.0f, z});
        p->set_collision_shape(box(0.5f, 0.5f));
        p->reclaimable_category = reclaimable;
        p->obstructs_building = obstructs;
        Prop* raw = p.get();
        sim.entity_registry().register_entity(std::move(p));
        bind(*raw, nullptr);
        if (associated) {
            lua_rawgeti(L, LUA_REGISTRYINDEX, raw->lua_table_ref());
            lua_pushstring(L, "AssociatedBP");
            lua_pushstring(L, associated);
            lua_rawset(L, -3);
            lua_pop(L, 1);
        }
        return raw->entity_id();
    }

    static osc::sim::CollisionShape box(osc::f32 half_x, osc::f32 half_z) {
        return {osc::sim::CollisionShapeType::BOX, 0.0f, 0.5f, 0.0f, half_x, 0.5f, half_z};
    }

    static osc::sim::CollisionShape sphere(osc::f32 radius) {
        return {osc::sim::CollisionShapeType::SPHERE, 0.0f, 0.0f, 0.0f, radius, 0.0f, 0.0f};
    }

    void build(const char* bp_id) {
        UnitCommand c;
        c.type = CommandType::BuildMobile;
        c.blueprint_id = bp_id;
        c.target_pos = {11.0f, 0.0f, 11.0f};
        engineer->push_command(c, true);
    }

    /// The build's first two ticks: its task prepares, then builds (Moho's
    /// CUnitMobileBuildTask leaves TASKSTATE_Preparing returning 1).
    void start() {
        sim.tick();
        sim.tick();
    }

    Unit* built() {
        auto* e = built_id ? sim.entity_registry().find(built_id) : nullptr;
        return e ? static_cast<Unit*>(e) : nullptr;
    }
};

} // namespace

TEST_CASE("A builder that has cleared its site turns its arm back, and builds once it is on the "
          "site",
          "[build][wreck][arm]") {
    WreckSite w(R"(
        __heard = ''
        function Engineer:OnStopReclaim(target) __heard = __heard .. 'stop ' end
    )");
    w.prop(11.0f, 11.0f, "ueb1103", true);
    auto made = std::make_unique<osc::sim::AimManipulator>();
    made->set_builder_arm(true);
    const auto* arm =
        static_cast<osc::sim::AimManipulator*>(w.engineer->add_manipulator(std::move(made)));
    w.build("uab1103");
    tick_until([&] { w.sim.tick(); }, "the reclaim begins", 5, [&] { return arm->has_target(); });
    tick_until([&] { w.sim.tick(); }, "the reclaim ends", 30,
               [&] { return !w.engineer->reclaim_target_id(); });
    CHECK_FALSE(arm->has_target());
    w.sim.tick();
    CHECK(arm->has_target());
    CHECK_FALSE(w.built());
    w.sim.tick();
    CHECK(w.built());
}

TEST_CASE("With OBSTRUCTSBUILDING in the data, only such props are cleared first",
          "[build][wreck]") {
    WreckSite w(
        "__blueprints.wreck = { BlueprintId = 'wreck', Categories = { 'OBSTRUCTSBUILDING' } }");
    const osc::sim::EntityId tree = w.prop(10.5f, 10.5f, nullptr, true);
    w.build("uab1103");
    w.start();
    REQUIRE(w.built());
    CHECK(w.sim.entity_registry().find(tree) != nullptr);
}

TEST_CASE("A mobile build aims at the middle of the structure's collision box over its site",
          "[build][arm]") {
    struct Row {
        const char* name;
        const char* blueprint;
        bool water;
        osc::f32 aim_y;
    };
    const std::vector<Row> rows = {
        {"on dry ground",
         "SizeY = 2, CollisionOffsetY = -0.25, Footprint = { SizeX = 2, SizeZ = 2 }", false,
         10.75f},
        {"on the water over the ground",
         "SizeY = 2, CollisionOffsetY = -0.25, Footprint = { SizeX = 2, SizeZ = 2 }", true, 12.75f},
        {"on the seabed under the water",
         "SizeY = 2, CollisionOffsetY = -0.25, Footprint = { SizeX = 2, SizeZ = 2, "
         "OccupancyCaps = 3 }",
         true, 10.75f},
        {"with no SizeY", "Footprint = { SizeX = 2, SizeZ = 2 }", false, 10.5f},
    };
    for (const auto& row : rows) {
        DYNAMIC_SECTION(row.name) {
            WreckSite w(
                (std::string("__blueprints.site = { BlueprintId = 'site', ") + row.blueprint + " }")
                    .c_str());
            std::vector<osc::u16> heights(static_cast<size_t>(65) * 65, 1280);
            osc::map::Heightmap hm(64, 64, 1.0f / 128.0f, std::move(heights));
            w.sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 12.0f, row.water));
            auto arm = std::make_unique<osc::sim::AimManipulator>();
            arm->set_builder_arm(true);
            auto* raw =
                static_cast<osc::sim::AimManipulator*>(w.engineer->add_manipulator(std::move(arm)));
            std::optional<osc::sim::Vector3> aimed;
            auto note = [&] {
                if (raw->has_target()) {
                    aimed = raw->target();
                }
            };
            lua_pushlightuserdata(w.L, &note);
            lua_pushcclosure(
                w.L,
                [](lua_State* L) -> int {
                    (*static_cast<decltype(note)*>(lua_touserdata(L, lua_upvalueindex(1))))();
                    return 0;
                },
                1);
            lua_setglobal(w.L, "__osc_note_aim");
            const std::string hook = "function Engineer:OnPrepareArmToBuild() __osc_note_aim() end";
            REQUIRE(luaL_loadbuffer(w.L, hook.c_str(), hook.size(), "hook") == 0);
            REQUIRE(lua_pcall(w.L, 0, 0, 0) == 0);
            w.build("site");
            w.sim.tick();
            w.sim.tick();
            REQUIRE(aimed);
            CHECK(aimed->x == 11.0f);
            CHECK(aimed->y == row.aim_y);
            CHECK(aimed->z == 11.0f);
        }
    }
}

TEST_CASE("A prop destroyed earlier in the tick is still on the site: the builder takes it, and "
          "the next prop on the tick after",
          "[build][wreck]") {
    const bool destroyed = GENERATE(false, true);
    CAPTURE(destroyed);
    WreckSite w;
    const auto far = w.prop(11.0f, 12.3f, nullptr, true);
    const auto near = w.prop(11.0f, 9.7f, nullptr, true);
    w.build("uab1103");
    if (destroyed) {
        w.sim.entity_registry().destroy(*w.sim.entity_registry().find(near));
    }
    const auto clearing = [&] { return w.engineer->command_queue().front().clearing_prop_id; };
    w.sim.tick();
    CHECK(clearing() == near);
    w.sim.tick();
    CHECK(clearing() == (destroyed ? far : near));
}
