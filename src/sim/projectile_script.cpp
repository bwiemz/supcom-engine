#include "sim/projectile_script.hpp"

#include "core/test_status.hpp"
#include "sim/entity_registry.hpp"
#include "sim/lua_sim.hpp"
#include "sim/projectile.hpp"
#include "sim/script_class.hpp"
#include "sim/sim_state.hpp"

extern "C" {
#include <lauxlib.h>
#include <lhost.h>
#include <lua.h>
}

#include <spdlog/spdlog.h>

#include <string>
#include <unordered_map>

namespace osc::sim {

namespace {

/// Push the bare moho.projectile_methods metatable (built once).
void push_bare_projectile_metatable(lua_State* L) {
    lua_pushstring(L, "__osc_proj_mt");
    lua_rawget(L, LUA_REGISTRYINDEX);
    if (lua_istable(L, -1)) return;
    lua_pop(L, 1);
    lua_newtable(L);
    const int mt = lua_gettop(L);
    lua_pushstring(L, "__index");
    lua_pushvalue(L, mt);
    lua_rawset(L, mt);
    lua_pushstring(L, "moho");
    lua_rawget(L, LUA_GLOBALSINDEX);
    if (lua_istable(L, -1)) {
        lua_pushstring(L, "projectile_methods");
        lua_rawget(L, -2);
        if (lua_istable(L, -1)) {
            const int src = lua_gettop(L);
            lua_pushnil(L);
            while (lua_next(L, src) != 0) {
                lua_pushvalue(L, -2);
                lua_pushvalue(L, -2);
                lua_rawset(L, mt);
                lua_pop(L, 1);
            }
        }
        lua_pop(L, 1); // projectile_methods
    }
    lua_pop(L, 1); // moho
    lua_pushstring(L, "__osc_proj_mt");
    lua_pushvalue(L, mt);
    lua_rawset(L, LUA_REGISTRYINDEX);
}

/// Push /lua/sim/Projectile.lua's Projectile class (loaded once), or nil.
void push_generic_projectile_class(lua_State* L) {
    constexpr const char* kKey = "__osc_generic_projectile_class";
    lua_pushstring(L, kKey);
    lua_rawget(L, LUA_REGISTRYINDEX);
    if (!lua_isnil(L, -1)) {
        if (!lua_istable(L, -1)) {
            lua_pop(L, 1);
            lua_pushnil(L);
        }
        return;
    }
    lua_pop(L, 1);
    const int top = lua_gettop(L);
    lua_pushstring(L, "import");
    lua_rawget(L, LUA_GLOBALSINDEX);
    bool found = false;
    if (lua_isfunction(L, -1)) {
        lua_pushstring(L, "/lua/sim/Projectile.lua");
        if (lua_pcall(L, 1, 1, 0) == 0 && lua_istable(L, -1)) {
            lua_pushstring(L, "Projectile");
            lua_rawget(L, -2);
            found = lua_istable(L, -1);
        }
    }
    if (found) {
        lua_pushstring(L, kKey);
        lua_pushvalue(L, -2);
        lua_rawset(L, LUA_REGISTRYINDEX);
        lua_replace(L, top + 1);
        lua_settop(L, top + 1);
        return;
    }
    lua_settop(L, top);
    lua_pushstring(L, kKey);
    lua_pushboolean(L, 0); // not there (tests without FA's scripts): don't retry
    lua_rawset(L, LUA_REGISTRYINDEX);
    lua_pushnil(L);
}

void push_projectile_class(lua_State* L, const std::string& bp_id) {
    if (!bp_id.empty()) {
        push_blueprint_script_class(L, bp_id, "_proj.bp", "__osc_proj_script_classes",
                                    "Projectile");
        if (lua_istable(L, -1)) return;
        lua_pop(L, 1);
    }
    push_generic_projectile_class(L);
    if (lua_istable(L, -1)) return;
    lua_pop(L, 1);
    push_bare_projectile_metatable(L);
}

/// Transient cache mapping projectile blueprint id -> Lua registry ref of its
/// resolved class metatable (L4), avoiding per-shot registry string lookups
/// while reusing persistent registry refs across save/load cycles.
struct ProjectileClassRefCache {
    u64 sim_gen = 0;
    const lua_State* main_lua = nullptr;
    u64 frozen_write_epoch = 0;
    u32 last_beat = 0;
    std::unordered_map<std::string, int> refs;

