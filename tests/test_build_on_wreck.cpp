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

TEST_CASE("A structure built on its own wreck starts half built, and the wreck goes",
          "[build][wreck]") {
    WreckSite w;
    const osc::sim::EntityId wreck = w.prop(11.0f, 11.0f, "ueb1103", true);
    w.build("ueb1103");
    w.start();
    REQUIRE(w.built());
    CHECK(w.built()->fraction_complete() == Catch::Approx(0.51f));
    CHECK(w.sim.entity_registry().find(wreck) == nullptr);
}

TEST_CASE("A wreck of another structure is reclaimed before the build starts", "[build][wreck]") {
    WreckSite w;
    const osc::sim::EntityId wreck = w.prop(11.0f, 11.0f, "ueb1103", true);
    w.build("uab1103");
    w.sim.tick();
    w.sim.tick();
    CHECK_FALSE(w.built());
    REQUIRE(w.engineer->command_queue().size() == 1);
    CHECK(w.engineer->command_queue().front().type == CommandType::BuildMobile);
    CHECK(w.engineer->reclaim_target_id() == wreck);
    tick_until([&] { w.sim.tick(); }, "the build starts", 20, [&] { return w.built() != nullptr; });
    CHECK(w.sim.entity_registry().find(wreck) == nullptr);
    CHECK(w.built()->fraction_complete() < 0.05f);
}

TEST_CASE("A build's site is reclaimed from the tick after the order first runs, and the build "
          "goes on in the tick the reclaim ends",
          "[build][wreck]") {
    WreckSite w(R"(
        Engineer.GetReclaimCosts = function(self, target) return 0.8, 0, 8 end
        __heard = ''
        function Engineer:OnStartReclaim(target) __heard = __heard .. 'start ' end
        function Engineer:OnStopReclaim(target) __heard = __heard .. 'stop ' end
    )");
    const osc::sim::EntityId wreck = w.prop(11.0f, 11.0f, "ueb1103", true);
    w.build("uab1103");
    std::vector<std::string> heard;
    int gone = 0;
    int built = 0;
    for (int t = 1; t <= 14 && !built; ++t) {
        lua_pushstring(w.L, "");
        lua_setglobal(w.L, "__heard");
        w.sim.tick();
        lua_getglobal(w.L, "__heard");
        heard.emplace_back(lua_tostring(w.L, -1));
        lua_pop(w.L, 1);
        if (!gone && w.sim.entity_registry().find(wreck) == nullptr) {
            gone = t;
        }
        if (w.built()) {
            built = t;
        }
    }
    REQUIRE(heard.size() >= 12);
    CHECK(heard[0].empty());
    CHECK(heard[1] == "start ");
    CHECK(heard[11] == "stop ");
    CHECK(gone == 11);
    CHECK(built == 13);
}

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

