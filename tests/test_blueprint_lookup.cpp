#include <catch2/catch_test_macros.hpp>

#include "blueprints/blueprint_store.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/sim_bindings.hpp"
#include "sim/sim_state.hpp"

#include <spdlog/sinks/ostream_sink.h>
#include <spdlog/spdlog.h>

extern "C" {
#include <lauxlib.h>
#include <lua.h>
#include <lualib.h>
}

#include <memory>
#include <sstream>
#include <string>

using osc::blueprints::BlueprintStore;
using osc::blueprints::BlueprintType;
using osc::blueprints::push_blueprint;
using osc::blueprints::push_blueprints;

namespace {

struct Blueprints {
    lua_State* L = lua_open();
    BlueprintStore store{L};

    Blueprints() {
        luaopen_base(L);
        lua_settop(L, 0);
        run("return { BlueprintId = 'XEA3204', Economy = { BuildCostEnergy = 1000 } }");
        store.register_blueprint(L, BlueprintType::Unit, lua_gettop(L));
        lua_pop(L, 1);
        store.expose_to_lua(L);
    }
    ~Blueprints() {
        store.rebind(nullptr);
        lua_close(L);
    }

    void run(const char* chunk) const {
        REQUIRE(luaL_loadbuffer(L, chunk, std::char_traits<char>::length(chunk), "test") == 0);
        REQUIRE(lua_pcall(L, 0, LUA_MULTRET, 0) == 0);
    }

    /// `id`'s Economy.BuildCostEnergy, or -1 without its table; checks the
    /// stack has one value more on a find and none on a miss.
    double build_cost_energy(const char* id) const {
        const int top = lua_gettop(L);
        if (!push_blueprint(L, id)) {
            CHECK(lua_gettop(L) == top);
            return -1;
        }
        CHECK(lua_gettop(L) == top + 1);
        lua_pushstring(L, "Economy");
        lua_rawget(L, -2);
        lua_pushstring(L, "BuildCostEnergy");
        lua_rawget(L, -2);
        const double value = lua_tonumber(L, -1);
        lua_settop(L, top);
        return value;
    }
};

} // namespace

TEST_CASE("push_blueprint finds an id in any case", "[blueprints]") {
    Blueprints b;
    // Retail's MaintainPodsState asks for its pod as 'XEA3204'.
    CHECK(b.build_cost_energy("XEA3204") == 1000);
    CHECK(b.build_cost_energy("xea3204") == 1000);
    CHECK(b.build_cost_energy("XeA3204") == 1000);
}

TEST_CASE("push_blueprint pushes nothing for a missing id", "[blueprints]") {
    Blueprints b;
    CHECK(b.build_cost_energy("xea9999") == -1);
    CHECK(b.build_cost_energy("") == -1);
    // A binding answers a miss with nil, as Moho's do.
    const int top = lua_gettop(b.L);
    if (!push_blueprint(b.L, "xea9999")) lua_pushnil(b.L);
    CHECK(lua_gettop(b.L) == top + 1);
    CHECK(lua_isnil(b.L, -1));
}

TEST_CASE("push_blueprint pushes nothing before the blueprints are exposed", "[blueprints]") {
    lua_State* L = lua_open();
    CHECK_FALSE(push_blueprint(L, "xea3204"));
    CHECK_FALSE(push_blueprints(L));
    CHECK(lua_gettop(L) == 0);
    lua_close(L);
}

TEST_CASE("push_blueprint asks the table's __index with the id as given", "[blueprints]") {
    Blueprints b;
    // A mod's alias: an old id that names another blueprint.
    b.run(R"(
        setmetatable(__blueprints, { __index = function(t, id)
            if id == 'OldPod' then return rawget(t, 'xea3204') end
        end })
    )");
    CHECK(b.build_cost_energy("OldPod") == 1000);
    CHECK(b.build_cost_energy("oldpod") == -1);
    CHECK(b.build_cost_energy("XEA3204") == 1000);
    CHECK(b.build_cost_energy("xea9999") == -1);
}

TEST_CASE("push_blueprints pushes the table keyed by lowercase id", "[blueprints]") {
    Blueprints b;
    REQUIRE(push_blueprints(b.L));
    lua_pushstring(b.L, "xea3204");
    lua_rawget(b.L, -2);
    CHECK(lua_istable(b.L, -1));
    lua_settop(b.L, 0);
}

