// UserUnit (M191 step 3): the UI state's unit objects. Moho's user side sees
// a unit as the sim last reported it, a tick at a time, and changes it only
// through its command stream. These methods read the tick's WorldSnapshot,
// captured for the UI the first time it asks after each tick; ProcessInfo
// and SetCustomName queue their change as a SimCallback. Two methods no
// retail UI script calls, GetStat and CanAttackTarget, still read the live
// unit (read-only): the snapshot doesn't carry a unit's stats or weapons.

#include "lua/arg_count.hpp"
#include "lua/category_utils.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings_internal.hpp"
#include "lua/sim_sync.hpp"
#include "blueprints/blueprint_store.hpp"
#include "sim/blueprint_categories.hpp"
#include "sim/sim_callback_queue.hpp"
#include "sim/script_class.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "sim/weapon.hpp"
#include "sim/world_snapshot.hpp"

#include <algorithm>
#include <array>
#include <new>
#include <string>
#include <unordered_set>

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

namespace osc::lua {

namespace {

constexpr const char* kUiWorldKey = "__osc_ui_world";
constexpr const char* kUiWorldSourceKey = "__osc_ui_world_source";
constexpr const char* kSelectionSetsKey = "__osc_selection_sets";

/// The UI's copy of the world, and the tick it shows.
struct UiWorld {
    u32 generation = 0;
    u32 tick = 0;
    bool valid = false;
    sim::WorldSnapshot snapshot;
};

int ui_world_gc(lua_State* L) {
    static_cast<UiWorld*>(lua_touserdata(L, 1))->~UiWorld();
    return 0;
}

/// The UI state's UiWorld, a userdata the registry keeps (and Lua frees).
UiWorld& ui_world_holder(lua_State* L) {
    lua_pushstring(L, kUiWorldKey);
    lua_rawget(L, LUA_REGISTRYINDEX);
    auto* world = static_cast<UiWorld*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    if (world) return *world;
    world = new (lua_newuserdata(L, sizeof(UiWorld))) UiWorld();
    lua_newtable(L);
    lua_pushstring(L, "__gc");
    lua_pushcfunction(L, ui_world_gc);
    lua_rawset(L, -3);
    lua_setmetatable(L, -2);
    lua_pushstring(L, kUiWorldKey);
    lua_insert(L, -2);
    lua_rawset(L, LUA_REGISTRYINDEX);
    return *world;
}

/// The unit object's id, or 0 for a handle from an earlier game.
sim::EntityId user_unit_id(lua_State* L, int idx = 1) {
    if (!lua_istable(L, idx)) {
        return sim::EntityId();
    }
    lua_pushstring(L, "_c_sim_gen");
    lua_rawget(L, idx);
    const bool stale = lua_isnumber(L, -1) &&
                       static_cast<u32>(lua_tonumber(L, -1)) != sim::SimState::sim_generation();
    lua_pop(L, 1);
    if (stale) {
        return sim::EntityId();
    }
    lua_pushstring(L, "_c_entity_id");
    lua_rawget(L, idx);
    const sim::EntityId id = sim::to_entity_key(L, -1);
    lua_pop(L, 1);
    return id;
}

/// The unit as the UI's tick shows it: null once it is gone.
const sim::EntityRecord* record(lua_State* L, int idx = 1) {
    const sim::EntityId id = user_unit_id(L, idx);
    const sim::WorldSnapshot* world = id ? ui_world(L) : nullptr;
    return world ? world->find_unit(id) : nullptr;
}

/// The unit `id` if the player's session holds it, as a unit object; else nil.
void push_user_unit_or_nil(lua_State* L, sim::EntityId id) {
    const sim::WorldSnapshot* world = id ? ui_world(L) : nullptr;
    const sim::EntityRecord* r = world ? world->find_unit(id) : nullptr;
    if (r && session_holds(*world, *r, focus_army(L))) {
        push_user_unit(L, id, r->army);
    } else {
        lua_pushnil(L);
    }
}

bool push_blueprint(lua_State* L, const std::string& bp_id) {
    auto* store = LuaState::get_blueprint_store(L);
    auto* entry = store && !bp_id.empty() ? store->find(bp_id) : nullptr;
    if (!entry) return false;
    store->push_lua_table(*entry, L);
    if (lua_istable(L, -1)) return true;
    lua_pop(L, 1);
    return false;
}

/// Queue a ProcessInfo pair for the unit, as Moho's UserUnit sends it.
void queue_process_info(lua_State* L, sim::EntityId id, const std::string& action,
                        const char* value) {
    auto* queue = get_callback_queue(L);
    if (!queue || !id) {
        return;
    }
    sim::SimCallbackEntry entry;
    entry.func_name = sim::kProcessInfoCallback;
    entry.args["Action"] = action;
    if (value) entry.args["Value"] = std::string(value);
    entry.unit_ids.push_back(id);
    queue->push(std::move(entry));
}

/// This unit's selection-set table (name -> true), made if `create`; else
/// nil when it has none. The UI's own bookkeeping.
void push_selection_sets(lua_State* L, sim::EntityId id, bool create) {
    lua_pushstring(L, kSelectionSetsKey);
    lua_rawget(L, LUA_REGISTRYINDEX);
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        lua_newtable(L);
        lua_pushstring(L, kSelectionSetsKey);
        lua_pushvalue(L, -2);
        lua_rawset(L, LUA_REGISTRYINDEX);
    }
    sim::push_entity_key(L, id);
    lua_rawget(L, -2);
    if (!lua_istable(L, -1) && create) {
        lua_pop(L, 1);
        lua_newtable(L);
        sim::push_entity_key(L, id);
        lua_pushvalue(L, -2);
        lua_rawset(L, -4);
    }
    lua_remove(L, -2);
}

template <typename T> int push_number_of(lua_State* L, T(sim::EntityRecord::* field), T absent) {
    const auto* r = record(L);
    lua_pushnumber(L, static_cast<lua_Number>(r ? r->*field : absent));
    return 1;
}

int push_bool_of(lua_State* L, bool(sim::EntityRecord::* field)) {
    const auto* r = record(L);
    lua_pushboolean(L, r && r->*field ? 1 : 0);
    return 1;
}

// --- Identity -------------------------------------------------------------

int uu_GetEntityId(lua_State* L) {
    if (!record(L)) {
        return luaL_error(L, "Game object has been destroyed");
    }
    sim::push_entity_id(L, user_unit_id(L));
    return 1;
}

int uu_GetArmy(lua_State* L) {
    const auto* r = record(L);
    lua_pushnumber(L, r && r->army >= 0 ? r->army + 1 : -1); // 1-based; -1 for none
    return 1;
}

int uu_GetBlueprint(lua_State* L) {
    const auto* r = record(L);
    if (!r || !push_blueprint(L, r->blueprint_id)) lua_pushnil(L);
    return 1;
}

int uu_GetUnitId(lua_State* L) {
    const auto* r = record(L);
    lua_pushstring(L, r ? r->unit_id.c_str() : "");
    return 1;
}

int uu_GetCustomName(lua_State* L) {
    const auto* r = record(L);
    if (r && !r->custom_name.empty()) lua_pushstring(L, r->custom_name.c_str());
    else lua_pushnil(L);
    return 1;
}

/// A name the player gives: it reaches the sim as a ProcessInfo pair, so
/// every peer and a replay name the unit in the same beat (M191).
int uu_SetCustomName(lua_State* L) {
    if (lua_type(L, 2) == LUA_TSTRING)
        queue_process_info(L, user_unit_id(L), "CustomName", lua_tostring(L, 2));
    return 0;
}

/// unit:ProcessInfo(action, value): a change of the unit's settings
/// (SetAutoMode, SetRepeatQueue, ...), sent through the command stream.
int uu_ProcessInfo(lua_State* L) {
    if (lua_type(L, 2) == LUA_TSTRING)
        queue_process_info(L, user_unit_id(L), lua_tostring(L, 2),
                           lua_isstring(L, 3) ? lua_tostring(L, 3) : nullptr);
    return 0;
}

int uu_IsInCategory(lua_State* L) {
    const auto* r = record(L);
    bool in = false;
    if (r && push_blueprint(L, r->blueprint_id)) {
        std::unordered_set<std::string> categories;
        sim::collect_blueprint_categories(L, lua_gettop(L), categories);
        lua_pop(L, 1);
        if (lua_type(L, 2) == LUA_TSTRING) in = categories.count(lua_tostring(L, 2)) > 0;
        else if (is_category_arg(L, 2)) in = unit_matches_category(L, 2, categories);
    }
    lua_pushboolean(L, in ? 1 : 0);
    return 1;
}

// --- State ----------------------------------------------------------------

int uu_GetPosition(lua_State* L) {
    const auto* r = record(L);
    push_vector3(L, r ? r->position : sim::Vector3{0, 0, 0});
    return 1;
}

int uu_GetHealth(lua_State* L) {
    return push_number_of(L, &sim::EntityRecord::health, 0.0f);
}
int uu_GetMaxHealth(lua_State* L) {
    return push_number_of(L, &sim::EntityRecord::max_health, 0.0f);
}
int uu_GetWorkProgress(lua_State* L) {
    return push_number_of(L, &sim::EntityRecord::work_progress, 0.0f);
}
/// FAF's patched game (UserUnit.cpp): how far the unit is built, 1 when
/// finished, and nothing for a unit gone. FAF's construction and orders
/// panels ask it of an external factory unguarded.
int uu_GetFractionComplete(lua_State* L) {
    const auto* r = record(L);
    if (!r) return 0;
    lua_pushnumber(L, static_cast<lua_Number>(r->fraction_complete));
    return 1;
}
int uu_GetFuelRatio(lua_State* L) {
    return push_number_of(L, &sim::EntityRecord::fuel_ratio, -1.0f);
}
int uu_GetShieldRatio(lua_State* L) {
    return push_number_of(L, &sim::EntityRecord::shield_ratio, 0.0f);
}
int uu_GetBuildRate(lua_State* L) {
    return push_number_of(L, &sim::EntityRecord::build_rate, 0.0f);
}
int uu_GetFootPrintSize(lua_State* L) {
    const auto* r = record(L);
    lua_pushnumber(L, r ? std::max(r->footprint_size_x, r->footprint_size_z) : 1.0f);
    return 1;
}

int uu_IsAutoMode(lua_State* L) {
    return push_bool_of(L, &sim::EntityRecord::auto_mode);
}
int uu_IsRepeatQueue(lua_State* L) {
    return push_bool_of(L, &sim::EntityRecord::repeat_queue);
}
int uu_IsOverchargePaused(lua_State* L) {
    return push_bool_of(L, &sim::EntityRecord::overcharge_paused);
}
int uu_IsAutoSurfaceMode(lua_State* L) {
    return push_bool_of(L, &sim::EntityRecord::auto_surface);
}

int uu_IsStunned(lua_State* L) {
    return push_bool_of(L, &sim::EntityRecord::stunned);
}

int uu_IsDead(lua_State* L) {
    const auto* r = record(L);
    lua_pushboolean(L, !r || r->is_dying ? 1 : 0);
    return 1;
}

int uu_IsIdle(lua_State* L) {
    const auto* r = record(L);
    const sim::WorldSnapshot* world = r ? ui_world(L) : nullptr;
    lua_pushboolean(L, world && !r->attached_any && world->orders_of(*r).empty() &&
                               !r->is_building() && !r->is_being_built && !r->is_repairing() &&
                               !r->is_capturing()
                           ? 1
                           : 0);
    return 1;
}

int uu_GetEconData(lua_State* L) {
    const auto* r = record(L);
    lua_newtable(L);
    if (!r) return 1;
    // Whole units a second, as the original game's UserUnit:GetEconData reports
    // them. FAF's patched exe reports the float instead (FA-Binary-Patches
    // hooks/GetEconDataAsFloats.cpp).
    const auto* sim = get_sim(L);
    const bool floats = sim && sim->faf_exe();
    const auto set = [&](const char* key, f32 value) {
        lua_pushstring(L, key);
        lua_pushnumber(L, floats ? static_cast<lua_Number>(value)
                                 : static_cast<lua_Number>(static_cast<int>(value)));
        lua_rawset(L, -3);
    };
    set("massProduced", r->mass_produced);
    set("energyProduced", r->energy_produced);
    set("massConsumed", r->mass_consumed);
    set("energyConsumed", r->energy_consumed);
    set("massRequested", r->mass_requested);
    set("energyRequested", r->energy_requested);
    return 1;
}

int uu_GetMissileInfo(lua_State* L) {
    const auto* r = record(L);
    lua_newtable(L);
    if (!r) return 1;
    const auto set = [&](const char* key, i32 value) {
        lua_pushstring(L, key);
        lua_pushnumber(L, value);
        lua_rawset(L, -3);
    };
    set("nukeSiloStorageCount", r->nuke_silo_ammo);
    set("nukeSiloMaxStorageCount", r->nuke_silo_max);
    set("nukeSiloBuildCount", r->nuke_silo_builds);
    set("tacticalSiloStorageCount", r->tactical_silo_ammo);
    set("tacticalSiloMaxStorageCount", r->tactical_silo_max);
    set("tacticalSiloBuildCount", r->tactical_silo_builds);
    return 1;
}

// --- Orders and other units ----------------------------------------------

/// The lexical of Moho's EUnitCommandType `number`.
const char* command_lexical(u8 number) {
    static constexpr std::array<const char*, 40> kNames = {
        "None",
        "Stop",
        "Move",
        "Dive",
        "FormMove",
        "BuildSiloTactical",
        "BuildSiloNuke",
        "BuildFactory",
        "BuildMobile",
        "BuildAssist",
        "Attack",
        "FormAttack",
        "Nuke",
        "Tactical",
        "Teleport",
        "Guard",
        "Patrol",
        "Ferry",
        "FormPatrol",
        "Reclaim",
        "Repair",
        "Capture",
        "TransportLoadUnits",
        "TransportReverseLoadUnits",
        "TransportUnloadUnits",
        "TransportUnloadSpecificUnits",
        "DetachFromTransport",
        "Upgrade",
        "Script",
        "AssistCommander",
        "KillSelf",
        "DestroySelf",
        "Sacrifice",
        "Pause",
        "OverCharge",
        "AggressiveMove",
        "FormAggressiveMove",
        "AssistMove",
        "SpecialAction",
        "Dock",
    };
    return number < kNames.size() ? kNames[number] : "None";
}

// Moho's rows ({ID, type, position}, faf-re cfunc_UserUnitGetCommandQueueL),
// from a factory's factory command queue (SelectActiveQueue).
int uu_GetCommandQueue(lua_State* L) {
    const auto* r = record(L);
    const sim::WorldSnapshot* world = r ? ui_world(L) : nullptr;
    lua_newtable(L);
    if (!world) {
        return 1;
    }
    const auto rally = world->rally_of(*r);
    const auto queue = rally.empty() ? world->orders_of(*r) : rally;
    int n = 1;
    for (const auto& c : queue) {
        lua_newtable(L);
        lua_pushstring(L, "ID");
        lua_pushnumber(L, c.command_id);
        lua_rawset(L, -3);
        lua_pushstring(L, "type");
        lua_pushstring(L, command_lexical(c.moho_command));
        lua_rawset(L, -3);
        sim::Vector3 at = c.target_pos;
        if (c.target_id) {
            if (const sim::EntityRecord* target = world->find(c.target_id)) {
                at = target->position;
            }
        }
        lua_pushstring(L, "position");
        lua_newtable(L);
        lua_pushnumber(L, at.x);
        lua_rawseti(L, -2, 1);
        lua_pushnumber(L, at.y);
        lua_rawseti(L, -2, 2);
        lua_pushnumber(L, at.z);
        lua_rawseti(L, -2, 3);
        lua_rawset(L, -3);
        lua_pushstring(L, "commandType");
        lua_pushnumber(L, c.moho_command);
        lua_rawset(L, -3);
        if (c.type == sim::CommandType::Move || c.type == sim::CommandType::Attack) {
            lua_pushstring(L, "x");
            lua_pushnumber(L, c.target_pos.x);
            lua_rawset(L, -3);
            lua_pushstring(L, "y");
            lua_pushnumber(L, c.target_pos.y);
            lua_rawset(L, -3);
            lua_pushstring(L, "z");
            lua_pushnumber(L, c.target_pos.z);
            lua_rawset(L, -3);
        }
        if (c.target_id) {
            lua_pushstring(L, "targetId");
            sim::push_entity_id(L, c.target_id);
            lua_rawset(L, -3);
        }
        lua_rawseti(L, -2, n++);
    }
    return 1;
}

int uu_HasUnloadCommandQueuedUp(lua_State* L) {
    const auto* r = record(L);
    const sim::WorldSnapshot* world = r ? ui_world(L) : nullptr;
    bool found = false;
    if (world)
        for (const auto& c : world->commands_of(*r))
            if (c.type == sim::CommandType::TransportUnload) found = true;
    lua_pushboolean(L, found ? 1 : 0);
    return 1;
}

int uu_GetFocus(lua_State* L) {
    const auto* r = record(L);
    push_user_unit_or_nil(L, r ? r->focus_id : sim::EntityId());
    return 1;
}

int uu_GetGuardedEntity(lua_State* L) {
    const auto* r = record(L);
    const sim::WorldSnapshot* world = r ? ui_world(L) : nullptr;
    sim::EntityId guarded{};
    if (world) {
        // Fighting for its guard, it still guards (as Unit::guard_order)
        for (const sim::CommandRecord& c : world->commands_of(*r)) {
            if (c.from_guard) continue;
            if (c.type == sim::CommandType::Guard) guarded = c.target_id;
            break;
        }
    }
    push_user_unit_or_nil(L, guarded);
    return 1;
}

int uu_GetCreator(lua_State* L) {
    const auto* r = record(L);
    push_user_unit_or_nil(L, r ? r->creator_id : sim::EntityId());
    return 1;
}

// --- Selection sets: the UI's own bookkeeping ------------------------------

int uu_AddSelectionSet(lua_State* L) {
    const sim::EntityId id = user_unit_id(L);
    if (!id || lua_type(L, 2) != LUA_TSTRING) {
        return 0;
    }
    push_selection_sets(L, id, true);
    lua_pushvalue(L, 2);
    lua_pushboolean(L, 1);
    lua_rawset(L, -3);
    lua_pop(L, 1);
    return 0;
}

int uu_RemoveSelectionSet(lua_State* L) {
    const sim::EntityId id = user_unit_id(L);
    if (!id || lua_type(L, 2) != LUA_TSTRING) {
        return 0;
    }
    push_selection_sets(L, id, false);
    if (lua_istable(L, -1)) {
        lua_pushvalue(L, 2);
        lua_pushnil(L);
        lua_rawset(L, -3);
    }
    lua_pop(L, 1);
    return 0;
}

int uu_HasSelectionSet(lua_State* L) {
    const sim::EntityId id = user_unit_id(L);
    bool has = false;
    if (id && lua_type(L, 2) == LUA_TSTRING) {
        push_selection_sets(L, id, false);
        if (lua_istable(L, -1)) {
            lua_pushvalue(L, 2);
            lua_rawget(L, -2);
            has = lua_toboolean(L, -1) != 0;
            lua_pop(L, 1);
        }
        lua_pop(L, 1);
    }
    lua_pushboolean(L, has ? 1 : 0);
    return 1;
}

int uu_GetSelectionSets(lua_State* L) {
    const sim::EntityId id = user_unit_id(L);
    lua_newtable(L);
    if (!id) {
        return 1;
    }
    const int out = lua_gettop(L);
    push_selection_sets(L, id, false);
    if (lua_istable(L, -1)) {
        int n = 1;
        lua_pushnil(L);
        while (lua_next(L, -2) != 0) {
            lua_pop(L, 1); // the value
            if (lua_type(L, -1) == LUA_TSTRING) {
                lua_pushvalue(L, -1);
                lua_rawseti(L, out, n++);
            }
        }
    }
    lua_pop(L, 1);
    return 1;
}

// --- Read from the live unit (read-only): not in the snapshot --------------

int uu_GetStat(lua_State* L) {
    auto* u = check_unit(L);
    f64 value = lua_isnumber(L, 3) ? lua_tonumber(L, 3) : 0;
    if (u && lua_type(L, 2) == LUA_TSTRING) value = u->get_stat(lua_tostring(L, 2), value);
    lua_newtable(L);
    lua_pushstring(L, "Value");
    lua_pushnumber(L, value);
    lua_rawset(L, -3);
    return 1;
}

int uu_CanAttackTarget(lua_State* L) {
    const auto* u = check_unit(L);
    const auto* target = check_entity(L, 2);
    const bool can = u && target && !target->destroyed() && target->is_unit() &&
                     sim::can_attack_target(*u, static_cast<const sim::Unit&>(*target),
                                            lua_toboolean(L, 3) != 0);
    lua_pushboolean(L, can ? 1 : 0);
    return 1;
}

} // namespace