TEST_CASE("A build stopped while it clears its site stops reclaiming", "[build][wreck]") {
    WreckSite w;
    w.prop(11.0f, 11.0f, "ueb1103", true);
    w.build("uab1103");
    w.sim.tick();
    w.sim.tick();
    REQUIRE(w.engineer->reclaim_target_id());
    w.engineer->clear_commands();
    w.sim.tick();
    CHECK_FALSE(w.engineer->reclaim_target_id());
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

TEST_CASE("A wreck worth nothing is reclaimed off the site all the same", "[build][wreck]") {
    WreckSite w("Engineer.GetReclaimCosts = function(self, target) return 1, 0, 0 end");
    const osc::sim::EntityId wreck = w.prop(11.0f, 11.0f, "ueb1103", true);
    w.build("uab1103");
    tick_until([&] { w.sim.tick(); }, "the build starts", 20, [&] { return w.built() != nullptr; });
    CHECK(w.sim.entity_registry().find(wreck) == nullptr);
}

TEST_CASE("A paused engineer clears its site, then makes its frame only on a retry after unpause",
          "[build][wreck][pause]") {
    WreckSite w;
    const osc::sim::EntityId wreck = w.prop(11.0f, 11.0f, "ueb1103", true);
    w.engineer->set_paused(true);
    w.build("uab1103");
    tick_until([&] { w.sim.tick(); }, "the paused engineer reclaims the wreck", 40,
               [&] { return w.sim.entity_registry().find(wreck) == nullptr; });
    for (int i = 0; i < 15; ++i) {
        w.sim.tick();
    }
    CHECK_FALSE(w.built());
    REQUIRE(w.engineer->command_queue().size() == 1);
    w.engineer->set_paused(false);
    const int ticks = tick_until([&] { w.sim.tick(); }, "the engineer makes its frame", 20,
                                 [&] { return w.built() != nullptr; });
    CHECK(ticks <= 10);
}

TEST_CASE("A paused engineer's frame decays while it holds it, and builds on after a retry",
          "[build][pause]") {
    WreckSite w;
    w.build("ueb1103");
    for (int i = 0; i < 3; ++i) {
        w.sim.tick();
    }
    REQUIRE(w.built());
    const osc::f32 frac = w.built()->fraction_complete();
    const osc::f32 work = w.engineer->work_progress();
    w.engineer->set_paused(true);
    for (int i = 0; i < 15; ++i) {
        w.sim.tick();
    }
    CHECK(w.engineer->is_building());
    CHECK(w.engineer->command_queue().size() == 1);
    CHECK(w.engineer->work_progress() == work);
    CHECK(w.built()->fraction_complete() == Catch::Approx(frac - 14 * 0.1f / 360.0f));
    w.engineer->set_paused(false);
    osc::f32 last = w.built()->fraction_complete();
    w.sim.tick();
    CHECK(w.built()->fraction_complete() < last);
    tick_until([&] { w.sim.tick(); }, "the frame builds on", 20,
               [&] { return w.built()->fraction_complete() > last; });
}

TEST_CASE("A builder that must face its site turns to it before it builds", "[build][face]") {
    WreckSite w;
    Unit::Drive drive;
    drive.turn_rate = 1.5f;
    drive.turn_degrees = 1.5f * 57.29578f;
    w.engineer->set_drive(drive);
    w.engineer->set_orientation(osc::sim::euler_to_quat(3.0f, 0.0f, 0.0f));
    w.engineer->set_need_to_face_target_to_build(true);
    w.build("ueb1103");
    w.sim.tick();
    CHECK_FALSE(w.built());
    tick_until([&] { w.sim.tick(); }, "the engineer turns to its site and builds", 30,
               [&] { return w.built() != nullptr; });
    CHECK(std::abs(osc::sim::quat_yaw(w.engineer->orientation())) < 0.32f);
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

namespace {

constexpr const char* kHeard = R"(
    __heard = ''
    function Engineer:OnStartBuild(u, order) __heard = __heard .. 'start ' .. tostring(order) .. ' ' end
    function Engineer:OnStopBuild(u, order) __heard = __heard .. 'stop ' .. tostring(order) .. ' ' end
    function Engineer:OnFailedToBuild() __heard = __heard .. 'failed ' end
)";

std::string heard(lua_State* L) {
    lua_getglobal(L, "__heard");
    std::string s = lua_tostring(L, -1);
    lua_pop(L, 1);
    return s;
}

} // namespace

TEST_CASE("A mobile build tells OnStartBuild and OnStopBuild its order", "[build]") {
    WreckSite w(kHeard);
    w.build("ueb1103");
    tick_until([&] { w.sim.tick(); }, "the engineer finishes its build", 200,
               [&] { return w.engineer->command_queue().empty(); });
    REQUIRE(w.built());
    CHECK_FALSE(w.built()->is_being_built());
    CHECK(heard(w.L) == "start MobileBuild stop MobileBuild ");
}

TEST_CASE("A mobile build whose orders are cleared is let go at once, its frame left", "[build]") {
    WreckSite w(kHeard);
    w.build("ueb1103");
    w.start();
    REQUIRE(w.built());
    REQUIRE(w.engineer->build_target_id() == w.built_id);
    osc::sim::SimContext ctx = w.sim.sim_context();
    w.engineer->clear_commands(ctx);
    CHECK_FALSE(w.engineer->build_target_id());
    CHECK_FALSE(w.engineer->economy().consumption_active);
    CHECK(heard(w.L) == "start MobileBuild stop MobileBuild failed ");
    REQUIRE(w.built());
    CHECK(w.built()->is_being_built());
}

TEST_CASE("A build whose unit is gone stops with nil for it, and fails as its task does",
          "[build]") {
    WreckSite w(R"(
        __heard = ''
        function Engineer:OnStopBuild(u, order)
            __heard = __heard .. 'stop ' .. tostring(u) .. ' ' .. tostring(order) .. ' '
        end
        function Engineer:OnFailedToBuild() __heard = __heard .. 'failed ' end
    )");
    std::string then;
    SECTION("a mobile build") {
        w.build("ueb1103");
        w.start();
        then = "stop nil MobileBuild failed ";
    }
    SECTION("a factory build") {
        UnitCommand c;
        c.type = CommandType::BuildFactory;
        c.blueprint_id = "ueb1103";
        w.engineer->push_command(c, true);
        w.sim.tick();
        then = "failed stop nil FactoryBuild ";
    }
    REQUIRE(w.built());
    REQUIRE(w.engineer->build_target_id() == w.built_id);
    w.built()->mark_destroyed();
    w.sim.entity_registry().unregister_entity(w.built_id);
    w.sim.tick();
    CHECK_FALSE(w.engineer->build_target_id());
    CHECK(heard(w.L) == then);
}

TEST_CASE("A build callback can clear its orders without stopping the build twice", "[build]") {
    WreckSite w(R"(
        __stops = 0
        __failed = 0
        function Engineer:OnStopBuild(u, order)
            __stops = __stops + 1
            if __stops == 1 and not __starting then __clear() end
        end
        function Engineer:OnFailedToBuild() __failed = __failed + 1 end
    )");
    lua_pushlightuserdata(w.L, &w);
    lua_pushcclosure(
        w.L,
        [](lua_State* L) {
            auto* site = static_cast<WreckSite*>(lua_touserdata(L, lua_upvalueindex(1)));
            osc::sim::SimContext ctx = site->sim.sim_context();
            ctx.L = L;
            site->engineer->clear_commands(ctx);
            lua_getglobal(L, "__replace");
            const bool replace = lua_toboolean(L, -1) != 0;
            lua_pop(L, 1);
            if (replace) {
                UnitCommand guard;
                guard.type = CommandType::Guard;
                guard.command_id = 12345;
                guard.target_pos = {1000.0f, 0.0f, 1000.0f};
                site->engineer->push_command(guard, false);
            }
            return 0;
        },
        1);
    lua_setglobal(w.L, "__clear");
    w.build("ueb1103");
    int failures = 0;
    SECTION("an incomplete build is cancelled") {
        w.start();
        REQUIRE(w.built());
        osc::sim::SimContext ctx = w.sim.sim_context();
        w.engineer->clear_commands(ctx);
        failures = 1;
        CHECK(w.built()->is_being_built());
    }
    SECTION("OnStartBuild replaces the queue") {
        lua_pushboolean(w.L, true);
        lua_setglobal(w.L, "__replace");
        lua_getglobal(w.L, "Engineer");
        lua_pushstring(w.L, "OnStartBuild");
        const std::string callback = "return function(self, target, order) __starting = true; "
                                     "__clear(); __starting = false end";
        REQUIRE(luaL_loadbuffer(w.L, callback.c_str(), callback.size(), "callback") == 0);
        REQUIRE(lua_pcall(w.L, 0, 1, 0) == 0);
        lua_rawset(w.L, -3);
        lua_pop(w.L, 1);
        w.start();
        failures = 1;
        REQUIRE(w.built());
        CHECK(w.built()->is_being_built());
        REQUIRE(w.engineer->command_queue().size() == 1);
        CHECK(w.engineer->command_queue().front().command_id == 12345);
    }
    SECTION("the build finishes") {
        SECTION("OnStopBuild clears the queue") {}
        SECTION("OnStopBuild replaces the queue") {
            lua_pushboolean(w.L, true);
            lua_setglobal(w.L, "__replace");
        }
        SECTION("OnStopBeingBuilt clears the builder's queue first") {
            w.start();
            REQUIRE(w.built());
            lua_rawgeti(w.L, LUA_REGISTRYINDEX, w.built()->lua_table_ref());
            lua_pushstring(w.L, "OnStopBeingBuilt");
            const std::string callback = "return function(self, builder) __clear() end";
            REQUIRE(luaL_loadbuffer(w.L, callback.c_str(), callback.size(), "callback") == 0);
            REQUIRE(lua_pcall(w.L, 0, 1, 0) == 0);
            lua_rawset(w.L, -3);
            lua_pop(w.L, 1);
        }
        tick_until([&] { w.sim.tick(); }, "the build finishes", 200,
                   [&] { return w.built() && !w.built()->is_being_built(); });
        lua_getglobal(w.L, "__replace");
        if (lua_toboolean(w.L, -1)) {
            REQUIRE(w.engineer->command_queue().size() == 1);
            CHECK(w.engineer->command_queue().front().command_id == 12345);
        } else {
            CHECK(w.engineer->command_queue().empty());
        }
        lua_pop(w.L, 1);
    }
    lua_getglobal(w.L, "__stops");
    CHECK(lua_tonumber(w.L, -1) == 1);
    lua_pop(w.L, 1);
    lua_getglobal(w.L, "__failed");
    CHECK(lua_tonumber(w.L, -1) == failures);
    lua_pop(w.L, 1);
    CHECK_FALSE(w.engineer->build_target_id());
    CHECK_FALSE(w.engineer->economy().consumption_active);
}

TEST_CASE("A prop is cleared off the site if its shape meets the footprint, wherever its centre",
          "[build][wreck]") {
    using osc::sim::CollisionShape;
    struct Row {
        const char* name;
        osc::f32 x, z;
        CollisionShape shape;
        osc::f32 yaw;
        bool cleared;
    };
    const std::vector<Row> rows = {
        {"a box reaching in", 13.0f, 11.0f, WreckSite::box(1.5f, 0.5f), 0.0f, true},
        {"a box short of it", 13.0f, 11.0f, WreckSite::box(0.5f, 0.5f), 0.0f, false},
        {"a box turned into it", 11.0f, 13.5f, WreckSite::box(2.0f, 0.5f), 1.5707964f, true},
        {"the same box not turned", 11.0f, 13.5f, WreckSite::box(2.0f, 0.5f), 0.0f, false},
        {"a sphere reaching in", 13.0f, 11.0f, WreckSite::sphere(1.2f), 0.0f, true},
        {"a sphere short of it", 13.0f, 11.0f, WreckSite::sphere(0.9f), 0.0f, false},
    };
    for (const auto& row : rows) {
        DYNAMIC_SECTION(row.name) {
            WreckSite w;
            const auto id = w.prop(row.x, row.z, nullptr, true);
            auto* prop = w.sim.entity_registry().find(id);
            prop->set_collision_shape(row.shape);
            prop->set_orientation(osc::sim::euler_to_quat(row.yaw, 0.0f, 0.0f));
            prop->place_now();
            w.build("uab1103");
            w.sim.tick();
            w.sim.tick();
            CHECK((w.engineer->reclaim_target_id() == id) == row.cleared);
            tick_until([&] { w.sim.tick(); }, "the build starts", 40,
                       [&] { return w.built() != nullptr; });
            CHECK((w.sim.entity_registry().find(id) == nullptr) == row.cleared);
        }
    }
}

TEST_CASE("The site's props are cleared nearest the builder first", "[build][wreck]") {
    WreckSite w;
    const auto far = w.prop(11.0f, 12.3f, nullptr, true);
    const auto near = w.prop(11.0f, 9.7f, nullptr, true);
    w.build("uab1103");
    w.sim.tick();
    w.sim.tick();
    CHECK(w.engineer->reclaim_target_id() == near);
    tick_until([&] { w.sim.tick(); }, "the engineer turns to the far prop", 40,
               [&] { return w.engineer->reclaim_target_id() == far; });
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