TEST_CASE("find_effect finds an effect blueprint as Moho's STR_InitFilename names it",
          "[blueprints]") {
    Blueprints b;
    // Blueprints.lua's id for an effect: its Source, lowercase.
    b.run("return { BlueprintId = '/effects/emitters/flash_01_emit.bp' }");
    b.store.register_blueprint(b.L, BlueprintType::Emitter, lua_gettop(b.L));
    b.run("return { BlueprintId = '/effects/emitters/ray_01_beam.bp' }");
    b.store.register_blueprint(b.L, BlueprintType::Beam, lua_gettop(b.L));
    lua_settop(b.L, 0);

    const auto* flash = b.store.find("/effects/emitters/flash_01_emit.bp");
    REQUIRE(flash);
    // In any case, with either slash.
    CHECK(b.store.find_effect("/effects/emitters/flash_01_emit.bp", BlueprintType::Emitter) ==
          flash);
    CHECK(b.store.find_effect("/Effects/Emitters/FLASH_01_emit.bp", BlueprintType::Emitter) ==
          flash);
    CHECK(b.store.find_effect("\\effects\\emitters\\flash_01_emit.bp", BlueprintType::Emitter) ==
          flash);
    // Among that kind alone: Moho looks an emitter up among the emitters.
    CHECK(b.store.find_effect("/effects/emitters/flash_01_emit.bp", BlueprintType::Beam) ==
          nullptr);
    CHECK(b.store.find_effect("/effects/emitters/ray_01_beam.bp", BlueprintType::Beam) != nullptr);
    CHECK(b.store.find_effect("/effects/emitters/ray_01_beam.bp", BlueprintType::Emitter) ==
          nullptr);
    // Nothing for a name none is registered under, nor for a unit's id.
    CHECK(b.store.find_effect("/effects/emitters/missing_emit.bp", BlueprintType::Emitter) ==
          nullptr);
    CHECK(b.store.find_effect("xea3204", BlueprintType::Emitter) == nullptr);
    CHECK(b.store.find_effect("", BlueprintType::Emitter) == nullptr);
}

namespace {

void register_unit(osc::lua::LuaState& state, BlueprintStore& store, const std::string& id) {
    lua_State* L = state.raw();
    REQUIRE(state
                .do_string("return {BlueprintId = '" + id +
                           "', Categories = {'LAND'}, Defense = {MaxHealth = 100},"
                           " Footprint = {SizeX = 1, SizeZ = 1},"
                           " Physics = {MotionType = 'RULEUMT_Land', MaxSpeed = 1}}")
                .ok());
    store.register_blueprint(L, BlueprintType::Unit, lua_gettop(L));
    lua_pop(L, 1);
}

} // namespace

TEST_CASE("A rebind leaves none of the last game's blueprints", "[blueprints]") {
    osc::lua::LuaState last;
    osc::lua::LuaState next;
    BlueprintStore store{last.raw()};
    register_unit(last, store, "tank");
    register_unit(last, store, "modunit");

    const osc::u64 before = store.mutation_epoch();
    store.rebind(next.raw());
    CHECK(store.mutation_epoch() > before);
    register_unit(next, store, "tank");

    CHECK(store.find("tank") != nullptr);
    CHECK(store.find("modunit") == nullptr);
    CHECK(store.total_count() == 1);
    CHECK(store.get_all(BlueprintType::Unit).size() == 1);
}

TEST_CASE("CreateUnit makes nothing of a unit only the last game had", "[blueprints]") {
    osc::lua::LuaState last;
    osc::lua::LuaState state;
    BlueprintStore store{last.raw()};
    register_unit(last, store, "modunit");
    store.rebind(state.raw());
    register_unit(state, store, "tank");
    store.expose_to_lua(state.raw());

    osc::sim::SimState sim{state.raw(), &store};
    osc::lua::register_moho_bindings(state, sim);
    osc::lua::register_sim_bindings(state, sim);
    sim.add_army("ARMY_1", "ARMY_1");

    std::ostringstream log;
    const auto previous = spdlog::default_logger();
    spdlog::set_default_logger(std::make_shared<spdlog::logger>(
        "capture", std::make_shared<spdlog::sinks::ostream_sink_st>(log)));
    const auto made = state.do_string("made = CreateUnit('modunit', 1, 0, 0, 0, 0, 0, 0, 1)");
    spdlog::set_default_logger(previous);

    INFO((made.ok() ? std::string() : made.error().message));
    CHECK(made.ok());
    CHECK(log.str().find("CreateUnit: unknown unit blueprint 'modunit'") != std::string::npos);
    CHECK(state.do_string("assert(rawget(_G, 'made') == nil)").ok());
    CHECK(sim.entity_registry().count() == 0);
}