    void sync(lua_State* L, const SimState* sim) {
        const u64 gen = SimState::sim_generation();
        const lua_State* main_L = sim ? sim->lua_state() : nullptr;
        const u64 fep = lua_frozenwriteepoch(L);
        const u32 beat = sim ? sim->beat_count() : 0;
        if (sim_gen != gen || main_lua != main_L || frozen_write_epoch != fep || beat < last_beat) {
            refs.clear();
            sim_gen = gen;
            main_lua = main_L;
            frozen_write_epoch = fep;
        }
        last_beat = beat;
    }
};

ProjectileClassRefCache& projectile_class_ref_cache() {
    static thread_local ProjectileClassRefCache cache;
    return cache;
}

/// Return a Lua registry integer ref for bp_id's projectile class table,
/// stored in LUA_REGISTRYINDEX["__osc_proj_mt_refs"][bp_id] so save/load
/// reuses the same ref slot without leaking across reloads.
int resolve_projectile_class_ref(lua_State* L, const SimState* sim, const std::string& bp_id) {
    auto& cache = projectile_class_ref_cache();
    cache.sync(L, sim);
    if (auto it = cache.refs.find(bp_id); it != cache.refs.end()) {
        return it->second;
    }
    constexpr const char* kRefMapKey = "__osc_proj_mt_refs";
    const int top = lua_gettop(L);
    lua_pushstring(L, kRefMapKey);
    lua_rawget(L, LUA_REGISTRYINDEX);
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        lua_newtable(L);
        lua_pushstring(L, kRefMapKey);
        lua_pushvalue(L, -2);
        lua_rawset(L, LUA_REGISTRYINDEX);
    }
    const int ref_map = lua_gettop(L);
    lua_pushlstring(L, bp_id.data(), bp_id.size());
    lua_rawget(L, ref_map);
    int class_ref = LUA_NOREF;
    if (lua_type(L, -1) == LUA_TNUMBER) {
        class_ref = static_cast<int>(lua_tonumber(L, -1));
    }
    lua_pop(L, 1);
    if (class_ref == LUA_NOREF) {
        push_projectile_class(L, bp_id);
        if (lua_istable(L, -1)) {
            class_ref = luaL_ref(L, LUA_REGISTRYINDEX);
            lua_pushlstring(L, bp_id.data(), bp_id.size());
            lua_pushnumber(L, static_cast<lua_Number>(class_ref));
            lua_rawset(L, ref_map);
        }
    }
    lua_settop(L, top);
    if (class_ref != LUA_NOREF) {
        cache.refs.emplace(bp_id, class_ref);
    }
    return class_ref;
}

} // namespace

void create_projectile_object(lua_State* L, Projectile& proj, bool in_water, bool push,
                              EntityId source) {
    // Below the water as it is made, as Moho's constructor sets mBelowWater: its surface pass
    // alone changes that (a shot that skims no surface keeps it)
    proj.in_water = in_water;
    if (!L) return;
    const int top = lua_gettop(L);
    // Its categories first: its own OnCreate may test them.
    auto* sim_of_registry = get_sim(L);
    if (sim_of_registry) {
        auto info = sim_of_registry->projectile_blueprint_info(proj.blueprint_id());
        const EntityId from = source ? source : proj.launcher_id;
        if (info->camera_follows && from) {
            sim_of_registry->add_camera_follow(
                {from, proj.entity_id(), info->camera_follow_timeout});
        }
        proj.set_blueprint_info(std::move(info));
    }
    lua_settop(L, top);
    int obj = 0;
    const int class_ref =
        (sim_of_registry && sim_of_registry->beat_count() >= 1)
            ? resolve_projectile_class_ref(L, sim_of_registry, proj.blueprint_id())
            : LUA_NOREF;
    int table_ref = LUA_NOREF;
    if (class_ref != LUA_NOREF &&
        lua_create_projectile_handle_fast(L, &proj, static_cast<u32>(SimState::sim_generation()),
                                          class_ref, &table_ref)) {
        obj = lua_gettop(L);
        if (table_ref == LUA_NOREF) {
            lua_pushvalue(L, obj);
            table_ref = luaL_ref(L, LUA_REGISTRYINDEX);
        }
        proj.set_lua_table_ref(table_ref);
    } else {
        lua_newtable(L);
        obj = lua_gettop(L);
        push_projectile_class(L, proj.blueprint_id());
        lua_setmetatable(L, obj);
        lua_pushstring(L, "_c_object");
        lua_pushlightuserdata(L, &proj);
        lua_rawset(L, obj);
        lua_pushstring(L, "_c_sim_gen");
        lua_pushnumber(L, static_cast<lua_Number>(SimState::sim_generation()));
        lua_rawset(L, obj);
        lua_pushvalue(L, obj);
        proj.set_lua_table_ref(luaL_ref(L, LUA_REGISTRYINDEX));
    }

    // Moho's Projectile constructor: one that tracks with no target to go
    // for (CAiTarget::HasTarget: none, or a dead or dying unit) is destroyed
    // at once, before its OnCreate, and its motion task popped
    // (PopOwnedTaskThreadTop): it never steps. Its maker gets the handle,
    // BeenDestroyed. A script creation passes no target; a weapon its own; a
    // child its parent's.
    if (proj.tracking && sim_of_registry &&
        !proj.has_live_target(sim_of_registry->entity_registry())) {
        proj.set_walk(Entity::Walk::Done);
        sim_of_registry->entity_registry().destroy(proj);
        lua_settop(L, push ? obj : top);
        return;
    }
    if (EntityRegistry* registry = proj.registry()) {
        if (!proj.tell_layer_change(L, *registry, "None")) {
            lua_settop(L, push ? obj : top);
            return;
        }
        if (in_water && proj.destroy_on_water) {
            proj.set_walk(Entity::Walk::Done);
            registry->destroy(proj);
            lua_settop(L, push ? obj : top);
            return;
        }
    }

    // OnCreate(inWater): damage data, trails, sounds, homing ground targets.
    lua_pushhostkey(L, LUA_HOSTKEY_ONCREATE, "OnCreate");
    lua_gettable(L, obj);
    if (lua_isfunction(L, -1)) {
        lua_pushvalue(L, obj);
        lua_pushboolean(L, in_water ? 1 : 0);
        if (lua_pcall(L, 2, 0, 0) != 0) {
            const char* err = lua_tostring(L, -1);
            const std::string message = std::string("Projectile ") + proj.blueprint_id() +
                                        " OnCreate error: " + (err ? err : "(unknown)");
            spdlog::warn("{}", message);
            if (test_status::count_lua_failures()) test_status::record_failure(message);
        }
    }
    lua_settop(L, push ? obj : top);
}

} // namespace osc::sim