void set_ui_world_source(lua_State* L, sim::WorldHistory* history) {
    lua_pushstring(L, kUiWorldSourceKey);
    lua_pushlightuserdata(L, history);
    lua_rawset(L, LUA_REGISTRYINDEX);
}

const sim::WorldSnapshot* ui_world(lua_State* L) {
    auto* sim = get_sim(L);
    if (!sim) return nullptr;
    // The renderer's capture of this very tick, when there is one.
    lua_pushstring(L, kUiWorldSourceKey);
    lua_rawget(L, LUA_REGISTRYINDEX);
    auto* history = static_cast<sim::WorldHistory*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    // While a tick runs on the sim's thread (OE-134) the live sim isn't
    // the UI's to read: the last published capture is what is drawn
    if (sim->ticking_elsewhere())
        return history && history->ticks_captured() > 0 ? &history->cur() : nullptr;
    if (history && history->ticks_captured() > 0 && history->cur().tick == sim->tick_count()) {
        history->refresh_pending(*sim);
        return &history->cur();
    }
    UiWorld& world = ui_world_holder(L);
    const u32 generation = sim::SimState::sim_generation();
    if (!world.valid || world.generation != generation || world.tick != sim->tick_count()) {
        sim::capture_world(*sim, world.snapshot);
        world.generation = generation;
        world.tick = sim->tick_count();
        world.valid = true;
    } else if (world.snapshot.pending_serial != sim->command_scheduler().submitted()) {
        sim::capture_pending(*sim, world.snapshot);
    }
    return &world.snapshot;
}

bool session_holds(const sim::WorldSnapshot& world, const sim::EntityRecord& r, int focus) {
    if (focus < 0 || !r.is_unit) {
        return true;
    }
    if (world.find_blip(r.id) == &r) {
        return focus < 32 && ((r.held >> focus) & 1u) != 0;
    }
    return r.army == focus;
}

const sim::EntityRecord* user_unit_record(lua_State* L, int idx) {
    return record(L, idx);
}

const sim::EntityRecord* user_blip_record(lua_State* L, int idx) {
    const sim::EntityId id = user_unit_id(L, idx);
    const sim::WorldSnapshot* world = id ? ui_world(L) : nullptr;
    return world ? world->find_blip(id) : nullptr;
}

int game_object_error(lua_State* L, int idx) {
    if (lua_istable(L, idx)) {
        lua_pushstring(L, "_c_entity_id");
        lua_rawget(L, idx);
        const bool unit = !lua_isnil(L, -1);
        lua_pushstring(L, "_c_object");
        lua_rawget(L, idx);
        const bool object = lua_isuserdata(L, -1) != 0;
        const bool live = unit ? record(L, idx) != nullptr : lua_touserdata(L, -1) != nullptr;
        lua_pop(L, 2);
        if ((unit || object) && !live) {
            return luaL_error(L, "Game object has been destroyed");
        }
        if (unit || object) {
            return luaL_error(L, "Incorrect type of game object.  (Did you call with '.' instead "
                                 "of ':'?)");
        }
    }
    return luaL_error(L, "Expected a game object. (Did you call with '.' instead of ':'?)");
}

int ui_GetBlueprint(lua_State* L) {
    if (lua_gettop(L) != 1) {
        return arg_count_error(L, "blueprint = GetBlueprint()", 1, lua_gettop(L));
    }
    if (!record(L)) {
        return game_object_error(L, 1);
    }
    return uu_GetBlueprint(L);
}

int ui_is_destroyed(lua_State* L) {
    bool destroyed = true;
    if (lua_istable(L, 1)) {
        lua_pushstring(L, "_c_entity_id");
        lua_rawget(L, 1);
        const bool unit = !lua_isnil(L, -1);
        lua_pop(L, 1);
        if (unit) {
            destroyed = record(L) == nullptr;
        } else {
            lua_pushstring(L, "_c_object");
            lua_rawget(L, 1);
            destroyed = lua_touserdata(L, -1) == nullptr;
            lua_pop(L, 1);
        }
    }
    lua_pushboolean(L, destroyed ? 1 : 0);
    return 1;
}

// Moho's UserUnit methods (all of them; UserEntity adds none).
// clang-format off
const MethodEntry user_unit_methods[] = {
    {"AddSelectionSet",          uu_AddSelectionSet},
    {"CanAttackTarget",          uu_CanAttackTarget},
    {"GetArmy",                  uu_GetArmy},
    {"GetBlueprint",             uu_GetBlueprint},
    {"GetBuildRate",             uu_GetBuildRate},
    {"GetCommandQueue",          uu_GetCommandQueue},
    {"GetCreator",               uu_GetCreator},
    {"GetCustomName",            uu_GetCustomName},
    {"GetEconData",              uu_GetEconData},
    {"GetEntityId",              uu_GetEntityId},
    {"GetFocus",                 uu_GetFocus},
    {"GetFootPrintSize",         uu_GetFootPrintSize},
    {"GetFractionComplete",      uu_GetFractionComplete},
    {"GetFuelRatio",             uu_GetFuelRatio},
    {"GetGuardedEntity",         uu_GetGuardedEntity},
    {"GetHealth",                uu_GetHealth},
    {"GetMaxHealth",             uu_GetMaxHealth},
    {"GetMissileInfo",           uu_GetMissileInfo},
    {"GetPosition",              uu_GetPosition},
    {"GetSelectionSets",         uu_GetSelectionSets},
    {"GetShieldRatio",           uu_GetShieldRatio},
    {"GetStat",                  uu_GetStat},
    {"GetUnitId",                uu_GetUnitId},
    {"GetWorkProgress",          uu_GetWorkProgress},
    {"HasSelectionSet",          uu_HasSelectionSet},
    {"HasUnloadCommandQueuedUp", uu_HasUnloadCommandQueuedUp},
    {"IsAutoMode",               uu_IsAutoMode},
    {"IsAutoSurfaceMode",        uu_IsAutoSurfaceMode},
    {"IsDead",                   uu_IsDead},
    {"IsIdle",                   uu_IsIdle},
    {"IsInCategory",             uu_IsInCategory},
    {"IsOverchargePaused",       uu_IsOverchargePaused},
    {"IsRepeatQueue",            uu_IsRepeatQueue},
    {"IsStunned",                uu_IsStunned},
    {"ProcessInfo",              uu_ProcessInfo},
    {"RemoveSelectionSet",       uu_RemoveSelectionSet},
    {"SetCustomName",            uu_SetCustomName},
    {nullptr, nullptr},
};
// clang-format on

} // namespace osc::lua
