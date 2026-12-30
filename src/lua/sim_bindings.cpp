#include "lua/sim_bindings.hpp"
#include "lua/arg_count.hpp"
#include "core/color.hpp"
#include "core/console_output.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/moho_bindings_internal.hpp"
#include "lua/unit_blueprint.hpp"
#include "lua/engine_bindings.hpp"
#include "core/dmath.hpp"
#include "sim/flight_math.hpp"
#include "sim/game_colors.hpp"
#include "sim/blueprint_categories.hpp"
#include "sim/category_expr.hpp"
#include "lua/category_utils.hpp"
#include "lua/game_mods.hpp"
#include "sim/lua_bytes.hpp"
#include "sim/lua_keys.hpp"
#include "sim/lua_sim.hpp"
#include "lua/lua_state.hpp"
#include "lua/sim_sync.hpp"
#include "core/game_state.hpp"
#include "map/terrain.hpp"
#include "sim/army_brain.hpp"
#include "sim/bone_cache.hpp"
#include "sim/bone_data.hpp"
#include "sim/collision.hpp"
#include "sim/decal.hpp"
#include "sim/entity.hpp"
#include "sim/economy_event.hpp"
#include "sim/ieffect.hpp"
#include "sim/manipulator.hpp"
#include "sim/occupancy.hpp"
#include "sim/pose.hpp"
#include "sim/sim_state.hpp"
#include "sim/terrain_types.hpp"
#include "sim/script_class.hpp"
#include "sim/projectile.hpp"
#include "sim/prop.hpp"
#include "sim/prop_script.hpp"
#include "core/test_status.hpp"
#include "sim/shield.hpp"
#include "sim/unit.hpp"
#include "sim/unit_command.hpp"
#include "sim/weapon.hpp"
#include "blueprints/blueprint_store.hpp"
#include "blueprints/footprint.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <spdlog/spdlog.h>

extern "C" {
#include <lhost.h>
#include <lua.h>
#include <lauxlib.h>
}

namespace osc::lua {

// Defined in lua/bindings/sim/unit.cpp for CreateUnitHPR weapon-creation fast path.
bool is_stock_get_weapon_count(lua_CFunction fn);
bool is_stock_get_weapon(lua_CFunction fn);
bool push_unit_weapon_fast(lua_State* L, sim::Unit* unit, int unit_tbl, i32 idx);

using sim::get_sim;

/// A Lua number as LuaPlus's GetInteger has it: truncated, and out of an
/// int's range the x87's integer indefinite.
static int lua_integer(lua_State* L, int arg) {
    const lua_Number v = lua_tonumber(L, arg);
    if (!(v > static_cast<lua_Number>(std::numeric_limits<int>::min()) - 1 &&
          v < static_cast<lua_Number>(std::numeric_limits<int>::max()) + 1)) {
        return std::numeric_limits<int>::min();
    }
    return static_cast<int>(v);
}

static i32 named_army(lua_State* L, int arg, sim::SimState* sim) {
    const char* name = lua_tostring(L, arg);
    if (auto* brain = sim->get_army_by_name(name)) {
        return brain->index();
    }
    return luaL_error(L, "Unknown army: %s", name);
}

/// Moho's ARMY_FromLuaState: the 0-based index of the army a 1-based number
/// or a name names, and an error for anything else.
static i32 resolve_army(lua_State* L, int arg, sim::SimState* sim) {
    if (!sim) {
        return -1;
    }
    if (lua_type(L, arg) == LUA_TNUMBER) {
        const int requested = lua_integer(L, arg);
        if (requested >= 1 && requested <= static_cast<int>(sim->army_count())) {
            return requested - 1;
        }
        if (requested >= 1) {
            return luaL_error(L, "Invalid army %d", requested - 1);
        }
        return luaL_error(L, "Invalid army %d. (Use a 1-based index)", requested);
    }
    if (lua_type(L, arg) == LUA_TSTRING) {
        return named_army(L, arg, sim);
    }
    return luaL_error(L, "Unexpected type for army object");
}

/// Moho's ARMY_IndexFromLuaState, the decals' and splats'.
static i32 army_index(lua_State* L, int arg, sim::SimState* sim) {
    if (!sim) {
        return -1;
    }
    if (lua_type(L, arg) == LUA_TNUMBER) {
        const int requested = lua_integer(L, arg);
        if (requested > 0) {
            return requested - 1;
        }
        if (requested == 0) {
            return luaL_error(L, "Invalid army %d, (Use a 1-based index)", 0);
        }
        return -1;
    }
    if (lua_type(L, arg) == LUA_TSTRING) {
        return named_army(L, arg, sim);
    }
    return -1;
}

/// CreateUnit's and CreateUnit2's army: a 1-based number, as Moho's reads it.
static i32 unit_army(lua_State* L, int arg, sim::SimState* sim) {
    if (lua_type(L, arg) != LUA_TNUMBER) {
        return arg_type_error(L, arg, "integer");
    }
    const int count = static_cast<int>(sim->army_count());
    const int requested = lua_integer(L, arg);
    if (requested < 1 || requested > count) {
        return luaL_error(L, "Invalid army index; must be >= 1 and < %d but got %d.", count,
                          requested);
    }
    return requested - 1;
}

// ====================================================================
// Entity creation
// ====================================================================

static sim::Entity* extract_entity(lua_State* L, int idx);

/// A handle that names its entity by id (_c_entity_id: blips, the UI's unit
/// objects), resolved through the registry, so a handle kept past its entity
/// finds nothing rather than freed memory. nullptr without one.
static sim::Entity* entity_by_handle_id(lua_State* L, int idx) {
    auto* sim = get_sim(L);
    if (!sim) return nullptr;
    sim::rawget_key(L, idx, sim::LuaKey::CEntityId);
    const sim::EntityId id = sim::to_entity_key(L, -1);
    lua_pop(L, 1);
    return id ? sim->entity_registry().find(id) : nullptr;
}

/// _c_CreateEntity(self, spec) — creates a C++ Entity and stores it.
static int l_c_CreateEntity(lua_State* L) {
    auto* sim = get_sim(L);
    if (!sim) return luaL_error(L, "_c_CreateEntity: no SimState");

    auto entity = std::make_unique<sim::Entity>();
    // Its army is its spec's Owner's or Army, as Moho's cfunc__c_CreateEntityL reads them: a
    // Flare or DepthCharge lures only the other side's missiles and torpedoes.
    if (lua_istable(L, 2)) {
        lua_pushhostkey(L, LUA_HOSTKEY_OWNER, "Owner");
        lua_gettable(L, 2);
        lua_pushhostkey(L, LUA_HOSTKEY_ARMY, "Army");
        lua_gettable(L, 2);
        const int owner = lua_gettop(L) - 1;
        const int army = lua_gettop(L);
        if (lua_type(L, owner) == LUA_TNUMBER) {
            const auto index = static_cast<i32>(lua_tonumber(L, owner));
            if (index >= 0 && index < 255) {
                entity->set_army(index);
            }
        } else if (!lua_isnil(L, owner)) {
            if (const auto* o = extract_entity(L, owner)) {
                entity->set_army(o->army());
            }
        } else if (!lua_isnil(L, army)) {
            const auto index = static_cast<i32>(lua_tonumber(L, army)) - 1;
            if (index < 0) {
                return luaL_error(L, "Army < 0 passed in");
            }
            entity->set_army(index);
        }
        lua_pop(L, 2);
    }
    sim::EntityId id = sim->entity_registry().register_entity(std::move(entity));
    auto* ent = sim->entity_registry().find(id);

    // Store C++ pointer in the Lua table (self at index 1)
    sim::push_key(L, sim::LuaKey::CObject);
    lua_pushlightuserdata(L, ent);
    lua_rawset(L, 1);

    lua_pushhostkey(L, LUA_HOSTKEY_ENTITY_ID_FIELD, "_entity_id");
    sim::push_entity_key(L, id);
    lua_rawset(L, 1);

    // Store Lua table ref for reverse lookup
    lua_pushvalue(L, 1);
    int ref = lua_ref_fast(L);
    ent->set_lua_table_ref(ref);

    return 0;
}

// ====================================================================
// Blueprint script classes. Moho makes each unit an instance of its
// blueprint's ScriptClass from ScriptModule; both default from the .bp
// file: /units/UEB1101/UEB1101_unit.bp -> /units/UEB1101/UEB1101_script.lua,
// class "TypeClass". The generic Unit class is the fallback when a
// blueprint has no script or it fails to load.
// ====================================================================

/// Push the generic Unit class (or moho.unit_methods, or nil).
static void push_generic_unit_class(lua_State* L) {
    lua_pushstring(L, "__unit_class");
    lua_rawget(L, LUA_GLOBALSINDEX);
    if (lua_istable(L, -1)) return;
    lua_pop(L, 1);
    lua_pushstring(L, "moho");
    lua_rawget(L, LUA_GLOBALSINDEX);
    if (lua_istable(L, -1)) {
        lua_pushstring(L, "unit_methods");
        lua_rawget(L, -2);
        lua_remove(L, -2);
    }
}

/// Post-beat-1 transient cache mapping unit blueprint id -> Lua registry ref of
/// its resolved class table (mirrors projectile_script.cpp; persistent refs live
/// in LUA_REGISTRYINDEX["__osc_unit_mt_refs"] so save/load never leaks slots).
struct UnitClassRefCache {
    u64 sim_gen = 0;
    const lua_State* main_lua = nullptr;
    u64 frozen_write_epoch = 0;
    u32 last_beat = 0;
    std::unordered_map<std::string, int> refs;

    void sync(lua_State* L, const sim::SimState* sim) {
        const u64 gen = sim::SimState::sim_generation();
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

static UnitClassRefCache& unit_class_ref_cache() {
    static thread_local UnitClassRefCache cache;
    return cache;
}

static void push_unit_layer_hostkey(lua_State* L, const sim::Unit& unit) {
    switch (unit.layer_enum()) {
    case sim::UnitLayer::Land: lua_pushhostkey(L, LUA_HOSTKEY_LAYER_LAND, "Land"); return;
    case sim::UnitLayer::Air: lua_pushhostkey(L, LUA_HOSTKEY_LAYER_AIR, "Air"); return;
    case sim::UnitLayer::Water: lua_pushhostkey(L, LUA_HOSTKEY_LAYER_WATER, "Water"); return;
    case sim::UnitLayer::Seabed: lua_pushhostkey(L, LUA_HOSTKEY_LAYER_SEABED, "Seabed"); return;
    case sim::UnitLayer::Sub: lua_pushhostkey(L, LUA_HOSTKEY_LAYER_SUB, "Sub"); return;
    case sim::UnitLayer::Orbit: lua_pushhostkey(L, LUA_HOSTKEY_LAYER_ORBIT, "Orbit"); return;
    default: {
        const std::string& layer = unit.layer();
        lua_pushlstring(L, layer.data(), layer.size());
        return;
    }
    }
}

/// Push the Lua class for units of bp_id: its script class, else the
/// generic Unit. Resolved once per blueprint (scripts load on first use).
static void push_unit_class(lua_State* L, const sim::SimState* sim, const std::string& bp_id) {
    if (sim && sim->beat_count() >= 1) {
        auto& cache = unit_class_ref_cache();
        cache.sync(L, sim);
        if (const auto it = cache.refs.find(bp_id); it != cache.refs.end()) {
            if (lua_push_reg_table_fast(L, it->second)) {
                return;
            }
            cache.refs.erase(it);
        }
        constexpr const char* kRefMapKey = "__osc_unit_mt_refs";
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
        if (class_ref != LUA_NOREF && lua_push_reg_table_fast(L, class_ref)) {
            lua_remove(L, ref_map);
            cache.refs.emplace(bp_id, class_ref);
            return;
        }
        sim::push_blueprint_script_class(L, bp_id, "_unit.bp", "__osc_unit_script_classes", "Unit");
        if (!lua_istable(L, -1)) {
            lua_pop(L, 1);
            push_generic_unit_class(L);
        }
        if (lua_istable(L, -1)) {
            lua_pushvalue(L, -1);
            class_ref = lua_ref_fast(L);
            lua_pushlstring(L, bp_id.data(), bp_id.size());
            lua_pushnumber(L, static_cast<lua_Number>(class_ref));
            lua_rawset(L, ref_map);
            lua_remove(L, ref_map);
            cache.refs.emplace(bp_id, class_ref);
            return;
        }
        lua_settop(L, top);
    }
    sim::push_blueprint_script_class(L, bp_id, "_unit.bp", "__osc_unit_script_classes", "Unit");
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        push_generic_unit_class(L);
    }
}

/// Whether a unit counts against its army's unit cap as it is made (Moho's
/// Sim::CreateUnit gate), and whether the brain hears it when it doesn't
/// fit: scripts' and builders' units tell, a transfer's is silent, and an
/// army's initial units and upgrades aren't capped.
enum class CapGate { None, Silent, Tell };

/// Moho's Unit made from a position alone (faf-re unit/core/UnitGuard.inl): a mobile unit whose
/// blueprint sets Display.SpawnRandomRotation faces a draw in [-pi/6, pi/6) about Y.
static void spawn_random_rotation(lua_State* L, sim::SimState& sim, sim::EntityId id) {
    auto* e = sim.entity_registry().find(id);
    auto* store = sim.blueprint_store();
    if (!e || !e->is_unit() || !store || !static_cast<sim::Unit*>(e)->is_mobile()) {
        return;
    }
    const auto* entry = store->find(e->blueprint_id());
    if (!entry || !read_unit_spawn_meta(L, sim, *store, *entry).spawn_random_rotation) {
        return;
    }
    const f32 half = sim.random().range(-0.52359879f, 0.52359879f) * 0.5f;
    const f32 s = osc::dmath::sin(half);
    e->set_orientation({0.0f * s, s, 0.0f * s, osc::dmath::cos(half)});
    e->place_now();
}

/// Moho's Unit, made: its army's unit stats (faf-re unit/core/Unit.cpp:13160-13195)
static void count_made(sim::SimState& sim, sim::EntityId id) {
    auto* e = sim.entity_registry().find(id);
    auto* brain = e ? sim.get_army(e->army()) : nullptr;
    if (brain && e->is_unit()) {
        brain->record_unit_made(*static_cast<sim::Unit*>(e));
    }
}

/// Moho's Unit ctor: OnStartBeingBuilt(creator, its own layer) after OnCreate,
/// before the builder's OnStartBuild.
static void tell_start_being_built(lua_State* L, sim::SimState& sim, sim::EntityId id, int tbl) {
    const auto* made = sim.entity_registry().find(id);
    if (!made || !made->is_unit()) {
        return;
    }
    const auto& unit = *static_cast<const sim::Unit*>(made);
    lua_pushhostkey(L, LUA_HOSTKEY_ONSTARTBEINGBUILT, "OnStartBeingBuilt");
    lua_gettable(L, tbl);
    if (!lua_isfunction(L, -1)) {
        lua_pop(L, 1);
        return;
    }
    lua_pushvalue(L, tbl);
    const auto* creator = sim.entity_registry().find(unit.creator_id());
    if (creator && creator->lua_table_ref() >= 0) {
        if (!lua_push_reg_table_fast(L, creator->lua_table_ref())) {
            lua_rawgeti(L, LUA_REGISTRYINDEX, creator->lua_table_ref());
        }
    } else {
        lua_pushnil(L);
    }
    push_unit_layer_hostkey(L, unit);
    if (lua_pcall(L, 3, 0, 0) != 0) {
        spdlog::warn("Building OnStartBeingBuilt error: {}", lua_tostring(L, -1));
        lua_pop(L, 1);
    }
}

/// Moho's Unit, as it is made: SetCurrentLayer(its starting layer) after OnPreCreate tells the
/// script OnLayerChange(layer, 'None').
static void tell_starting_layer(lua_State* L, sim::SimState& sim, sim::EntityId id) {
    auto* made = sim.entity_registry().find(id);
    if (made && made->is_unit() && static_cast<sim::Unit*>(made)->layer() != "None") {
        static_cast<sim::Unit*>(made)->call_on_layer_change(L, "None");
    }
}

/// Moho's Unit ctor: UpdateTerrainType after OnPreCreate, so its script hears
/// the type it is made on.
static void tell_terrain_type(lua_State* L, sim::SimState& sim, sim::EntityId id) {
    auto* made = sim.entity_registry().find(id);
    if (made && made->is_unit()) {
        static_cast<sim::Unit*>(made)->update_terrain_type(sim.terrain(), made->position(), L);
    }
}

/// Moho's Unit, as it is made: SetAutoMode(AI.InitialAutoMode) just before
/// OnPreCreate, which tells the script OnAutoModeOn or OnAutoModeOff either
/// way (Unit::SetAutoMode always does). `tbl` is the unit's table.
static void tell_initial_auto_mode(lua_State* L, sim::SimState& sim, sim::EntityId id, int tbl) {
    const auto* e = sim.entity_registry().find(id);
    if (!e || !e->is_unit()) return;
    const bool on = static_cast<const sim::Unit*>(e)->auto_mode();
    const char* hook = on ? "OnAutoModeOn" : "OnAutoModeOff";
    lua_pushstring(L, hook);
    lua_gettable(L, tbl);
    if (lua_isfunction(L, -1)) {
        lua_pushvalue(L, tbl);
        if (lua_pcall(L, 1, 0, 0) != 0) {
            spdlog::warn("Unit {} error: {}", hook, lua_tostring(L, -1));
            lua_pop(L, 1);
        }
    } else {
        lua_pop(L, 1);
    }
}

// ====================================================================
// Shared unit creation core — creates C++ Unit + Lua table.
// Returns entity ID (0 on failure). Leaves Lua table on top of stack.
// If being_built: fraction_complete=0, health=1, is_being_built=true.
// Does NOT call any Lua callbacks — callers handle those (but the brain's
// OnUnitCapLimitReached, under CapGate::Tell). A unit over its army's cap
// is not made: 0, with *at_cap set.
// ====================================================================
static sim::EntityId create_unit_core(lua_State* L, const char* bp_id, int army, f32 x, f32 y,
                                      f32 z, bool being_built, CapGate gate = CapGate::None,
                                      bool* at_cap = nullptr) {
    if (at_cap) *at_cap = false;
    auto* sim = get_sim(L);
    if (!sim) {
        return sim::EntityId();
    }

    auto* store = sim->blueprint_store();
    // A blueprint the store doesn't know makes no unit (the reads below
    // all assume one).
    auto* entry = store ? store->find(bp_id) : nullptr;
    if (store && !entry) {
        spdlog::warn("CreateUnit: unknown unit blueprint '{}'", bp_id);
        return sim::EntityId();
    }
    const std::optional<UnitSpawnMeta> spawn_meta =
        entry ? std::optional<UnitSpawnMeta>(read_unit_spawn_meta(L, *sim, *store, *entry))
              : std::nullopt;
    const f32 cap_cost = spawn_meta ? spawn_meta->cap_cost : 1.0f;
    if (gate != CapGate::None && !sim->unit_cap_allows(army, cap_cost, gate == CapGate::Tell)) {
        if (at_cap) *at_cap = true;
        return sim::EntityId();
    }

    // Its id as the store keeps it -- lowercase, as Moho's blueprint names
    // are (retail scripts write 'UEB1103'): the script class and every
    // __blueprints lookup key on it.
    std::string lower_id = entry ? entry->id : std::string(bp_id);
    if (!entry)
        std::transform(lower_id.begin(), lower_id.end(), lower_id.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    bp_id = lower_id.c_str();

    auto unit = std::make_unique<sim::Unit>();
    unit->set_blueprint_id(bp_id);
    unit->set_unit_id(bp_id);
    unit->set_army(army);
    unit->set_position({x, y, z});
    unit->set_motion_target({x, y, z});
    unit->set_cap_cost(cap_cost);
    if (spawn_meta) unit->set_auto_mode(spawn_meta->initial_auto_mode);

    if (being_built) {
        unit->set_fraction_complete(0.0f);
        unit->set_is_being_built(true);
    } else {
        unit->set_fraction_complete(1.0f);
    }

    // Its blueprint's rules (an unknown blueprint returned above)
    if (entry) read_unit_blueprint(L, *sim, *store, *entry, *unit, being_built, x, z);

    // Wire bone data from BoneCache + init animated bone matrices
    auto* bc = sim->bone_cache();
    if (bc) {
        unit->set_bone_data(bc->get(bp_id, L));
        unit->init_animated_bones();
    }

    unit->set_creation_tick(sim->tick_count());
    sim::EntityId id = sim->entity_registry().register_entity(std::move(unit));
    auto* unit_ptr = static_cast<sim::Unit*>(sim->entity_registry().find(id));
    unit_ptr->navigator().set_sim_state(sim, unit_ptr);

    // An immobile unit claims its ground as it is made, finished or not
    // (Moho's ExecuteOccupyGround): its Physics.OccupyRects (a quantum
    // gateway's sides: centre offset and half size, x then z), else its
    // footprint. Ferry beacons and in-place upgrades stand on ground
    // another unit holds.
    if (!unit_ptr->is_mobile() && !unit_ptr->has_category("FERRYBEACON") &&
        !unit_ptr->has_category("UPGRADE")) {
        sim::GroundOccupant ground;
        ground.caps = unit_ptr->footprint().caps;
        const sim::Vector3 at = unit_ptr->position();
        const auto edge = [](f32 v) { return static_cast<i32>(std::floor(v + 0.5f)); };
        if (spawn_meta) {
            for (const auto& r : spawn_meta->occupy_rects) {
                ground.rects.push_back({edge(at.x + r.cx - r.hx), edge(at.z + r.cz - r.hz),
                                        edge(at.x + r.cx + r.hx), edge(at.z + r.cz + r.hz)});
            }
        }
        if (ground.rects.empty())
            ground.rects.push_back(sim::footprint_rect(unit_ptr->footprint(), at.x, at.z));
        sim->occupy_ground(id, std::move(ground));
    }
    if (unit_ptr->reserves_skirt()) {
        sim->reserve_ground(unit_ptr->skirt_cells(), true);
    }

    // Set weapon owner back-pointers now that entity ID is assigned
    for (i32 wi = 0; wi < unit_ptr->weapon_count(); ++wi) {
        auto* w = unit_ptr->get_weapon(wi);
        if (w) w->owner_entity_id = id;
    }

    // The Lua object: made by the blueprint's script class (else the generic
    // Unit), as Moho makes it, so a class's __init runs -- FAF's ACUs and
    // SCUs name their gun there. (Props and projectiles skip the call: their
    // classes' __init and __post_init are empty in retail and FAF alike.)
    push_unit_class(L, sim, lower_id);
    sim::push_new_script_object(L, "Unit");

    // _c_object
    sim::push_key(L, sim::LuaKey::CObject);
    lua_pushlightuserdata(L, unit_ptr);
    lua_rawset(L, -3);

    // Store sim generation for stale-handle detection across reloads
    sim::push_key(L, sim::LuaKey::CSimGen);
    lua_pushnumber(L, static_cast<f64>(sim::SimState::sim_generation()));
    lua_rawset(L, -3);

    // Standard fields
    lua_pushhostkey(L, LUA_HOSTKEY_ENTITYID, "EntityId");
    sim::push_entity_id(L, id);
    lua_rawset(L, -3);
    sim::push_key(L, sim::LuaKey::CEntityId);
    sim::push_entity_key(L, id);
    lua_rawset(L, -3);
    lua_pushhostkey(L, LUA_HOSTKEY_ARMY, "Army");
    lua_pushnumber(L, army + 1);
    lua_rawset(L, -3);

    // Veterancy fields
    lua_pushhostkey(L, LUA_HOSTKEY_VETINSTIGATORS, "VetInstigators");
    lua_newtable(L);
    lua_rawset(L, -3);
    lua_pushhostkey(L, LUA_HOSTKEY_VETDAMAGE, "VetDamage");
    lua_newtable(L);
    lua_rawset(L, -3);
    lua_pushhostkey(L, LUA_HOSTKEY_VETDAMAGETAKEN, "VetDamageTaken");
    lua_pushnumber(L, 0);
    lua_rawset(L, -3);

    // Layer
    lua_pushhostkey(L, LUA_HOSTKEY_LAYER, "Layer");
    push_unit_layer_hostkey(L, *unit_ptr);
    lua_rawset(L, -3);

    // UnitId field (FA reads self.UnitId)
    lua_pushhostkey(L, LUA_HOSTKEY_UNITID, "UnitId");
    lua_pushlstring(L, lower_id.data(), lower_id.size());
    lua_rawset(L, -3);

    // Store Lua table ref
    lua_pushvalue(L, -1);
    int ref = lua_ref_fast(L);
    unit_ptr->set_lua_table_ref(ref);

    // Air units: start at flight altitude
    if (unit_ptr->is_air_unit()) {
        unit_ptr->set_current_altitude(unit_ptr->elevation_target());
        // At its height over its air floor (the water's surface at sea)
        auto p = unit_ptr->position();
        p.y = unit_ptr->air_floor(sim ? sim->terrain() : nullptr, p.x, p.z) +
              unit_ptr->elevation_target();
        unit_ptr->set_position(p);
        // Initialize heading and orientation
        unit_ptr->set_heading(0);
        unit_ptr->set_orientation(sim::euler_to_quat(0, 0, 0));
        unit_ptr->set_air_facing({0.0f, 0.0f, 1.0f});
        unit_ptr->place_now();
    }

    spdlog::debug("Created unit {} (entity #{}) at ({}, {}, {})",
                  bp_id, id, x, y, z);
    return id; // Lua table left on stack
}

/// Moho creates a unit's weapon objects between OnPreCreate and OnCreate:
/// each is an instance of unit:GetWeaponClass(label) (see unit:GetWeapon),
/// and its OnCreate sets up turret aim controllers, target priorities and
/// initial silo ammo, and enters IdleState. Unit scripts then find their
/// weapons by label in their own OnCreate.
static void create_unit_weapons(lua_State* L, int unit_tbl, const char* what) {
    lua_pushhostkey(L, LUA_HOSTKEY_GETWEAPONCOUNT, "GetWeaponCount");
    lua_gettable(L, unit_tbl);
    if (!lua_isfunction(L, -1)) { lua_pop(L, 1); return; }

    lua_pushhostkey(L, LUA_HOSTKEY_GETWEAPON, "GetWeapon");
    lua_gettable(L, unit_tbl);
    if (is_stock_get_weapon_count(lua_tocfunction(L, -2)) &&
        is_stock_get_weapon(lua_tocfunction(L, -1))) {
        lua_pop(L, 2);
        auto* unit = check_unit(L, unit_tbl);
        if (!unit) return;
        const i32 count = unit->weapon_count();
        for (i32 i = 0; i < count; ++i) {
            if (!push_unit_weapon_fast(L, unit, unit_tbl, i)) {
                continue;
            }
            const int weapon_tbl = lua_gettop(L);
            lua_pushhostkey(L, LUA_HOSTKEY_ONCREATE, "OnCreate");
            lua_gettable(L, weapon_tbl);
            if (lua_isfunction(L, -1)) {
                lua_pushvalue(L, weapon_tbl);
                if (lua_pcall(L, 1, 0, 0) != 0) {
                    spdlog::warn("{} weapon OnCreate error: {}", what, lua_tostring(L, -1));
                    lua_pop(L, 1);
                }
            } else {
                lua_pop(L, 1);
            }
            lua_settop(L, weapon_tbl - 1);
        }
        return;
    }
    lua_pop(L, 1); // pop GetWeapon; keep GetWeaponCount on top

    lua_pushvalue(L, unit_tbl);
    if (lua_pcall(L, 1, 1, 0) != 0) {
        spdlog::warn("{} GetWeaponCount error: {}", what, lua_tostring(L, -1));
        lua_pop(L, 1);
        return;
    }
    const int count = static_cast<int>(lua_tonumber(L, -1));
    lua_pop(L, 1);
    for (int i = 1; i <= count; ++i) {
        lua_pushhostkey(L, LUA_HOSTKEY_GETWEAPON, "GetWeapon");
        lua_gettable(L, unit_tbl);
        lua_pushvalue(L, unit_tbl);
        lua_pushnumber(L, i);
        if (lua_pcall(L, 2, 1, 0) != 0 || !lua_istable(L, -1)) {
            if (lua_isstring(L, -1))
                spdlog::warn("{} GetWeapon({}) error: {}", what, i, lua_tostring(L, -1));
            lua_pop(L, 1);
            continue;
        }
        const int weapon_tbl = lua_gettop(L);
        lua_pushhostkey(L, LUA_HOSTKEY_ONCREATE, "OnCreate");
        lua_gettable(L, weapon_tbl);
        if (lua_isfunction(L, -1)) {
            lua_pushvalue(L, weapon_tbl);
            if (lua_pcall(L, 1, 0, 0) != 0) {
                spdlog::warn("{} weapon OnCreate error: {}", what, lua_tostring(L, -1));
                lua_pop(L, 1);
            }
        } else {
            lua_pop(L, 1);
        }
        lua_settop(L, weapon_tbl - 1);
    }
}

// Moho's Unit constructor (faf-re Unit.cpp): a factory's initial rally
// (BuilderSetUpInitialRally) after its weapons, before OnCreate.
static void set_up_initial_rally(sim::SimState& sim, sim::EntityId id) {
    if (auto* unit = static_cast<sim::Unit*>(sim.entity_registry().find(id))) {
        unit->set_up_initial_rally(sim.lua_state(), &sim);
    }
}

/// CreateUnit(blueprintId, army, x, y, z, qx, qy, qz, qw, layer)
/// CreateUnit and CreateUnitHPR: a complete unit at (x, y, z) facing
/// `orientation`, its script told as retail's are (OnPreCreate, OnCreate,
/// OnStopBeingBuilt). Over the army's unit cap it is an error, "<what>(<bp>)
/// failed", as Moho's is.
static int create_complete_unit(lua_State* L, const sim::Quaternion& orientation,
                                i32 (*army_of)(lua_State*, int, sim::SimState*),
                                const char* what = "CreateUnit", CapGate gate = CapGate::Tell,
                                u8 layer = 0);

static constexpr std::pair<const char*, u8> kLayerBits[] = {
    {"Land", blueprints::occupancy::kLand}, {"Seabed", blueprints::occupancy::kSeabed},
    {"Sub", blueprints::occupancy::kSub},   {"Water", blueprints::occupancy::kWater},
    {"Air", blueprints::occupancy::kAir},   {"Orbit", blueprints::occupancy::kOrbit},
};

/// Moho's COORDS_StringToLayer: the layer's bit, 0 for a name it doesn't know.
static u8 layer_bit(const char* name) {
    for (const auto& [layer, bit] : kLayerBits) {
        if (std::strcmp(name, layer) == 0) {
            return bit;
        }
    }
    return 0;
}

// CreateUnit(bp, army, x, y, z, qx, qy, qz, qw[, layer])
static int l_CreateUnit(lua_State* L) {
    sim::Quaternion orientation;
    if (lua_isnumber(L, 6) && lua_isnumber(L, 7) && lua_isnumber(L, 8) && lua_isnumber(L, 9)) {
        const sim::Quaternion given{
            static_cast<f32>(lua_tonumber(L, 6)), static_cast<f32>(lua_tonumber(L, 7)),
            static_cast<f32>(lua_tonumber(L, 8)), static_cast<f32>(lua_tonumber(L, 9))};
        const auto bits = [](f32 v) { return std::bit_cast<u32>(v); };
        if ((bits(given.x) | bits(given.y) | bits(given.z) | bits(given.w)) == 0) {
            spdlog::warn("Passed in an invalid quaternion when creating unit {}",
                         luaL_checkstring(L, 1));
        } else {
            orientation = given;
        }
    }
    const u8 layer = lua_isstring(L, 10) ? layer_bit(lua_tostring(L, 10)) : 0;
    return create_complete_unit(L, orientation, unit_army, "CreateUnit", CapGate::Tell, layer);
}

/// Moho's SUnitConstructionParams with a layer asked for: the unit starts on
/// it where its footprint fits there (Entity::GetStartingLayer), at the
/// height it was given (mFixElevation).
static void settle_on_layer(sim::SimState& sim, sim::Unit& made, const sim::Vector3& pos,
                            u8 layer) {
    const auto* terrain = sim.terrain();
    if (!terrain) {
        return;
    }
    const auto& fp = made.footprint();
    const sim::OccupancyRect cell = sim::footprint_rect(fp, pos.x, pos.z);
    if ((sim::footprint_fits(fp, *terrain, sim.occupancy(), cell.x0, cell.z0) & layer) != 0) {
        for (const auto& [name, bit] : kLayerBits) {
            if (bit == layer) {
                made.set_layer(name);
            }
        }
    }
    made.set_position(pos);
    made.set_lifts_off(false);
    if (made.is_air_unit()) {
        made.set_current_altitude(pos.y - made.air_floor(terrain, pos.x, pos.z));
    }
}

/// A complete unit of `bp_id` for `army` (0-based) at `pos` facing
/// `orientation`, made as CreateUnit makes one: OnPreCreate, its weapons,
/// OnCreate, then OnStopBeingBuilt, its footprint and adjacency, and the
/// ArmyPool. When `place_of` is given the unit is made where that one
/// stands, before its scripts run (Moho's transfer passes the old unit's
/// transform and layer, elevation fixed): its layer, and an aircraft's
/// height and heading. Leaves its table on the stack and returns its id; 0,
/// with nothing pushed, when the blueprint makes none or `gate` finds the
/// army at its unit cap (*at_cap set).
static sim::EntityId spawn_complete_unit(lua_State* L, sim::SimState& sim, const char* bp_id,
                                         int army, const sim::Vector3& pos,
                                         const sim::Quaternion& orientation,
                                         const sim::Unit* place_of, CapGate gate,
                                         bool* at_cap = nullptr, u8 layer = 0) {
    sim::EntityId id =
        create_unit_core(L, bp_id, army, pos.x, pos.y, pos.z, /*being_built=*/false, gate, at_cap);
    if (!id) {
        return sim::EntityId();
    }
    if (auto* made = static_cast<sim::Unit*>(sim.entity_registry().find(id))) {
        made->set_orientation(orientation);
        if (made->can_fly()) {
            made->set_air_facing(sim::forward_of(orientation));
        }
        if (place_of) {
            // The unit it replaces: its place and layer, flying or landed (no
            // lift-off from where it was made)
            made->set_position(pos);
            made->set_layer(place_of->layer());
            made->set_lifts_off(false);
            made->set_heading(place_of->heading());
            made->set_current_altitude(place_of->current_altitude());
        } else if (layer != 0) {
            settle_on_layer(sim, *made, pos, layer);
        }
        made->place_now();
    }

    // Lua table is now on top of stack
    int tbl = lua_gettop(L);
    tell_initial_auto_mode(L, sim, id, tbl);

    // OnPreCreate
    lua_pushhostkey(L, LUA_HOSTKEY_ONPRECREATE, "OnPreCreate");
    lua_gettable(L, tbl);
    if (lua_isfunction(L, -1)) {
        lua_pushvalue(L, tbl);
        if (lua_pcall(L, 1, 0, 0) != 0) {
            spdlog::warn("Unit OnPreCreate error: {}", lua_tostring(L, -1));
            lua_pop(L, 1);
        }
    } else {
        lua_pop(L, 1);
    }
    tell_starting_layer(L, sim, id);
    tell_terrain_type(L, sim, id);

    create_unit_weapons(L, tbl, "Unit");
    set_up_initial_rally(sim, id);

    // OnCreate
    lua_pushhostkey(L, LUA_HOSTKEY_ONCREATE, "OnCreate");
    lua_gettable(L, tbl);
    if (lua_isfunction(L, -1)) {
        lua_pushvalue(L, tbl);
        if (lua_pcall(L, 1, 0, 0) != 0) {
            spdlog::warn("Unit OnCreate error: {}", lua_tostring(L, -1));
            lua_pop(L, 1);
        }
    } else {
        lua_pop(L, 1);
    }

    auto* unit_ptr = static_cast<sim::Unit*>(sim.entity_registry().find(id));
    if (unit_ptr && !unit_ptr->is_being_built()) {
        // A structure created complete (map-placed, scripted) blocks paths
        // like a freshly built one; released when it leaves the registry.
        sim.occupy_footprint(*unit_ptr);
        unit_ptr->fire_adjacency_callbacks(sim, L);
        unit_ptr = static_cast<sim::Unit*>(sim.entity_registry().find(id));
    }
    // OnStopBeingBuilt (only for pre-placed units), after its adjacency, as Moho's Unit ctor.
    if (unit_ptr && !unit_ptr->destroyed() && !unit_ptr->is_being_built()) {
        lua_pushhostkey(L, LUA_HOSTKEY_ONSTOPBEINGBUILT, "OnStopBeingBuilt");
        lua_gettable(L, tbl);
        if (lua_isfunction(L, -1)) {
            lua_pushvalue(L, tbl);
            lua_pushnil(L);
            push_unit_layer_hostkey(L, *unit_ptr);
            if (lua_pcall(L, 3, 0, 0) != 0) {
                spdlog::warn("Unit OnStopBeingBuilt error: {}", lua_tostring(L, -1));
                lua_pop(L, 1);
            }
        } else {
            lua_pop(L, 1);
        }
    }
    count_made(sim, id);

    // Auto-add fully-built units to their army's ArmyPool platoon.
    // In the original GPG engine, every completed unit is in ArmyPool by default;
    // AI managers (PlatoonFormManager, FactoryBuilderManager) pull from it.
    {
        auto* u = static_cast<sim::Unit*>(sim.entity_registry().find(id));
        if (u && !u->destroyed() && !u->is_being_built()) {
            auto* brain = sim.get_army(army);
            if (brain) {
                auto* pool = brain->find_platoon_by_name("ArmyPool");
                if (pool && !pool->has_unit(id)) {
                    pool->add_unit(id);
                }
            }
        }
    }

    return id; // its table on the stack
}

static int create_complete_unit(lua_State* L, const sim::Quaternion& orientation,
                                i32 (*army_of)(lua_State*, int, sim::SimState*), const char* what,
                                CapGate gate, u8 layer) {
    auto* sim = get_sim(L);
    if (!sim) return luaL_error(L, "CreateUnit: no SimState");

    const char* bp_id = luaL_checkstring(L, 1);
    const int army = army_of(L, 2, sim);

    sim::Vector3 pos{};
    if (lua_gettop(L) >= 5) {
        pos = {static_cast<f32>(lua_tonumber(L, 3)), static_cast<f32>(lua_tonumber(L, 4)),
               static_cast<f32>(lua_tonumber(L, 5))};
    }
    bool at_cap = false;
    if (!spawn_complete_unit(L, *sim, bp_id, army, pos, orientation, nullptr, gate, &at_cap,
                             layer)) {
        if (at_cap) return luaL_error(L, "%s(%s) failed", what, bp_id);
        lua_pushnil(L);
    }
    return 1; // its table (or nil)
}

/// Internal: create a unit in "being built" state.
/// Called from C++ build processing via Lua registry.
/// Args: (bp_id, army_1based, x, y, z[, capped[, builder_id]]); y nil: where
/// the structure stands at (x, z) -- on the ground, the water or the seabed,
/// as Moho places it. capped (default true): held to the army's unit cap, its
/// brain told when over it (an upgrade passes false: Moho makes those
/// uncapped). builder_id: its creator.
/// Returns: entity_id, lua_table (2 values); nil, nil -- or nil, "cap" when
/// the army is at its cap.
static int l_create_building_unit(lua_State* L) {
    const char* bp_id = luaL_checkstring(L, 1);
    int army = static_cast<int>(lua_tonumber(L, 2)) - 1;
    f32 x = static_cast<f32>(lua_tonumber(L, 3));
    f32 z = static_cast<f32>(lua_tonumber(L, 5));
    f32 y = static_cast<f32>(lua_tonumber(L, 4));
    const bool in_place = !lua_isnil(L, 4);
    if (!in_place) {
        auto* sim = get_sim(L);
        y = sim ? sim::structure_elevation(*sim, sim::structure_rules(L, *sim, bp_id), x, z) : 0.0f;
    }

    const bool capped = lua_gettop(L) < 6 || lua_isnil(L, 6) || lua_toboolean(L, 6) != 0;
    bool at_cap = false;
    sim::EntityId id = create_unit_core(L, bp_id, army, x, y, z, /*being_built=*/true,
                                        capped ? CapGate::Tell : CapGate::None, &at_cap);
    if (!id) {
        lua_pushnil(L);
        if (at_cap) lua_pushstring(L, "cap");
        else lua_pushnil(L);
        return 2;
    }

    // Lua table on top of stack
    int tbl = lua_gettop(L);
    if (auto* sim = get_sim(L)) {
        auto* built = sim->entity_registry().find(id);
        if (lua_isnumber(L, 8) && built) {
            // func_OrderBuildStructure's build orientation from its angle in degrees.
            const f32 half = static_cast<f32>(lua_tonumber(L, 8)) * 0.017453292f * -0.5f;
            const f32 s = osc::dmath::sin(half);
            built->set_orientation({s * 0.0f, s, s * 0.0f, osc::dmath::cos(half)});
            built->place_now();
        }
        if (lua_isnumber(L, 7) && built && built->is_unit()) {
            static_cast<sim::Unit*>(built)->set_creator_id(sim::to_entity_key(L, 7));
        }
        tell_initial_auto_mode(L, *sim, id, tbl);
    }

    // OnPreCreate
    lua_pushstring(L, "OnPreCreate");
    lua_gettable(L, tbl);
    if (lua_isfunction(L, -1)) {
        lua_pushvalue(L, tbl);
        if (lua_pcall(L, 1, 0, 0) != 0) {
            spdlog::warn("Building OnPreCreate error: {}", lua_tostring(L, -1));
            lua_pop(L, 1);
        }
    } else {
        lua_pop(L, 1);
    }
    if (auto* sim = get_sim(L)) {
        if (in_place) {
            spawn_random_rotation(L, *sim, id);
        }
        tell_starting_layer(L, *sim, id);
        tell_terrain_type(L, *sim, id);
    }

    create_unit_weapons(L, tbl, "Building");
    if (auto* sim = get_sim(L)) {
        set_up_initial_rally(*sim, id);
    }

    // OnCreate
    lua_pushstring(L, "OnCreate");
    lua_gettable(L, tbl);
    if (lua_isfunction(L, -1)) {
        lua_pushvalue(L, tbl);
        if (lua_pcall(L, 1, 0, 0) != 0) {
            spdlog::warn("Building OnCreate error: {}", lua_tostring(L, -1));
            lua_pop(L, 1);
        }
    } else {
        lua_pop(L, 1);
    }
    if (auto* sim = get_sim(L)) {
        count_made(*sim, id);
        tell_start_being_built(L, *sim, id, tbl);
    }

    // Do NOT call OnStopBeingBuilt — that happens when construction finishes

    // Return entity_id and the Lua table
    sim::push_entity_key(L, id);
    lua_pushvalue(L, tbl);
    // Remove the original table copy, leave the two return values
    lua_remove(L, tbl);
    return 2;
}

// Alternate forms
// CreateUnitHPR(bp, army, x, y, z, rx, ry, rz): the angles about the X, Y and
// Z axes, as a scenario's Orientation gives them (retail's
// ScenarioUtilities passes its three in order; map units store their
// heading second). FAF's annotation names them heading, pitch and roll.
static int l_CreateUnitHPR(lua_State* L) {
    const auto angle = [L](int idx) {
        return lua_isnumber(L, idx) ? static_cast<f32>(lua_tonumber(L, idx)) : 0.0f;
    };
    return create_complete_unit(L, sim::hpr_orientation(angle(7), angle(6), angle(8)), resolve_army,
                                "CreateUnitHPR");
}

static int l_CreateUnit2(lua_State* L) {
    // CreateUnit2(bp, army, layer, x, z, heading)
    auto* sim = get_sim(L);
    if (!sim) return luaL_error(L, "CreateUnit2: no SimState");

    // Copy string before clearing stack (bp_id points into Lua-managed memory)
    std::string bp_id_str(luaL_checkstring(L, 1));
    const int army = unit_army(L, 2, sim);
    // layer at 3 (ignored for now)
    f32 x = static_cast<f32>(lua_tonumber(L, 4));
    f32 z = static_cast<f32>(lua_tonumber(L, 5));
    const f32 half = static_cast<f32>(lua_tonumber(L, 6)) * 0.017453292f * 0.5f;
    const f32 s = osc::dmath::sin(half);

    // Rewrite stack for l_CreateUnit: bp, army, x, y, z and its turn about Y -- y where the unit
    // stands at (x, z), as for a structure built there
    const f32 y = sim::structure_elevation(*sim, sim::structure_rules(L, *sim, bp_id_str), x, z);
    lua_settop(L, 0);
    lua_pushstring(L, bp_id_str.c_str());
    lua_pushnumber(L, army + 1);
    lua_pushnumber(L, x);
    lua_pushnumber(L, y);
    lua_pushnumber(L, z);
    lua_pushnumber(L, s * 0.0f);
    lua_pushnumber(L, s);
    lua_pushnumber(L, s * 0.0f);
    lua_pushnumber(L, osc::dmath::cos(half));
    return l_CreateUnit(L);
}

static int l_CreateInitialArmyUnit(lua_State* L) {
    // CreateInitialArmyUnit(army, unitBpId) — note reversed arg order from CreateUnit
    auto* sim = get_sim(L);
    if (!sim) return luaL_error(L, "CreateInitialArmyUnit: no SimState");

    const i32 army_idx = resolve_army(L, 1, sim);
    std::string bp_id(luaL_checkstring(L, 2));
    auto* brain = sim->get_army(army_idx);

    const auto& pos = brain->start_position();
    lua_settop(L, 0);
    lua_pushstring(L, bp_id.c_str());
    lua_pushnumber(L, army_idx + 1);
    lua_pushnumber(L, pos.x);
    lua_pushnumber(L, pos.y);
    lua_pushnumber(L, pos.z);
    // Not held to the unit cap (Moho makes it without Sim::CreateUnit's gate).
    return create_complete_unit(L, {}, resolve_army, "CreateInitialArmyUnit", CapGate::None);
}

// ====================================================================
// Thread / fiber system
// ====================================================================

static int l_ForkThread(lua_State* L) {
    auto* sim = get_sim(L);
    if (!sim) {
        // Fallback: return nil if no sim
        lua_pushnil(L);
        return 1;
    }
    return sim->thread_manager().fork_thread(L);
}

static int l_KillThread(lua_State* L) {
    if (auto* sim = get_sim(L)) {
        sim->thread_manager().kill_handle(L, 1);
    }
    return 0;
}


// ====================================================================
// Game state queries
// ====================================================================

static int l_GetGameTimeSeconds(lua_State* L) {
    auto* sim = get_sim(L);
    lua_pushnumber(L, sim ? sim->game_time() : 0);
    return 1;
}

/// SetArmyStatsSyncArmy(army): the army (0-based, -1 none) whose stats each
/// beat's Sync carries as __ArmyStats, as Moho's (cfunc_SetArmyStatsSyncArmyL
/// 0x0075D9F0). Retail's ArmyStats.lua calls it through ExecLuaInSim.
static int l_SetArmyStatsSyncArmy(lua_State* L) {
    constexpr const char* kHelp = "Set the army index for which to sync army stats (-1 for none)";
    if (lua_gettop(L) != 1) return arg_count_error(L, kHelp, 1, lua_gettop(L));
    if (lua_type(L, 1) != LUA_TNUMBER) return luaL_typerror(L, 1, "integer");
    // (a NaN or a number past an int is no army)
    const lua_Number army = lua_tonumber(L, 1);
    if (auto* sim = get_sim(L))
        sim->set_sync_army(army > -1e9 && army < 1e9 ? static_cast<i32>(army) : -1);
    return 0;
}

/// SubmitXMLArmyStats(): the game's army stats asked for, for the online
/// service -- Moho's cfunc_SubmitXMLArmyStats (faf-re SimLuaFunctions.cpp;
/// Steam exe 0x765010) only sets the sim's flag. The beat's sync builds the
/// <GameStats> document (army_stats_xml) and the user side hands it to GPGNet
/// as Stats, if linked. Retail's victory.lua asks when an army is defeated
/// and when the game is won or drawn.
static int l_SubmitXMLArmyStats(lua_State* L) {
    constexpr const char* kHelp = "Request that we submit xml army stats to gpg.net.";
    if (lua_gettop(L) != 0) return arg_count_error(L, kHelp, 0, lua_gettop(L));
    if (auto* sim = get_sim(L)) sim->request_xml_army_stats();
    return 0;
}

static int l_GetGameTick(lua_State* L) {
    auto* sim = get_sim(L);
    lua_pushnumber(L, sim ? sim->tick_count() : 0);
    return 1;
}

static int l_SecondsPerTick(lua_State* L) {
    lua_pushnumber(L, sim::SimState::SECONDS_PER_TICK);
    return 1;
}

static int l_ListArmies(lua_State* L) {
    auto* sim = get_sim(L);
    if (!sim) {
        lua_newtable(L);
        return 1;
    }
    osc_createtable(L, static_cast<int>(sim->army_count()), 0);
    for (size_t i = 0; i < sim->army_count(); i++) {
        auto* brain = sim->army_at(i);
        if (brain) {
            lua_pushstring(L, brain->name().c_str());
            lua_rawseti(L, -2, static_cast<int>(i) + 1);
        }
    }
    return 1;
}

static int l_GetFocusArmy(lua_State* L) {
    lua_pushstring(L, "__osc_focus_army");
    lua_rawget(L, LUA_REGISTRYINDEX);
    if (lua_isnumber(L, -1)) {
        int stored = static_cast<int>(lua_tonumber(L, -1));
        lua_pop(L, 1);
        lua_pushnumber(L, stored >= 0 ? stored + 1 : -1);
        return 1;
    }
    lua_pop(L, 1);
    lua_pushnumber(L, 1); // default: ARMY_1 in Lua's 1-based convention
    return 1;
}

/// SetFocusArmy(army): FAF's sim one (its exe patch), 0-based, -1 an
/// observer: this client watches and plays `army` from the next beat, as
/// the UI's does (simInit's MergeArmyPair moves a merged player's focus).
static int l_SetFocusArmy(lua_State* L) {
    auto* sim = get_sim(L);
    const lua_Number army = luaL_checknumber(L, 1);
    // (Moho's takes any number; one past the armies would be no army)
    if (!(army >= -1 && (!sim || army < static_cast<lua_Number>(sim->army_count())))) {
        spdlog::warn("SetFocusArmy({}): no such army", army);
        return 0;
    }
    lua_pushstring(L, kFocusArmyRequestKey);
    lua_pushnumber(L, static_cast<int>(army));
    lua_rawset(L, LUA_REGISTRYINDEX);
    return 0;
}

static int l_GetArmyBrain(lua_State* L) {
    auto* sim = get_sim(L);
    i32 army_idx = resolve_army(L, 1, sim);
    if (sim) {
        auto* brain = sim->get_army(army_idx);
        if (brain && brain->lua_table_ref() >= 0) {
            lua_rawgeti(L, LUA_REGISTRYINDEX, brain->lua_table_ref());
            return 1;
        }
    }
    // Fallback: return a stub table with metatable
    lua_newtable(L);
    lua_getglobal(L, "moho");
    if (lua_istable(L, -1)) {
        lua_pushstring(L, "aibrain_methods");
        lua_rawget(L, -2);
        if (lua_istable(L, -1)) {
            lua_setmetatable(L, -3);
        } else {
            lua_pop(L, 1);
        }
    }
    lua_pop(L, 1); // pop moho
    return 1;
}

// ====================================================================
// Entity queries
// ====================================================================

static int l_GetEntityById(lua_State* L) {
    auto* sim = get_sim(L);
    if (!sim) {
        lua_pushnil(L);
        return 1;
    }
    luaL_checknumber(L, 1);
    auto* entity = sim->entity_registry().find(sim::to_entity_id(L, 1, sim->entity_registry()));
    if (!entity || entity->lua_table_ref() < 0) {
        lua_pushnil(L);
        return 1;
    }
    lua_rawgeti(L, LUA_REGISTRYINDEX, entity->lua_table_ref());
    return 1;
}

static int l_Warp(lua_State* L) {
    // Warp(entity, position, [orientation]) — FA's teleport: the entity
    // jumps to its new pose rather than being drawn sliding there. A unit
    // lands on the layer and height a unit made there would (Unit::Warp).
    auto* sim = get_sim(L);
    if (!sim) return 0;

    // Get entity from first arg
    auto* entity = static_cast<sim::Entity*>(osc_rawget_cobject(L, 1));
    if (!entity) return 0;

    // Get position from second arg
    if (lua_istable(L, 2)) {
        sim::Vector3 v;
        lua_rawgeti(L, 2, 1);
        v.x = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);
        lua_rawgeti(L, 2, 2);
        v.y = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);
        lua_rawgeti(L, 2, 3);
        v.z = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);
        // Orientation is a quaternion {x, y, z, w}, as GetOrientation returns it.
        sim::Quaternion facing = entity->orientation();
        if (lua_istable(L, 3)) {
            f32 q[4];
            for (int i = 0; i < 4; ++i) {
                lua_rawgeti(L, 3, i + 1);
                q[i] = static_cast<f32>(lua_tonumber(L, -1));
                lua_pop(L, 1);
            }
            facing = {q[0], q[1], q[2], q[3]};
        }
        entity->set_orientation(facing);
        entity->reset_velocity_scale();
        if (entity->is_unit()) {
            static_cast<sim::Unit*>(entity)->warp(sim->terrain(), v, L);
        } else {
            entity->set_position(v);
            entity->note_snap();
            entity->place_now();
            sim->update_intel(*entity);
        }
    }
    return 0;
}

/// IsDestroyed(obj): Moho's rule, true unless obj holds a live C object.
/// That may be any script object's: an entity lives until the deletion queue
/// purges it, a weapon until its unit does, and
/// anything else (a manipulator, an emitter, ...) by its handle, cleared or
/// marked _destroyed when it goes. Reading a weapon as an entity made FAF's
/// SetWeaponEnabled skip every weapon it turned off.
static int l_IsDestroyed(lua_State* L) {
    bool destroyed = true;
    CObjectFields f;
    if (osc_get_cobject(L, 1, f)) {
        const void* object = f.c_object;
        const void* owner = f.c_unit;
        const auto* sim = get_sim(L);
        const auto* registry = sim ? &sim->entity_registry() : nullptr;
        if (!object) {
            destroyed = true;
        } else if (registry && registry->holds(object)) {
            destroyed = false;
        } else if (registry && registry->departed(object)) {
            destroyed = true;
        } else if (owner) {
            destroyed = !registry || !registry->holds(owner);
        } else {
            lua_pushstring(L, "_destroyed");
            lua_rawget(L, 1);
            destroyed = lua_toboolean(L, -1) != 0;
            lua_pop(L, 1);
        }
    }
    lua_pushboolean(L, destroyed ? 1 : 0);
    return 1;
}

// ====================================================================
// Type checks
// ====================================================================

static int l_IsUnit(lua_State* L) {
    auto* e = static_cast<sim::Entity*>(osc_rawget_cobject(L, 1));
    lua_pushboolean(L, e && e->is_unit() ? 1 : 0);
    return 1;
}

static int l_IsEntity(lua_State* L) {
    if (!lua_istable(L, 1)) { lua_pushboolean(L, 0); return 1; }
    sim::rawget_key(L, 1, sim::LuaKey::CObject);
    bool is_entity = lua_isuserdata(L, -1) != 0;
    lua_pop(L, 1);
    lua_pushboolean(L, is_entity ? 1 : 0);
    return 1;
}

// ArmyGetHandicap(army) -> handicap fraction (0..1)
static int l_ArmyGetHandicap(lua_State* L) {
    auto* sim = get_sim(L);
    if (!sim) { lua_pushnumber(L, 0); return 1; }
    auto* brain = sim->get_army(resolve_army(L, 1, sim));
    lua_pushnumber(L, brain ? brain->handicap() : 0.0);
    return 1;
}

// ====================================================================
// Terrain queries
// ====================================================================

static int l_GetTerrainHeight(lua_State* L) {
    auto* sim = get_sim(L);
    f32 x = static_cast<f32>(luaL_checknumber(L, 1));
    f32 z = static_cast<f32>(luaL_checknumber(L, 2));
    if (sim && sim->terrain()) {
        lua_pushnumber(L, sim->terrain()->get_terrain_height(x, z));
    } else {
        lua_pushnumber(L, 0);
    }
    return 1;
}

static int l_FlattenMapRect(lua_State* L) {
    if (lua_gettop(L) != 5) {
        return arg_count_error(L, "FlattenRect(x, z, sizex, sizez, elevation)", 5, lua_gettop(L));
    }
    const auto x = static_cast<i32>(luaL_checknumber(L, 1));
    const auto z = static_cast<i32>(luaL_checknumber(L, 2));
    const auto size_x = static_cast<i32>(luaL_checknumber(L, 3));
    const auto size_z = static_cast<i32>(luaL_checknumber(L, 4));
    const auto elevation = static_cast<f32>(luaL_checknumber(L, 5));
    auto* sim = get_sim(L);
    if (sim && sim->terrain() && !sim->flatten_map_rect(x, z, size_x, size_z, elevation)) {
        spdlog::warn("Attempted to flatten terrain outside map boundary! Operation Failed!");
    }
    return 0;
}

static int l_GetSurfaceHeight(lua_State* L) {
    auto* sim = get_sim(L);
    f32 x = static_cast<f32>(luaL_checknumber(L, 1));
    f32 z = static_cast<f32>(luaL_checknumber(L, 2));
    if (sim && sim->terrain()) {
        lua_pushnumber(L, sim->terrain()->get_surface_height(x, z));
    } else {
        lua_pushnumber(L, 0);
    }
    return 1;
}

/// GetTerrainType(x, z): the /lua/TerrainTypes.lua entry for the map's
/// terrain at a point -- 'Default' off the map, as at (-1, -1). Retail
/// picks impact, movement and layer-change effects from it (FXImpact and
/// the rest), and trees read it when they are uprooted.
static int l_GetTerrainType(lua_State* L) {
    auto* sim = get_sim(L);
    const auto x = static_cast<f32>(luaL_optnumber(L, 1, -1));
    const auto z = static_cast<f32>(luaL_optnumber(L, 2, -1));
    sim::push_terrain_type(L, sim && sim->terrain() ? sim->terrain()->terrain_type(x, z) : 1);
    return 1;
}

/// GetTerrainTypeOffset(x, z) -- the terrain type's HeightOffset at a point, 0
/// for one without (Moho's STIMap::GetTerrainTypeOffset). Retail's
/// CreateWreckageProp adds it to the ground's height: a wreck on lava
/// (Lava01, -0.15) sinks into it. Moho truncates each coordinate first, so
/// -0.5 reads cell 0 and -1.5 is off the map.
static int l_GetTerrainTypeOffset(lua_State* L) {
    auto* sim = get_sim(L);
    const auto x = std::trunc(static_cast<f32>(luaL_optnumber(L, 1, -1)));
    const auto z = std::trunc(static_cast<f32>(luaL_optnumber(L, 2, -1)));
    sim::push_terrain_type(L, sim && sim->terrain() ? sim->terrain()->terrain_type(x, z) : 1);
    lua_pushstring(L, "HeightOffset");
    lua_gettable(L, -2);
    const lua_Number offset = lua_isnumber(L, -1) ? lua_tonumber(L, -1) : 0;
    lua_pop(L, 2);
    lua_pushnumber(L, offset);
    return 1;
}

// ====================================================================
// Categories system
// ====================================================================

// Category metatable — supports __add (union), __sub (difference),
// __mul (intersection) for combining categories into EntityCategory userdata.
static int category_compound(lua_State* L, sim::CategoryExpr::Op op) {
    sim::CategoryExpr left = sim::compile_category(L, 1);
    sim::CategoryExpr right = sim::compile_category(L, 2);
    sim::push_category_userdata(L,
                                sim::CategoryExpr::combine(op, std::move(left), std::move(right)));
    evict_cached_category_matcher(L, lua_topointer(L, -1));
    return 1;
}

static int category_add(lua_State* L) {
    return category_compound(L, sim::CategoryExpr::Op::Union);
}

static int category_sub(lua_State* L) {
    return category_compound(L, sim::CategoryExpr::Op::Difference);
}

static int category_mul(lua_State* L) {
    return category_compound(L, sim::CategoryExpr::Op::Intersection);
}

static int category_tostring(lua_State* L) {
    if (const auto* hdr = sim::category_userdata_at(L, 1)) {
        if (hdr->payload_size >= 1) {
            const u8* p = hdr->payload();
            const auto op = static_cast<sim::CategoryExpr::Op>(p[0]);
            // (A combined one's bytes start with its first name)
            if (op == sim::CategoryExpr::Op::Name && hdr->payload_size >= 3) {
                const u16 len = static_cast<u16>(p[1] | (static_cast<u16>(p[2]) << 8u));
                if (3u + len == hdr->payload_size) {
                    lua_pushlstring(L, reinterpret_cast<const char*>(p + 3), len);
                    return 1;
                }
            }
            if (op == sim::CategoryExpr::Op::All && hdr->payload_size == 1) {
                lua_pushstring(L, "ALLUNITS");
                return 1;
            }
        }
        lua_pushstring(L, "EntityCategory");
        return 1;
    }
    if (lua_istable(L, 1)) {
        sim::rawget_key(L, 1, sim::LuaKey::Name);
        if (lua_isstring(L, -1)) return 1;
        lua_pop(L, 1);
    }
    lua_pushstring(L, "EntityCategory");
    return 1;
}

// categories.__index: lazy-create EntityCategory userdata on demand
static int categories_index(lua_State* L) {
    const char* name = lua_tostring(L, 2);
    if (!name) {
        lua_pushnil(L);
        return 1;
    }

    sim::push_category_userdata(L, sim::CategoryExpr::name(name));
    evict_cached_category_matcher(L, lua_topointer(L, -1));

    // Cache it in the categories table
    lua_pushvalue(L, 2); // key
    lua_pushvalue(L, -2); // value
    lua_rawset(L, 1); // categories[key] = value

    return 1;
}

static void setup_categories(lua_State* L) {
    // Create category metatable
    lua_newtable(L);
    lua_pushstring(L, "__add");
    lua_pushcfunction(L, category_add);
    lua_rawset(L, -3);
    lua_pushstring(L, "__sub");
    lua_pushcfunction(L, category_sub);
    lua_rawset(L, -3);
    lua_pushstring(L, "__mul");
    lua_pushcfunction(L, category_mul);
    lua_rawset(L, -3);
    lua_pushstring(L, "__tostring");
    lua_pushcfunction(L, category_tostring);
    lua_rawset(L, -3);

    // Store in registry
    lua_pushstring(L, "osc_category_mt");
    lua_pushvalue(L, -2);
    lua_rawset(L, LUA_REGISTRYINDEX);
    osc_lua_set_category_mt(L, -1);
    register_category_metatable(L, -1);
    sim::invalidate_blueprint_category_index(L);
    lua_pop(L, 1);

    // Create the categories global table with __index metamethod
    lua_newtable(L); // categories table

    lua_newtable(L); // metatable
    lua_pushstring(L, "__index");
    lua_pushcfunction(L, categories_index);
    lua_rawset(L, -3);
    lua_setmetatable(L, -2);

    lua_setglobal(L, "categories");
}

// ====================================================================
// Damage system
// ====================================================================

static void push_vec3(lua_State* L, f32 x, f32 y, f32 z);

// Moho's SIM_DoDamagePoint: a unit hit by an entity of an army hears OnDamageBy(army + 1) first.
static void call_ondamageby(lua_State* L, int target_idx, const sim::Entity* by) {
    if (!by || by->army() < 0) {
        return;
    }
    lua_pushhostkey(L, LUA_HOSTKEY_ONDAMAGEBY, "OnDamageBy");
    lua_gettable(L, target_idx);
    if (!lua_isfunction(L, -1)) {
        lua_pop(L, 1);
        return;
    }
    lua_pushvalue(L, target_idx);
    lua_pushnumber(L, by->army() + 1);
    if (lua_pcall(L, 2, 0, 0) != 0) {
        const char* err = lua_tostring(L, -1);
        const std::string message = std::string("OnDamageBy error: ") + (err ? err : "(unknown)");
        spdlog::warn("{}", message);
        if (test_status::count_lua_failures()) {
            test_status::record_failure(message);
        }
        lua_pop(L, 1);
    }
}

static void call_onextradamagedealt(lua_State* L, int target_idx, const char* dtype) {
    lua_pushstring(L, "OnExtraDamageDealt");
    lua_gettable(L, target_idx);
    if (!lua_isfunction(L, -1)) {
        lua_pop(L, 1);
        return;
    }
    lua_pushvalue(L, target_idx);
    lua_pushstring(L, dtype);
    if (lua_pcall(L, 2, 0, 0) != 0) {
        const char* err = lua_tostring(L, -1);
        const std::string message =
            std::string("OnExtraDamageDealt error: ") + (err ? err : "(unknown)");
        spdlog::warn("{}", message);
        if (test_status::count_lua_failures()) {
            test_status::record_failure(message);
        }
        lua_pop(L, 1);
    }
}

// Moho's SIM_DoDamagePoint: whom a hit without damageSelf spares.
static const sim::Entity* damage_source(sim::SimState& sim, const sim::Entity* instigator) {
    if (!instigator || !instigator->is_projectile()) {
        return instigator;
    }
    return sim.entity_registry().find(static_cast<const sim::Projectile*>(instigator)->launcher_id);
}

// Damage(instigator, target, amount, damageType)
// or: Damage(instigator, target, amount, vector, damageType)
// FA canonical signature. Calls target:OnDamage(instigator, amount, vector, damageType).
static int l_Damage(lua_State* L) {
    // Retail's order is Damage(instigator, location, target, amount, type)
    // (Projectile.DoDamage, CollisionBeam, DoT all call it so); this
    // engine's own tests use Damage(instigator, target, amount, [vector],
    // type). Only retail's has a table third. Handle retail's order directly
    // without shifting stack slots or allocating a direction Vector3 before
    // early-outs reject dead/zero-damage targets.
    const int orig_top = lua_gettop(L);
    const bool retail_order = lua_istable(L, 3) && lua_type(L, 4) == LUA_TNUMBER;
    int target_idx = 2;
    int amount_idx = 3;
    int vector_idx = 0;
    int dtype_idx = 4;
    if (retail_order) {
        target_idx = 3;
        amount_idx = 4;
        dtype_idx = 5;
    } else {
        if (!lua_istable(L, 2)) return 0; // target must be a table
        vector_idx = (orig_top >= 5) ? 4 : 0;
        dtype_idx = (orig_top >= 5) ? 5 : 4;
    }

    f32 amount = static_cast<f32>(lua_tonumber(L, amount_idx));
    if (amount <= 0) return 0;

    // Apply armor multiplier
    auto* sim = get_sim(L);
    auto* target_e = static_cast<sim::Entity*>(osc_rawget_cobject(L, target_idx));
    // Moho's SIM_Damage deals single-target damage only to the living.
    if (target_e && target_e->is_unit() && static_cast<sim::Unit*>(target_e)->is_dying()) {
        return 0;
    }
    if (target_e && sim && damage_source(*sim, extract_entity(L, 1)) == target_e) {
        return 0;
    }
    const sim::Entity* by = nullptr;
    const char* extra_dtype = nullptr;
    if (target_e && target_e->is_unit() && sim) {
        auto* target_unit = static_cast<sim::Unit*>(target_e);
        // can_take_damage guard
        if (!target_unit->can_take_damage()) return 0;
        const char* dtype = (dtype_idx <= orig_top && lua_type(L, dtype_idx) == LUA_TSTRING)
                                ? lua_tostring(L, dtype_idx)
                                : "Normal";
        const f32 dealt = amount;
        amount *= sim->armor_definition().get_multiplier(target_unit->armor_type(), dtype);
        if (amount <= 0) return 0;
        if (amount / dealt >= 2.0f) {
            extra_dtype = dtype;
        }
        // Track attacker
        if (auto* instigator = static_cast<sim::Entity*>(osc_rawget_cobject(L, 1))) {
            target_unit->set_last_attacker_id(instigator->entity_id());
            by = instigator;
        }
    }

    // Read retail location vector BEFORE OnDamageBy in case a callback mutates it.
    bool has_retail_dir = false;
    sim::Vector3 retail_dir{};
    if (retail_order && target_e && lua_istable(L, 2)) {
        f32 loc[3];
        if (!lua_read_vec3(L, 2, loc)) {
            for (int i = 1; i <= 3; ++i) {
                lua_rawgeti(L, 2, i);
                loc[i - 1] = static_cast<f32>(lua_tonumber(L, -1));
                lua_pop(L, 1);
            }
        }
        retail_dir = {target_e->position().x - loc[0], target_e->position().y - loc[1],
                      target_e->position().z - loc[2]};
        has_retail_dir = true;
    }

    call_ondamageby(L, target_idx, by);
    if (extra_dtype) {
        call_onextradamagedealt(L, target_idx, extra_dtype);
    }

    // Look up OnDamage method on the target
    lua_pushhostkey(L, LUA_HOSTKEY_ONDAMAGE, "OnDamage");
    lua_gettable(L, target_idx); // target["OnDamage"]
    if (!lua_isfunction(L, -1)) {
        lua_pop(L, 1);
        // Fallback: directly reduce health if no OnDamage handler
        if (target_e && !target_e->destroyed()) {
            target_e->set_health(target_e->health() - amount);
        }
        return 0;
    }

    // Call target:OnDamage(instigator, amount, vector, damageType)
    lua_pushvalue(L, target_idx); // self (target)
    lua_pushvalue(L, 1);          // instigator
    lua_pushnumber(L, amount);
    if (retail_order) {
        if (has_retail_dir) {
            push_vec3(L, retail_dir.x, retail_dir.y, retail_dir.z);
        } else {
            lua_pushnil(L);
        }
    } else if (vector_idx > 0) {
        lua_pushvalue(L, vector_idx); // vector
    } else {
        lua_pushnil(L); // no vector provided
    }
    if (dtype_idx <= orig_top) {
        lua_pushvalue(L, dtype_idx); // damageType
    } else {
        lua_pushnil(L);
    }
    if (lua_pcall(L, 5, 0, 0) != 0) {
        spdlog::warn("OnDamage error: {}", lua_tostring(L, -1));
        lua_pop(L, 1);
    }
    return 0;
}

// Helper: get the C++ Entity* from a Lua entity table
static sim::Entity* extract_entity(lua_State* L, int idx) {
    if (!lua_istable(L, idx)) return nullptr;
    void* object = osc_rawget_cobject(L, idx);
    if (!object) return entity_by_handle_id(L, idx);
    // Platoons, brains and weapons carry a _c_object too: only a registered
    // entity's is one.
    auto* sim = get_sim(L);
    return sim && sim->entity_registry().holds(object) ? static_cast<sim::Entity*>(object)
                                                       : nullptr;
}

/// Whether the table at `idx` is a handle to one object (a unit, a blip),
/// not a list of them.
static bool is_object_handle(lua_State* L, int idx) {
    if (idx < 0 && idx > LUA_REGISTRYINDEX) idx = lua_gettop(L) + idx + 1;
    for (const sim::LuaKey key : {sim::LuaKey::CObject, sim::LuaKey::CEntityId}) {
        sim::rawget_key(L, idx, key);
        const bool present = !lua_isnil(L, -1);
        lua_pop(L, 1);
        if (present) return true;
    }
    return false;
}

// Helper: call OnDamage on a target entity via its Lua table registry ref.
// Returns true if the call succeeded (regardless of whether OnDamage existed).
static bool call_ondamage(lua_State* L, int target_ref, int instigator_idx, f32 amount,
                          int damageType_idx, const sim::Vector3* direction = nullptr,
                          const char* pre_dtype = nullptr, sim::EntityId pre_instigator_id = {}) {
    lua_rawgeti(L, LUA_REGISTRYINDEX, target_ref);
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        return false;
    }

    // Apply armor multiplier
    auto* e = static_cast<sim::Entity*>(osc_rawget_cobject(L, -1));
    const sim::Entity* by = nullptr;
    const char* extra_dtype = nullptr;
    if (e && e->is_unit()) {
        auto* sim = get_sim(L);
        const char* dtype = pre_dtype ? pre_dtype
                            : (damageType_idx > 0 && lua_type(L, damageType_idx) == LUA_TSTRING)
                                ? lua_tostring(L, damageType_idx)
                                : "Normal";
        auto* u = static_cast<sim::Unit*>(e);
        if (sim) {
            const f32 dealt = amount;
            amount *= sim->armor_definition().get_multiplier(u->armor_type(), dtype);
            if (amount / dealt >= 2.0f) {
                extra_dtype = dtype;
            }
        }
        if (pre_instigator_id && sim) {
            by = sim->entity_registry().find(pre_instigator_id);
        } else if (instigator_idx > 0 && !pre_instigator_id) {
            by = extract_entity(L, instigator_idx);
        }
        if (by && amount > 0) {
            u->set_last_attacker_id(by->entity_id());
        }
    }
    if (amount <= 0) { lua_pop(L, 1); return true; }
    call_ondamageby(L, lua_gettop(L), by);
    if (extra_dtype) {
        call_onextradamagedealt(L, lua_gettop(L), extra_dtype);
    }

    lua_pushhostkey(L, LUA_HOSTKEY_ONDAMAGE, "OnDamage");
    lua_gettable(L, -2);
    if (!lua_isfunction(L, -1)) {
        lua_pop(L, 2); // pop non-function + target table
        return true;    // no handler is not an error
    }

    lua_pushvalue(L, -2);            // self (target)
    if (instigator_idx > 0)
        lua_pushvalue(L, instigator_idx);
    else
        lua_pushnil(L);              // no instigator
    lua_pushnumber(L, amount);
    if (direction) push_vec3(L, direction->x, direction->y, direction->z);
    else lua_pushnil(L);
    if (damageType_idx > 0)
        lua_pushvalue(L, damageType_idx);
    else
        lua_pushnil(L);
    if (lua_pcall(L, 5, 0, 0) != 0) {
        const char* err = lua_tostring(L, -1);
        const std::string message = std::string("OnDamage error: ") + (err ? err : "(unknown)");
        spdlog::warn("{}", message);
        if (test_status::count_lua_failures()) test_status::record_failure(message);
        lua_pop(L, 1);
    }

    lua_pop(L, 1); // pop target table
    return true;
}

namespace {

/// A DamageArea or DamageRing, its arguments read off the Lua stack (the
/// instigator at 1, the location at 2).
struct Blast {
    sim::Vector3 at;
    f32 inner = 0;
    f32 outer = 0;
    f32 amount = 0;
    int type_idx = 0; ///< the damage type's stack index
    bool friendly = false;
    bool self = false;
    bool ring = false;
};

/// A shield the blast meets from outside, and how much of it it absorbs.
struct Cover {
    sim::EntityId id{};
    f32 absorbed = 0;
};

} // namespace

/// shield:OnGetDamageAbsorption(instigator, amount, type), which Moho asks
/// to learn how much of a blast passes to the units under the shield: all
/// its health can hold without one.
static f32 shield_absorption(lua_State* L, const sim::Entity& shield, const Blast& blast) {
    f32 absorbed = std::min(shield.health(), blast.amount);
    const int top = lua_gettop(L);
    lua_rawgeti(L, LUA_REGISTRYINDEX, shield.lua_table_ref());
    lua_pushhostkey(L, LUA_HOSTKEY_ONGETDAMAGEABSORPTION, "OnGetDamageAbsorption");
    lua_gettable(L, -2);
    if (lua_isfunction(L, -1)) {
        lua_pushvalue(L, top + 1);
        lua_pushvalue(L, 1);
        lua_pushnumber(L, blast.amount);
        lua_pushvalue(L, blast.type_idx);
        if (lua_pcall(L, 4, 1, 0) == 0) {
            if (lua_type(L, -1) == LUA_TNUMBER) absorbed = static_cast<f32>(lua_tonumber(L, -1));
        } else {
            const char* err = lua_tostring(L, -1);
            const std::string message =
                std::string("OnGetDamageAbsorption error: ") + (err ? err : "(unknown)");
            spdlog::warn("{}", message);
            if (test_status::count_lua_failures()) test_status::record_failure(message);
        }
    }
    lua_settop(L, top);
    return std::max(absorbed, 0.0f);
}

/// Moho's AxisAlignedBoundsOverlapEntityBounds: a NaN bound passes.
static bool box_meets_cube(const sim::Entity& e, const sim::Vector3& c, f32 half) {
    const auto bounds = sim::collision_bounds(e);
    if (!bounds) {
        return false;
    }
    const auto& [lo, hi] = *bounds;
    return !(c.x - half > hi.x) && !(lo.x > c.x + half) && !(c.y - half > hi.y) &&
           !(lo.y > c.y + half) && !(c.z - half > hi.z) && !(lo.z > c.z + half);
}

/// Moho's SIM_DoDamage: a blast starts inside a sphere shield at least 0.1 under its surface,
/// inside a box one never.
static bool blast_inside_shield(const sim::Entity& shield, const sim::Vector3& at) {
    const sim::CollisionShape& s = shield.collision_shape();
    if (s.type != sim::CollisionShapeType::SPHERE) {
        return false;
    }
    const sim::Vector3 c = sim::collision_centre(shield);
    const f32 dx = at.x - c.x;
    const f32 dy = at.y - c.y;
    const f32 dz = at.z - c.z;
    return s.sx - 0.1f >= std::sqrt((dx * dx + dy * dy) + dz * dz);
}

static bool no_splash(const sim::Entity& e) {
    static const sim::CategoryName kNoSplash{"NOSPLASHDAMAGE"};
    static const std::string kNoSplashStr{"NOSPLASHDAMAGE"};
    if (e.is_unit()) {
        return static_cast<const sim::Unit&>(e).has_category(kNoSplash);
    }
    if (e.is_projectile()) {
        return static_cast<const sim::Projectile&>(e).categories().count(kNoSplashStr) > 0;
    }
    return false;
}

namespace {

/// Re-entrancy-safe scratch buffers for deal_blast (OnDamage can trigger death
/// weapons that recursively call DamageArea).
struct BlastScratch {
    std::vector<sim::EntityId> near;
    std::vector<std::pair<sim::EntityId, sim::Entity*>> shields;
    std::vector<Cover> covers;
    std::vector<sim::EntityId> candidates;
    std::vector<sim::EntityId> hits;

    void clear() {
        near.clear();
        shields.clear();
        covers.clear();
        candidates.clear();
        hits.clear();
    }
};

struct BlastScratchGuard {
    static std::vector<std::unique_ptr<BlastScratch>>& pool() {
        thread_local std::vector<std::unique_ptr<BlastScratch>> p;
        return p;
    }
    std::unique_ptr<BlastScratch> buf;

    BlastScratchGuard() {
        auto& p = pool();
        if (!p.empty()) {
            buf = std::move(p.back());
            p.pop_back();
            buf->clear();
        } else {
            buf = std::make_unique<BlastScratch>();
        }
    }
    ~BlastScratchGuard() {
        buf->clear();
        auto& p = pool();
        if (p.size() < 4) p.push_back(std::move(buf));
    }
    BlastScratchGuard(const BlastScratchGuard&) = delete;
    BlastScratchGuard& operator=(const BlastScratchGuard&) = delete;
};

} // namespace

/// Who a blast spares: its instigator's allies unless it is friendly, and its source unless it
/// harms itself.
class BlastSparing {
public:
    BlastSparing(lua_State* L, sim::SimState& sim, const Blast& blast)
        : sim_(&sim), blast_(&blast) {
        const sim::Entity* instigator = extract_entity(L, 1);
        army_ = instigator ? instigator->army() : -1;
        const sim::Entity* source = damage_source(sim, instigator);
        source_ = source ? source->entity_id() : sim::EntityId();
    }
    bool operator()(const sim::Entity& e) const {
        return (source_ && e.entity_id() == source_ && !blast_->self) || ally(e);
    }
    bool ally(const sim::Entity& e) const {
        return !blast_->friendly && army_ >= 0 && e.army() >= 0 && sim_->is_ally(army_, e.army());
    }

private:
    const sim::SimState* sim_;
    const Blast* blast_;
    i32 army_ = -1;
    sim::EntityId source_{};
};

/// The shields a blast meets from outside, and what each absorbs, if anything (Moho's SIM_DoDamage;
/// asked before any damage, as a script may drop a shield when it is spent). A shield
/// takes part as any target does: one the blast spares (an ally's, without
/// friendly fire) neither takes it nor shields anyone from it, so it gives
/// no protection for free.
static void find_covers(lua_State* L, sim::SimState& sim, const Blast& blast,
                        const BlastSparing& spared, BlastScratch& scratch) {
    auto& covers = scratch.covers;
    const f32 radius = std::max(blast.inner, blast.outer);
    sim.shields().near(blast.at.x, blast.at.z, radius, scratch.shields);
    for (const auto& [shield_id, e] : scratch.shields) {
        if (e->destroyed() || e->collision_shape().type == sim::CollisionShapeType::NONE ||
            e->lua_table_ref() < 0 || spared(*e)) {
            continue;
        }
        const f32 reach = std::max(sim::EntityRegistry::COLLIDER_REACH, e->shape_reach()) + radius;
        const sim::Vector3& sp = e->position();
        if (sp.x < blast.at.x - reach || sp.x > blast.at.x + reach || sp.z < blast.at.z - reach ||
            sp.z > blast.at.z + reach) {
            continue;
        }
        if (blast_inside_shield(*e, blast.at)) {
            continue;
        }
        if (!sim::collides_sphere(*e, blast.at, blast.ring ? blast.inner : blast.outer) &&
            !(blast.ring && sim::collides_sphere(*e, blast.at, blast.outer))) {
            continue;
        }
        covers.push_back({e->entity_id(), 0});
    }
    for (auto& c : covers) {
        if (const sim::Entity* e = sim.entity_registry().find(c.id)) {
            c.absorbed = shield_absorption(L, *e, blast);
        }
    }
    std::erase_if(covers, [](const Cover& c) { return c.absorbed <= 0; });
}

static bool shelters(const sim::EntityRegistry& registry, const Cover& cover,
                     const sim::Entity& e) {
    const sim::Entity* shield = registry.find(cover.id);
    return shield && sim::point_in_shape(*shield, e.position());
}

/// Whether a blast reaches `e`'s collision shape. Moho's COGrid::ForAllEntitiesIterator, which
/// DamageArea gathers with: past a radius of 3, whatever's box meets the cube of 0.707 the radius
/// round the centre is reached untested. A ring's GatherEntitiesInDamageRing has no cube.
static bool blast_reaches(const Blast& blast, const sim::Entity& e) {
    if (blast.ring) {
        return !sim::collides_sphere(e, blast.at, blast.inner) &&
               sim::collides_sphere(e, blast.at, blast.outer);
    }
    return (blast.outer > 3.0f && box_meets_cube(e, blast.at, blast.outer * 0.70700002f)) ||
           sim::collides_sphere(e, blast.at, blast.outer);
}

/// Whatever may be in a blast's reach, in the order of Moho's GatherUnmarkedEntities.
template <typename Fn>
static void for_each_near_blast(sim::EntityRegistry& registry, const Blast& blast,
                                BlastScratch& scratch, const Fn& fn) {
    const f32 x0 = blast.at.x - blast.outer;
    const f32 z0 = blast.at.z - blast.outer;
    const f32 x1 = blast.at.x + blast.outer;
    const f32 z1 = blast.at.z + blast.outer;
    if (auto& cells = registry.collision_cells(); cells.initialized()) {
        cells.for_each_in_rect(sim::CollisionCells::box_rect(x0, z0, x1, z1), true, true, true,
                               [&](sim::Entity& e) { fn(e); });
        return;
    }
    auto& candidates = scratch.candidates;
    registry.collect_colliders(x0, z0, x1, z1, scratch.near);
    candidates = registry.collect_in_radius(blast.at.x, blast.at.z, blast.outer);
    candidates.insert(candidates.end(), scratch.near.begin(), scratch.near.end());
    std::sort(candidates.begin(), candidates.end());
    candidates.erase(std::unique(candidates.begin(), candidates.end()), candidates.end());
    for (const sim::EntityId id : candidates) {
        if (sim::Entity* e = registry.find(id)) {
            fn(*e);
        }
    }
}

/// Moho's DamageArea and DamageRing, as FAF's Lua copy of it
/// (/lua/sim/DamageArea.lua) and retail's shields describe it:
/// - It reaches the collision shapes that reach into its radius, all taking
///   the full amount.
/// - Allies are spared unless damageFriendly, and the instigator (a shot's
///   launcher) unless damageSelf; NOSPLASHDAMAGE ones always.
/// - A shield the blast meets from outside, if it absorbs anything, takes what
///   it absorbs after the units (a ring's, nothing), and what is under it
///   takes only what its OnGetDamageAbsorption leaves.
static void deal_blast(lua_State* L, sim::SimState& sim, const Blast& blast) {
    auto& registry = sim.entity_registry();
    const sim::Entity* instigator = extract_entity(L, 1);
    const sim::EntityId instigator_id = instigator ? instigator->entity_id() : sim::EntityId();
    const BlastSparing spared(L, sim, blast);

    BlastScratchGuard scratch_guard;
    auto& covers = scratch_guard.buf->covers;
    auto& hits = scratch_guard.buf->hits;
    find_covers(L, sim, blast, spared, *scratch_guard.buf);

    for_each_near_blast(registry, blast, *scratch_guard.buf, [&](const sim::Entity& e) {
        if (e.lua_table_ref() >= 0 && blast_reaches(blast, e)) {
            hits.push_back(e.entity_id());
        }
    });

    // Moho's SIM_DoDamageArea and func_DoDamageRing: each hit's vector runs from the centre to it.
    const auto from_centre = [&](const sim::Entity& e) {
        return sim::Vector3{e.position().x - blast.at.x, e.position().y - blast.at.y,
                            e.position().z - blast.at.z};
    };
    const char* dtype = (blast.type_idx > 0 && lua_type(L, blast.type_idx) == LUA_TSTRING)
                            ? lua_tostring(L, blast.type_idx)
                            : "Normal";
    for (const sim::EntityId id : hits) {
        const sim::Entity* e = registry.find(id);
        if (!e || e->lua_table_ref() < 0 || no_splash(*e) || spared(*e)) {
            continue;
        }
        f32 amount = blast.amount;
        for (const auto& c : covers) {
            if (shelters(registry, c, *e)) {
                amount -= c.absorbed;
            }
        }
        if (amount <= 0) {
            continue;
        }
        const sim::Vector3 v = from_centre(*e);
        call_ondamage(L, e->lua_table_ref(), 1, amount, blast.type_idx, &v, dtype, instigator_id);
    }
    if (blast.ring) {
        return;
    }
    for (const auto& c : covers) {
        const sim::Entity* e = registry.find(c.id);
        if (!e || e->lua_table_ref() < 0) {
            continue;
        }
        const sim::Vector3 v = from_centre(*e);
        call_ondamage(L, e->lua_table_ref(), 1, c.absorbed, blast.type_idx, &v, dtype,
                      instigator_id);
    }
}

/// MetaImpact's units of `category`, thrown (see l_MetaImpact).
static void throw_units(lua_State* L, sim::SimState& sim, const Blast& blast,
                        const sim::CategoryExpr& category) {
    auto& registry = sim.entity_registry();
    const BlastSparing spared(L, sim, blast);
    BlastScratchGuard scratch_guard;
    auto& covers = scratch_guard.buf->covers;
    auto& hits = scratch_guard.buf->hits;
    find_covers(L, sim, blast, spared, *scratch_guard.buf);
    for_each_near_blast(registry, blast, *scratch_guard.buf, [&](const sim::Entity& e) {
        if (!e.is_unit() || !static_cast<const sim::Unit&>(e).has_motion() || spared.ally(e) ||
            !blast_reaches(blast, e)) {
            return;
        }
        hits.push_back(e.entity_id());
    });
    for (const sim::EntityId id : hits) {
        sim::Entity* e = registry.find(id);
        if (!e || e->destroyed()) {
            continue;
        }
        auto& unit = static_cast<sim::Unit&>(*e);
        if (unit.is_dying() || !category.matches(unit.category_bits()) ||
            std::any_of(covers.begin(), covers.end(),
                        [&](const Cover& c) { return shelters(registry, c, unit); })) {
            continue;
        }
        // Away from the place, and up the nearer it is.
        const f32 dx = unit.position().x - blast.at.x;
        const f32 dz = unit.position().z - blast.at.z;
        const f32 off = std::sqrt(dx * dx + dz * dz);
        sim::Vector3 impulse{dx, blast.outer - off, dz};
        sim::wm3_normalize(impulse);
        const f32 push = (1.0f - (off / blast.outer) * 0.25f) * blast.amount;
        impulse = {impulse.x * push, impulse.y * push, impulse.z * push};
        unit.throw_up(impulse, sim.terrain(), sim.random(), L);
    }
}

static sim::Vector3 lua_position(lua_State* L, int idx) {
    f32 raw[3];
    if (lua_read_vec3(L, idx, raw)) return {raw[0], raw[1], raw[2]};
    sim::Vector3 v;
    if (!lua_istable(L, idx)) return v;
    for (int i = 1; i <= 3; ++i) {
        lua_pushnumber(L, i);
        lua_gettable(L, idx);
        const auto c = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);
        (i == 1 ? v.x : i == 2 ? v.y : v.z) = c;
    }
    return v;
}

// DamageArea(instigator, location, radius, amount, damageType, damageFriendly, damageSelf)
static int l_DamageArea(lua_State* L) {
    auto* sim = get_sim(L);
    if (!sim) return 0;
    lua_settop(L, 7);
    Blast blast;
    blast.at = lua_position(L, 2);
    blast.outer = static_cast<f32>(lua_tonumber(L, 3));
    blast.amount = static_cast<f32>(lua_tonumber(L, 4));
    blast.type_idx = 5;
    blast.friendly = lua_toboolean(L, 6) != 0;
    blast.self = lua_toboolean(L, 7) != 0;
    if (blast.amount <= 0 || blast.outer <= 0) return 0;
    deal_blast(L, *sim, blast);
    return 0;
}

// DamageRing(instigator, location, innerRadius, outerRadius, amount, damageType,
//            damageFriendly, damageSelf): DamageArea sparing the inner circle.
static int l_DamageRing(lua_State* L) {
    auto* sim = get_sim(L);
    if (!sim) return 0;
    lua_settop(L, 8);
    Blast blast;
    blast.at = lua_position(L, 2);
    blast.inner = static_cast<f32>(lua_tonumber(L, 3));
    blast.outer = static_cast<f32>(lua_tonumber(L, 4));
    blast.amount = static_cast<f32>(lua_tonumber(L, 5));
    blast.type_idx = 6;
    blast.friendly = lua_toboolean(L, 7) != 0;
    blast.self = lua_toboolean(L, 8) != 0;
    blast.ring = true;
    if (blast.amount <= 0 || blast.outer <= 0) return 0;
    deal_blast(L, *sim, blast);
    return 0;
}

/// MetaImpact(instigator, location, fMaxRadius, iAmount, affectsCategory, [damageFriendly]): no
/// damage, but what is near is thrown into the air away from the place (faf-re sim/CDamage.cpp,
/// SIM_MetaImpactArea): the live units of that category that can move, by less further out,
/// but for the instigator's allies, unless damageFriendly, and those under a shield that would
/// take some of a blast like it.
static int l_MetaImpact(lua_State* L) {
    constexpr const char* kHelp = "MetaImpact(instigator, location, fMaxRadius, iAmount, "
                                  "affectsCategory, [damageFriendly])";
    const int args = lua_gettop(L);
    if (args < 5 || args > 6) return arg_range_error(L, kHelp, 5, 6, args);
    auto* sim = get_sim(L);
    if (!sim) return 0;
    for (const int number : {3, 4}) {
        if (lua_type(L, number) != LUA_TNUMBER) return arg_type_error(L, number, "number");
    }
    const char* category = lua_tostring(L, 5);
    if (!category) return arg_type_error(L, 5, "string");
    lua_settop(L, 6);
    Blast blast;
    blast.at = lua_position(L, 2);
    blast.outer = static_cast<f32>(lua_tonumber(L, 3));
    blast.amount = static_cast<f32>(lua_tonumber(L, 4));
    blast.type_idx = 5;
    blast.friendly = arg_boolean(L, 6);
    if (!(blast.outer > 0)) return luaL_error(L, "Radius given is invalid. It must be > 0");
    if (!(blast.amount > 0)) return luaL_error(L, "Amount given is invalid. It must be > 0");

    throw_units(L, *sim, blast, sim::CategoryExpr::name(category));
    return 0;
}

// ====================================================================
// Speed/pause control (M145d)
// ====================================================================

static int l_sim_RequestPause(lua_State* L) {
    lua_pushstring(L, "__osc_game_state_mgr");
    lua_rawget(L, LUA_REGISTRYINDEX);
    auto* mgr = static_cast<osc::GameStateManager*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    if (mgr) mgr->set_paused(true);
    return 0;
}

static int l_sim_ResumeSim(lua_State* L) {
    lua_pushstring(L, "__osc_game_state_mgr");
    lua_rawget(L, LUA_REGISTRYINDEX);
    auto* mgr = static_cast<osc::GameStateManager*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    if (mgr) mgr->set_paused(false);
    return 0;
}

// ====================================================================
// Misc stubs
// ====================================================================

// Stub functions — shared definitions in lua_stubs.hpp, local aliases for brevity
#include "lua/lua_stubs.hpp"
static int (*const stub_noop)(lua_State*) = lua_stubs::noop;

// Returns a dummy object (table) whose methods are no-ops that return self
// for chaining (e.g., CreateAnimator(self):PlayAnim(anim):SetRate(1)).
// The metatable's __index returns a function that returns self.
static int dummy_method(lua_State* L) {
    // Return self (first arg) for method chaining
    lua_pushvalue(L, 1);
    return 1;
}
static int dummy_index(lua_State* L) {
    // For any key lookup, return the dummy_method function
    lua_pushcfunction(L, dummy_method);
    return 1;
}
static int stub_dummy_object(lua_State* L) {
    lua_newtable(L); // the dummy object

    // Create or reuse a shared metatable stored in the registry
    lua_pushstring(L, "__dummy_object_mt");
    lua_rawget(L, LUA_REGISTRYINDEX);
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        lua_newtable(L); // metatable

        lua_pushstring(L, "__index");
        lua_pushcfunction(L, dummy_index);
        lua_rawset(L, -3);

        // Store in registry for reuse
        lua_pushstring(L, "__dummy_object_mt");
        lua_pushvalue(L, -2);
        lua_rawset(L, LUA_REGISTRYINDEX);
    }
    lua_setmetatable(L, -2);
    return 1;
}

// ====================================================================
// Retail-only globals (binding-coverage report, roadmap M185)
// ====================================================================

/// The C++ entity behind a Lua entity table, or nullptr.
static sim::Entity* entity_of_table(lua_State* L, int idx) {
    return static_cast<sim::Entity*>(osc_rawget_cobject(L, idx));
}

static int l_IsProp(lua_State* L) {
    auto* e = entity_of_table(L, 1);
    lua_pushboolean(L, e && e->is_prop() ? 1 : 0);
    return 1;
}

static int l_IsProjectile(lua_State* L) {
    auto* e = entity_of_table(L, 1);
    lua_pushboolean(L, e && e->is_projectile() ? 1 : 0);
    return 1;
}

static int l_IsCollisionBeam(lua_State* L) {
    auto* e = entity_of_table(L, 1);
    lua_pushboolean(L, e && e->is_collision_beam() ? 1 : 0);
    return 1;
}

/// OkayToMessWithArmy(army): may the running command source act for the
/// army (give resources, self-destruct, ...)? Moho's: it is in the game and
/// takes that source's commands, or cheats are on. No such army: false.
static int l_OkayToMessWithArmy(lua_State* L) {
    auto* sim = get_sim(L);
    if (lua_gettop(L) != 1) return luaL_error(L, "OkayToMessWithArmy(army) takes 1 argument");
    const i32 army = resolve_army(L, 1, sim);
    lua_pushboolean(L, sim && sim->get_army(army) && sim->okay_to_mess_with(army) ? 1 : 0);
    return 1;
}

/// GetCurrentCommandSource(): the running command source (1-based), or nil
/// outside a source's order or callback.
static int l_GetCurrentCommandSource(lua_State* L) {
    auto* sim = get_sim(L);
    if (!sim || sim->current_command_source() == sim::kEngineSource) {
        lua_pushnil(L);
        return 1;
    }
    lua_pushnumber(L, static_cast<lua_Number>(sim->current_command_source()) + 1);
    return 1;
}

/// SetCommandSource(army, source, valid): FAF's (its exe patch
/// SimSetCommandSource), both 0-based: `army` takes `source`'s commands, or
/// no longer does. Its union and common armies share control by it.
static int l_SetCommandSource(lua_State* L) {
    auto* sim = get_sim(L);
    const lua_Number army = lua_tonumber(L, 1);
    const lua_Number source = lua_tonumber(L, 2);
    // (A NaN or a number out of range names no army or source)
    if (!sim || !(army >= 0 && army < 1e6) || !(source >= 0 && source < 1e6)) return 0;
    sim->set_command_source(static_cast<i32>(army), static_cast<u32>(source),
                            lua_toboolean(L, 3) != 0);
    return 0;
}

/// CheatsEnabled(): whether the game allows cheats, logging the attempt
/// either way, as Moho's does.
static int l_CheatsEnabled(lua_State* L) {
    auto* sim = get_sim(L);
    lua_pushboolean(L, sim && sim->cheats_enabled() ? 1 : 0);
    return 1;
}

/// GetCueBank(sound) -> cue, bank of a Sound{Cue=, Bank=} descriptor.
static int l_GetCueBank(lua_State* L) {
    if (!lua_istable(L, 1)) {
        lua_pushnil(L);
        lua_pushnil(L);
        return 2;
    }
    lua_pushstring(L, "Cue");
    lua_rawget(L, 1);
    lua_pushstring(L, "Bank");
    lua_rawget(L, 1);
    return 2;
}

/// SetIgnoreArmyCap(brain, bool): not Moho's. Retail's own
/// AIBrain.IgnoreArmyUnitCap calls it, where FA would fail on a nil call;
/// it does nothing here (SetIgnoreArmyUnitCap is the real exemption).
static int l_SetIgnoreArmyCap(lua_State* /*L*/) { return 0; }

/// TryCopyPose(unit, prop, bool): copy the dying unit's animation pose onto
/// its wreckage mesh. stub: cosmetic (wrecks render in the bind pose).
/// TryCopyPose(unit, prop, copyWorldTransform): the prop takes the unit's
/// current pose, so a wreck keeps the pose its unit died in. Moho copies it
/// only when both draw the same skeleton -- here, when the prop's mesh is
/// the unit's or a variant of it (its wreck) -- and otherwise does nothing.
static int l_TryCopyPose(lua_State* L) {
    auto* from = extract_entity(L, 1);
    auto* to = extract_entity(L, 2);
    auto* sim = get_sim(L);
    if (!from || !to || !sim || from->destroyed() || to->destroyed() || !from->is_unit() ||
        !to->is_prop())
        return 0;
    const auto& unit = static_cast<const sim::Unit&>(*from);
    auto& prop = static_cast<sim::Prop&>(*to);
    // "/units/x/x_mesh_wreck" -> "/units/x/x_mesh", lowercased.
    const auto base_mesh = [](std::string id) {
        std::transform(id.begin(), id.end(), id.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        for (const std::string_view variant : {"_wreck", "_build"})
            if (id.size() > variant.size() && id.ends_with(variant))
                id.resize(id.size() - variant.size());
        return id;
    };
    std::string unit_mesh = unit.mesh_override();
    if (unit_mesh.empty()) {
        auto* store = sim->blueprint_store();
        const auto* entry = store ? store->find(unit.blueprint_id()) : nullptr;
        if (!entry) return 0;
        const int top = lua_gettop(L);
        store->push_lua_table(*entry, L);
        lua_pushstring(L, "Display");
        lua_rawget(L, -2);
        if (lua_istable(L, -1)) {
            lua_pushstring(L, "MeshBlueprint");
            lua_rawget(L, -2);
            if (lua_type(L, -1) == LUA_TSTRING) unit_mesh = lua_tostring(L, -1);
        }
        lua_settop(L, top);
    }
    if (unit_mesh.empty() || prop.mesh_override().empty() ||
        base_mesh(prop.mesh_override()) != base_mesh(unit_mesh))
        return 0;
    prop.set_pose(unit.animated_bone_matrices());
    if (lua_toboolean(L, 3)) {
        prop.set_position(unit.position());
        prop.set_orientation(unit.orientation());
    }
    return 0;
}

/// NotifyUpgrade(from, to): defined with the army transfers below.
static int l_NotifyUpgrade(lua_State* L);

/// IssueFactoryAssist(units, factory): assist a factory == guard it.
static int l_IssueFactoryAssist(lua_State* L);

// ====================================================================
// Asset prefetch sets (retail simInit.lua: Prefetcher = CreatePrefetchSet())
// ====================================================================
// In Moho a prefetch set asks the resource streamer to preload models,
// animations and textures. It is a loading hint with no sim-visible effect,
// so the object accepts requests and does nothing; the renderer's own async
// texture cache covers the latency. Methods: Update(set), Reset().

static int prefetch_accept(lua_State* /*L*/) { return 0; }

static int l_CreatePrefetchSet(lua_State* L) {
    lua_newtable(L);
    lua_pushstring(L, "__osc_prefetch_mt");
    lua_rawget(L, LUA_REGISTRYINDEX);
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        lua_newtable(L); // metatable; also serves as the method table
        lua_pushstring(L, "__index");
        lua_pushvalue(L, -2);
        lua_rawset(L, -3);
        for (const char* method : {"Update", "Reset"}) {
            lua_pushstring(L, method);
            lua_pushcfunction(L, prefetch_accept);
            lua_rawset(L, -3);
        }
        lua_pushstring(L, "__osc_prefetch_mt");
        lua_pushvalue(L, -2);
        lua_rawset(L, LUA_REGISTRYINDEX);
    }
    lua_setmetatable(L, -2);
    return 1;
}

void register_prefetch_bindings(LuaState& state) {
    state.register_function("CreatePrefetchSet", l_CreatePrefetchSet);
}

static int l_ParseEntityCategory(lua_State* L); // defined with the category helpers

/// The user state's ParseEntityCategory: the sim's, but one argument and a
/// session first, as Moho's user version parses with the session's rules
/// (faf-re cfunc_ParseEntityCategoryUserL).
static int l_ui_ParseEntityCategory(lua_State* L) {
    if (lua_gettop(L) != 1)
        return arg_count_error(L, "parse a string to generate a new entity category", 1,
                               lua_gettop(L));
    if (!session_active(L)) return luaL_error(L, "ParseEntityCategory: no session loaded");
    return l_ParseEntityCategory(L);
}

static int l_EntityCategoryEmpty(lua_State* L);

void register_category_bindings(LuaState& state) {
    setup_categories(state.raw());
    state.register_function("ParseEntityCategory", l_ui_ParseEntityCategory);
    state.register_function("EntityCategoryEmpty", l_EntityCategoryEmpty);
}

// ====================================================================
// IEffect creation helpers
// ====================================================================

/// Extract Entity* from a Lua arg (table with _c_object lightuserdata).
static sim::Entity* effect_check_entity(lua_State* L, int idx) {
    CObjectFields f;
    if (!osc_get_cobject(L, idx, f) || f.c_unit != nullptr) return nullptr;
    return static_cast<sim::Entity*>(f.c_object);
}

/// A bone argument to an effect function: a bone name (as retail scripts
/// mostly pass), an index, or nil. Unknown names and nil give `fallback`.
static i32 effect_bone_arg(lua_State* L, int idx, const sim::Entity* entity, i32 fallback) {
    const int tt = lua_type(L, idx);
    if (tt == LUA_TNUMBER) return static_cast<i32>(lua_tonumber(L, idx));
    if (tt == LUA_TSTRING && entity && entity->bone_data()) {
        const auto* bd = entity->bone_data();
        const char* name = nullptr;
        size_t len = 0;
        if (const void* ts = lua_string_identity(L, idx, &name, &len)) {
            struct EffectBoneCache {
                struct Slot {
                    const sim::BoneData* bd = nullptr;
                    const void* ts = nullptr;
                    i32 bone = -1;
                };
                const void* reg_key = nullptr;
                u64 gc_epoch = 0;
                std::array<Slot, 64> slots{};
            };
            thread_local EffectBoneCache cache;
            const void* rk = lua_topointer(L, LUA_REGISTRYINDEX);
            const u64 ep = osc_lua_gc_epoch(L);
            if (cache.reg_key != rk || cache.gc_epoch != ep) {
                cache.slots.fill({});
                cache.reg_key = rk;
                cache.gc_epoch = ep;
            }
            const auto h = (reinterpret_cast<std::uintptr_t>(bd) >> 5u) ^
                           (reinterpret_cast<std::uintptr_t>(ts) >> 4u);
            auto& slot = cache.slots[(h ^ (h >> 6u)) & 63u];
            if (slot.bd == bd && slot.ts == ts) {
                return slot.bone >= 0 ? slot.bone : fallback;
            }
            const i32 bone = name ? bd->find_bone(std::string_view(name, len)) : -1;
            slot = {bd, ts, bone};
            return bone >= 0 ? bone : fallback;
        }
        const char* raw = lua_tostring(L, idx);
        const i32 bone = raw ? bd->find_bone(std::string_view(raw, lua_strlen(L, idx))) : -1;
        return bone >= 0 ? bone : fallback;
    }
    return fallback;
}

/// Push an effect's Lua table (with __osc_ieffect_mt). It names its effect
/// by id, resolved through the registry on every call: the registry frees
/// destroyed effects while scripts still hold the handles. Each effect has
/// one table, which the effect keeps alive until it is freed, as Moho's C++
/// object holds its Lua object: scripts keep effects in trash bags, which
/// are weak tables, and a handle collected from one was never destroyed
/// through it (a builder's build beams outlived the build).
static void push_ieffect_table(lua_State* L, sim::IEffect* fx) {
    if (fx->lua_table_ref() >= 0) {
        lua_rawgeti(L, LUA_REGISTRYINDEX, fx->lua_table_ref());
        return;
    }
    int ref = LUA_NOREF;
    if (lua_push_ieffect_fast_ref(L, fx->id(), &ref)) {
        if (ref == LUA_NOREF) {
            lua_pushvalue(L, -1);
            ref = luaL_ref(L, LUA_REGISTRYINDEX);
        }
        fx->set_lua_table_ref(ref);
        return;
    }
    {
        osc_createtable(L, 0, 1); // fits _c_effect_id with 0 rehashes

        lua_pushhostkey(L, LUA_HOSTKEY_EFFECT_ID, "_c_effect_id");
        lua_pushdouble(L, fx->id());
        lua_rawset(L, -3);

        // Set metatable: cached __osc_ieffect_mt in registry
        lua_pushhostkey(L, LUA_HOSTKEY_EFFECT_MT, "__osc_ieffect_mt");
        lua_rawget(L, LUA_REGISTRYINDEX);
        if (!lua_istable(L, -1)) {
            // First time: build from moho.IEffect
            lua_pop(L, 1);
            osc_createtable(L, 0, 1); // metatable

            // __index = moho.IEffect (after flattening, has all methods)
            lua_pushstring(L, "__index");
            lua_pushstring(L, "moho");
            lua_rawget(L, LUA_GLOBALSINDEX);
            if (lua_istable(L, -1)) {
                lua_pushstring(L, "IEffect");
                lua_rawget(L, -2);
                lua_remove(L, -2); // remove moho table
            }
            if (!lua_istable(L, -1)) {
                // moho.IEffect not available yet — use dummy __index
                lua_pop(L, 1);
                lua_pushcfunction(L, [](lua_State* Ls) -> int {
                    lua_pushvalue(Ls, 1);
                    return 1;
                });
            }
            lua_rawset(L, -3); // mt.__index = moho.IEffect or dummy

            // Cache it
            lua_pushhostkey(L, LUA_HOSTKEY_EFFECT_MT, "__osc_ieffect_mt");
            lua_pushvalue(L, -2);
            lua_rawset(L, LUA_REGISTRYINDEX);
        }
        lua_setmetatable(L, -2);
    }
    lua_pushvalue(L, -1);
    fx->set_lua_table_ref(luaL_ref(L, LUA_REGISTRYINDEX));
}

/// Look up (and lazily cache) an effect blueprint entry by raw Lua string arg.
/// Zero heap allocations on cache hit; validates against BlueprintStore once.
static sim::IEffectRegistry::CachedEffectBlueprint&
cached_effect_blueprint(sim::SimState& sim, std::string_view raw_path) {
    const auto* store = sim.blueprint_store();
    return sim.effect_registry().effect_blueprint_cache_entry(raw_path, store,
                                                              store ? store->total_count() : 0);
}

static bool effect_blueprint_exists_entry(sim::SimState& sim,
                                          sim::IEffectRegistry::CachedEffectBlueprint& entry,
                                          std::string_view raw_path,
                                          blueprints::BlueprintType type) {
    const auto* store = sim.blueprint_store();
    if (type == blueprints::BlueprintType::Emitter) {
        if (!entry.emitter_checked) {
            entry.emitter_checked = true;
            if (store && store->find_effect(raw_path, type)) entry.valid_mask |= 1u;
        }
        return (entry.valid_mask & 1u) != 0;
    }
    if (type == blueprints::BlueprintType::Beam) {
        if (!entry.beam_checked) {
            entry.beam_checked = true;
            if (store && store->find_effect(raw_path, type)) entry.valid_mask |= 2u;
        }
        return (entry.valid_mask & 2u) != 0;
    }
    if (type == blueprints::BlueprintType::TrailEmitter) {
        if (!entry.trail_checked) {
            entry.trail_checked = true;
            if (store && store->find_effect(raw_path, type)) entry.valid_mask |= 4u;
        }
        return (entry.valid_mask & 4u) != 0;
    }
    return store && store->find_effect(raw_path, type);
}

static bool
effect_blueprint_exists_ts(lua_State* L, sim::SimState& sim, const void* ts_ptr,
                           std::string_view raw_path, blueprints::BlueprintType type,
                           sim::IEffectRegistry::CachedEffectBlueprint** out_entry = nullptr) {
    const auto* store = sim.blueprint_store();
    auto& entry = sim.effect_registry().effect_blueprint_cache_entry_ts(
        ts_ptr, raw_path, osc_lua_gc_epoch(L), store, store ? store->total_count() : 0);
    if (out_entry) *out_entry = &entry;
    return effect_blueprint_exists_entry(sim, entry, raw_path, type);
}

static std::optional<f64>
emitter_lifetime_cached(lua_State* L, sim::SimState& sim,
                        sim::IEffectRegistry::CachedEffectBlueprint& entry) {
    if (!entry.lifetime_checked) {
        entry.lifetime_checked = true;
        const std::string& path = entry.interned_path.str();
        entry.emitter_lifetime =
            sim.effect_registry().blueprint_lifetime(path, [&]() -> std::optional<f64> {
                auto* store = sim.blueprint_store();
                const auto* bp =
                    store ? store->find_effect(path, blueprints::BlueprintType::Emitter) : nullptr;
                if (!bp) return std::nullopt;
                store->push_lua_table(*bp, L);
                lua_pushstring(L, "Lifetime");
                lua_rawget(L, -2);
                const f64 lifetime = lua_type(L, -1) == LUA_TNUMBER ? lua_tonumber(L, -1) : 0.0;
                lua_pop(L, 2);
                return lifetime;
            });
    }
    return entry.emitter_lifetime;
}

/// An emitter made now ends when its blueprint's Lifetime runs out (see
/// sim::emitter_life_ticks). Without this, every muzzle flash and explosion
/// stayed in the registry for the rest of the game: 388,000 effects by tick
/// 16,000 of a four-AI game, walked three times a tick. One without an
/// emitter blueprint (a beam; Moho makes no emitter for an unknown one) runs
/// until it is destroyed or its entity goes.
static void time_emitter(lua_State* L, sim::SimState& sim, sim::IEffect& fx,
                         sim::IEffectRegistry::CachedEffectBlueprint* cached = nullptr) {
    fx.set_created_tick(sim.tick_count());
    auto& entry = cached ? *cached : cached_effect_blueprint(sim, fx.blueprint_path());
    const std::optional<f64> lifetime = emitter_lifetime_cached(L, sim, entry);
    fx.set_has_emitter_blueprint(lifetime.has_value());
    fx.end_after(lifetime.value_or(-1.0), sim::SimState::SECONDS_PER_TICK);
}

/// Moho: CEffectManagerImpl::CreateEmitter and CreateTrail warn; cfunc_CreateBeamEmitterL errors.
static bool unknown_effect(lua_State* L, sim::SimState& sim, int idx,
                           blueprints::BlueprintType type, const char* kind,
                           sim::IEffectRegistry::CachedEffectBlueprint** out_entry = nullptr) {
    const char* name = nullptr;
    size_t len = 0;
    const void* ts = lua_string_identity(L, idx, &name, &len);
    if (!ts) {
        name = lua_tostring(L, idx);
        if (!name) {
            if (out_entry) *out_entry = nullptr;
            return false;
        }
        len = lua_strlen(L, idx);
    }
    const std::string_view sv(name, len);
    if (effect_blueprint_exists_ts(L, sim, ts, sv, type, out_entry)) {
        return false;
    }
    spdlog::warn("Failed to create {} as you passed in an invalid blueprint name {}.", kind, name);
    return true;
}

static sim::IEffectRegistry::CachedEffectBlueprint* check_beam_name(lua_State* L,
                                                                    sim::SimState& sim, int idx) {
    const char* name = nullptr;
    size_t len = 0;
    const void* ts = lua_string_identity(L, idx, &name, &len);
    if (!ts) {
        name = luaL_checklstring(L, idx, &len);
    }
    sim::IEffectRegistry::CachedEffectBlueprint* entry = nullptr;
    if (!effect_blueprint_exists_ts(L, sim, ts, std::string_view(name, len),
                                    blueprints::BlueprintType::Beam, &entry)) {
        luaL_error(L, "Unknown beam kind: %s", name);
    }
    return entry;
}

// CreateEmitterAtEntity(entity, army, blueprintPath): an emitter where the
// entity is, not attached to it.
// Where an At-emitter is made: its entity's bone as it is now (M214c; the
// entity itself for a bone it doesn't have, or one that isn't a unit). It
// stays there, as Moho's emitter keeps the matrix it was made with.
static void frame_at(sim::IEffect& fx, const sim::Entity* entity, i32 bone) {
    if (!entity) return;
    if (entity->is_unit()) {
        const auto& unit = static_cast<const sim::Unit&>(*entity);
        if (const auto* bd = unit.bone_data(); bd && bd->is_valid(bone)) {
            const sim::BonePose pose = unit.bone_world_transform(bone);
            fx.set_frame(pose.position, pose.rotation);
        } else {
            fx.set_frame(unit.pending_position(), unit.pending_orientation());
        }
        return;
    }
    fx.set_frame(entity->position(), entity->orientation());
}

static int l_CreateEmitterAtEntity(lua_State* L) {
    auto* sim = get_sim(L);
    if (!sim) { lua_pushnil(L); return 1; }
    auto* entity = effect_check_entity(L, 1);
    const i32 army = static_cast<i32>(luaL_optnumber(L, 2, 0));
    sim::IEffectRegistry::CachedEffectBlueprint* cached = nullptr;
    if (unknown_effect(L, *sim, 3, blueprints::BlueprintType::Emitter, "emitter", &cached)) {
        return 0;
    }
    auto* fx = sim->effect_registry().create();
    fx->set_type(sim::EffectType::EMITTER_AT_ENTITY);
    fx->set_entity_id(entity ? entity->entity_id() : sim::EntityId());
    fx->set_army(army);
    if (cached) fx->set_blueprint_path(cached->interned_path);
    else fx->set_blueprint_path(luaL_optstring(L, 3, ""));
    frame_at(*fx, entity, -1);
    time_emitter(L, *sim, *fx, cached);
    push_ieffect_table(L, fx);
    return 1;
}

// CreateEmitterOnEntity(entity, army, blueprintPath): an emitter attached to
// the entity, which it follows and goes with -- a projectile's trail, whose
// emitter emits on (Moho: "creates an emitter on an object and attaches the
// emitter to it"). As an at-entity emitter, every trail outlived its shot.
static int l_CreateEmitterOnEntity(lua_State* L) {
    auto* sim = get_sim(L);
    if (!sim) {
        lua_pushnil(L);
        return 1;
    }
    auto* entity = effect_check_entity(L, 1);
    const i32 army = static_cast<i32>(luaL_optnumber(L, 2, 0));
    sim::IEffectRegistry::CachedEffectBlueprint* cached = nullptr;
    if (unknown_effect(L, *sim, 3, blueprints::BlueprintType::Emitter, "emitter", &cached)) {
        return 0;
    }
    auto* fx = sim->effect_registry().create();
    fx->set_type(sim::EffectType::ATTACHED_EMITTER);
    fx->set_entity_id(entity ? entity->entity_id() : sim::EntityId());
    fx->set_army(army);
    if (cached) fx->set_blueprint_path(cached->interned_path);
    else fx->set_blueprint_path(luaL_optstring(L, 3, ""));
    time_emitter(L, *sim, *fx, cached);
    push_ieffect_table(L, fx);
    return 1;
}

// CreateEmitterAtBone(entity, boneIndex, army, blueprintPath)
static int l_CreateEmitterAtBone(lua_State* L) {
    auto* sim = get_sim(L);
    if (!sim) { lua_pushnil(L); return 1; }
    auto* entity = effect_check_entity(L, 1);
    const i32 bone = effect_bone_arg(L, 2, entity, -1);
    const i32 army = static_cast<i32>(luaL_optnumber(L, 3, 0));
    sim::IEffectRegistry::CachedEffectBlueprint* cached = nullptr;
    if (unknown_effect(L, *sim, 4, blueprints::BlueprintType::Emitter, "emitter", &cached)) {
        return 0;
    }
    auto* fx = sim->effect_registry().create();
    fx->set_type(sim::EffectType::EMITTER_AT_BONE);
    fx->set_entity_id(entity ? entity->entity_id() : sim::EntityId());
    fx->set_bone_index(bone);
    fx->set_army(army);
    if (cached) fx->set_blueprint_path(cached->interned_path);
    else fx->set_blueprint_path(luaL_optstring(L, 4, ""));
    frame_at(*fx, entity, bone);
    time_emitter(L, *sim, *fx, cached);
    push_ieffect_table(L, fx);
    return 1;
}

// CreateAttachedEmitter / CreateBeamEmitterOnEntity(entity, boneIndex, army, blueprintPath)
static int create_attached_emitter(lua_State* L, bool beam) {
    auto* sim = get_sim(L);
    if (!sim) { lua_pushnil(L); return 1; }
    auto* entity = effect_check_entity(L, 1);
    const i32 bone = effect_bone_arg(L, 2, entity, -1);
    const i32 army = static_cast<i32>(luaL_optnumber(L, 3, 0));
    sim::IEffectRegistry::CachedEffectBlueprint* cached = nullptr;
    if (beam) {
        cached = check_beam_name(L, *sim, 4);
    } else if (unknown_effect(L, *sim, 4, blueprints::BlueprintType::Emitter, "emitter", &cached)) {
        return 0;
    }
    auto* fx = sim->effect_registry().create();
    fx->set_type(sim::EffectType::ATTACHED_EMITTER);
    fx->set_entity_id(entity ? entity->entity_id() : sim::EntityId());
    fx->set_bone_index(bone);
    fx->set_army(army);
    if (cached) fx->set_blueprint_path(cached->interned_path);
    else fx->set_blueprint_path(luaL_optstring(L, 4, ""));
    time_emitter(L, *sim, *fx, cached);
    push_ieffect_table(L, fx);
    return 1;
}

static int l_CreateAttachedEmitter(lua_State* L) {
    return create_attached_emitter(L, false);
}

static int l_CreateBeamEmitterOnEntity(lua_State* L) {
    return create_attached_emitter(L, true);
}

// CreateTrail(entity, bone, army, blueprintPath) -> IEffect: a polytrail
// that follows the entity (projectile scripts make theirs in OnCreate). The
// handle chains like an emitter's (OffsetEmitter, SetEmitterParam, ...).
static int l_CreateTrail(lua_State* L) {
    auto* sim = get_sim(L);
    if (!sim) {
        lua_pushnil(L);
        return 1;
    }
    auto* entity = effect_check_entity(L, 1);
    const i32 bone = effect_bone_arg(L, 2, entity, -1);
    const i32 army = static_cast<i32>(luaL_optnumber(L, 3, 0));
    sim::IEffectRegistry::CachedEffectBlueprint* cached = nullptr;
    if (unknown_effect(L, *sim, 4, blueprints::BlueprintType::TrailEmitter, "trail", &cached)) {
        return 0;
    }
    auto* fx = sim->effect_registry().create();
    fx->set_type(sim::EffectType::TRAIL_EMITTER);
    fx->set_entity_id(entity ? entity->entity_id() : sim::EntityId());
    fx->set_bone_index(bone);
    fx->set_army(army);
    if (cached) fx->set_blueprint_path(cached->interned_path);
    else fx->set_blueprint_path(luaL_optstring(L, 4, ""));
    push_ieffect_table(L, fx);
    return 1;
}

// CreateBeamEmitter(blueprintPath, army)
static int l_CreateBeamEmitter(lua_State* L) {
    auto* sim = get_sim(L);
    if (!sim) { lua_pushnil(L); return 1; }
    auto* cached = check_beam_name(L, *sim, 1);
    const i32 army = static_cast<i32>(luaL_optnumber(L, 2, 0));
    auto* fx = sim->effect_registry().create();
    fx->set_type(sim::EffectType::BEAM_EMITTER);
    fx->set_army(army);
    if (cached) fx->set_blueprint_path(cached->interned_path);
    else fx->set_blueprint_path(lua_tostring(L, 1));
    push_ieffect_table(L, fx);
    return 1;
}

// CreateAttachedBeam(entity, bone, army, length, thickness, blueprintPath)
static int l_CreateAttachedBeam(lua_State* L) {
    auto* sim = get_sim(L);
    if (!sim) { lua_pushnil(L); return 1; }
    auto* entity = effect_check_entity(L, 1);
    i32 bone = effect_bone_arg(L, 2, entity, -1);
    i32 army = static_cast<i32>(luaL_optnumber(L, 3, 0));
    // length and thickness at args 4,5 stored as params for future rendering
    const char* bp = luaL_optstring(L, 6, "");
    auto* fx = sim->effect_registry().create();
    fx->set_type(sim::EffectType::ATTACHED_BEAM);
    fx->set_entity_id(entity ? entity->entity_id() : sim::EntityId());
    fx->set_bone_index(bone);
    fx->set_army(army);
    fx->set_blueprint_path(bp);
    fx->set_param("LENGTH", luaL_optnumber(L, 4, 1.0));
    fx->set_param("THICKNESS", luaL_optnumber(L, 5, 0.1));
    push_ieffect_table(L, fx);
    return 1;
}

// AttachBeamToEntity(emitter, entity, bone, army) → emitter (modified in place)
static int l_AttachBeamToEntity(lua_State* L) {
    // arg1 = emitter (IEffect table), arg2 = entity, arg3 = bone, arg4 = army
    u32 id = 0;
    if (lua_get_effect_id(L, 1, &id)) {
        auto* sim = get_sim(L);
        auto* fx = sim ? sim->effect_registry().find(id) : nullptr;
        if (fx) {
            auto* entity = effect_check_entity(L, 2);
            fx->set_entity_id(entity ? entity->entity_id() : sim::EntityId());
            fx->set_bone_index(effect_bone_arg(L, 3, entity, -1));
        }
    }
    lua_pushvalue(L, 1); // return emitter
    return 1;
}

// AttachBeamEntityToEntity(startEntity, startBone, endEntity, endBone, army, bp)
// Also used as CreateBeamEntityToEntity
static int l_AttachBeamEntityToEntity(lua_State* L) {
    auto* sim = get_sim(L);
    if (!sim) { lua_pushnil(L); return 1; }
    auto* start_ent = effect_check_entity(L, 1);
    const i32 start_bone = effect_bone_arg(L, 2, start_ent, -1);
    auto* end_ent = effect_check_entity(L, 3);
    const i32 end_bone = effect_bone_arg(L, 4, end_ent, -1);
    const i32 army = static_cast<i32>(luaL_optnumber(L, 5, 0));
    auto* cached = check_beam_name(L, *sim, 6);
    auto* fx = sim->effect_registry().create();
    fx->set_type(sim::EffectType::BEAM_ENTITY_TO_ENTITY);
    fx->set_entity_id(start_ent ? start_ent->entity_id() : sim::EntityId());
    fx->set_bone_index(start_bone);
    fx->set_target_entity_id(end_ent ? end_ent->entity_id() : sim::EntityId());
    fx->set_target_bone_index(end_bone);
    fx->set_army(army);
    if (cached) fx->set_blueprint_path(cached->interned_path);
    else fx->set_blueprint_path(lua_tostring(L, 6));
    push_ieffect_table(L, fx);
    return 1;
}

// cfunc_CreateLightParticleL, CEffectManagerImpl::CreateLightParticle
static int create_light_particle(lua_State* L, sim::EffectType type) {
    auto* sim = get_sim(L);
    if (!sim) {
        return 0;
    }
    auto* entity = effect_check_entity(L, 1);
    const std::string ramp = luaL_optstring(L, 7, "");
    if (!entity || ramp.empty()) {
        return 0;
    }
    const std::string glow = luaL_optstring(L, 6, "");
    f32 size = static_cast<f32>(luaL_optnumber(L, 4, 1.0));
    f32 duration = static_cast<f32>(luaL_optnumber(L, 5, 1.0));
    auto* fx = sim->effect_registry().create();
    fx->set_type(type);
    fx->set_entity_id(entity->entity_id());
    fx->set_bone_index(effect_bone_arg(L, 2, entity, -1));
    fx->set_army(static_cast<i32>(luaL_optnumber(L, 3, 0)));
    fx->set_light_size(size);
    fx->set_light_duration(duration);
    fx->set_glow_texture(glow.empty() ? std::string("/textures/particles/beam_white_01.dds")
                                      : "/textures/particles/" + glow + ".dds");
    fx->set_ramp_texture("/textures/particles/" + ramp + ".dds");
    frame_at(*fx, entity, fx->bone_index());
    if (duration > 0) {
        fx->set_param("LIFETIME", duration * sim::SimState::SECONDS_PER_TICK);
        fx->set_birth_time(sim->game_time());
    }
    return 0;
}

static int l_CreateLightParticle(lua_State* L) {
    return create_light_particle(L, sim::EffectType::LIGHT_PARTICLE);
}

static int l_CreateLightParticleIntel(lua_State* L) {
    return create_light_particle(L, sim::EffectType::LIGHT_PARTICLE_INTEL);
}

// Runtime decals and splats (M212c), as faf-re's cfunc_CreateDecalL,
// cfunc_CreateSplatL and cfunc_CreateSplatOnBoneL make them: each a record
// placed from its transform (sim::make_decal_spec), which armies see it
// (CDecalBuffer::CreateHandle), and its end at its removal tick.

/// A vector argument ({x, y, z} at [1..3]), or the origin.
static sim::Vector3 decal_vector_arg(lua_State* L, int idx) {
    f32 out[3];
    if (lua_read_vec3(L, idx, out)) return {out[0], out[1], out[2]};
    if (!lua_istable(L, idx)) return {};
    lua_rawgeti(L, idx, 1);
    lua_rawgeti(L, idx, 2);
    lua_rawgeti(L, idx, 3);
    const sim::Vector3 v{static_cast<f32>(lua_tonumber(L, -3)),
                         static_cast<f32>(lua_tonumber(L, -2)),
                         static_cast<f32>(lua_tonumber(L, -1))};
    lua_pop(L, 3);
    return v;
}

/// Intern an optional Lua string arg via IEffectRegistry's TString* L1 cache
/// (zero std::string malloc, zero global mutex lock on repeated splat textures).
static InternedString decal_string_arg(lua_State* L, sim::SimState& sim, int idx) {
    const char* s = nullptr;
    size_t len = 0;
    if (const void* ts = lua_string_identity(L, idx, &s, &len)) {
        return sim.effect_registry().intern_string_ts(ts, std::string_view(s, len),
                                                      osc_lua_gc_epoch(L));
    }
    const char* raw = luaL_optstring(L, idx, "");
    return raw && raw[0] != '\0' ? InternedString(raw) : InternedString{};
}

/// The effect that holds a decal or splat.
static sim::IEffect* make_decal_effect(sim::SimState& sim, sim::EffectType type,
                                       const sim::DecalSpec& spec) {
    auto& reg = sim.effect_registry();
    auto* fx = reg.create();
    fx->set_type(type);
    fx->set_army(spec.army);
    fx->set_blueprint_path(spec.texture1.value);
    fx->set_created_tick(sim.tick_count());
    if (spec.remove_tick != 0)
        fx->set_ends_at(static_cast<f64>(spec.remove_tick) * sim::SimState::SECONDS_PER_TICK);
    const u32 seen = sim.init_decal_sight(fx->id(), spec);
    fx->set_seen_by(seen);
    fx->set_decal(reg.alloc_decal_spec(spec));
    return fx;
}

/// An optional fidelity argument: 1 when nil.
static u32 decal_fidelity_arg(lua_State* L, int idx) {
    return lua_isnil(L, idx) || lua_isnone(L, idx) ? 1u : static_cast<u32>(lua_tonumber(L, idx));
}

// CreateDecal(position, heading, tex1, tex2, type, sizeX, sizeZ, lod,
// duration, army[, fidelity]) -> its handle
static int l_CreateDecal(lua_State* L) {
    auto* sim = get_sim(L);
    if (!sim) { lua_pushnil(L); return 1; }
    sim::DecalSpec spec = sim::make_decal_spec(
        decal_vector_arg(L, 1), sim::heading_quaternion(static_cast<f32>(luaL_optnumber(L, 2, 0))),
        static_cast<f32>(luaL_optnumber(L, 6, 1)), static_cast<f32>(luaL_optnumber(L, 7, 1)),
        static_cast<f32>(luaL_optnumber(L, 9, 0)), sim->tick_count());
    spec.texture1 = decal_string_arg(L, *sim, 3);
    spec.texture2 = decal_string_arg(L, *sim, 4);
    spec.type = decal_string_arg(L, *sim, 5);
    spec.lod = static_cast<f32>(luaL_optnumber(L, 8, 0));
    spec.army = army_index(L, 10, sim);
    spec.fidelity = decal_fidelity_arg(L, 11);
    push_ieffect_table(L, make_decal_effect(*sim, sim::EffectType::DECAL, spec));
    return 1;
}

// CreateSplat(position, heading, texture, sizeX, sizeZ, lod, duration,
// army[, fidelity]): returns nothing
static int l_CreateSplat(lua_State* L) {
    auto* sim = get_sim(L);
    if (!sim) return 0;
    sim::DecalSpec spec = sim::make_decal_spec(
        decal_vector_arg(L, 1), sim::heading_quaternion(static_cast<f32>(luaL_optnumber(L, 2, 0))),
        static_cast<f32>(luaL_optnumber(L, 4, 1)), static_cast<f32>(luaL_optnumber(L, 5, 1)),
        static_cast<f32>(luaL_optnumber(L, 7, 0)), sim->tick_count());
    spec.splat = true;
    spec.texture1 = decal_string_arg(L, *sim, 3);
    spec.lod = static_cast<f32>(luaL_optnumber(L, 6, 0));
    spec.army = army_index(L, 8, sim);
    spec.fidelity = decal_fidelity_arg(L, 9);
    (void)make_decal_effect(*sim, sim::EffectType::SPLAT, spec);
    return 0;
}

// CreateSplatOnBone(entity, offset, bone, texture, sizeX, sizeZ, lod,
// duration, army): at the bone's world transform, the offset turned by the
// bone (a tank's tread marks); returns nothing
static int l_CreateSplatOnBone(lua_State* L) {
    auto* sim = get_sim(L);
    if (!sim) return 0;
    auto* entity = effect_check_entity(L, 1);
    if (!entity) return 0;
    const sim::Vector3 offset = decal_vector_arg(L, 2);
    const i32 bone = effect_bone_arg(L, 3, entity, 0);
    sim::Vector3 position = entity->position();
    sim::Quaternion rotation = entity->orientation();
    if (entity->is_unit()) {
        const auto& unit = static_cast<const sim::Unit&>(*entity);
        if (const auto* bd = unit.bone_data(); bd && bd->is_valid(bone)) {
            const sim::BonePose pose = unit.bone_world_transform(bone);
            position = pose.position;
            rotation = pose.rotation;
        } else {
            position = unit.pending_position();
            rotation = unit.pending_orientation();
        }
    }
    const sim::Vector3 turned = sim::quat_rotate(rotation, offset);
    const sim::Vector3 centre{position.x + turned.x, position.y + turned.y, position.z + turned.z};
    sim::DecalSpec spec =
        sim::make_decal_spec(centre, rotation, static_cast<f32>(luaL_optnumber(L, 5, 1)),
                             static_cast<f32>(luaL_optnumber(L, 6, 1)),
                             static_cast<f32>(luaL_optnumber(L, 8, 0)), sim->tick_count());
    spec.splat = true;
    spec.texture1 = decal_string_arg(L, *sim, 4);
    spec.lod = static_cast<f32>(luaL_optnumber(L, 7, 0));
    spec.army = army_index(L, 9, sim);
    (void)make_decal_effect(*sim, sim::EffectType::SPLAT, spec);
    return 0;
}

// ====================================================================
// Manipulator helpers — extract unit from self, resolve bones, set metatable
// ====================================================================

/// Extract Unit* from a Lua self table (arg 1) containing _c_object.
static sim::Unit* manip_check_unit(lua_State* L, int idx = 1) {
    auto* e = static_cast<sim::Entity*>(osc_rawget_cobject(L, idx));
    if (e && e->is_unit()) return static_cast<sim::Unit*>(e);
    return nullptr;
}

/// Resolve bone argument (string name or number) → bone index. Returns 0 if
/// not found. Same logic as moho_bindings resolve_bone_index.
static i32 manip_resolve_bone(const sim::Entity* e, lua_State* L, int arg) {
    auto* bd = e->bone_data();
    if (!bd) return 0;
    if (lua_type(L, arg) == LUA_TSTRING) {
        const char* name = lua_tostring(L, arg);
        const i32 idx = name ? bd->find_bone(std::string_view(name, lua_strlen(L, arg))) : -1;
        return (idx >= 0) ? idx : 0;
    }
    if (lua_type(L, arg) == LUA_TNUMBER) {
        i32 idx = static_cast<i32>(lua_tonumber(L, arg));
        return bd->is_valid(idx) ? idx : 0;
    }
    return 0;
}

/// Set a cached metatable for a manipulator Lua table.
/// Registry key = cache_key, copies methods from moho.{moho_class_name}.
/// Also copies inherited methods from moho.manipulator_methods.
void set_manip_metatable(lua_State* L, int table_idx, const char* cache_key,
                         const char* moho_class_name) {
    lua_pushstring(L, cache_key);
    lua_rawget(L, LUA_REGISTRYINDEX);
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        lua_newtable(L); // mt
        int mt_idx = lua_gettop(L);

        // mt.__index = mt (self-referencing for method lookup)
        lua_pushstring(L, "__index");
        lua_pushvalue(L, mt_idx);
        lua_rawset(L, mt_idx);

        // Copy methods from moho.{class_name} and moho.manipulator_methods
        lua_pushstring(L, "moho");
        lua_rawget(L, LUA_GLOBALSINDEX);
        if (lua_istable(L, -1)) {
            int moho_idx = lua_gettop(L);

            // Copy base manipulator_methods first
            lua_pushstring(L, "manipulator_methods");
            lua_rawget(L, moho_idx);
            if (lua_istable(L, -1)) {
                lua_pushnil(L);
                while (lua_next(L, -2) != 0) {
                    lua_pushvalue(L, -2); // key
                    lua_pushvalue(L, -2); // value
                    lua_rawset(L, mt_idx);
                    lua_pop(L, 1); // pop value, keep key
                }
            }
            lua_pop(L, 1); // manipulator_methods

            // Copy specialized methods (override base where needed)
            lua_pushstring(L, moho_class_name);
            lua_rawget(L, moho_idx);
            if (lua_istable(L, -1)) {
                lua_pushnil(L);
                while (lua_next(L, -2) != 0) {
                    lua_pushvalue(L, -2);
                    lua_pushvalue(L, -2);
                    lua_rawset(L, mt_idx);
                    lua_pop(L, 1);
                }
            }
            lua_pop(L, 1); // class table
        }
        lua_pop(L, 1); // moho

        // Cache in registry
        lua_pushstring(L, cache_key);
        lua_pushvalue(L, mt_idx);
        lua_rawset(L, LUA_REGISTRYINDEX);
    }
    lua_setmetatable(L, table_idx);

    // Let the manipulator detach this table when it is freed.
    auto* manip = static_cast<sim::Manipulator*>(osc_rawget_cobject(L, table_idx));
    if (manip && manip->lua_table_ref() < 0) {
        lua_pushvalue(L, table_idx);
        manip->set_lua_table_ref(luaL_ref(L, LUA_REGISTRYINDEX));
    }
}

static bool parse_rotator_axis(const char* text, sim::Vector3& axis) {
    if (*text == '+') {
        ++text;
    }
    f32 sign = 1.0f;
    if (*text == '-') {
        sign = -1.0f;
        ++text;
    }
    if (text[0] == '\0' || text[1] != '\0') {
        return false;
    }
    axis = {0.0f, 0.0f, 0.0f};
    switch (text[0]) {
    case 'x':
    case 'X': axis.x = sign; return true;
    case 'y':
    case 'Y': axis.y = sign; return true;
    case 'z':
    case 'Z': axis.z = sign; return true;
    default: return false;
    }
}

// ====================================================================
// CreateRotator(unit, bone, axis, goal, speed [, accel [, targetSpeed]])
// ====================================================================
static int l_CreateRotator(lua_State* L) {
    auto* unit = manip_check_unit(L, 1);
    if (!unit) return stub_dummy_object(L);

    i32 bone = manip_resolve_bone(unit, L, 2);

    const char* axis_text = luaL_checkstring(L, 3);
    sim::Vector3 axis{};
    if (!parse_rotator_axis(axis_text, axis)) {
        return luaL_error(L,
                          "CreateRotator: Invalid axis, should be \"[+|-]x\", \"[+|-]y\", or "
                          "\"[+|-]z\" but got \"%s\".",
                          axis_text);
    }

    auto manip = std::make_unique<sim::RotateManipulator>();
    manip->set_bone_index(bone);
    manip->set_axis(axis);

    // arg 4 = goal (nil for continuous), arg 5 = speed
    if (lua_type(L, 4) == LUA_TNUMBER) {
        manip->set_goal(static_cast<f32>(lua_tonumber(L, 4)));
        manip->set_speed(std::numeric_limits<f32>::infinity());
    }
    if (lua_type(L, 5) == LUA_TNUMBER) {
        manip->set_speed(static_cast<f32>(lua_tonumber(L, 5)));
    }
    if (lua_type(L, 6) == LUA_TNUMBER) {
        manip->set_accel(static_cast<f32>(lua_tonumber(L, 6)));
    }
    if (lua_type(L, 7) == LUA_TNUMBER) {
        manip->set_target_speed(static_cast<f32>(lua_tonumber(L, 7)));
    }

    auto* raw = unit->add_manipulator(std::move(manip));

    // Create Lua table with _c_object
    lua_newtable(L);
    int tbl = lua_gettop(L);
    sim::push_key(L, sim::LuaKey::CObject);
    lua_pushlightuserdata(L, raw);
    lua_rawset(L, tbl);

    set_manip_metatable(L, tbl, "__osc_rotate_mt", "RotateManipulator");
    return 1;
}

// ====================================================================
// CreateAnimator(unit [, bindGoalUnit])
// ====================================================================
static int l_CreateAnimator(lua_State* L) {
    auto* unit = manip_check_unit(L, 1);
    if (!unit) return stub_dummy_object(L);

    auto manip = std::make_unique<sim::AnimManipulator>();
    manip->set_motion_scaled(lua_gettop(L) > 1 && lua_toboolean(L, 2) != 0);
    auto* raw = unit->add_manipulator(std::move(manip));

    lua_newtable(L);
    int tbl = lua_gettop(L);
    sim::push_key(L, sim::LuaKey::CObject);
    lua_pushlightuserdata(L, raw);
    lua_rawset(L, tbl);

    set_manip_metatable(L, tbl, "__osc_anim_mt", "AnimationManipulator");
    return 1;
}

// ====================================================================
// CreateSlider(unit, bone [, goalX, goalY, goalZ [, speed [, worldUnits]]])
// ====================================================================
static int l_CreateSlider(lua_State* L) {
    auto* unit = manip_check_unit(L, 1);
    if (!unit) return stub_dummy_object(L);

    i32 bone = manip_resolve_bone(unit, L, 2);

    auto manip = std::make_unique<sim::SlideManipulator>();
    manip->set_bone_index(bone);
    manip->set_owner(unit);

    if (lua_gettop(L) >= 7) {
        manip->set_world_units(lua_toboolean(L, 7) != 0);
    }
    if (lua_type(L, 3) == LUA_TNUMBER &&
        lua_type(L, 4) == LUA_TNUMBER &&
        lua_type(L, 5) == LUA_TNUMBER) {
        manip->set_goal(static_cast<f32>(lua_tonumber(L, 3)),
                         static_cast<f32>(lua_tonumber(L, 4)),
                         static_cast<f32>(lua_tonumber(L, 5)));
    }
    if (lua_type(L, 6) == LUA_TNUMBER) {
        manip->set_speed(static_cast<f32>(lua_tonumber(L, 6)));
    }

    auto* raw = unit->add_manipulator(std::move(manip));

    lua_newtable(L);
    int tbl = lua_gettop(L);
    sim::push_key(L, sim::LuaKey::CObject);
    lua_pushlightuserdata(L, raw);
    lua_rawset(L, tbl);

    set_manip_metatable(L, tbl, "__osc_slide_mt", "SlideManipulator");
    return 1;
}

// ====================================================================
// CreateAimController(weapon_or_unit, name, yawBone [, pitchBone, muzzleBone])
// ====================================================================
static int l_CreateAimController(lua_State* L) {
    // arg 1 can be either a weapon table or a unit table
    sim::Unit* unit = nullptr;
    sim::Weapon* weapon = nullptr;
    CObjectFields f;
    if (osc_get_cobject(L, 1, f)) {
        // A weapon table stores its owner in _c_unit (its _c_object is a
        // Weapon*, which must never be treated as an Entity*); a unit table
        // has only _c_object.
        if (f.c_unit != nullptr) {
            unit = static_cast<sim::Unit*>(f.c_unit);
            weapon = static_cast<sim::Weapon*>(f.c_object);
        } else {
            auto* ent = static_cast<sim::Entity*>(f.c_object);
            if (ent && ent->is_unit()) unit = static_cast<sim::Unit*>(ent);
        }
    }

    if (!unit) return stub_dummy_object(L);

    auto manip = std::make_unique<sim::AimManipulator>();

    // arg 2 = the label: OnStartTracking's argument, SetFireControl's key.
    // A weapon's controllers aim for it (Weapon::update_aim).
    if (weapon) {
        manip->set_weapon(weapon->weapon_index,
                          lua_type(L, 2) == LUA_TSTRING ? lua_tostring(L, 2) : "");
        manip->set_yaw_only_on_target(weapon->yaw_only_on_target);
        manip->set_aims_straight_on_disable(weapon->aims_straight_on_disable);
    }
    const i32 yaw_bone = lua_gettop(L) >= 3 ? manip_resolve_bone(unit, L, 3) : -1;
    const i32 pitch_bone = lua_gettop(L) >= 4 ? manip_resolve_bone(unit, L, 4) : -1;
    const i32 muzzle_bone = lua_gettop(L) >= 5 ? manip_resolve_bone(unit, L, 5) : -1;
    manip->set_yaw_bone(yaw_bone);
    manip->set_pitch_bone(pitch_bone);
    manip->set_muzzle_bone(muzzle_bone);
    if (weapon) {
        weapon->aim_bone = muzzle_bone >= 0 ? muzzle_bone : pitch_bone >= 0 ? pitch_bone : yaw_bone;
    }

    auto* raw = unit->add_manipulator(std::move(manip));

    lua_newtable(L);
    int tbl = lua_gettop(L);
    sim::push_key(L, sim::LuaKey::CObject);
    lua_pushlightuserdata(L, raw);
    lua_rawset(L, tbl);

    set_manip_metatable(L, tbl, "__osc_aim_mt", "AimManipulator");
    return 1;
}

// ====================================================================
// CreateBuilderArmController(unit, yawBone, pitchBone, aimBone)
// ====================================================================
static int l_CreateBuilderArmController(lua_State* L) {
    auto* unit = manip_check_unit(L, 1);
    if (!unit) return stub_dummy_object(L);

    auto manip = std::make_unique<sim::AimManipulator>();
    manip->set_builder_arm(true);
    manip->set_yaw_only_on_target(true);
    unit->set_builder_on_target(false);

    // arg 2 = yawBone
    if (lua_gettop(L) >= 2) {
        manip->set_yaw_bone(manip_resolve_bone(unit, L, 2));
    }
    // arg 3 = pitchBone
    if (lua_gettop(L) >= 3) {
        manip->set_pitch_bone(manip_resolve_bone(unit, L, 3));
    }
    // arg 4 = aimBone (used as muzzle reference)
    if (lua_gettop(L) >= 4) {
        manip->set_muzzle_bone(manip_resolve_bone(unit, L, 4));
    }

    auto* raw = unit->add_manipulator(std::move(manip));
    static_cast<sim::AimManipulator*>(raw)->note_pose();

    lua_newtable(L);
    int tbl = lua_gettop(L);
    sim::push_key(L, sim::LuaKey::CObject);
    lua_pushlightuserdata(L, raw);
    lua_rawset(L, tbl);

    // Use AimManipulator metatable — has SetAimingArc, SetPrecedence, etc.
    set_manip_metatable(L, tbl, "__osc_aim_mt", "AimManipulator");
    return 1;
}

// ====================================================================
// CreateCollisionDetector(unit) -> collision detector manipulator
// ====================================================================
static int l_CreateCollisionDetector(lua_State* L) {
    auto* unit = manip_check_unit(L, 1);
    if (!unit) return stub_dummy_object(L);

    // Made disabled, as Moho's: retail's units enable theirs as they move.
    auto manip = std::make_unique<sim::CollisionDetectorManipulator>();
    manip->set_enabled(false);
    auto* raw = unit->add_manipulator(std::move(manip));

    lua_newtable(L);
    int tbl = lua_gettop(L);
    sim::push_key(L, sim::LuaKey::CObject);
    lua_pushlightuserdata(L, raw);
    lua_rawset(L, tbl);

    set_manip_metatable(L, tbl, "__osc_coldet_mt", "CollisionManipulator");
    return 1;
}

// ====================================================================
// CreateFootPlantController(unit, footBone, kneeBone, hipBone,
//                           straightLegs, maxFootFall) -> manipulator
// ====================================================================
static int l_CreateFootPlantController(lua_State* L) {
    auto* unit = manip_check_unit(L, 1);
    if (!unit) return stub_dummy_object(L);

    auto manip = std::make_unique<sim::FootPlantManipulator>();
    if (lua_gettop(L) >= 2) manip->set_foot_bone(manip_resolve_bone(unit, L, 2));
    if (lua_gettop(L) >= 3) manip->set_knee_bone(manip_resolve_bone(unit, L, 3));
    if (lua_gettop(L) >= 4) manip->set_hip_bone(manip_resolve_bone(unit, L, 4));
    if (lua_gettop(L) >= 5) manip->set_straight_legs(lua_toboolean(L, 5) != 0);
    if (lua_gettop(L) >= 6) manip->set_max_foot_fall(static_cast<f32>(luaL_optnumber(L, 6, 0.0)));

    auto* raw = unit->add_manipulator(std::move(manip));

    lua_newtable(L);
    int tbl = lua_gettop(L);
    sim::push_key(L, sim::LuaKey::CObject);
    lua_pushlightuserdata(L, raw);
    lua_rawset(L, tbl);

    set_manip_metatable(L, tbl, "__osc_footplant_mt", "FootPlantManipulator");
    return 1;
}

// ====================================================================
// CreateSlaver(unit, slaveBone, masterBone) -> slaver manipulator
// ====================================================================
static int l_CreateSlaver(lua_State* L) {
    auto* unit = manip_check_unit(L, 1);
    if (!unit) return stub_dummy_object(L);

    auto manip = std::make_unique<sim::SlaverManipulator>();
    if (lua_gettop(L) >= 2) manip->set_slave_bone(manip_resolve_bone(unit, L, 2));
    if (lua_gettop(L) >= 3) manip->set_master_bone(manip_resolve_bone(unit, L, 3));

    auto* raw = unit->add_manipulator(std::move(manip));

    lua_newtable(L);
    int tbl = lua_gettop(L);
    sim::push_key(L, sim::LuaKey::CObject);
    lua_pushlightuserdata(L, raw);
    lua_rawset(L, tbl);

    set_manip_metatable(L, tbl, "__osc_slaver_mt", "SlaveManipulator");
    return 1;
}

// ====================================================================
// CreateStorageManip(unit, bone, resource, minX, minY, minZ, maxX, maxY, maxZ)
// A bone that moves from the min offset at empty storage to the max one at
// full, for the army's MASS or ENERGY (faf-re cfunc_CreateStorageManipL).
// ====================================================================
static int l_CreateStorageManip(lua_State* L) {
    const int n = lua_gettop(L);
    if (n < 2 || n > 9)
        return arg_range_error(L,
                               "CreateStorageManip(unit, bone, resouceName, minX, minY, minZ, "
                               "maxX, maxY, maxZ)",
                               2, 9, n);
    auto* unit = manip_check_unit(L, 1);
    if (!unit) return stub_dummy_object(L);
    const i32 bone = manip_resolve_bone(unit, L, 2);
    if (lua_type(L, 3) != LUA_TSTRING) return luaL_typerror(L, 3, "string");
    const std::string resource = lua_tostring(L, 3);
    if (resource != "MASS" && resource != "ENERGY")
        return luaL_error(L, "Invalid enum value %s", resource.c_str());
    // Moho checks the offsets last to first.
    f32 offsets[6] = {};
    for (int arg = 9; arg >= 4; --arg) {
        if (lua_type(L, arg) != LUA_TNUMBER) return luaL_typerror(L, arg, "number");
        offsets[arg - 4] = static_cast<f32>(lua_tonumber(L, arg));
    }

    auto manip = std::make_unique<sim::StorageManipulator>(
        get_sim(L), resource == "MASS", sim::Vector3{offsets[0], offsets[1], offsets[2]},
        sim::Vector3{offsets[3], offsets[4], offsets[5]});
    manip->set_bone_index(bone);
    auto* raw = unit->add_manipulator(std::move(manip));

    lua_newtable(L);
    int tbl = lua_gettop(L);
    sim::push_key(L, sim::LuaKey::CObject);
    lua_pushlightuserdata(L, raw);
    lua_rawset(L, tbl);

    set_manip_metatable(L, tbl, "__osc_storage_mt", "StorageManipulator");
    return 1;
}

// ====================================================================
// CreateThrustController(unit, label, thrustBone)
// ====================================================================
static int l_CreateThrustController(lua_State* L) {
    const int n = lua_gettop(L);
    if (n != 3) {
        return arg_count_error(L, "CreateThrustController(unit, label, thrustBone)", 3, n);
    }
    auto* unit = manip_check_unit(L, 1);
    if (!unit) return stub_dummy_object(L);
    const i32 bone = manip_resolve_bone(unit, L, 3);

    auto manip = std::make_unique<sim::ThrustManipulator>();
    manip->set_bone_index(bone);
    const sim::BoneData* bd = unit->bone_data();
    if (bd && bd->is_valid(bone)) {
        manip->set_rest(
            sim::quat_rotate(bd->bones[static_cast<size_t>(bone)].local_rotation, {0, 0, 1}));
    }
    auto* raw = unit->add_manipulator(std::move(manip));

    lua_newtable(L);
    int tbl = lua_gettop(L);
    sim::push_key(L, sim::LuaKey::CObject);
    lua_pushlightuserdata(L, raw);
    lua_rawset(L, tbl);

    set_manip_metatable(L, tbl, "__osc_thrust_mt", "ThrustManipulator");
    return 1;
}

// ====================================================================
// CreateResourceDeposit(type, x, y, z, size) -> nil
// ====================================================================
static int l_CreateResourceDeposit(lua_State* L) {
    auto* sim_state = get_sim(L);
    if (!sim_state) return 0;

    const char* type_str = luaL_optstring(L, 1, "Mass");
    f32 x = static_cast<f32>(luaL_optnumber(L, 2, 0.0));
    f32 y = static_cast<f32>(luaL_optnumber(L, 3, 0.0));
    f32 z = static_cast<f32>(luaL_optnumber(L, 4, 0.0));
    f32 size = static_cast<f32>(luaL_optnumber(L, 5, 1.0));

    sim::ResourceDeposit dep;
    dep.x = x;
    dep.y = y;
    dep.z = z;
    dep.size = size;
    if (type_str && (type_str[0] == 'H' || type_str[0] == 'h'))
        dep.type = sim::ResourceDeposit::Hydrocarbon;
    else
        dep.type = sim::ResourceDeposit::Mass;

    sim_state->add_resource_deposit(dep);
    return 0;
}

/// Moho's SCR_FromLua_CScriptEvent; null for an economy event that finished and was freed.
static sim::Waitable* check_event(lua_State* L, int idx) {
    CObjectFields f;
    if (osc_get_cobject(L, idx, f)) {
        auto* event = static_cast<sim::Waitable*>(f.c_object);
        if (event && !event->is_cancelled()) {
            return event;
        }
        if (f.has_c_object) {
            luaL_error(L, "Game object has been destroyed");
            return nullptr;
        }
        lua_pushstring(L, "_c_finished");
        lua_rawget(L, idx);
        const bool finished = lua_toboolean(L, -1) != 0;
        lua_pop(L, 1);
        if (finished) {
            return nullptr;
        }
    }
    luaL_error(L, "Expected a game object. (Did you call with '.' instead of ':'?)");
    return nullptr;
}

// ====================================================================
// WaitFor(waitable) — yield until manipulator/economy event completes
// ====================================================================
static int l_WaitFor(lua_State* L) {
    auto* waitable = check_event(L, 1);

    // If already done, return immediately (no yield)
    if (!waitable || waitable->is_done()) {
        return 0;
    }
    sim::ThreadManager::hold_wait_object(L, 1);

    // Yield with the waitable pointer as a lightuserdata sentinel.
    // ThreadManager::resume_all() recognizes this and sets wait_until_tick
    // to INT32_MAX. The owner (manipulator tick or economy event tick)
    // will wake the thread when the waitable completes.
    lua_pushlightuserdata(L, waitable);
    return lua_yield(L, 1);
}

// ====================================================================
// CreateEconomyEvent(unit, energy, mass, duration[, callback]) -> handle
// ====================================================================
static int l_CreateEconomyEvent(lua_State* L) {
    auto* sim = get_sim(L);
    if (!sim) { lua_pushnil(L); return 1; }

    auto* unit = extract_entity(L, 1);
    sim::EntityId unit_id =
        (unit && !unit->destroyed() && unit->is_unit()) ? unit->entity_id() : sim::EntityId();
    f64 energy = luaL_optnumber(L, 2, 0.0);
    f64 mass = luaL_optnumber(L, 3, 0.0);
    f64 duration = luaL_optnumber(L, 4, 0.0);

    auto* evt = sim->economy_events().create(unit_id, mass, energy, duration);
    // callback(unit, progress) as it moves on (a teleport's SetWorkProgress).
    if (lua_isfunction(L, 5)) {
        lua_pushvalue(L, 5);
        evt->set_callback_ref(luaL_ref(L, LUA_REGISTRYINDEX));
    }

    // Return a Lua table with _c_object = lightuserdata(EconomyEvent*); the
    // event keeps a ref to it so it can detach it before being freed.
    lua_newtable(L);
    sim::push_key(L, sim::LuaKey::CObject);
    lua_pushlightuserdata(L, static_cast<sim::Waitable*>(evt));
    lua_rawset(L, -3);
    lua_pushvalue(L, -1);
    evt->set_lua_table_ref(luaL_ref(L, LUA_REGISTRYINDEX));
    return 1;
}

// EconomyEventIsDone(handle) -> bool
static int l_EconomyEventIsDone(lua_State* L) {
    auto* waitable = static_cast<sim::Waitable*>(osc_rawget_cobject(L, 1));
    lua_pushboolean(L, (!waitable || waitable->is_done() || waitable->is_cancelled()) ? 1 : 0);
    return 1;
}

// RemoveEconomyEvent(unit, handle) — cancel the economy event
static int l_RemoveEconomyEvent(lua_State* L) {
    // arg1 = unit (not used), arg2 = handle table
    int handle_idx = lua_istable(L, 2) ? 2 : 1;
    auto* waitable = static_cast<sim::Waitable*>(osc_rawget_cobject(L, handle_idx));
    if (waitable) {
        auto* evt = dynamic_cast<sim::EconomyEvent*>(waitable);
        if (evt) {
            evt->cancel();
            auto* sim = get_sim(L);
            auto* unit = sim ? sim->entity_registry().find(evt->unit_id()) : nullptr;
            if (unit && unit->is_unit()) {
                static_cast<sim::Unit*>(unit)->set_maintenance_cost({});
            }
        }
    }
    return 0;
}

// ArmyIsCivilian(army_index) -> bool
static int l_ArmyIsCivilian(lua_State* L) {
    auto* sim = get_sim(L);
    if (!sim) { lua_pushboolean(L, 0); return 1; }
    auto* brain = sim->get_army(resolve_army(L, 1, sim));
    lua_pushboolean(L, brain && brain->is_civilian() ? 1 : 0);
    return 1;
}

// ArmyIsOutOfGame(army_index) -> bool
static int l_ArmyIsOutOfGame(lua_State* L) {
    auto* sim = get_sim(L);
    if (!sim) { lua_pushboolean(L, 0); return 1; }
    auto* brain = sim->get_army(resolve_army(L, 1, sim));
    lua_pushboolean(L, brain && brain->is_defeated() ? 1 : 0);
    return 1;
}

/// Whether the blueprint named `id` (of any kind: a unit's, a prop's, a
/// projectile's) answers to `category`; nullopt for no such blueprint.
static std::optional<bool> blueprint_matches(lua_State* L, std::string_view id,
                                             const osc::lua::CategoryMatcher& category) {
    auto* sim = get_sim(L);
    auto* store = sim ? sim->blueprint_store() : nullptr;
    if (const auto* index = sim::get_blueprint_category_index(L, store)) {
        if (const auto* entry = index->find(id)) {
            return category.matches(entry->bits, entry->is_unit);
        }
        return std::nullopt;
    }
    return std::nullopt;
}

/// What Moho's category queries test (ResolveEntityCategoryCountBlueprint):
/// the value at `idx` as a blueprint id, or an entity by its blueprint -- a
/// unit by its categories' ids (no string hashed), a projectile by its names
/// (M206b), any other (a prop) by its blueprint's. nullopt for a value that
/// names no blueprint (a script's bare Entity, a number). An entity
/// destroyed this beat still answers, as Moho's does until the beat's end.
static std::optional<bool> category_test(lua_State* L, int idx,
                                         const osc::lua::CategoryMatcher& category) {
    if (lua_type(L, idx) == LUA_TSTRING) {
        const char* s = lua_tostring(L, idx);
        return blueprint_matches(
            L, s ? std::string_view(s, lua_strlen(L, idx)) : std::string_view{}, category);
    }
    const sim::Entity* entity = extract_entity(L, idx);
    if (!entity) return std::nullopt;
    if (entity->is_unit())
        return category.matches(static_cast<const sim::Unit*>(entity)->category_bits());
    if (entity->is_projectile())
        return category.matches(static_cast<const sim::Projectile*>(entity)->categories());
    if (entity->blueprint_id().empty()) return std::nullopt;
    return blueprint_matches(L, entity->blueprint_id(), category);
}

// EntityCategoryCount(category, units_table) -> number
static int l_EntityCategoryCount(lua_State* L) {
    if (!osc::lua::is_category_arg(L, 1) || !lua_istable(L, 2)) {
        lua_pushnumber(L, 0);
        return 1;
    }
    const osc::lua::CategoryMatcher category(L, 1);
    int count = 0;
    for (int i = 1; ; i++) {
        lua_rawgeti(L, 2, i);
        if (lua_isnil(L, -1)) { lua_pop(L, 1); break; }
        if (category_test(L, lua_gettop(L), category).value_or(false)) count++;
        lua_pop(L, 1);
    }
    lua_pushnumber(L, count);
    return 1;
}

// GetUnitBlueprintByName(bp_id) -> blueprint table or nil
static int l_GetUnitBlueprintByName(lua_State* L) {
    if (!blueprints::push_blueprint(L, luaL_checkstring(L, 1))) lua_pushnil(L);
    return 1;
}

// EntityCategoryContains(category, entity or blueprint id) -> bool
static int l_EntityCategoryContains(lua_State* L) {
    const bool match = osc::lua::is_category_arg(L, 1) &&
                       category_test(L, 2, osc::lua::CategoryMatcher(L, 1)).value_or(false);
    lua_pushboolean(L, match ? 1 : 0);
    return 1;
}

// Helper: iterate a 1-based Lua array of entities or blueprint ids, filter by
// category match. If keep_matches is true, keep those that match
// (FilterDown); if false, those that don't (FilterOut). As Moho's, an entry
// that names no blueprint is in neither.
static int category_filter(lua_State* L, bool keep_matches) {
    lua_newtable(L);
    int result = lua_gettop(L);
    int out_idx = 1;

    if (!osc::lua::is_category_arg(L, 1) || !lua_istable(L, 2)) return 1;

    const osc::lua::CategoryMatcher category(L, 1);
    for (int i = 1; ; i++) {
        lua_rawgeti(L, 2, i);
        if (lua_isnil(L, -1)) { lua_pop(L, 1); break; }

        const int item = lua_gettop(L);
        const std::optional<bool> matches = category_test(L, item, category);
        if (matches && *matches == keep_matches) {
            lua_pushvalue(L, item);
            lua_rawseti(L, result, out_idx++);
        }
        lua_pop(L, 1); // pop the item
    }
    return 1;
}

// EntityCategoryFilterDown(category, unitList) -> filtered table
static int l_EntityCategoryFilterDown(lua_State* L) {
    return category_filter(L, true);
}

// EntityCategoryFilterOut(category, unitList) -> filtered table
static int l_EntityCategoryFilterOut(lua_State* L) {
    return category_filter(L, false);
}

/// EntityCategoryEmpty(category): whether no blueprint is in the category,
/// as Moho's answers from the set's bits (faf-re cfunc_EntityCategoryEmptyL):
/// every entity blueprint has a bit there, a unit's, a prop's or a
/// projectile's (REntityBlueprint's mCategoryBitIndex). The sim's and the
/// UI's; the blueprint phase's stand-in answers true.
static int l_EntityCategoryEmpty(lua_State* L) {
    if (lua_gettop(L) != 1) {
        return arg_count_error(L, "Test for an empty category", 1, lua_gettop(L));
    }
    if (!osc::lua::is_category_arg(L, 1)) {
        return arg_type_error(L, 1, "EntityCategory");
    }
    auto* store = LuaState::get_blueprint_store(L);
    if (!store) {
        if (auto* sim = get_sim(L)) store = sim->blueprint_store();
    }
    bool empty = true;
    if (const auto* index = sim::get_blueprint_category_index(L, store)) {
        const osc::lua::CategoryMatcher category(L, 1);
        empty = category.is_empty_for_blueprints(*index);
    }
    lua_pushboolean(L, empty ? 1 : 0);
    return 1;
}

// EntityCategoryGetUnitList(category) -> table of blueprint IDs
static int l_EntityCategoryGetUnitList(lua_State* L) {
    auto* sim = get_sim(L);
    auto* store = sim ? sim->blueprint_store() : nullptr;
    const auto* index =
        osc::lua::is_category_arg(L, 1) ? sim::get_blueprint_category_index(L, store) : nullptr;
    if (!index) {
        lua_newtable(L);
        return 1;
    }

    const osc::lua::CategoryMatcher category(L, 1);
    size_t match_count = 0;
    const auto& bits = category.matching_unit_blueprints(*index, &match_count);
    osc_createtable(L, static_cast<int>(match_count), 0);
    const int result = lua_gettop(L);
    const auto& entries = index->entries();
    int out_idx = 1;
    for (size_t w = 0; w < bits.size(); ++w) {
        u64 word = bits[w];
        while (word != 0) {
            const size_t bit = static_cast<size_t>(std::countr_zero(word));
            word &= word - 1;
            const auto& id = entries[w * 64 + bit].id;
            lua_pushlstring(L, id.data(), id.size());
            lua_rawseti(L, result, out_idx++);
        }
    }
    return 1;
}

/// Moho's army keeps the blueprints the category holds when called
/// (CArmyImpl::AddBuildRestriction on mCategoryFilterSet), not the category
static void restrict_army_builds(lua_State* L, bool restrict) {
    auto* sim = get_sim(L);
    if (!sim || !sim->blueprint_store()) {
        return;
    }
    const i32 army = resolve_army(L, 1, sim);
    auto* brain = sim->get_army(army);
    if (!brain) {
        return;
    }
    const sim::CategoryExpr category = lua_type(L, 2) == LUA_TSTRING
                                           ? sim::parse_category_list(lua_tostring(L, 2))
                                           : sim::compile_category(L, 2);
    std::vector<std::string> ids;
    if (const auto* index = sim::get_blueprint_category_index(L, sim->blueprint_store())) {
        const auto& entries = index->entries();
        for (size_t i = 0; i < index->unit_count(); ++i) {
            if (category.matches(entries[i].bits)) {
                ids.push_back(entries[i].id);
            }
        }
    }
    if (restrict) {
        brain->add_build_restriction(ids);
    } else {
        brain->remove_build_restriction(ids);
    }
    sim->entity_registry().for_each_unit([army](sim::Entity& e) {
        if (e.army() == army) {
            e.request_ui_refresh();
        }
    });
}

// Helper: create a simple EntityCategory userdata
static void push_simple_category(lua_State* L, const char* name) {
    sim::push_category_userdata(L, sim::CategoryExpr::name(name));
    evict_cached_category_matcher(L, lua_topointer(L, -1));
}

/// A category that matches nothing (a parse that named no known word)
static void push_empty_category(lua_State* L) {
    sim::push_category_userdata(L, sim::CategoryExpr{});
    evict_cached_category_matcher(L, lua_topointer(L, -1));
}

/// The two categories on top of the stack combined by `op`, in their place
static void combine_categories(lua_State* L, const char* op) {
    const sim::CategoryExpr::Op kind =
        std::string_view(op) == "union"          ? sim::CategoryExpr::Op::Union
        : std::string_view(op) == "intersection" ? sim::CategoryExpr::Op::Intersection
        : std::string_view(op) == "difference"   ? sim::CategoryExpr::Op::Difference
                                                 : sim::CategoryExpr::Op::None;
    sim::CategoryExpr left = sim::compile_category(L, -2);
    sim::CategoryExpr right = sim::compile_category(L, -1);
    sim::push_category_userdata(
        L, sim::CategoryExpr::combine(kind, std::move(left), std::move(right)));
    evict_cached_category_matcher(L, lua_topointer(L, -1));
    lua_replace(L, -3); // the node where the left one was
    lua_pop(L, 1);      // and the right one gone
}

/// Push the words ParseEntityCategory knows: Moho's category lookup table,
/// which also fills `categories` -- every unit's, projectile's and prop's
/// blueprint categories and id, ALLUNITS and ALLPROJECTILES. Built once a
/// state, once its blueprints are in.
static void push_category_words(lua_State* L) {
    lua_pushstring(L, "__osc_category_words");
    lua_rawget(L, LUA_REGISTRYINDEX);
    if (lua_istable(L, -1)) return;
    lua_pop(L, 1);
    lua_newtable(L);
    const int words = lua_gettop(L);
    const auto add = [&](const std::string& word) {
        lua_pushstring(L, word.c_str());
        lua_pushboolean(L, 1);
        lua_rawset(L, words);
    };
    add("ALLUNITS");
    add("ALLPROJECTILES");
    auto* store = osc::lua::LuaState::get_blueprint_store(L);
    if (!store || store->total_count() == 0) return; // not kept: blueprints to come
    for (const auto type : {blueprints::BlueprintType::Unit, blueprints::BlueprintType::Projectile,
                            blueprints::BlueprintType::Prop}) {
        for (const auto* entry : store->get_all(type)) {
            store->push_lua_table(*entry, L);
            std::unordered_set<std::string> cats;
            sim::collect_blueprint_categories(L, lua_gettop(L), cats);
            lua_pop(L, 1);
            for (const auto& cat : cats) add(cat);
        }
    }
    lua_pushstring(L, "__osc_category_words");
    lua_pushvalue(L, words);
    lua_rawset(L, LUA_REGISTRYINDEX);
}

// ParseEntityCategory(str) -> category, as Moho parses one (faf-re
// EntityCategoryLookupResolver.cpp): commas separate clauses, each the
// intersection of its space-separated words, and the category is the union
// of the clauses. A word no blueprint has is left out of its clause, and a
// clause with none adds nothing. Parsed strings are kept while their
// categories are in use (AI conditions parse theirs each time they're asked).
static int l_ParseEntityCategory(lua_State* L) {
    const char* raw = lua_tostring(L, 1);
    if (!raw) {
        push_empty_category(L);
        return 1;
    }
    const std::string input(raw);

    lua_pushstring(L, "__osc_parsed_categories");
    lua_rawget(L, LUA_REGISTRYINDEX);
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        lua_newtable(L);
        lua_newtable(L); // weak values: a category no one holds is let go
        lua_pushstring(L, "__mode");
        lua_pushstring(L, "v");
        lua_rawset(L, -3);
        lua_setmetatable(L, -2);
        lua_pushstring(L, "__osc_parsed_categories");
        lua_pushvalue(L, -2);
        lua_rawset(L, LUA_REGISTRYINDEX);
    }
    const int cache = lua_gettop(L);
    lua_pushstring(L, raw);
    lua_rawget(L, cache);
    if (osc::lua::is_category_arg(L, -1)) return 1;
    lua_pop(L, 1);

    push_category_words(L);
    const int words = lua_gettop(L);
    bool any = false; // a clause folded into the result (on the stack)
    size_t clause_start = 0;
    while (clause_start <= input.size()) {
        const size_t clause_end = std::min(input.find(',', clause_start), input.size());
        bool clause_any = false;
        size_t term_start = clause_start;
        while (term_start < clause_end) {
            const size_t space = input.find(' ', term_start);
            const size_t term_end = std::min(space, clause_end);
            const std::string term = input.substr(term_start, term_end - term_start);
            term_start = term_end + 1;
            if (term.empty()) continue;
            lua_pushstring(L, term.c_str());
            lua_rawget(L, words);
            const bool known = !lua_isnil(L, -1);
            lua_pop(L, 1);
            if (!known) continue;
            push_simple_category(L, term.c_str());
            if (clause_any) combine_categories(L, "intersection");
            clause_any = true;
        }
        if (clause_any) {
            if (any) combine_categories(L, "union");
            any = true;
        }
        clause_start = clause_end + 1;
    }
    if (!any) push_empty_category(L);

    lua_pushstring(L, raw);
    lua_pushvalue(L, -2);
    lua_rawset(L, cache);
    return 1;
}

sim::CategoryExpr parse_entity_category(lua_State* L, const std::string& text) {
    const int top = lua_gettop(L);
    lua_pushcfunction(L, l_ParseEntityCategory);
    lua_pushstring(L, text.c_str());
    sim::CategoryExpr category;
    if (lua_pcall(L, 1, 1, 0) == 0) {
        category = sim::compile_category(L, -1);
    }
    lua_settop(L, top);
    return category;
}

/// A Rect at `idx` as Moho reads one (SCR_FromLuaCopy<Rect2f>): its x0, y0,
/// x1 and y1 fields, y being the map's z. A plain {x0, z0, x1, z1} array
/// (the engine's own callers) is read too.
static void read_rect(lua_State* L, int idx, f32& x0, f32& z0, f32& x1, f32& z1) {
    f32* const out[4] = {&x0, &z0, &x1, &z1};
    lua_pushstring(L, "x0");
    lua_gettable(L, idx);
    const bool named = !lua_isnil(L, -1);
    lua_pop(L, 1);
    static const char* const keys[4] = {"x0", "y0", "x1", "y1"};
    for (int i = 0; i < 4; ++i) {
        if (named) {
            lua_pushstring(L, keys[i]);
            lua_gettable(L, idx);
        } else {
            lua_rawgeti(L, idx, i + 1);
        }
        *out[i] = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);
    }
}

/// Moho's rect queries (cfunc_GetUnitsInRectL, cfunc_GetReclaimablesInRectL)
/// take a Rect, or x0, z0, x1, z1, and give what the collision cells under it
/// hold (CollisionCells): each unit, and with `props` each prop, whose
/// collision box touches those cells, in their order. A destroyed one is
/// still there until the beat ends, as in Moho. Nil if there is none.
static int push_rect_gather(lua_State* L, bool props) {
    auto* sim = get_sim(L);
    if (!sim) {
        lua_pushnil(L);
        return 1;
    }
    f32 x0 = 0, z0 = 0, x1 = 0, z1 = 0;
    if (lua_istable(L, 1)) {
        read_rect(L, 1, x0, z0, x1, z1);
    } else {
        x0 = static_cast<f32>(luaL_checknumber(L, 1));
        z0 = static_cast<f32>(luaL_checknumber(L, 2));
        x1 = static_cast<f32>(luaL_checknumber(L, 3));
        z1 = static_cast<f32>(luaL_checknumber(L, 4));
    }
    const auto found = sim->entity_registry().collision_cells().gather(
        sim::CollisionCells::query_rect(x0, z0, x1, z1), true, props);
    osc_createtable(L, static_cast<int>(found.size()), 0);
    const int result = lua_gettop(L);
    int n = 0;
    for (const sim::Entity* e : found) {
        if (e->lua_table_ref() < 0) continue;
        lua_rawgeti(L, LUA_REGISTRYINDEX, e->lua_table_ref());
        lua_rawseti(L, result, ++n);
    }
    if (n == 0) {
        lua_pop(L, 1);
        lua_pushnil(L);
    }
    return 1;
}

// GetUnitsInRect(rect) or (x0, z0, x1, z1): the units there, or nil.
static int l_GetUnitsInRect(lua_State* L) {
    return push_rect_gather(L, false);
}

// Math helpers
static void read_vec3(lua_State* L, int idx, f32& x, f32& y, f32& z);

/// A quaternion as scripts get one: {x, y, z, w}, with the vector
/// metatable, as Moho hands them out (SCR_ToLua<Quaternion>). FAF adds
/// quaternion arithmetic to that metatable (utils.lua: `q1 * q2`).
static void push_quaternion(lua_State* L, f32 x, f32 y, f32 z, f32 w) {
    osc_createtable(L, 4, 0);
    lua_pushnumber(L, x);
    lua_rawseti(L, -2, 1);
    lua_pushnumber(L, y);
    lua_rawseti(L, -2, 2);
    lua_pushnumber(L, z);
    lua_rawseti(L, -2, 3);
    lua_pushnumber(L, w);
    lua_rawseti(L, -2, 4);
    push_vector_metatable(L);
    lua_setmetatable(L, -2);
}

/// EulerToQuaternion(roll, pitch, yaw), as Moho converts (faf-re
/// MathReflection.cpp, func_EulerToQuaternion).
static int l_EulerToQuaternion(lua_State* L) {
    const f32 roll = static_cast<f32>(lua_tonumber(L, 1));
    const f32 pitch = static_cast<f32>(lua_tonumber(L, 2));
    const f32 yaw = static_cast<f32>(lua_tonumber(L, 3));
    const f32 cr = osc::dmath::cos(roll * 0.5f), sr = osc::dmath::sin(roll * 0.5f);
    const f32 cp = osc::dmath::cos(pitch * 0.5f), sp = osc::dmath::sin(pitch * 0.5f);
    const f32 cy = osc::dmath::cos(yaw * 0.5f), sy = osc::dmath::sin(yaw * 0.5f);
    push_quaternion(L,
                    cy * cp * sr - sy * sp * cr,  // x
                    sp * cy * cr + sy * cp * sr,  // y
                    sy * cp * cr - sp * cy * sr,  // z
                    cy * cp * cr + sy * sp * sr); // w
    return 1;
}

/// OrientFromDir(v): the orientation whose forward axis is v, as Moho's
/// COORDS_Orient builds it (faf-re Entity.cpp): rows right, up and forward,
/// with right level; a zero vector gives the identity, and straight up or
/// down a quarter turn about X.
static int l_OrientFromDir(lua_State* L) {
    sim::Vector3 dir;
    if (lua_istable(L, 1)) read_vec3(L, 1, dir.x, dir.y, dir.z);
    const sim::Quaternion q = sim::coords_orient_moho(dir);
    push_quaternion(L, q.x, q.y, q.z, q.w);
    return 1;
}

// ====================================================================
// Vector math — engine-provided C++ globals
// ====================================================================

// Retrieves or creates the shared vector metatable from the registry.
// The metatable provides __index for named access (x->1, y->2, z->3)
// and __newindex for named assignment.
void push_vector_metatable(lua_State* L) {
    lua_pushstring(L, "__osc_vector_mt");
    lua_gettable(L, LUA_REGISTRYINDEX);
    if (!lua_isnil(L, -1)) {
        lua_set_vector_mt(L, -1);
        return; // already created
    }
    lua_pop(L, 1); // pop nil

    lua_newtable(L); // the metatable

    // __index: map "x"->1, "y"->2, "z"->3
    lua_pushstring(L, "__index");
    lua_pushcfunction(L, [](lua_State* Ls) -> int {
        const char* key = lua_tostring(Ls, 2);
        if (key) {
            if (key[0] == 'x' && key[1] == '\0') { lua_rawgeti(Ls, 1, 1); return 1; }
            if (key[0] == 'y' && key[1] == '\0') { lua_rawgeti(Ls, 1, 2); return 1; }
            if (key[0] == 'z' && key[1] == '\0') { lua_rawgeti(Ls, 1, 3); return 1; }
        }
        lua_pushnil(Ls);
        return 1;
    });
    lua_rawset(L, -3);

    // __newindex: map "x"->1, "y"->2, "z"->3
    lua_pushstring(L, "__newindex");
    lua_pushcfunction(L, [](lua_State* Ls) -> int {
        const char* key = lua_tostring(Ls, 2);
        if (key) {
            if (key[0] == 'x' && key[1] == '\0') { lua_pushvalue(Ls, 3); lua_rawseti(Ls, 1, 1); return 0; }
            if (key[0] == 'y' && key[1] == '\0') { lua_pushvalue(Ls, 3); lua_rawseti(Ls, 1, 2); return 0; }
            if (key[0] == 'z' && key[1] == '\0') { lua_pushvalue(Ls, 3); lua_rawseti(Ls, 1, 3); return 0; }
        }
        lua_rawset(Ls, 1);
        return 0;
    });
    lua_rawset(L, -3);

    // Store in registry
    lua_pushstring(L, "__osc_vector_mt");
    lua_pushvalue(L, -2);
    lua_settable(L, LUA_REGISTRYINDEX);
    lua_set_vector_mt(L, -1);
}

static void push_vec3(lua_State* L, f32 x, f32 y, f32 z) {
    osc_pushvec3(L, x, y, z);
}

static void read_vec3(lua_State* L, int idx, f32& x, f32& y, f32& z) {
    f32 out[3];
    if (lua_read_vec3(L, idx, out)) {
        x = out[0];
        y = out[1];
        z = out[2];
        return;
    }
    // A script passing nothing gets Moho's error, not a crash: rawgeti
    // assumes a table.
    luaL_checktype(L, idx, LUA_TTABLE);
    lua_rawgeti(L, idx, 1); x = static_cast<f32>(lua_tonumber(L, -1)); lua_pop(L, 1);
    lua_rawgeti(L, idx, 2); y = static_cast<f32>(lua_tonumber(L, -1)); lua_pop(L, 1);
    lua_rawgeti(L, idx, 3); z = static_cast<f32>(lua_tonumber(L, -1)); lua_pop(L, 1);
}

// The sim's debug drawing (faf-re Sim.cpp: cfunc_DrawLineL 0x0075DC00, cfunc_DrawLinePopL
// 0x0075DE20, cfunc_DrawCircleL 0x0075E130): into the sim's debug canvas, which the UI draws
// for a beat. Three arguments each; the colour as SCR_DecodeColor reads it.
static u32 debug_color(lua_State* L, int idx) {
    const char* text = luaL_checkstring(L, idx);
    const std::optional<u32> color = decode_color(text);
    if (!color) luaL_error(L, "Unknown color: %s", text);
    return color.value_or(0u);
}

static sim::Vector3 debug_point(lua_State* L, int idx) {
    sim::Vector3 v;
    read_vec3(L, idx, v.x, v.y, v.z);
    return v;
}

static int l_DrawLine(lua_State* L) {
    if (const int n = lua_gettop(L); n != 3)
        return arg_count_error(L, "Draw a 3d line from a to b with color c", 3, n);
    auto* sim = get_sim(L);
    if (!sim) return 0;
    sim->debug_canvas().line(debug_point(L, 1), debug_point(L, 2), debug_color(L, 3));
    return 0;
}

static int l_DrawLinePop(lua_State* L) {
    if (const int n = lua_gettop(L); n != 3)
        return arg_count_error(
            L,
            "Draw a 3d line from a to b with color c with a circle at the end of the target line",
            3, n);
    auto* sim = get_sim(L);
    if (!sim) return 0;
    sim->debug_canvas().line_pop(debug_point(L, 1), debug_point(L, 2), debug_color(L, 3));
    return 0;
}

static int l_DrawCircle(lua_State* L) {
    if (const int n = lua_gettop(L); n != 3)
        return arg_count_error(L, "Draw a 3d circle at a with size s and color c", 3, n);
    auto* sim = get_sim(L);
    if (!sim) return 0;
    const sim::Vector3 at = debug_point(L, 1);
    const auto size = static_cast<f32>(luaL_checknumber(L, 2));
    sim->debug_canvas().circle(at, size, debug_color(L, 3));
    return 0;
}

/// DebugGetSelection(): the local UI's selected units, as the last beat's Sync
/// gave the sim them (Moho's cfunc_DebugGetSelectionL over Sim::mSyncFilter.maskB,
/// SimState::debug_selection): in ascending ids, each one still found and a unit
/// (the binary tests IsUnit; faf-re's text keeps any entity), one its deletion
/// queue holds too. No arguments. Each peer's own player's selection, as Moho's,
/// so only debug scripts read it: FAF's AI state-machine view, retail's PrintBuffs.
static int l_DebugGetSelection(lua_State* L) {
    if (const int n = lua_gettop(L); n != 0)
        return arg_count_error(L, "Get DEBUG info for UI selection", 0, n);
    lua_newtable(L);
    const auto* sim = get_sim(L);
    if (!sim) return 1;
    int i = 0;
    for (const sim::EntityId id : sim->debug_selection()) {
        const sim::Entity* e = sim->entity_registry().find(id);
        if (!e || !e->is_unit() || e->lua_table_ref() < 0) continue;
        lua_rawgeti(L, LUA_REGISTRYINDEX, e->lua_table_ref());
        lua_rawseti(L, -2, ++i);
    }
    return 1;
}

static int l_Vector(lua_State* L) {
    f32 x = static_cast<f32>(lua_tonumber(L, 1));
    f32 y = static_cast<f32>(lua_tonumber(L, 2));
    f32 z = static_cast<f32>(lua_tonumber(L, 3));
    push_vec3(L, x, y, z);
    return 1;
}

static int l_Vector2(lua_State* L) {
    f32 x = static_cast<f32>(lua_tonumber(L, 1));
    f32 y = static_cast<f32>(lua_tonumber(L, 2));
    push_vector2(L, x, y);
    return 1;
}

static int l_VDist3(lua_State* L) {
    f32 ax, ay, az, bx, by, bz;
    read_vec3(L, 1, ax, ay, az);
    read_vec3(L, 2, bx, by, bz);
    f32 dx = bx - ax, dy = by - ay, dz = bz - az;
    lua_pushnumber(L, std::sqrt(dx*dx + dy*dy + dz*dz));
    return 1;
}

static int l_VDist3Sq(lua_State* L) {
    f32 ax, ay, az, bx, by, bz;
    read_vec3(L, 1, ax, ay, az);
    read_vec3(L, 2, bx, by, bz);
    f32 dx = bx - ax, dy = by - ay, dz = bz - az;
    lua_pushnumber(L, dx*dx + dy*dy + dz*dz);
    return 1;
}

static int l_VDist2(lua_State* L) {
    f32 x1 = static_cast<f32>(lua_tonumber(L, 1));
    f32 y1 = static_cast<f32>(lua_tonumber(L, 2));
    f32 x2 = static_cast<f32>(lua_tonumber(L, 3));
    f32 y2 = static_cast<f32>(lua_tonumber(L, 4));
    f32 dx = x2 - x1, dy = y2 - y1;
    lua_pushnumber(L, std::sqrt(dx*dx + dy*dy));
    return 1;
}

static int l_VDist2Sq(lua_State* L) {
    f32 x1 = static_cast<f32>(lua_tonumber(L, 1));
    f32 y1 = static_cast<f32>(lua_tonumber(L, 2));
    f32 x2 = static_cast<f32>(lua_tonumber(L, 3));
    f32 y2 = static_cast<f32>(lua_tonumber(L, 4));
    f32 dx = x2 - x1, dy = y2 - y1;
    lua_pushnumber(L, dx*dx + dy*dy);
    return 1;
}

static int l_VAdd(lua_State* L) {
    f32 ax, ay, az, bx, by, bz;
    read_vec3(L, 1, ax, ay, az);
    read_vec3(L, 2, bx, by, bz);
    push_vec3(L, ax+bx, ay+by, az+bz);
    return 1;
}

static int l_VDiff(lua_State* L) {
    f32 ax, ay, az, bx, by, bz;
    read_vec3(L, 1, ax, ay, az);
    read_vec3(L, 2, bx, by, bz);
    push_vec3(L, ax-bx, ay-by, az-bz);
    return 1;
}

static int l_VMult(lua_State* L) {
    f32 vx, vy, vz;
    read_vec3(L, 1, vx, vy, vz);
    f32 s = static_cast<f32>(lua_tonumber(L, 2));
    push_vec3(L, vx*s, vy*s, vz*s);
    return 1;
}

static int l_VDot(lua_State* L) {
    f32 ax, ay, az, bx, by, bz;
    read_vec3(L, 1, ax, ay, az);
    read_vec3(L, 2, bx, by, bz);
    lua_pushnumber(L, ax*bx + ay*by + az*bz);
    return 1;
}

static int l_VPerpDot(lua_State* L) {
    f32 ax, ay, az, bx, by, bz;
    read_vec3(L, 1, ax, ay, az);
    read_vec3(L, 2, bx, by, bz);
    lua_pushnumber(L, az * bx - ax * bz);
    return 1;
}

static int l_MATH_IRound(lua_State* L) {
    lua_pushnumber(L, std::nearbyint(lua_tonumber(L, 1)));
    return 1;
}

/// MATH_Lerp(s, a, b) or MATH_Lerp(s, sMin, sMax, a, b): a at s = 0 (or
/// sMin), b at 1 (or sMax), in floats -- Moho's cfunc_MATH_lerpL, in both
/// states. Four arguments give nil, as there; FAF's SimPing and UI pulse
/// effects use the five. Another count raises Moho's error, with its usage.
static int l_MATH_Lerp(lua_State* L) {
    const int n = lua_gettop(L);
    if (n < 3 || n > 5)
        return arg_range_error(L,
                               "MATH_Lerp(s, a, b) or MATH_Lerp(s, sMin, sMax, a, b) -> number -- "
                               "linear interpolation from a (at s=0 or s=sMin) to b (at s=1 or "
                               "s=sMax)",
                               3, 5, n);
    if (n == 3) {
        const auto b = static_cast<f32>(luaL_checknumber(L, 3));
        const auto a = static_cast<f32>(luaL_checknumber(L, 2));
        const auto s = static_cast<f32>(luaL_checknumber(L, 1));
        lua_pushnumber(L, a + (b - a) * s);
    } else if (n == 5) {
        const auto b = static_cast<f32>(lua_tonumber(L, 5));
        const auto a = static_cast<f32>(lua_tonumber(L, 4));
        const auto s = static_cast<f32>(lua_tonumber(L, 1));
        const auto s_min = static_cast<f32>(lua_tonumber(L, 2));
        const auto s_max = static_cast<f32>(lua_tonumber(L, 3));
        lua_pushnumber(L, a + (b - a) * ((s - s_min) / (s_max - s_min)));
    } else {
        lua_pushnil(L);
    }
    return 1;
}

/// Field `i` of the table at `table` as LuaPlus's LuaObject::GetNumber reads
/// it, for Moho's SCR_FromLuaCopy<Wm3::Vector3f>: a number, or FA's
/// luaG_typeerror for a value off the stack, "get as number expected but got
/// <type>" (a numeric string is no number to it).
static f32 object_number(lua_State* L, int table, int i) {
    lua_rawgeti(L, table, i);
    if (lua_type(L, -1) != LUA_TNUMBER)
        luaL_error(L, "get as number expected but got %s", lua_typename(L, lua_type(L, -1)));
    const auto v = static_cast<f32>(lua_tonumber(L, -1));
    lua_pop(L, 1);
    return v;
}

/// A quaternion argument, as Moho's SCR_FromLuaCopy<Quaternion> reads one.
static sim::Quaternion object_quaternion(lua_State* L, int idx) {
    if (!lua_istable(L, idx)) {
        luaL_error(L, "index expected but got %s", lua_typename(L, lua_type(L, idx)));
    }
    return {object_number(L, idx, 1), object_number(L, idx, 2), object_number(L, idx, 3),
            object_number(L, idx, 4)};
}

static f32 number_arg(lua_State* L, int idx) {
    if (lua_type(L, idx) != LUA_TNUMBER) {
        arg_type_error(L, idx, "number");
    }
    return static_cast<f32>(lua_tonumber(L, idx));
}

static int l_MinLerp(lua_State* L) {
    if (const int n = lua_gettop(L); n != 3) {
        return arg_count_error(L,
                               "quaternion MinLerp(float alpha, quaternion L, quaternion R) - "
                               "returns minimal lerp between L and R",
                               3, n);
    }
    const f32 alpha = number_arg(L, 1);
    const sim::Quaternion from = object_quaternion(L, 2);
    const sim::Quaternion q = sim::quat_lerp_moho(from, object_quaternion(L, 3), alpha);
    push_quaternion(L, q.x, q.y, q.z, q.w);
    return 1;
}

static int l_MinSlerp(lua_State* L) {
    if (const int n = lua_gettop(L); n != 3) {
        return arg_count_error(L,
                               "quaternion MinSlerp(float alpha, quaternion L, quaternion R) - "
                               "returns minimal slerp between L and R",
                               3, n);
    }
    const f32 alpha = number_arg(L, 1);
    const sim::Quaternion from = object_quaternion(L, 2);
    const sim::Quaternion q = sim::quat_slerp_moho(from, object_quaternion(L, 3), alpha);
    push_quaternion(L, q.x, q.y, q.z, q.w);
    return 1;
}

static int l_PointVector(lua_State* L) {
    if (const int n = lua_gettop(L); n != 6) {
        return arg_count_error(L, "Create a point vector(px,py,pz, vx,vy,vz)", 6, n);
    }
    static constexpr std::array<const char*, 6> kFields{"px", "py", "pz", "vx", "vy", "vz"};
    std::array<f32, 6> values{};
    for (size_t i = 0; i < values.size(); ++i) {
        values[i] = number_arg(L, static_cast<int>(i) + 1);
    }
    osc_createtable(L, 0, 6);
    for (size_t i = 0; i < values.size(); ++i) {
        lua_pushstring(L, kFields[i]);
        lua_pushnumber(L, values[i]);
        lua_rawset(L, -3);
    }
    return 1;
}

/// AITarget([target]): an AI target as a table -- Moho's cfunc_AITargetL makes
/// a CAiTarget of its argument and SCR_ToLua<CAiTarget> writes it (faf-re
/// ai/AITarget_LuaFuncDef.cpp, ai/CAiTarget.cpp), a Core function both states
/// have. An entity (a blip too, dead or destroyed this beat alike) is
/// {Type = 'Entity', Entity = its object}; any other table is a point on the
/// ground, {Type = 'Ground', Position = Vector(t[1], t[2], t[3])}, each a
/// number or a Lua error, so a handle whose entity is gone raises; anything
/// else, or nothing, is {Type = 'None'}. More than one argument raises.
static int l_AITarget(lua_State* L) {
    const int n = lua_gettop(L);
    if (n > 1) return arg_range_error(L, "Create a target object", 0, 1, n);
    const auto target = [L](const char* type) {
        lua_newtable(L);
        lua_pushstring(L, "Type");
        lua_pushstring(L, type);
        lua_rawset(L, -3);
    };
    if (extract_entity(L, 1)) {
        // The entity's own object (Moho's Entity::mLuaObj): the handle given
        target("Entity");
        lua_pushstring(L, "Entity");
        lua_pushvalue(L, 1);
        lua_rawset(L, -3);
        return 1;
    }
    if (lua_type(L, 1) == LUA_TTABLE) {
        const f32 x = object_number(L, 1, 1);
        const f32 y = object_number(L, 1, 2);
        const f32 z = object_number(L, 1, 3);
        target("Ground");
        lua_pushstring(L, "Position");
        push_vec3(L, x, y, z);
        lua_rawset(L, -3);
        return 1;
    }
    target("None");
    return 1;
}

// Sim scripts' randomness all comes from the session's SimRandom: seeded
// per game (and shared by lockstep peers), drawn with our own distributions
// so every platform rolls the same numbers.
static sim::SimRandom* session_random(lua_State* L) {
    auto* sim = get_sim(L);
    return sim ? &sim->random() : nullptr;
}

/// While a script draws: which Lua state it is, for --rng-trace.
struct RandomCaller {
    sim::SimRandom& rng;
    RandomCaller(sim::SimRandom& r, lua_State* L) : rng(r) { rng.set_caller(L); }
    ~RandomCaller() { rng.set_caller(nullptr); }
    RandomCaller(const RandomCaller&) = delete;
    RandomCaller& operator=(const RandomCaller&) = delete;
};

/// Random() -> [0, 1); Random(n) -> an integer in [1, n]; Random(a, b) ->
/// an integer in [a, b] (either order).
static int l_Random(lua_State* L) {
    auto* session = session_random(L);
    if (!session) return luaL_error(L, "Random: no sim");
    auto& rng = *session;
    const RandomCaller caller(rng, L);
    const int n = lua_gettop(L);
    if (n == 0) {
        lua_pushnumber(L, rng.next_double());
        return 1;
    }
    i64 lo = 1;
    i64 hi = static_cast<i64>(luaL_checknumber(L, 1));
    if (n >= 2) {
        lo = hi;
        hi = static_cast<i64>(luaL_checknumber(L, 2));
    }
    if (lo > hi) std::swap(lo, hi);
    lua_pushnumber(L, static_cast<lua_Number>(rng.next_int(lo, hi)));
    return 1;
}

/// math.random in the sim state: Lua 5.0's contract (errors included) on the
/// session's stream, instead of the C library's rand(), which differs
/// between platforms and is shared with the UI state and the renderer.
static int l_sim_math_random(lua_State* L) {
    auto* session = session_random(L);
    if (!session) return luaL_error(L, "math.random: no sim");
    auto& rng = *session;
    const RandomCaller caller(rng, L);
    switch (lua_gettop(L)) {
    case 0: lua_pushnumber(L, rng.next_double()); break;
    case 1: {
        const int u = luaL_checkint(L, 1);
        luaL_argcheck(L, 1 <= u, 1, "interval is empty");
        lua_pushnumber(L, static_cast<lua_Number>(rng.next_int(1, u)));
        break;
    }
    case 2: {
        const int l = luaL_checkint(L, 1);
        const int u = luaL_checkint(L, 2);
        luaL_argcheck(L, l <= u, 2, "interval is empty");
        lua_pushnumber(L, static_cast<lua_Number>(rng.next_int(l, u)));
        break;
    }
    default: return luaL_error(L, "wrong number of arguments");
    }
    return 1;
}

/// math.randomseed in the sim state reseeds the session's stream (as
/// deterministic as the seed a script passes).
static int l_sim_math_randomseed(lua_State* L) {
    auto* session = session_random(L);
    if (!session) return luaL_error(L, "math.randomseed: no sim");
    session->seed(static_cast<u64>(static_cast<i64>(luaL_checkint(L, 1))));
    return 0;
}

static int l_STR_GetTokens(lua_State* L) {
    const char* str = luaL_checkstring(L, 1);
    const char* delim = luaL_checkstring(L, 2);
    lua_newtable(L);
    int idx = 1;
    std::string s(str);
    std::string d(delim);
    if (d.empty()) {
        if (!s.empty()) {
            lua_pushnumber(L, 1);
            lua_pushstring(L, s.c_str());
            lua_rawset(L, -3);
        }
        return 1;
    }
    size_t pos = 0;
    while ((pos = s.find(d)) != std::string::npos) {
        lua_pushnumber(L, idx++);
        lua_pushstring(L, s.substr(0, pos).c_str());
        lua_rawset(L, -3);
        s.erase(0, pos + d.length());
    }
    if (!s.empty()) {
        lua_pushnumber(L, idx);
        lua_pushstring(L, s.c_str());
        lua_rawset(L, -3);
    }
    return 1;
}

static int l_STR_Utf8Len(lua_State* L) {
    const char* str = luaL_checkstring(L, 1);
    // Simple: count non-continuation bytes
    int len = 0;
    for (const char* p = str; *p; p++) {
        if ((*p & 0xC0) != 0x80) len++;
    }
    lua_pushnumber(L, len);
    return 1;
}

static int l_STR_Utf8SubString(lua_State* L) {
    const char* str = luaL_checkstring(L, 1);
    const int start = static_cast<int>(luaL_checknumber(L, 2));
    const int count = static_cast<int>(luaL_checknumber(L, 3));
    lua_pushstring(L, utf8_substring(str, start, count).c_str());
    return 1;
}

static int l_Trace(lua_State*) { return 0; }

// ====================================================================
// Army / Alliance / Session — real implementations
// ====================================================================

/// An alliance's script name ("Ally", "Neutral", else "Enemy").
static sim::Alliance parse_alliance(const char* type) {
    if (std::strcmp(type, "Ally") == 0) return sim::Alliance::Ally;
    if (std::strcmp(type, "Neutral") == 0) return sim::Alliance::Neutral;
    return sim::Alliance::Enemy;
}

static int l_SetAlliance(lua_State* L) {
    auto* sim = get_sim(L);
    if (!sim) return 0;
    i32 a1 = resolve_army(L, 1, sim);
    i32 a2 = resolve_army(L, 2, sim);
    sim->set_alliance(a1, a2, parse_alliance(luaL_checkstring(L, 3)));
    return 0;
}

/// SetAllianceOneWay(army1, army2, alliance): how the first army stands to
/// the second, that way only (faf-re cfunc_SetAllianceOneWayL). A campaign's
/// armies set their custom alliances so (ScenarioUtilities).
static int l_SetAllianceOneWay(lua_State* L) {
    auto* sim = get_sim(L);
    if (!sim) return 0;
    const i32 a1 = resolve_army(L, 1, sim);
    const i32 a2 = resolve_army(L, 2, sim);
    const sim::Alliance alliance = parse_alliance(luaL_checkstring(L, 3));
    sim->set_alliance_one_way(a1, a2, alliance);
    return 0;
}

static int l_IsAlly(lua_State* L) {
    auto* sim = get_sim(L);
    i32 a1 = resolve_army(L, 1, sim);
    i32 a2 = resolve_army(L, 2, sim);
    lua_pushboolean(L, sim && sim->is_ally(a1, a2));
    return 1;
}

static int l_IsEnemy(lua_State* L) {
    auto* sim = get_sim(L);
    i32 a1 = resolve_army(L, 1, sim);
    i32 a2 = resolve_army(L, 2, sim);
    lua_pushboolean(L, sim && sim->is_enemy(a1, a2));
    return 1;
}

static int l_IsNeutral(lua_State* L) {
    auto* sim = get_sim(L);
    i32 a1 = resolve_army(L, 1, sim);
    i32 a2 = resolve_army(L, 2, sim);
    lua_pushboolean(L, sim && sim->is_neutral(a1, a2));
    return 1;
}

static int l_SetArmyUnitCap(lua_State* L) {
    auto* sim = get_sim(L);
    i32 army = resolve_army(L, 1, sim);
    i32 cap = static_cast<i32>(luaL_checknumber(L, 2));
    if (sim) {
        auto* brain = sim->get_army(army);
        if (brain) brain->set_unit_cap(cap);
    }
    return 0;
}

/// SetIgnoreArmyUnitCap(army, flag): the army makes units past its unit cap
/// (Moho's CArmyImpl::SetUseUnitCap; campaign scripts set it around a big
/// spawn, and a capture under ScenarioFramework). Its usage text, in Moho's
/// count error, is just "army, flag".
static int l_SetIgnoreArmyUnitCap(lua_State* L) {
    if (lua_gettop(L) != 2) return arg_count_error(L, "army, flag", 2, lua_gettop(L));
    auto* sim = get_sim(L);
    if (!sim) return 0;
    if (auto* brain = sim->get_army(resolve_army(L, 1, sim)))
        brain->set_ignore_unit_cap(lua_toboolean(L, 2) != 0);
    return 0;
}

static int l_GetArmyUnitCap(lua_State* L) {
    auto* sim = get_sim(L);
    i32 army = resolve_army(L, 1, sim);
    if (sim) {
        auto* brain = sim->get_army(army);
        if (brain) {
            lua_pushnumber(L, brain->unit_cap());
            return 1;
        }
    }
    lua_pushnumber(L, 1000);
    return 1;
}

static int l_GetArmyUnitCostTotal(lua_State* L) {
    auto* sim = get_sim(L);
    i32 army = resolve_army(L, 1, sim);
    if (sim) {
        auto* brain = sim->get_army(army);
        if (brain) {
            lua_pushnumber(L, brain->get_unit_cost_total(sim->entity_registry()));
            return 1;
        }
    }
    lua_pushnumber(L, 0);
    return 1;
}

static int l_SetArmyOutOfGame(lua_State* L) {
    auto* sim = get_sim(L);
    i32 army = resolve_army(L, 1, sim);
    if (sim) {
        auto* brain = sim->get_army(army);
        if (brain) brain->set_state(sim::BrainState::Defeat);
    }
    return 0;
}

// Moho's cfunc_SetArmyEconomyL banks both amounts, as GiveResource: income at the next economy.
static int l_SetArmyEconomy(lua_State* L) {
    auto* sim = get_sim(L);
    i32 army = resolve_army(L, 1, sim);
    f64 mass = luaL_checknumber(L, 2);
    f64 energy = luaL_checknumber(L, 3);
    auto* brain = sim ? sim->get_army(army) : nullptr;
    if (brain) {
        brain->bank(mass / sim::SimState::SECONDS_PER_TICK,
                    energy / sim::SimState::SECONDS_PER_TICK);
    }
    return 0;
}

static int l_SetArmyColor(lua_State* L) {
    auto* sim = get_sim(L);
    i32 army = resolve_army(L, 1, sim);
    u8 r = static_cast<u8>(luaL_checknumber(L, 2));
    u8 g = static_cast<u8>(luaL_checknumber(L, 3));
    u8 b = static_cast<u8>(luaL_checknumber(L, 4));
    if (sim) {
        auto* brain = sim->get_army(army);
        if (brain) brain->set_color(r, g, b);
    }
    return 0;
}

/// SetArmyShowScore(army, show): whether the army's score is shown (Moho's
/// cfunc_SetArmyShowScoreL, SSTIArmyVariableData::mShowScore). Every army's
/// is, civilians' too, until this says otherwise; GetArmiesTable answers it
/// as showScore, which the score screens and the unit view read.
static int l_SetArmyShowScore(lua_State* L) {
    if (lua_gettop(L) != 2) {
        // Moho's help text names SetArmyColor, as the executable has it.
        return arg_count_error(L,
                               "SetArmyColor(army, bool) - determines if the user should be able "
                               "to see the army score",
                               2, lua_gettop(L));
    }
    auto* sim = get_sim(L);
    const i32 army = resolve_army(L, 1, sim);
    const bool show = arg_boolean(L, 2);
    if (auto* brain = sim ? sim->get_army(army) : nullptr) {
        brain->set_show_score(show);
    }
    return 0;
}

/// SetAlliedVictory(army, bool): Moho's cfunc_SetAlliedVictoryL sets the army
/// brain's RequestingAlliedVictory, which retail's victory.lua reads.
static int l_SetAlliedVictory(lua_State* L) {
    if (lua_gettop(L) != 2) {
        return arg_count_error(L, "SetAlliedVictory(army,bool)", 2, lua_gettop(L));
    }
    auto* sim = get_sim(L);
    const i32 army = resolve_army(L, 1, sim);
    const bool requesting = arg_boolean(L, 2);
    auto* brain = sim ? sim->get_army(army) : nullptr;
    if (!brain || brain->lua_table_ref() < 0) {
        return 0;
    }
    lua_rawgeti(L, LUA_REGISTRYINDEX, brain->lua_table_ref());
    lua_pushstring(L, "RequestingAlliedVictory");
    lua_pushboolean(L, requesting ? 1 : 0);
    lua_settable(L, -3);
    lua_pop(L, 1);
    return 0;
}

// Moho's cfunc_SetArmyColorIndexL: GameColors.PlayerColors[index + 1].
static int l_SetArmyColorIndex(lua_State* L) {
    auto* sim = get_sim(L);
    const i32 army = resolve_army(L, 1, sim);
    const int index = static_cast<int>(luaL_checknumber(L, 2));
    auto* brain = sim ? sim->get_army(army) : nullptr;
    if (!brain) {
        return 0;
    }
    const std::vector<u32> colors = sim::read_game_colors(L).player_colors;
    if (index >= 0 && index < static_cast<int>(colors.size())) {
        const u32 argb = colors[static_cast<size_t>(index)];
        brain->set_color(static_cast<u8>(argb >> 16), static_cast<u8>(argb >> 8),
                         static_cast<u8>(argb));
    }
    return 0;
}

static int l_InternalCreateArmy(lua_State* L) {
    auto* sim = get_sim(L);
    if (!sim) return 0;
    const char* name = lua_isstring(L, 1) ? lua_tostring(L, 1) : nullptr;
    if (!name) return 0;

    auto* existing = sim->get_army_by_name(name);
    if (!existing) {
        spdlog::info("InternalCreateArmy: creating '{}'", name);
        sim->add_army(name, name);
    }
    return 0;
}

// InitializeArmyAI(armyName) — imports aibrain.lua, applies AIBrain class
// to the brain table, and calls OnCreateHuman or OnCreateAI.
static int l_InitializeArmyAI(lua_State* L) {
    const char* name = luaL_checkstring(L, 1);
    auto* sim = get_sim(L);
    if (!sim) return 0;

    auto* brain_obj = sim->get_army_by_name(name);
    if (!brain_obj || brain_obj->lua_table_ref() < 0) {
        spdlog::warn("InitializeArmyAI: no brain for '{}'", name);
        return 0;
    }

    // Get brain Lua table from registry
    lua_rawgeti(L, LUA_REGISTRYINDEX, brain_obj->lua_table_ref());
    int brain_idx = lua_gettop(L);

    // Determine if human from ScenarioInfo.ArmySetup[name].Human
    bool is_human = true;
    lua_pushstring(L, "ScenarioInfo");
    lua_rawget(L, LUA_GLOBALSINDEX);
    if (lua_istable(L, -1)) {
        lua_pushstring(L, "ArmySetup");
        lua_gettable(L, -2);
        if (lua_istable(L, -1)) {
            lua_pushstring(L, name);
            lua_gettable(L, -2);
            if (lua_istable(L, -1)) {
                lua_pushstring(L, "Human");
                lua_gettable(L, -2);
                is_human = lua_toboolean(L, -1) != 0;
                lua_pop(L, 1); // Human
            }
            lua_pop(L, 1); // info
        }
        lua_pop(L, 1); // ArmySetup
    }
    lua_pop(L, 1); // ScenarioInfo

    // Check if the brain already has OnCreateHuman/OnCreateAI
    // (AI brains may have been setmetatable'd in OnCreateArmyBrain Lua code)
    const char* method = is_human ? "OnCreateHuman" : "OnCreateAI";
    lua_pushstring(L, method);
    lua_gettable(L, brain_idx);
    bool has_method = lua_isfunction(L, -1);
    lua_pop(L, 1);

    if (!has_method) {
        // Import aibrain.lua and set AIBrain class as the brain's metatable
        lua_getglobal(L, "import");
        lua_pushstring(L, "/lua/aibrain.lua");
        if (lua_pcall(L, 1, 1, 0) != 0) {
            const char* err = lua_tostring(L, -1);
            spdlog::warn("InitializeArmyAI: aibrain.lua import failed: {}",
                         err ? err : "?");
            lua_pop(L, 2); // error + brain
            return 0;
        }
        // Stack: brain, module_table
        lua_pushstring(L, "AIBrain");
        lua_gettable(L, -2);
        if (lua_istable(L, -1)) {
            // setmetatable(brain, AIBrain) — AIBrain has __index = AIBrain
            // via the Class() system, so method lookups work through it.
            // AIBrain inherits from moho.aibrain_methods, so C++ methods
            // are also accessible.
            lua_setmetatable(L, brain_idx);
        } else {
            spdlog::warn("InitializeArmyAI: AIBrain class not found in module");
            lua_pop(L, 1);
        }
        lua_pop(L, 1); // module_table
    }

    // Call brain:OnCreateHuman(plan) or brain:OnCreateAI(plan)
    lua_pushstring(L, method);
    lua_gettable(L, brain_idx);
    if (lua_isfunction(L, -1)) {
        lua_pushvalue(L, brain_idx); // self
        // Get plan name from brain.PlanName (set by SetArmyPlans)
        lua_pushstring(L, "PlanName");
        lua_gettable(L, brain_idx);
        if (!lua_isstring(L, -1)) {
            lua_pop(L, 1);
            lua_pushstring(L, "");
        }
        if (lua_pcall(L, 2, 0, 0) != 0) {
            const char* err = lua_tostring(L, -1);
            spdlog::warn("InitializeArmyAI: {}('{}') failed: {}",
                         method, name, err ? err : "?");
            lua_pop(L, 1);
        } else {
            spdlog::info("InitializeArmyAI: {} for '{}'", method, name);
        }
    } else {
        lua_pop(L, 1);
        spdlog::warn("InitializeArmyAI: {} not available for '{}'", method,
                     name);
    }

    lua_pop(L, 1); // brain
    return 0;
}

/// SetArmyFactionIndex(army, index): the army's faction, 0-based as Moho
/// keeps it (faf-re cfunc_SetArmyFactionIndexL; GetFactionIndex answers it
/// + 1). The brain keeps it 1-based, as the lobby gives it (M209: the
/// campaign's AI armies got the faction before theirs, 0 for the UEF, whose
/// AIPlansList has no entry).
static int l_SetArmyFactionIndex(lua_State* L) {
    auto* sim = get_sim(L);
    i32 army = resolve_army(L, 1, sim);
    i32 faction = static_cast<i32>(luaL_checknumber(L, 2));
    if (sim) {
        auto* brain = sim->get_army(army);
        if (brain) brain->set_faction(faction + 1);
    }
    return 0;
}

// SetArmyAIPersonality(armyName, personality) — stores AIPersonality on the
// ArmySetup entry so the Lua code can read it during OnCreateArmyBrain.
static int l_SetArmyAIPersonality(lua_State* L) {
    const char* name = luaL_checkstring(L, 1);
    const char* personality = lua_isstring(L, 2) ? lua_tostring(L, 2) : "";

    // Set ScenarioInfo.ArmySetup[name].AIPersonality = personality
    lua_pushstring(L, "ScenarioInfo");
    lua_rawget(L, LUA_GLOBALSINDEX);
    if (!lua_istable(L, -1)) { lua_pop(L, 1); return 0; }
    lua_pushstring(L, "ArmySetup");
    lua_gettable(L, -2);
    if (!lua_istable(L, -1)) { lua_pop(L, 2); return 0; }
    lua_pushstring(L, name);
    lua_gettable(L, -2);
    if (!lua_istable(L, -1)) { lua_pop(L, 3); return 0; }

    lua_pushstring(L, "AIPersonality");
    lua_pushstring(L, personality);
    lua_rawset(L, -3);

    lua_pop(L, 3); // info, ArmySetup, ScenarioInfo
    return 0;
}

// SetArmyPlans(armyName, planFilePath) — stores PlanName on the brain's Lua
// table so that InitializeArmyAI can pass it to OnCreateAI.
static int l_SetArmyPlans(lua_State* L) {
    const char* name = luaL_checkstring(L, 1);
    const char* plans = lua_isstring(L, 2) ? lua_tostring(L, 2) : nullptr;
    auto* sim = get_sim(L);
    if (!sim) return 0;

    auto* brain = sim->get_army_by_name(name);
    if (!brain || brain->lua_table_ref() < 0) return 0;

    // Set brain.PlanName = plans
    lua_rawgeti(L, LUA_REGISTRYINDEX, brain->lua_table_ref());
    lua_pushstring(L, "PlanName");
    if (plans) {
        lua_pushstring(L, plans);
    } else {
        lua_pushstring(L, "");
    }
    lua_rawset(L, -3);
    lua_pop(L, 1); // pop brain table
    return 0;
}

static int l_SetArmyStart(lua_State* L) {
    auto* sim = get_sim(L);
    i32 army = resolve_army(L, 1, sim);
    f32 x = static_cast<f32>(luaL_checknumber(L, 2));
    f32 z = static_cast<f32>(luaL_checknumber(L, 3));
    if (sim) {
        auto* brain = sim->get_army(army);
        // SetArmyStart carries no height; the start point is on the surface.
        // (With y = 0 the initial ACU spawned inside the terrain.)
        const f32 y = sim->terrain() ? sim->terrain()->get_surface_height(x, z) : 0.0f;
        if (brain) brain->set_start_position({x, y, z});
    }
    return 0;
}

/// GenerateArmyStart(army): a start for an army with no marker (a
/// campaign's), as Moho's CArmyImpl::GenerateArmyStart.
static int l_GenerateArmyStart(lua_State* L) {
    auto* sim = get_sim(L);
    if (!sim) return 0;
    auto* brain = sim->get_army(resolve_army(L, 1, sim));
    if (!brain) return 0;
    sim->generate_army_start(*brain);
    return 0;
}

/// SetIgnorePlayableRect(army, flag): the army's units may go anywhere on
/// the map (faf-re cfunc_SetIgnorePlayableRectL, CArmyImpl::UseWholeMap).
static int l_SetIgnorePlayableRect(lua_State* L) {
    auto* sim = get_sim(L);
    if (!sim) return 0;
    if (auto* brain = sim->get_army(resolve_army(L, 1, sim)))
        brain->set_use_whole_map(lua_toboolean(L, 2) != 0);
    return 0;
}

/// GetDepositsAroundPoint(X, Z, Radius, Type): the map's deposits about a
/// point (FAF's patch; see push_deposits_around_point).
static int l_GetDepositsAroundPoint(lua_State* L) {
    const auto* sim = get_sim(L);
    if (!sim) return 0;
    return push_deposits_around_point(L, sim->resource_deposits());
}

/// SessionIsReplay() in the sim: whether the game is a replay being played
/// (FAF's SimIsReplay patch answers the session's isReplay; the original
/// answers false). FAF's score.lua reads it beside GetFocusArmy, to choose
/// what Sync.Score shows the local player, so it decides nothing the game
/// does. A saved game catching up plays back too, but it is the player's
/// game.
static int l_SessionIsReplay(lua_State* L) {
    const auto* sim = get_sim(L);
    lua_pushboolean(L, sim && sim->playback() && !sim->resuming() ? 1 : 0);
    return 1;
}

static int l_SessionIsActive(lua_State* L) {
    // Check if session_active flag is stored in registry
    lua_pushstring(L, "osc_session_active");
    lua_rawget(L, LUA_REGISTRYINDEX);
    bool active = lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);
    lua_pushboolean(L, active);
    return 1;
}

static int l_SessionGetScenarioInfo(lua_State* L) {
    lua_getglobal(L, "ScenarioInfo");
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        lua_newtable(L);
    }
    return 1;
}

/// ShouldCreateInitialArmyUnits(): false when `/noinitialunits` is on the
/// command line, as Moho's asks CFG_GetArgOption (faf-re
/// cfunc_ShouldCreateInitialArmyUnitsL). Retail's ScenarioUtilities asks it
/// before making each army's starting units. Like Moho's, it reads this
/// process's command line, not the game's setup.
static int l_ShouldCreateInitialArmyUnits(lua_State* L) {
    if (lua_gettop(L) != 0) {
        return arg_count_error(L, "", 0, lua_gettop(L));
    }
    lua_pushboolean(L, command_line_has("/noinitialunits") ? 0 : 1);
    return 1;
}

// ====================================================================
// Orders / Commands
// ====================================================================

// Helper: iterate a Lua table of unit tables, calling fn for each valid Unit*.
static void for_each_unit_in_table(lua_State* L, int table_idx,
                                    void (*fn)(sim::Unit*, void*),
                                    void* ctx) {
    if (!lua_istable(L, table_idx)) return;
    lua_pushnil(L);
    while (lua_next(L, table_idx) != 0) {
        if (auto* e = static_cast<sim::Entity*>(osc_rawget_cobject(L, -1));
            e && e->is_unit() && !e->destroyed()) {
            fn(static_cast<sim::Unit*>(e), ctx);
        }
        lua_pop(L, 1); // value (keep key for lua_next)
    }
}

// Helper: extract Vector3 position from a Lua table at stack index.
static sim::Vector3 extract_position(lua_State* L, int idx) {
    sim::Vector3 pos;
    if (!lua_istable(L, idx)) return pos;
    lua_pushnumber(L, 1);
    lua_gettable(L, idx);
    pos.x = static_cast<f32>(lua_tonumber(L, -1));
    lua_pop(L, 1);
    lua_pushnumber(L, 2);
    lua_gettable(L, idx);
    pos.y = static_cast<f32>(lua_tonumber(L, -1));
    lua_pop(L, 1);
    lua_pushnumber(L, 3);
    lua_gettable(L, idx);
    pos.z = static_cast<f32>(lua_tonumber(L, -1));
    lua_pop(L, 1);
    return pos;
}

// Collect the entity ids of live units from a Lua table of units -- or of
// blips, which stand for their units (an AI orders an attack on the blips it
// sees). One unit on its own counts too, as in Moho: FAF's AI calls
// IssueClearCommands(scout).
static std::vector<sim::EntityId> collect_unit_ids(lua_State* L, int table_idx) {
    std::vector<sim::EntityId> ids;
    if (!lua_istable(L, table_idx)) return ids;
    if (table_idx < 0) table_idx = lua_gettop(L) + table_idx + 1;
    if (is_object_handle(L, table_idx)) {
        if (auto* e = extract_entity(L, table_idx); e && e->is_unit() && !e->destroyed())
            ids.push_back(e->entity_id());
        return ids;
    }
    lua_pushnil(L);
    while (lua_next(L, table_idx) != 0) {
        if (auto* e = extract_entity(L, lua_gettop(L)); e && e->is_unit() && !e->destroyed())
            ids.push_back(e->entity_id());
        lua_pop(L, 1); // value (keep key for lua_next)
    }
    return ids;
}

// Moho's func_GetUnitList (faf-re CollectLiveUnitsFromLuaTable, 0x006EEE40):
// the live units of the list at `idx`, read from its entries 1 to n, a
// destroyed or dead one left out. Anything but a table, and an entry that is
// no game object (SCR_ScriptObjectSlot) or no unit, raise its errors. `help`
// is the calling function's help text.
static std::vector<sim::EntityId> live_unit_list(lua_State* L, int idx, const char* help) {
    if (!lua_istable(L, idx)) {
        luaL_error(L, "Invalid unit set in %s; expected a table but got a %s", help,
                   lua_typename(L, lua_type(L, idx)));
        return {};
    }
    if (idx < 0) idx = lua_gettop(L) + idx + 1;
    std::vector<sim::EntityId> ids;
    auto* sim = get_sim(L);
    if (!sim) return ids;
    const int count = luaL_getn(L, idx);
    for (int i = 1; i <= count; ++i) {
        lua_rawgeti(L, idx, i);
        const int entry = lua_gettop(L);
        // (a blip names its entity by id alone: a game object, but no unit)
        if (!lua_istable(L, entry) || !is_object_handle(L, entry)) {
            luaL_error(L, "Expected a game object. (Did you call with '.' instead of ':'?)");
            return {};
        }
        sim::rawget_key(L, entry, sim::LuaKey::CObject);
        const bool held = lua_isuserdata(L, -1) != 0;
        void* object = held ? lua_touserdata(L, -1) : nullptr;
        lua_settop(L, entry - 1);
        if (held && !object) {
            continue; // its entity is gone, as Moho's null script object
        }
        const sim::Entity* e = object && sim->entity_registry().holds(object)
                                   ? static_cast<const sim::Entity*>(object)
                                   : nullptr;
        if (!e || !e->is_unit()) {
            luaL_error(L, "Incorrect type of game object.  (Did you call with '.' instead of "
                          "':'?)");
            return {};
        }
        const auto& unit = static_cast<const sim::Unit&>(*e);
        if (!unit.destroyed() && !unit.is_dying()) {
            ids.push_back(unit.entity_id());
        }
    }
    return ids;
}

// Route a command for a table of units through SimState. In single-player (and
// for deterministic AI/sim orders under multiplayer) this applies the order
// directly; a networked client's *local human* orders are instead handed to the
// lockstep session to broadcast + schedule. Replaces the direct push_command
// loops so every Issue* obeys the multiplayer command path uniformly.
static u32 route_units_command(lua_State* L, int table_idx, const sim::UnitCommand& cmd,
                               bool clear) {
    auto* sim = get_sim(L);
    if (!sim) return 0;
    auto ids = collect_unit_ids(L, table_idx);
    return ids.empty() ? 0 : sim->route_command(ids, cmd, clear);
}

// Moho's func_Validate_IssueCommand; factories_only is IssueFactoryAssist's filter.
// L5 single-pass: walks Unit* directly with pre-resolved CommandCap enum bitmask
// and static CategoryName("FACTORY") instead of re-looking up every EntityId.
static std::vector<sim::EntityId> units_with_command_cap(lua_State* L, const std::string& cap,
                                                         bool factories_only = false) {
    std::vector<sim::EntityId> ids;
    if (!lua_istable(L, 1)) return ids;
    const std::optional<sim::CommandCap> cap_enum = sim::find_command_cap(cap);
    const bool movement = cap == "RULEUCC_Move" || cap == "RULEUCC_Guard" ||
                          cap == "RULEUCC_Patrol" || cap == "RULEUCC_Ferry";
    static const sim::CategoryName kFactory("FACTORY");
    const auto accept = [&](const sim::Entity* e) {
        if (!e || !e->is_unit() || e->destroyed()) return;
        const auto& unit = static_cast<const sim::Unit&>(*e);
        const bool has_cap = cap_enum ? unit.has_command_cap(*cap_enum) : unit.has_command_cap(cap);
        if (!has_cap) return;
        if (factories_only) {
            if (!unit.has_category(kFactory)) return;
        } else if (movement && unit.keeps_rally_orders()) {
            return;
        }
        ids.push_back(unit.entity_id());
    };
    if (is_object_handle(L, 1)) {
        accept(extract_entity(L, 1));
        return ids;
    }
    lua_pushnil(L);
    while (lua_next(L, 1) != 0) {
        accept(extract_entity(L, lua_gettop(L)));
        lua_pop(L, 1);
    }
    return ids;
}

// The target point an Issue* picks as it reads its target into a CAiTarget (Moho's SetTarget or
// UpdateTarget), before its command picks its own.
static void read_target(lua_State* L, const sim::Entity& target) {
    auto* sim = get_sim(L);
    if (sim && target.is_unit() && !target.destroyed()) {
        (void)static_cast<const sim::Unit&>(target).pick_target_point(sim->random());
    }
}

static u32 route_capable_command(lua_State* L, const std::string& cap, const sim::UnitCommand& cmd,
                                 bool factories_only = false, const sim::Entity* read = nullptr) {
    auto* sim = get_sim(L);
    const auto ids = units_with_command_cap(L, cap, factories_only);
    if (!sim || ids.empty()) {
        return 0;
    }
    if (read) {
        read_target(L, *read);
    }
    return sim->route_command(ids, cmd, false);
}

// faf-re cfunc_IssueRepairL and its siblings: the target never takes its own order. Reclaim and
// Capture read their target before they drop it from the units, Repair and Sacrifice after.
static void route_capable_command_but_target(lua_State* L, const std::string& cap,
                                             const sim::UnitCommand& cmd, const sim::Entity& target,
                                             bool read_first) {
    auto* sim = get_sim(L);
    auto ids = units_with_command_cap(L, cap);
    if (!sim || ids.empty()) {
        return;
    }
    if (read_first) {
        read_target(L, target);
    }
    std::erase(ids, cmd.target_id);
    if (ids.empty()) {
        return;
    }
    if (!read_first) {
        read_target(L, target);
    }
    sim->route_command(ids, cmd, false);
}

/// A unit, a blip or a position, as Moho's CAiTarget::SetTarget reads it.
static void read_place(lua_State* L, int idx, sim::UnitCommand& cmd) {
    if (auto* sim = get_sim(L); sim && lua_istable(L, idx)) {
        lua_pushstring(L, "_c_blip");
        lua_rawget(L, idx);
        const sim::EntityId id = sim::to_entity_key(L, -1);
        lua_pop(L, 1);
        if (const sim::ReconBlip* blip = id ? sim->find_blip(id) : nullptr) {
            cmd.target_id = blip->id;
            cmd.target_pos = blip->position;
            return;
        }
    }
    const sim::Entity* target = extract_entity(L, idx);
    if (target && target->is_unit() && !target->destroyed()) {
        cmd.target_id = target->entity_id();
        cmd.target_pos = target->position();
        return;
    }
    cmd.target_pos = extract_position(L, idx);
}

static std::vector<sim::EntityId> live_units_with_command_cap(lua_State* L,
                                                              const std::string& cap) {
    auto ids = units_with_command_cap(L, cap);
    auto* sim = get_sim(L);
    std::erase_if(ids, [&](sim::EntityId id) {
        const auto* unit =
            sim ? static_cast<const sim::Unit*>(sim->entity_registry().find(id)) : nullptr;
        return !unit || unit->dead();
    });
    return ids;
}

enum class TargetRead : u8 { BeforeUnits, WithUnits };

static u32 route_to_place(lua_State* L, const std::string& cap, const sim::UnitCommand& cmd,
                          TargetRead read) {
    auto* sim = get_sim(L);
    if (!sim) {
        return 0;
    }
    const auto ids = live_units_with_command_cap(L, cap);
    if (read == TargetRead::BeforeUnits || !ids.empty()) {
        sim::UnitCommand target = cmd;
        sim->pick_target_point(target);
    }
    return ids.empty() ? 0 : sim->route_command(ids, cmd, false, sim::UnitTarget::Place);
}

/// What IssueMove and the other Issue* that return their command return: the
/// command its units took (its id, the handle IsCommandDone and
/// platoon:IsCommandsActive take), or nil when none took it -- as Moho returns
/// the issued CUnitCommand's object, or nil.
static int push_command_handle(lua_State* L, u32 command_id) {
    if (command_id != 0) {
        lua_pushdouble(L, command_id);
    } else {
        lua_pushnil(L);
    }
    return 1;
}

// FlushIntelInRect(minX, minZ, maxX, maxZ): every army forgets what its
// intel found of the units there (SimState::flush_intel_in_rect). Moho reads
// the corners as integers, in reverse (faf-re cfunc_FlushIntelInRectL).
static int l_FlushIntelInRect(lua_State* L) {
    const int n = lua_gettop(L);
    if (n != 4) return arg_count_error(L, "FlushIntelInRect( minX, minZ, maxX, maxZ )", 4, n);
    std::array<i32, 4> corner{};
    for (int i = 4; i >= 1; --i) {
        if (lua_type(L, i) != LUA_TNUMBER) return luaL_typerror(L, i, "integer");
        corner[static_cast<size_t>(i - 1)] = static_cast<i32>(lua_tonumber(L, i));
    }
    if (auto* sim = get_sim(L))
        sim->flush_intel_in_rect(corner[0], corner[1], corner[2], corner[3]);
    return 0;
}

// IsCommandDone(command): whether an Issue*'s command is finished: Moho's
// CUnitCommand is gone (faf-re cfunc_IsCommandDoneL). Retail's factories wait
// on it for a new unit to roll off before they take the next build.
static int l_IsCommandDone(lua_State* L) {
    const int n = lua_gettop(L);
    if (n != 1) return arg_count_error(L, "IsCommandDone(command)", 1, n);
    if (lua_type(L, 1) != LUA_TNUMBER)
        return luaL_error(L, "Expected a game object. (Did you call with '.' instead of ':'?)");
    auto* sim = get_sim(L);
    const lua_Number id = lua_tonumber(L, 1);
    const bool alive =
        sim && id >= 1 && id <= 4294967295.0 && sim->command_alive(static_cast<u32>(id));
    lua_pushboolean(L, alive ? 0 : 1);
    return 1;
}

// IssueMove(units_table, target)
static int l_IssueMove(lua_State* L) {
    sim::UnitCommand cmd;
    cmd.type = sim::CommandType::Move;
    read_place(L, 2, cmd);
    return push_command_handle(L, route_to_place(L, "RULEUCC_Move", cmd, TargetRead::WithUnits));
}

// IssueAggressiveMove(units_table, target): an attack-move.
static int l_IssueAggressiveMove(lua_State* L) {
    sim::UnitCommand cmd;
    cmd.type = sim::CommandType::AggressiveMove;
    read_place(L, 2, cmd);
    return push_command_handle(L, route_to_place(L, "RULEUCC_Move", cmd, TargetRead::BeforeUnits));
}

// IssueFormMove(units, position, formation, degrees),
// IssueFormAggressiveMove and IssueFormPatrol: an order laid out in a
// /lua/formations.lua formation about the position, facing `degrees` (south 0,
// east 90: the engine's heading), held to the slowest unit's pace (M204).
static int form_order(lua_State* L, sim::CommandType type, const char* cap = "RULEUCC_Move") {
    sim::UnitCommand cmd;
    cmd.type = type;
    read_place(L, 2, cmd);
    if (lua_type(L, 3) == LUA_TSTRING) cmd.formation = lua_tostring(L, 3);
    if (lua_isnumber(L, 4)) {
        cmd.has_facing = true;
        cmd.facing = static_cast<f32>(lua_tonumber(L, 4)) * 3.14159265358979f / 180.0f;
    }
    return push_command_handle(L, route_to_place(L, cap, cmd, TargetRead::WithUnits));
}
static int l_IssueFormMove(lua_State* L) {
    return form_order(L, sim::CommandType::Move);
}
static int l_IssueFormAggressiveMove(lua_State* L) {
    return form_order(L, sim::CommandType::AggressiveMove);
}
static int l_IssueFormPatrol(lua_State* L) {
    form_order(L, sim::CommandType::Patrol, "RULEUCC_Patrol");
    return 0;
}

// IssueStop(units_table): a Stop at the back of each queue (faf-re
// cfunc_IssueStopL issues it without clearing).
static int l_IssueStop(lua_State* L) {
    sim::UnitCommand cmd;
    cmd.type = sim::CommandType::Stop;
    route_units_command(L, 1, cmd, false);
    return 0;
}

// IssuePause(units): a Pause at the back of each unit's queue, as Moho's
// (faf-re cfunc_IssuePauseL 0x006F1C50: IssueSimpleUnitCommand, which issues
// without clearing). As the order comes up, a unit that can pause toggles its
// pause (Unit::order_pause). Retail's and FAF's scripts never call it: their
// pause button is the UI's SetPaused.
static int l_IssuePause(lua_State* L) {
    const int n = lua_gettop(L);
    if (n != 1) return arg_count_error(L, "IssuePause", 1, n);
    const auto ids = live_unit_list(L, 1, "IssuePause");
    auto* sim = get_sim(L);
    if (sim && !ids.empty()) {
        sim::UnitCommand cmd;
        cmd.type = sim::CommandType::Pause;
        sim->route_command(ids, cmd, false);
    }
    return 0;
}

static int l_IssueClearCommands(lua_State* L) {
    auto* sim = get_sim(L);
    if (!sim) {
        return 0;
    }
    sim::SimContext ctx = sim->sim_context();
    ctx.L = L;
    for (const sim::EntityId id : collect_unit_ids(L, 1)) {
        auto* e = sim->entity_registry().find(id);
        // The queue cleared, and no more: each task that ends decides whether its move does
        // (Moho's ClearCommandQueue, for no order; its tasks take that for an instant one, as a
        // Stop is). A patrol or attack-move still waiting for its path keeps its place in the
        // army's queue, and goes there.
        if (e && !e->destroyed() && e->is_unit()) {
            static_cast<sim::Unit*>(e)->clear_commands(ctx, sim::CommandType::Stop);
        }
        e = sim->entity_registry().find(id);
        if (e && !e->destroyed() && e->is_unit()) {
            static_cast<sim::Unit*>(e)->stop_attacker(L);
        }
    }
    return 0;
}

// ====================================================================
// IssueToUnit* — single-unit variants of Issue* commands.
// These are engine globals called extensively by FA's AI code.
// Each takes a single unit entity table (not a table of units).
// ====================================================================

// Helper: extract a Unit* from a single entity table at stack index.
static sim::Unit* extract_unit(lua_State* L, int idx) {
    auto* e = extract_entity(L, idx);
    if (e && e->is_unit() && !e->destroyed())
        return static_cast<sim::Unit*>(e);
    return nullptr;
}

// IssueToUnitClearCommands(unit)
static int l_IssueToUnitClearCommands(lua_State* L) {
    auto* u = extract_unit(L, 1);
    auto* sim = get_sim(L);
    if (u && sim) {
        sim::SimContext ctx = sim->sim_context();
        ctx.L = L;
        u->clear_commands(ctx, sim::CommandType::Stop); // as IssueClearCommands
    }
    return 0;
}

// IssueToUnitStop(unit): FAF's SimHooks.lua IssueStop for one unit.
static int l_IssueToUnitStop(lua_State* L) {
    auto* u = extract_unit(L, 1);
    auto* sim = get_sim(L);
    if (u && sim) {
        sim::UnitCommand cmd;
        cmd.type = sim::CommandType::Stop;
        sim->route_command({u->entity_id()}, cmd, false);
    }
    return 0;
}

// IssueToUnitMove(unit, position)
static int l_IssueToUnitMove(lua_State* L) {
    auto* u = extract_unit(L, 1);
    if (!u) return 0;
    auto target_pos = extract_position(L, 2);
    sim::UnitCommand cmd;
    cmd.type = sim::CommandType::Move;
    cmd.target_pos = target_pos;
    if (auto* sim = get_sim(L)) {
        sim->number_command(cmd);
    }
    u->push_command(cmd, false);
    return 0;
}

// IssueToUnitMoveOffFactory(unit, position)
static int l_IssueToUnitMoveOffFactory(lua_State* L) {
    auto* u = extract_unit(L, 1);
    if (!u) return 0;
    auto target_pos = extract_position(L, 2);
    sim::UnitCommand cmd;
    cmd.type = sim::CommandType::Move;
    cmd.target_pos = target_pos;
    if (auto* sim = get_sim(L)) {
        sim->number_command(cmd);
    }
    u->push_command(cmd, true);
    return 0;
}

// IssueAttack(units_table, target): a unit, or a position (a ground attack,
// as Moho's command target takes either; retail's AI attacks positions).
static int l_IssueAttack(lua_State* L) {
    auto* sim = get_sim(L);
    if (!sim) return 0;

    sim::UnitCommand cmd;
    cmd.type = sim::CommandType::Attack;
    if (lua_istable(L, 2) && !is_object_handle(L, 2)) {
        cmd.target_pos = extract_position(L, 2);
    } else {
        auto* target = extract_entity(L, 2);
        if (!target || target->destroyed()) return 0;
        read_target(L, *target);
        cmd.target_id = target->entity_id();
        cmd.target_pos = target->position();
    }
    return push_command_handle(L, route_capable_command(L, "RULEUCC_Attack", cmd));
}

// IssueFormAttack(units, target, formation, degrees): an attack laid out in a
// /lua/formations.lua formation about the target, facing `degrees` as
// IssueFormMove's do (faf-re cfunc_IssueFormAttackL: UNITCOMMAND_FormAttack).
// Unlike IssueAttack it returns nothing.
static int l_IssueFormAttack(lua_State* L) {
    sim::UnitCommand cmd;
    cmd.type = sim::CommandType::Attack;
    if (lua_istable(L, 2) && !is_object_handle(L, 2)) {
        cmd.target_pos = extract_position(L, 2);
    } else {
        auto* target = extract_entity(L, 2);
        if (!target || target->destroyed()) return 0;
        read_target(L, *target);
        cmd.target_id = target->entity_id();
        cmd.target_pos = target->position();
    }
    if (lua_type(L, 3) == LUA_TSTRING) cmd.formation = lua_tostring(L, 3);
    if (lua_isnumber(L, 4)) {
        cmd.has_facing = true;
        cmd.facing = static_cast<f32>(lua_tonumber(L, 4)) * 3.14159265358979f / 180.0f;
    }
    cmd.form_attack = true;
    route_capable_command(L, "RULEUCC_Attack", cmd);
    return 0;
}

// IssueGuard(units_table, target_entity)
static int l_IssueGuard(lua_State* L) {
    auto* sim = get_sim(L);
    if (!sim) return 0;

    sim::UnitCommand cmd;
    cmd.type = sim::CommandType::Guard;
    if (lua_istable(L, 2) && !is_object_handle(L, 2)) {
        // A place to guard (retail's AI guards bases and markers by
        // position): only mobile units take it (SimState::takes_command).
        cmd.target_pos = extract_position(L, 2);
    } else {
        auto* target = extract_entity(L, 2);
        if (!target || target->destroyed() || !target->is_unit()) return 0;
        read_target(L, *target);
        cmd.target_id = target->entity_id();
        cmd.target_pos = target->position();
    }
    route_capable_command(L, "RULEUCC_Guard", cmd);
    return 0;
}

static int l_IssueFactoryAssist(lua_State* L) {
    auto* target = extract_entity(L, 2);
    if (!target || target->destroyed() || !target->is_unit()) {
        return 0;
    }
    sim::UnitCommand cmd;
    cmd.type = sim::CommandType::Guard;
    cmd.target_id = target->entity_id();
    cmd.target_pos = target->position();
    route_capable_command(L, "RULEUCC_Guard", cmd, true, target);
    return 0;
}

// IssueRepair(units_table, target_entity)
static int l_IssueRepair(lua_State* L) {
    auto* sim = get_sim(L);
    if (!sim) return 0;

    auto* target = extract_entity(L, 2);
    if (!target || target->destroyed() || !target->is_unit()) return 0;

    sim::UnitCommand cmd;
    cmd.type = sim::CommandType::Repair;
    cmd.target_id = target->entity_id();
    cmd.target_pos = target->position();
    route_capable_command_but_target(L, "RULEUCC_Repair", cmd, *target, false);
    return 0;
}

// IssueCapture(units_table, target)
static int l_IssueCapture(lua_State* L) {
    auto* sim = get_sim(L);
    if (!sim) return 0;

    auto* target = extract_entity(L, 2);
    if (!target || target->destroyed() || !target->is_unit()) return 0;

    sim::UnitCommand cmd;
    cmd.type = sim::CommandType::Capture;
    cmd.target_id = target->entity_id();
    cmd.target_pos = target->position();
    route_capable_command_but_target(L, "RULEUCC_Capture", cmd, *target, true);
    return 0;
}

static int l_IssueDive(lua_State* L) {
    sim::UnitCommand cmd;
    cmd.type = sim::CommandType::Dive;
    return push_command_handle(L, route_units_command(L, 1, cmd, false));
}

// ====================================================================
// Units change army by replacement (M206v; Moho's Sim::TransferUnit, faf-re
// Sim.cpp). A new unit of the new army takes the old one's place and the
// old one is destroyed, so none of the old owner's script state (threads,
// AI manager data, callbacks) follows the unit. Scripts carry over what
// they keep -- veterancy, enhancements, fuel, silo ammo, shield -- by
// applying it to the unit returned (retail's and FAF's
// TransferUnitsOwnership).
// ====================================================================

// From moho_bindings_internal.hpp: the entity a handle names
// (moho_bindings.cpp), and Entity:Destroy.
sim::Entity* check_entity(lua_State* L, int idx);
int entity_Destroy(lua_State* L);

/// A live unit (not destroyed, not dying) by id, or null.
static sim::Unit* transferable_unit(sim::SimState& sim, sim::EntityId id) {
    auto* e = sim.entity_registry().find(id);
    if (!e || e->destroyed() || !e->is_unit()) return nullptr;
    auto* u = static_cast<sim::Unit*>(e);
    return u->is_dying() ? nullptr : u;
}

/// Move `unit_id` to `army` (0-based) as Moho's TransferUnit does, its
/// stored and carried units with it: the new unit's id, 0 when none was
/// made (the unit is dead, its blueprint makes none, or the new army is at
/// its unit cap -- its brain then hears OnFailedUnitTransfer).
static sim::EntityId transfer_unit(lua_State* L, sim::SimState& sim, sim::EntityId unit_id,
                                   int army) {
    auto& registry = sim.entity_registry();
    sim::Unit* unit = transferable_unit(sim, unit_id);
    if (!unit) {
        return sim::EntityId();
    }

    // Its stored units come out of storage and change army first.
    std::vector<sim::EntityId> stored;
    for (const sim::EntityId id : std::vector<sim::EntityId>(unit->stored_ids())) {
        unit = transferable_unit(sim, unit_id);
        auto* s = transferable_unit(sim, id);
        if (!unit || !s) continue;
        unit->remove_from_storage(*s, registry, L);
        stored.push_back(transfer_unit(L, sim, id, army));
    }
    // So do the mobile units it carries, taken off in the order their
    // slots were given, so each gets the same slot on the new transport.
    unit = transferable_unit(sim, unit_id);
    if (!unit) {
        return sim::EntityId();
    }
    std::vector<sim::EntityId> carried;
    if (const auto* slots = unit->built_transport_slots())
        for (const auto& slot : slots->slots()) carried.push_back(slot.unit_id);
    for (const sim::EntityId id : unit->cargo_ids()) {
        if (std::find(carried.begin(), carried.end(), id) == carried.end()) carried.push_back(id);
    }
    std::erase_if(carried, [&](sim::EntityId id) {
        const auto* c = transferable_unit(sim, id);
        return !c || !c->is_mobile() || c->transport_id() != unit_id || unit->is_stored_unit(id);
    });
    unit->detach_cargo(carried, registry, L);
    for (sim::EntityId& id : carried) {
        id = transfer_unit(L, sim, id, army);
    }

    // The replacement: made where the old one stands, complete.
    unit = transferable_unit(sim, unit_id);
    if (!unit) {
        return sim::EntityId();
    }
    const std::string bp = unit->blueprint_id();
    bool at_cap = false;
    const sim::EntityId new_id =
        spawn_complete_unit(L, sim, bp.c_str(), army, unit->position(), unit->orientation(), unit,
                            CapGate::Silent, &at_cap);
    if (!new_id) {
        if (at_cap) sim.brain_hears(army, "OnFailedUnitTransfer");
        return sim::EntityId();
    }
    lua_pop(L, 1);
    unit = transferable_unit(sim, unit_id);
    auto* fresh = transferable_unit(sim, new_id);
    if (!fresh) {
        return sim::EntityId();
    }
    if (unit) {
        if (unit->health() != fresh->health()) fresh->set_health(unit->health());
        fresh->set_custom_name(unit->custom_name());
    }

    // Its stored and carried units come back aboard (each one's scripts
    // run, so the new unit is looked up again every time).
    for (const sim::EntityId id : stored) {
        fresh = transferable_unit(sim, new_id);
        if (auto* s = transferable_unit(sim, id);
            s && fresh && fresh->transport_has_available_storage())
            fresh->add_to_storage(*s, registry, L);
    }
    for (const sim::EntityId id : carried) {
        fresh = transferable_unit(sim, new_id);
        if (auto* c = transferable_unit(sim, id); c && fresh)
            c->attach_to_transport(fresh, registry, L);
    }

    // The old one is destroyed: a hand-over, not a loss. A structure's
    // ground stays occupied by its replacement.
    if (sim::Entity* old = registry.find(unit_id)) {
        static_cast<sim::Unit*>(old)->set_transferred();
    }
    unit = transferable_unit(sim, unit_id);
    if (unit && unit->lua_table_ref() >= 0) {
        lua_pushcfunction(L, entity_Destroy);
        lua_rawgeti(L, LUA_REGISTRYINDEX, unit->lua_table_ref());
        if (lua_pcall(L, 1, 0, 0) != 0) {
            spdlog::warn("ChangeUnitArmy: destroying #{}: {}", unit_id, lua_tostring(L, -1));
            lua_pop(L, 1);
        }
    }
    return transferable_unit(sim, new_id) ? new_id : sim::EntityId();
}

/// NotifyUpgrade(from, to): an upgrade's new unit takes over from the old
/// one, as Moho's cfunc_NotifyUpgradeL hands it over. Retail calls it from
/// OnStopBuild as the upgrade finishes, then destroys `from`.
/// 1. `to` gets `from`'s orders, but the upgrade that made it.
/// 2. A factory's rally orders replace the new factory's.
/// 3. `to` takes `from`'s place in its platoon, in its squad.
/// 4. The repeat flag carries over, `to` told OnStartRepeatQueue or
///    OnStopRepeatQueue as it turns on or off.
/// 5. `to` keeps `from`'s share of health.
/// 6. Units guarding `from` guard `to`.
/// (Moho also queues the pair for the allies' UI; the engine's selection
/// follows an upgrade on its own.)
static int l_NotifyUpgrade(lua_State* L) {
    if (lua_gettop(L) != 2) return arg_count_error(L, "NotifyUpgrade(from,to)", 2, lua_gettop(L));
    auto* sim = get_sim(L);
    const auto live = [](sim::Entity* e) -> sim::Unit* {
        if (!e || e->destroyed() || !e->is_unit()) return nullptr;
        auto* u = static_cast<sim::Unit*>(e);
        return u->is_dying() ? nullptr : u;
    };
    sim::Unit* from = live(check_entity(L, 1));
    sim::Unit* to = live(check_entity(L, 2));
    if (!from) return luaL_error(L, "Passed in invalid source object to upgrade");
    if (!to) return luaL_error(L, "Passed in invalid destination object to upgrade");
    if (!sim) return 0;

    const auto same_blueprint = [](const std::string& a, const std::string& b) {
        return a.size() == b.size() &&
               std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
                   return std::tolower(static_cast<unsigned char>(x)) ==
                          std::tolower(static_cast<unsigned char>(y));
               });
    };
    for (const sim::UnitCommand& cmd : std::vector<sim::UnitCommand>(from->command_queue().begin(),
                                                                     from->command_queue().end())) {
        if (cmd.type == sim::CommandType::Upgrade &&
            same_blueprint(cmd.blueprint_id, to->blueprint_id()))
            continue;
        to->append_command(cmd);
    }

    if (from->keeps_rally_orders() && to->keeps_rally_orders()) {
        to->clear_rally_orders();
        for (const sim::UnitCommand& rally : from->rally_orders()) to->add_rally_order(rally);
    }

    if (auto* brain = sim->get_army(from->army())) {
        brain->remove_unit_from_other_platoons(to->entity_id(), nullptr);
        if (sim::Platoon* p = brain->find_unit_platoon(from->entity_id())) {
            const std::string squad = p->get_unit_squad(from->entity_id());
            p->add_unit(to->entity_id());
            p->set_unit_squad(to->entity_id(), squad);
            p->remove_unit(from->entity_id());
        }
    }

    const sim::EntityId from_id = from->entity_id();
    const sim::EntityId to_id = to->entity_id();
    const bool repeat = from->repeat_queue();
    const bool was = to->repeat_queue();
    to->set_repeat_queue(repeat);
    to->request_ui_refresh();
    if (repeat && !was) to->call_lua_method(L, "OnStartRepeatQueue");
    else if (!repeat && was) to->call_lua_method(L, "OnStopRepeatQueue");

    // The scripts above may have ended either unit.
    from = live(sim->entity_registry().find(from_id));
    to = live(sim->entity_registry().find(to_id));
    if (!from || !to) return 0;
    if (from->max_health() > 0.0f) {
        const f32 health = to->max_health() * (from->health() / from->max_health());
        if (health != to->health()) to->set_health(health);
    }
    sim->entity_registry().for_each_unit([&](sim::Entity& e) {
        if (!e.destroyed() && e.is_unit()) {
            static_cast<sim::Unit&>(e).retarget_guard(from_id, *to);
        }
    });
    return 0;
}

// ChangeUnitArmy(unit, army): Moho's cfunc_ChangeUnitArmyL. The unit (and
// what it carries) changes army by replacement; returns the new unit, or
// nil. A unit already of that army is an error; a commander, a unit being
// built or one carrying a commander stays as it is (nil). FAF's exe gives the
// first two (FA-Binary-Patches hooks/HTransferACUs.cpp NOPs that refusal), a
// unit being built as a complete one; FAF's Lua refuses commanders again
// unless its third argument, noRestrictions, is set (SimHooks.lua).
static int l_ChangeUnitArmy(lua_State* L) {
    if (lua_gettop(L) != 2)
        return arg_count_error(L, "ChangeUnitArmy(unit, army)", 2, lua_gettop(L));
    auto* sim = get_sim(L);
    auto* e = check_entity(L, 1);
    if (!sim || !e || !e->is_unit()) {
        lua_pushnil(L);
        return 1;
    }
    auto* unit = static_cast<sim::Unit*>(e);
    const int army = resolve_army(L, 2, sim);
    if (unit->army() == army) return luaL_error(L, "Unit already belongs to army %d", army);
    if (!sim->faf_exe() && (unit->is_being_built() || unit->has_category("COMMAND"))) {
        lua_pushnil(L);
        return 1;
    }
    for (const sim::EntityId id : unit->cargo_ids()) {
        const auto* c = sim->entity_registry().find(id);
        if (c && c->is_unit() && static_cast<const sim::Unit*>(c)->has_category("COMMAND")) {
            lua_pushnil(L);
            return 1;
        }
    }
    const sim::EntityId old_id = unit->entity_id(); // the unit is gone after
    const sim::EntityId new_id = transfer_unit(L, *sim, old_id, army);
    auto* fresh = new_id ? sim->entity_registry().find(new_id) : nullptr;
    if (fresh && fresh->lua_table_ref() >= 0) {
        spdlog::info("ChangeUnitArmy: #{} to army {} as #{}", old_id, army, new_id);
        lua_rawgeti(L, LUA_REGISTRYINDEX, fresh->lua_table_ref());
    } else {
        lua_pushnil(L);
    }
    return 1;
}

// IssueUpgrade(units_table, blueprintId)
static int l_IssueUpgrade(lua_State* L) {
    const char* bp_id = luaL_checkstring(L, 2);

    sim::UnitCommand cmd;
    cmd.type = sim::CommandType::Upgrade;
    cmd.blueprint_id = bp_id;
    route_units_command(L, 1, cmd, false);
    return 0;
}

// IssueScript(units, args): a Script order (M206w) after what each unit
// has, its task the class args.TaskName names (retail's AI enhances its
// commander so: {TaskName = 'EnhanceTask', Enhancement = ...}).
static int l_IssueScript(lua_State* L) {
    luaL_checktype(L, 2, LUA_TTABLE);
    sim::UnitCommand cmd;
    cmd.type = sim::CommandType::Script;
    auto bytes = sim::lua_to_bytes(L, 2);
    if (!bytes) return luaL_error(L, "IssueScript: its table can't be carried (nested too deep)");
    cmd.script_args = std::move(*bytes);
    route_units_command(L, 1, cmd, false);
    return 0;
}

// IssueEnhancement(units_table, enhancementName): the engine's own (retail
// enhances through IssueScript's EnhanceTask).
static int l_IssueEnhancement(lua_State* L) {
    const char* enh_name = luaL_checkstring(L, 2);

    sim::UnitCommand cmd;
    cmd.type = sim::CommandType::Enhance;
    cmd.blueprint_id = enh_name;

    struct Ctx { sim::UnitCommand cmd; lua_State* L; };
    Ctx ctx{cmd, L};
    for_each_unit_in_table(L, 1, [](sim::Unit* u, void* c) {
        auto* ec = static_cast<Ctx*>(c);
        // Cancel any in-progress enhancement before clearing queue
        if (u->is_enhancing()) {
            u->cancel_enhance(ec->L);
        }
        u->push_command(ec->cmd, true);
    }, &ctx);
    return 0;
}

// IssueBuildMobile(units, position, blueprintId, cells[, all]): Moho gives the
// build to the one unit that can build it nearest the site (3-D distance), and
// none if no unit can (faf-re cfunc_IssueBuildMobileL). FAF's game takes a
// fifth argument: true gives it to every unit instead, once one can build it.
static int l_IssueBuildMobile(lua_State* L) {
    auto target_pos = extract_position(L, 2);
    const char* bp_id = luaL_checkstring(L, 3);
    auto* sim = get_sim(L);
    if (!sim) return 0;

    sim::UnitCommand cmd;
    cmd.type = sim::CommandType::BuildMobile;
    cmd.target_pos = target_pos;
    cmd.blueprint_id = bp_id;

    const auto ids = collect_unit_ids(L, 1);
    sim::EntityId nearest{};
    f32 nearest_d2 = 0.0f;
    for (const sim::EntityId id : ids) {
        const sim::Entity* e = sim->entity_registry().find(id);
        if (!e || !e->is_unit()) continue;
        const auto& u = static_cast<const sim::Unit&>(*e);
        const auto* brain = sim->get_army(u.army());
        if (!sim::blueprint_can_build(L, u.blueprint_id(), bp_id) ||
            (brain && brain->is_build_restricted(bp_id)))
            continue;
        const sim::Vector3& p = u.position();
        const f32 dx = p.x - target_pos.x;
        const f32 dy = p.y - target_pos.y;
        const f32 dz = p.z - target_pos.z;
        const f32 d2 = dx * dx + dy * dy + dz * dz;
        if (!nearest || d2 < nearest_d2) {
            nearest = id;
            nearest_d2 = d2;
        }
    }
    if (!nearest) {
        return 0;
    }
    if (lua_toboolean(L, 5)) {
        sim->route_command(ids, cmd, false);
    } else {
        sim->route_command({nearest}, cmd, false);
    }
    return 0;
}

// IssueBuildFactory(units_table, blueprintId, count)
static int l_IssueBuildFactory(lua_State* L) {
    const char* bp_id = luaL_checkstring(L, 2);
    int count = lua_isnumber(L, 3) ? static_cast<int>(lua_tonumber(L, 3)) : 1;

    sim::UnitCommand cmd;
    cmd.type = sim::CommandType::BuildFactory;
    cmd.blueprint_id = bp_id;

    for (int i = 0; i < count; i++) {
        route_units_command(L, 1, cmd, false);
    }
    return 0;
}

// IssueMoveOffFactory(units_table, target) — clears commands, issues Move
static int l_IssueMoveOffFactory(lua_State* L) {
    sim::UnitCommand cmd;
    cmd.type = sim::CommandType::Move;
    read_place(L, 2, cmd);
    cmd.from_factory = true;
    return push_command_handle(L, route_to_place(L, "RULEUCC_Move", cmd, TargetRead::WithUnits));
}

// IssueFactoryRallyPoint(units_table, target): a Move, after their other
// rally orders, for what each factory among the units builds (Moho: one
// command in each factory's command queue; M206j).
static int l_IssueFactoryRallyPoint(lua_State* L) {
    auto* sim = get_sim(L);
    if (!sim) {
        return 0;
    }
    std::vector<sim::Unit*> factories;
    for_each_unit_in_table(
        L, 1,
        [](sim::Unit* u, void* out) {
            if (!u->dead() && u->keeps_rally_orders() && u->has_command_cap("RULEUCC_Move")) {
                static_cast<std::vector<sim::Unit*>*>(out)->push_back(u);
            }
        },
        &factories);
    if (factories.empty()) {
        return 0;
    }
    sim::UnitCommand move;
    move.type = sim::CommandType::Move;
    read_place(L, 2, move);
    const sim::Vector3 no_rush_at = move.target_id ? sim::Vector3{} : move.target_pos;
    sim::UnitCommand read = move;
    sim->pick_target_point(read);
    for (sim::Unit* u : factories) {
        if (sim->outside_no_rush(u->army(), no_rush_at)) {
            continue;
        }
        if (move.serial == 0) {
            move = sim->make_command(std::move(move), sim::UnitTarget::Place);
        }
        u->add_rally_order(move);
    }
    if (move.command_id == 0) {
        return 0;
    }
    lua_pushdouble(L, move.command_id);
    return 1;
}

// IssueClearFactoryCommands(units_table): clears each factory's rally orders
// (Moho's factory command queue), not its build orders. Retail's AI calls it
// before IssueFactoryRallyPoint; clearing build orders here instead dropped
// the builds it had queued.
static int l_IssueClearFactoryCommands(lua_State* L) {
    for_each_unit_in_table(L, 1, [](sim::Unit* u, void*) { u->clear_rally_orders(); }, nullptr);
    return 0;
}

// IssueReclaim(units_table, target_entity)
static int l_IssueReclaim(lua_State* L) {
    auto* sim = get_sim(L);
    if (!sim) return 0;

    auto* target = extract_entity(L, 2);
    if (!target || target->destroyed()) return 0;

    sim::UnitCommand cmd;
    cmd.type = sim::CommandType::Reclaim;
    cmd.target_id = target->entity_id();
    cmd.target_pos = target->position();
    route_capable_command_but_target(L, "RULEUCC_Reclaim", cmd, *target, true);
    return 0;
}

// CreateProp(position, blueprint_path) -> prop Lua table
static int l_CreateProp(lua_State* L) {
    auto* sim = get_sim(L);
    if (!sim) { lua_pushnil(L); return 1; }

    // Read position from arg 1: {x, y, z} table
    f32 x = 0, y = 0, z = 0;
    if (lua_istable(L, 1)) {
        lua_rawgeti(L, 1, 1);
        if (lua_isnumber(L, -1)) x = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);
        lua_rawgeti(L, 1, 2);
        if (lua_isnumber(L, -1)) y = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);
        lua_rawgeti(L, 1, 3);
        if (lua_isnumber(L, -1)) z = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);
    }

    const char* bp_path = lua_isstring(L, 2) ? lua_tostring(L, 2) : "";
    sim::spawn_prop(L, *sim, bp_path, {x, y, z}, {}, true);
    return 1; // prop Lua table on stack
}

// _c_CreateShield(self, spec) — creates C++ Shield entity and wires to Lua table
// Called from ClassShield.__init in shield.lua. self is the already-constructed
// Shield Lua table, spec has shield params + Owner (the owning unit Lua table).
static int l_CreateShield(lua_State* L) {
    auto* sim = get_sim(L);
    if (!sim) return 0;

    // arg 1 = self (shield Lua table), arg 2 = spec table
    if (!lua_istable(L, 1) || !lua_istable(L, 2)) {
        spdlog::warn("_c_CreateShield: expected (self_table, spec_table)");
        return 0;
    }

    // Read spec.Owner to get the owning unit
    lua_pushstring(L, "Owner");
    lua_rawget(L, 2);
    if (!lua_istable(L, -1)) {
        spdlog::warn("_c_CreateShield: spec.Owner is not a table");
        lua_pop(L, 1);
        return 0;
    }
    int owner_tbl = lua_gettop(L);

    // Get owner's _c_object
    auto* owner_entity = static_cast<sim::Entity*>(osc_rawget_cobject(L, owner_tbl));
    if (!owner_entity || !owner_entity->is_unit()) {
        spdlog::warn("_c_CreateShield: spec.Owner has no valid _c_object unit");
        lua_pop(L, 1); // pop owner table
        return 0;
    }

    auto* owner = static_cast<sim::Unit*>(owner_entity);

    // Read spec.Size
    lua_pushstring(L, "Size");
    lua_rawget(L, 2);
    f32 size = lua_isnumber(L, -1) ? static_cast<f32>(lua_tonumber(L, -1)) : 10.0f;
    lua_pop(L, 1);

    // Read spec.ShieldMaxHealth
    lua_pushstring(L, "ShieldMaxHealth");
    lua_rawget(L, 2);
    f32 max_hp = lua_isnumber(L, -1) ? static_cast<f32>(lua_tonumber(L, -1)) : 250.0f;
    lua_pop(L, 1);

    // Read shield type from spec flags
    std::string shield_type = "Bubble"; // default
    lua_pushstring(L, "PersonalShield");
    lua_rawget(L, 2);
    if (lua_toboolean(L, -1)) shield_type = "Personal";
    lua_pop(L, 1);
    if (shield_type != "Personal") {
        lua_pushstring(L, "PersonalBubble");
        lua_rawget(L, 2);
        if (lua_toboolean(L, -1)) shield_type = "Personal";
        lua_pop(L, 1);
    }

    lua_pop(L, 1); // pop owner table

    // Create Shield C++ entity
    auto shield = std::make_unique<sim::Shield>();
    shield->set_army(owner->army());
    shield->set_position(owner->position());
    shield->owner_id = owner->entity_id();
    shield->size = size;
    shield->shield_type = shield_type;
    shield->set_max_health(max_hp);
    shield->set_health(max_hp);
    shield->set_fraction_complete(1.0f);

    sim::EntityId id = sim->entity_registry().register_entity(std::move(shield));
    auto* shield_ptr = static_cast<sim::Shield*>(sim->entity_registry().find(id));
    if (!shield_ptr) {
        spdlog::warn("_c_CreateShield: failed to register shield entity");
        lua_pop(L, 1); // pop owner table
        return 0;
    }

    // Set _c_object on self table (arg 1)
    sim::push_key(L, sim::LuaKey::CObject);
    lua_pushlightuserdata(L, shield_ptr);
    lua_rawset(L, 1);

    // Set EntityId on self table
    lua_pushstring(L, "EntityId");
    sim::push_entity_id(L, id);
    lua_rawset(L, 1);

    // Store Lua table ref on the C++ entity
    lua_pushvalue(L, 1);
    int ref = luaL_ref(L, LUA_REGISTRYINDEX);
    shield_ptr->set_lua_table_ref(ref);

    // Store shield entity ID on owner unit for O(1) lookup
    owner->set_shield_entity_id(id);

    spdlog::debug("_c_CreateShield: entity #{} for owner #{} (army {}), size={:.1f}, maxHP={:.0f}",
                  id, owner->entity_id(), owner->army(), size, max_hp);

    // NOTE: Do NOT call OnCreate from here! Entity.__post_init (inherited by Shield)
    // calls self:OnCreate(spec) after __init returns. Calling it here too would
    // invoke OnCreate twice, causing ForkThread(self.RegenThread) to fail on the
    // second call (self.RegenThread already set to thread wrapper from first call).

    return 0; // _c_CreateShield returns nothing (self is already on caller's stack)
}

// CreatePropHPR(blueprint_path, x, y, z, heading, pitch, roll) -> prop Lua table
// The angles are degrees (faf-re cfunc_CreatePropHPRL).
static int l_CreatePropHPR(lua_State* L) {
    auto* sim = get_sim(L);
    if (!sim) { lua_pushnil(L); return 1; }

    constexpr f32 kDegToRad = 0.017453292f;
    const auto angle = [L](int idx) {
        return lua_isnumber(L, idx) ? static_cast<f32>(lua_tonumber(L, idx)) * kDegToRad : 0.0f;
    };
    const char* bp_path = lua_isstring(L, 1) ? lua_tostring(L, 1) : "";
    f32 x = lua_isnumber(L, 2) ? static_cast<f32>(lua_tonumber(L, 2)) : 0;
    f32 y = lua_isnumber(L, 3) ? static_cast<f32>(lua_tonumber(L, 3)) : 0;
    f32 z = lua_isnumber(L, 4) ? static_cast<f32>(lua_tonumber(L, 4)) : 0;

    sim::spawn_prop(L, *sim, bp_path, {x, y, z}, sim::hpr_orientation(angle(5), angle(6), angle(7)),
                    true);
    return 1;
}

// SplitProp(prop, blueprint) -> props...: a prop of `blueprint` at each of the
// prop's bones, as Moho's SplitPropIntoBoneChildren makes them; the original goes.
static int l_SplitProp(lua_State* L) {
    auto* sim = get_sim(L);
    auto* prop = extract_entity(L, 1);
    if (!sim || !prop || prop->destroyed() || lua_type(L, 2) != LUA_TSTRING) {
        return 0;
    }
    const std::string bp = lua_tostring(L, 2);
    if (!blueprints::push_blueprint(L, bp)) {
        return 0;
    }
    lua_pop(L, 1);
    const sim::BoneData* bones = prop->bone_data();
    if (!bones) {
        return 0;
    }
    lua_settop(L, 2);
    const f32 s = bones->model_scale;
    const sim::Vector3 scale{s * prop->scale_x(), s * prop->scale_y(), s * prop->scale_z()};
    const sim::BonePose group{prop->position(), prop->orientation()};
    int n = 0;
    for (const sim::BoneInfo& bone : bones->bones) {
        sim::BonePose local = sim::inverse_moho(bone.inverse_bind);
        local.position = {local.position.x * scale.x, local.position.y * scale.y,
                          local.position.z * scale.z};
        // A quarter turn about X, its zero lanes multiplied in as Moho's: they sign a zero.
        constexpr f32 k = 0.70710677f;
        const sim::Quaternion q = local.rotation;
        local.rotation = {((q.y * 0.0f + q.x * k) + q.w * k) - q.z * 0.0f,
                          ((q.y * k + q.w * 0.0f) + q.z * k) - q.x * 0.0f,
                          ((q.x * 0.0f + q.w * 0.0f) + q.z * k) - q.y * k,
                          ((q.w * k - q.x * k) - q.y * 0.0f) - q.z * 0.0f};
        const sim::BonePose at = sim::compose_moho(local, group);
        sim::Prop* child = sim::spawn_prop(L, *sim, bp, at.position, at.rotation, true);
        if (!child) {
            lua_pop(L, 1);
            continue;
        }
        ++n;
        const sim::BoneData* own = child->bone_data();
        if (!own || !own->mesh_bounds) {
            continue;
        }
        const sim::MeshBounds& mesh = *own->mesh_bounds;
        const sim::MeshBounds& box = bone.box;
        const sim::Vector3 sized{((box.hi.x - box.lo.x) * scale.x) / (mesh.hi.x - mesh.lo.x),
                                 (scale.y * (box.hi.z - box.lo.z)) / (mesh.hi.y - mesh.lo.y),
                                 (scale.z * (box.hi.y - box.lo.y)) / (mesh.hi.z - mesh.lo.z)};
        if (own->is_valid(0)) {
            const sim::Vector3& root = own->bones[0].inverse_bind.position;
            const sim::Vector3 offset = sim::mult_quad_vec(
                at.rotation, {sized.x * root.x, sized.y * root.z, sized.z * -root.y});
            child->set_position(
                {at.position.x + offset.x, at.position.y + offset.y, at.position.z + offset.z});
            child->note_snap();
            child->place_now();
        }
        const f32 unit = own->model_scale;
        child->set_scale(sized.x / unit, sized.y / unit, sized.z / unit);
        sim->entity_registry().coords_to_tail(*child);
    }
    lua_pushstring(L, "Destroy");
    lua_gettable(L, 1);
    if (lua_isfunction(L, -1)) {
        lua_pushvalue(L, 1);
        if (lua_pcall(L, 1, 0, 0) != 0) {
            spdlog::warn("SplitProp: Destroy error: {}", lua_tostring(L, -1));
            lua_pop(L, 1);
        }
    } else {
        lua_pop(L, 1);
    }
    return n;
}

// GetReclaimablesInRect(rect) or (x0, z0, x1, z1): the units and props
// there, or nil. Retail's AI reclaim conditions and engineers read it through
// AIGetReclaimablesAroundLocation.
static int l_GetReclaimablesInRect(lua_State* L) {
    return push_rect_gather(L, true);
}

// IssuePatrol(units_table, target) — append patrol waypoint (no clear)
static int l_IssuePatrol(lua_State* L) {
    sim::UnitCommand cmd;
    cmd.type = sim::CommandType::Patrol;
    read_place(L, 2, cmd);
    route_to_place(L, "RULEUCC_Patrol", cmd, TargetRead::BeforeUnits);
    return 0;
}

// Stub for unimplemented order types — just does nothing
// IssueTransportLoad(units_table, transport_unit_table)
// Ground units → load into transport
static int l_IssueTransportLoad(lua_State* L) {
    // arg 1 = table of ground units to load
    // arg 2 = transport unit (single unit table)
    auto* target = extract_entity(L, 2);
    if (!target || target->destroyed() || !target->is_unit()) return 0;

    sim::UnitCommand cmd;
    // At a ferry beacon: wait there for a ferry (Moho's command dispatch
    // sends a load order at a FERRYBEACON to CUnitWaitForFerryTask).
    cmd.type = static_cast<sim::Unit*>(target)->has_category("FERRYBEACON")
                   ? sim::CommandType::WaitForFerry
                   : sim::CommandType::TransportLoad;
    cmd.target_id = target->entity_id();
    cmd.target_pos = target->position();

    auto* sim = get_sim(L);
    auto ids = collect_unit_ids(L, 1);
    if (sim && !ids.empty()) {
        read_target(L, *target);
        // Moho's IssueTransportLoad gives the transport the order too.
        if (cmd.type == sim::CommandType::TransportLoad &&
            !static_cast<sim::Unit*>(target)->is_staging_platform() &&
            std::find(ids.begin(), ids.end(), target->entity_id()) == ids.end()) {
            ids.push_back(target->entity_id());
        }
        sim->route_command(ids, cmd, false);
    }
    return 0;
}

// IssueTransportUnload(transports_table, target)
// Transports → unload all cargo at the target
static int l_IssueTransportUnload(lua_State* L) {
    auto* sim = get_sim(L);
    const auto ids = live_units_with_command_cap(L, "RULEUCC_Transport");
    if (!sim || ids.empty()) {
        return 0;
    }
    sim::UnitCommand cmd;
    cmd.type = sim::CommandType::TransportUnload;
    read_place(L, 2, cmd);
    // Moho's issues it at the place it read (cfunc_IssueTransportUnloadL).
    sim->aim_at_target_point(cmd);
    sim->route_command(ids, cmd, false);
    return 0;
}

// IssueTransportUnloadSpecific(transports, category, position): the
// transports' cargo in the category, chosen now, is dropped at the position;
// the rest stays aboard (Moho's UNITCOMMAND_TransportUnloadSpecificUnits).
// With no such cargo aboard, no order is given.
static int l_IssueTransportUnloadSpecific(lua_State* L) {
    auto* sim = get_sim(L);
    if (!sim || !osc::lua::is_category_arg(L, 2)) return 0;
    sim::UnitCommand cmd;
    cmd.type = sim::CommandType::TransportUnload;
    cmd.target_pos = extract_position(L, 3);
    const CategoryMatcher category(L, 2);
    for (sim::EntityId transport_id : collect_unit_ids(L, 1)) {
        const auto* te = sim->entity_registry().find(transport_id);
        if (!te || te->destroyed() || !te->is_unit()) continue;
        for (sim::EntityId cargo_id : static_cast<const sim::Unit*>(te)->cargo_ids()) {
            const auto* e = sim->entity_registry().find(cargo_id);
            if (!e || e->destroyed() || !e->is_unit()) continue;
            if (category.matches(static_cast<const sim::Unit*>(e)->category_bits()))
                cmd.unload_ids.push_back(cargo_id);
        }
    }
    if (cmd.unload_ids.empty()) return 0;
    route_capable_command(L, "RULEUCC_Transport", cmd);
    return 0;
}

// IssueNuke(units_table, position): launch a nuke at the position. Like
// Moho's Issue* orders it queues (retail's NukeAI clears the queue itself).
static int l_IssueNuke(lua_State* L) {
    sim::UnitCommand cmd;
    cmd.type = sim::CommandType::Nuke;
    read_place(L, 2, cmd);
    route_to_place(L, "RULEUCC_Nuke", cmd, TargetRead::WithUnits);
    return 0;
}

// IssueTactical(units_table, target): launch a tactical missile at a unit or
// a position. It queues.
static int l_IssueTactical(lua_State* L) {
    sim::UnitCommand cmd;
    cmd.type = sim::CommandType::Tactical;

    // Target can be entity or position
    auto* target = extract_entity(L, 2);
    if (target && !target->destroyed()) {
        read_target(L, *target);
        cmd.target_id = target->entity_id();
        cmd.target_pos = target->position();
    } else {
        cmd.target_pos = extract_position(L, 2);
    }
    route_capable_command(L, "RULEUCC_Tactical", cmd);
    return 0;
}

// IssueSiloBuildNuke(units) / IssueSiloBuildTactical(units): one missile
// more for each unit's silo to build (M206).
static int l_IssueSiloBuildNuke(lua_State* L) {
    sim::UnitCommand cmd;
    cmd.type = sim::CommandType::SiloBuildNuke;
    route_units_command(L, 1, cmd, false);
    return 0;
}

static int l_IssueSiloBuildTactical(lua_State* L) {
    sim::UnitCommand cmd;
    cmd.type = sim::CommandType::SiloBuildTactical;
    route_units_command(L, 1, cmd, false);
    return 0;
}

// IssueOvercharge(units_table, target_entity) — overcharge attack
static int l_IssueOvercharge(lua_State* L) {
    auto* target = extract_entity(L, 2);
    if (!target || target->destroyed()) return 0;

    sim::UnitCommand cmd;
    cmd.type = sim::CommandType::Overcharge;
    cmd.target_id = target->entity_id();
    cmd.target_pos = target->position();
    route_capable_command(L, "RULEUCC_Overcharge", cmd, false, target);
    return 0;
}

// IssueSacrifice(units_table, target_entity) — sacrifice unit to build target
static int l_IssueSacrifice(lua_State* L) {
    auto* target = extract_entity(L, 2);
    if (!target || target->destroyed() || !target->is_unit()) return 0;

    sim::UnitCommand cmd;
    cmd.type = sim::CommandType::Sacrifice;
    cmd.target_id = target->entity_id();
    cmd.target_pos = target->position();
    route_capable_command_but_target(L, "RULEUCC_Sacrifice", cmd, *target, false);
    return 0;
}

// IssueTeleport(units_table, location) — teleport to position
static int l_IssueTeleport(lua_State* L) {
    sim::UnitCommand cmd;
    cmd.type = sim::CommandType::Teleport;
    read_place(L, 2, cmd);
    route_to_place(L, "RULEUCC_Teleport", cmd, TargetRead::WithUnits);
    return 0;
}

// CreateVisibleAreaAtPoint(army, x, y, z, radius, lifetime) — temporary vision (scrying)
static int l_CreateVisibleAreaAtPoint(lua_State* L) {
    int army = static_cast<int>(luaL_checknumber(L, 1)) - 1; // 0-based
    f32 x = static_cast<f32>(luaL_checknumber(L, 2));
    // arg 3 = y (unused)
    f32 z = static_cast<f32>(luaL_checknumber(L, 4));
    f32 radius = static_cast<f32>(luaL_checknumber(L, 5));
    f32 lifetime = static_cast<f32>(luaL_optnumber(L, 6, 10.0));

    auto* sim = get_sim(L);
    if (sim && army >= 0) {
        sim->add_temp_vision(static_cast<u32>(army), x, z, radius, lifetime);
    }
    return 0;
}

// Moho's cfunc_IssueKillSelfL: IssueSimpleUnitCommand, which issues without clearing.
static int l_IssueKillSelf(lua_State* L) {
    const int n = lua_gettop(L);
    if (n != 1) {
        return arg_count_error(L, "IssueKillSelf", 1, n);
    }
    const auto ids = live_unit_list(L, 1, "IssueKillSelf");
    auto* sim = get_sim(L);
    if (sim && !ids.empty()) {
        sim::UnitCommand cmd;
        cmd.type = sim::CommandType::KillSelf;
        sim->route_command(ids, cmd, false);
    }
    return 0;
}

// IssueFerry(units_table, waypoint) — ferry route waypoint for transports
static int l_IssueFerry(lua_State* L) {
    sim::UnitCommand cmd;
    cmd.type = sim::CommandType::Ferry;
    read_place(L, 2, cmd);
    // Ferry appends like Patrol, doesn't clear
    route_to_place(L, "RULEUCC_Ferry", cmd, TargetRead::BeforeUnits);
    return 0;
}

/// print(...) in the sim state: a console line for the beat's sync (Moho's cfunc_printSim).
static int l_print_sim(lua_State* L) {
    auto* sim = get_sim(L);
    core::concat_print_args(L, '\t', [sim](const std::string& line) {
        if (sim) {
            sim->print_line(line);
        }
    });
    return 0;
}

// ====================================================================
// Registration
// ====================================================================

void register_core_math_bindings(LuaState& state) {
    // osc_pushvec3 gives a vector the metatable only once the state has it
    push_vector_metatable(state.raw());
    lua_pop(state.raw(), 1);

    state.register_function("EulerToQuaternion", l_EulerToQuaternion);
    state.register_function("OrientFromDir", l_OrientFromDir);
    state.register_function("VDist3", l_VDist3);
    state.register_function("VDist3Sq", l_VDist3Sq);
    state.register_function("VDist2", l_VDist2);
    state.register_function("VDist2Sq", l_VDist2Sq);
    state.register_function("VAdd", l_VAdd);
    state.register_function("VDiff", l_VDiff);
    state.register_function("VMult", l_VMult);
    state.register_function("VDot", l_VDot);
    state.register_function("VPerpDot", l_VPerpDot);
    state.register_function("MATH_Lerp", l_MATH_Lerp);
    state.register_function("MinLerp", l_MinLerp);
    state.register_function("MinSlerp", l_MinSlerp);
    state.register_function("PointVector", l_PointVector);
}

void register_core_bindings(LuaState& state) {
    register_core_math_bindings(state);
    state.register_function("Vector", l_Vector);
    state.register_function("Vector2", l_Vector2);
    state.register_function("MATH_IRound", l_MATH_IRound);
    state.register_function("AITarget", l_AITarget);
    // The game's alliances (the UI's state reads the sim it shows, as the
    // sim's own does: both hold it under osc_sim_state)
    state.register_function("IsAlly", l_IsAlly);
    state.register_function("IsEnemy", l_IsEnemy);
    state.register_function("IsNeutral", l_IsNeutral);
}

void register_sim_bindings(LuaState& state, sim::SimState& sim) {
    lua_State* L = state.raw();

    // Prime the cached vector metatable for lua_pushvec3
    push_vector_metatable(L);
    lua_pop(L, 1);

    state.register_function("print", l_print_sim);

    // Entity creation
    state.register_function("_c_CreateEntity", l_c_CreateEntity);
    state.register_function("CreateUnit", l_CreateUnit);
    state.register_function("CreateUnitHPR", l_CreateUnitHPR);
    state.register_function("CreateUnit2", l_CreateUnit2);
    state.register_function("CreateInitialArmyUnit", l_CreateInitialArmyUnit);

    // Internal: create building unit (called from C++ build processing)
    lua_pushstring(L, "__osc_create_building_unit");
    lua_pushcfunction(L, l_create_building_unit);
    lua_rawset(L, LUA_REGISTRYINDEX);

    // Thread/fiber — register ThreadManager in registry for Destroy()
    sim.thread_manager().register_in_registry(L);
    state.register_function("ForkThread", l_ForkThread);
    state.register_function("KillThread", l_KillThread);
    state.register_function("CurrentThread", sim::ThreadManager::lua_current_thread);
    state.register_function("SuspendCurrentThread", sim::ThreadManager::lua_suspend_current_thread);
    state.register_function("ResumeThread", sim::ThreadManager::lua_resume_thread);

    // Loading hints
    state.register_function("CreatePrefetchSet", l_CreatePrefetchSet);

    // Retail-only globals (binding-coverage report)
    state.register_function("IsProp", l_IsProp);
    state.register_function("IsProjectile", l_IsProjectile);
    state.register_function("IsCollisionBeam", l_IsCollisionBeam);
    state.register_function("OkayToMessWithArmy", l_OkayToMessWithArmy);
    state.register_function("CheatsEnabled", l_CheatsEnabled);
    state.register_function("GetCueBank", l_GetCueBank);
    state.register_function("SetIgnoreArmyCap", l_SetIgnoreArmyCap);
    state.register_function("TryCopyPose", l_TryCopyPose);
    state.register_function("NotifyUpgrade", l_NotifyUpgrade);
    state.register_function("IssueFactoryAssist", l_IssueFactoryAssist);
    // Retail spells it OverCharge; FAF-era code here used Overcharge.
    state.register_function("IssueOverCharge", l_IssueOvercharge);
    state.register_function("IssueFormMove", l_IssueFormMove);
    state.register_function("IssueFormAggressiveMove", l_IssueFormAggressiveMove);
    state.register_function("IssueFormPatrol", l_IssueFormPatrol);
    state.register_function("IssueFormAttack", l_IssueFormAttack);

    state.register_function("SubmitXMLArmyStats", l_SubmitXMLArmyStats);
    state.register_function("SetArmyStatsSyncArmy", l_SetArmyStatsSyncArmy);

    // Game state
    state.register_function("GetGameTimeSeconds", l_GetGameTimeSeconds);
    state.register_function("GetGameTick", l_GetGameTick);
    state.register_function("SecondsPerTick", l_SecondsPerTick);
    state.register_function("ListArmies", l_ListArmies);
    state.register_function("GetFocusArmy", l_GetFocusArmy);
    state.register_function("SetFocusArmy", l_SetFocusArmy);
    state.register_function("GetArmyBrain", l_GetArmyBrain);
    state.register_function("IsGameOver", [](lua_State* L) -> int {
        auto* sim = get_sim(L);
        lua_pushboolean(L, sim && sim->game_ended());
        return 1;
    });
    // FAF's patched exe's (FA-Binary-Patches section/PathfindingTweaks.cpp):
    // FAF's simInit sets 9999, so that a long move takes no hidden waypoints
    state.register_function("SetNavigatorPersonalPosMaxDistance", [](lua_State* L) -> int {
        if (auto* sim = get_sim(L))
            sim->set_navigator_personal_pos_max_distance(
                static_cast<f32>(luaL_optnumber(L, 1, 50.0)));
        return 0;
    });

    // Entity queries
    state.register_function("GetEntityById", l_GetEntityById);
    state.register_function("Warp", l_Warp);
    state.register_function("IsDestroyed", l_IsDestroyed);
    state.register_function("IsUnit", l_IsUnit);
    state.register_function("IsEntity", l_IsEntity);
    state.register_function("ArmyGetHandicap", l_ArmyGetHandicap);
    state.register_function("_c_CreateShield", l_CreateShield);

    // Terrain
    state.register_function("GetTerrainHeight", l_GetTerrainHeight);
    state.register_function("GetSurfaceHeight", l_GetSurfaceHeight);
    state.register_function("GetTerrainType", l_GetTerrainType);
    state.register_function("GetTerrainTypeOffset", l_GetTerrainTypeOffset);
    state.register_function("GetPlayableRect", [](lua_State* L) -> int {
        auto* sim = get_sim(L);
        osc_createtable(L, 4, 0);
        if (sim) {
            f32 x0 = 0, z0 = 0, x1 = 0, z1 = 0;
            if (sim->has_playable_rect()) {
                x0 = sim->playable_x0(); z0 = sim->playable_z0();
                x1 = sim->playable_x1(); z1 = sim->playable_z1();
            } else if (sim->terrain()) {
                x1 = static_cast<f32>(sim->terrain()->map_width());
                z1 = static_cast<f32>(sim->terrain()->map_height());
            }
            lua_pushnumber(L, x0);
            lua_rawseti(L, -2, 1);
            lua_pushnumber(L, z0);
            lua_rawseti(L, -2, 2);
            lua_pushnumber(L, x1);
            lua_rawseti(L, -2, 3);
            lua_pushnumber(L, z1);
            lua_rawseti(L, -2, 4);
        }
        return 1;
    });
    state.register_function("SetPlayableRect", [](lua_State* L) -> int {
        auto* sim = get_sim(L);
        if (!sim) return 0;
        f32 x0 = static_cast<f32>(lua_tonumber(L, 1));
        f32 z0 = static_cast<f32>(lua_tonumber(L, 2));
        f32 x1 = static_cast<f32>(lua_tonumber(L, 3));
        f32 z1 = static_cast<f32>(lua_tonumber(L, 4));
        sim->set_playable_rect(x0, z0, x1, z1);
        return 0;
    });
    state.register_function("FlattenMapRect", l_FlattenMapRect);
    state.register_function("FlushIntelInRect", l_FlushIntelInRect);

    // Categories
    setup_categories(L);
    state.register_function("ParseEntityCategory", l_ParseEntityCategory);
    state.register_function("EntityCategoryContains",
                            l_EntityCategoryContains);
    state.register_function("EntityCategoryFilterDown",
                            l_EntityCategoryFilterDown);
    state.register_function("EntityCategoryFilterOut",
                            l_EntityCategoryFilterOut);
    state.register_function("EntityCategoryGetUnitList",
                            l_EntityCategoryGetUnitList);
    state.register_function("EntityCategoryEmpty", l_EntityCategoryEmpty);
    state.register_function("EntityCategoryCount", l_EntityCategoryCount);

    // Math / vector, and the alliance queries: Moho's Core functions
    register_core_bindings(state);
    state.register_function("Random", l_Random);
    {
        // math.random/randomseed on the session's stream (see above).
        lua_State* L = state.raw();
        lua_pushstring(L, "math");
        lua_rawget(L, LUA_GLOBALSINDEX);
        if (lua_istable(L, -1)) {
            lua_pushstring(L, "random");
            lua_pushcfunction(L, l_sim_math_random);
            lua_rawset(L, -3);
            lua_pushstring(L, "randomseed");
            lua_pushcfunction(L, l_sim_math_randomseed);
            lua_rawset(L, -3);
        }
        lua_pop(L, 1);
    }

    // String utilities
    state.register_function("STR_GetTokens", l_STR_GetTokens);
    state.register_function("STR_Utf8Len", l_STR_Utf8Len);
    state.register_function("STR_Utf8SubString", l_STR_Utf8SubString);
    state.register_function("STR_itox", l_STR_itox);
    state.register_function("STR_xtoi", l_STR_xtoi);

    // Debug/trace
    state.register_function("Trace", l_Trace);

    // The sim's debug drawing (navutils.lua and debug.lua cache these as
    // upvalues at file scope)
    state.register_function("DrawCircle", l_DrawCircle);
    state.register_function("DrawLinePop", l_DrawLinePop);
    state.register_function("DrawLine", l_DrawLine);
    state.register_function("DebugGetSelection", l_DebugGetSelection);

    // Effects — real IEffect creation (state tracking, rendering deferred)
    state.register_function("CreateEmitterAtBone", l_CreateEmitterAtBone);
    state.register_function("CreateEmitterAtEntity", l_CreateEmitterAtEntity);
    state.register_function("CreateEmitterOnEntity", l_CreateEmitterOnEntity);
    state.register_function("CreateAttachedEmitter", l_CreateAttachedEmitter);
    state.register_function("CreateTrail", l_CreateTrail);
    state.register_function("CreateAttachedBeam", l_CreateAttachedBeam);
    state.register_function("AttachBeamToEntity", l_AttachBeamToEntity);
    state.register_function("AttachBeamEntityToEntity", l_AttachBeamEntityToEntity);
    state.register_function("CreateBeamEntityToEntity", l_AttachBeamEntityToEntity); // same
    state.register_function("CreateBeamEmitter", l_CreateBeamEmitter);
    state.register_function("CreateBeamEmitterOnEntity", l_CreateBeamEmitterOnEntity);
    state.register_function("CreateLightParticle", l_CreateLightParticle);
    state.register_function("CreateLightParticleIntel", l_CreateLightParticleIntel);
    state.register_function("CreateDecal", l_CreateDecal);
    state.register_function("CreateSplat", l_CreateSplat);
    state.register_function("CreateSplatOnBone", l_CreateSplatOnBone);
    // These Create* functions return dummy objects whose methods are
    // no-ops that return self for chaining.  FA Lua code calls methods
    // on the returned objects (e.g., CreateAnimator(self):PlayAnim():SetRate(1)).
    state.register_function("CreateAnimator", l_CreateAnimator);
    state.register_function("CreateAimController", l_CreateAimController);
    state.register_function("CreateBuilderArmController", l_CreateBuilderArmController);
    state.register_function("CreateCollisionDetector", l_CreateCollisionDetector);
    state.register_function("CreateFootPlantController", l_CreateFootPlantController);
    state.register_function("CreateRotator", l_CreateRotator);
    state.register_function("CreateSlider", l_CreateSlider);
    state.register_function("CreateSlaver", l_CreateSlaver);
    state.register_function("CreateStorageManip", l_CreateStorageManip);
    state.register_function("CreateThrustController", l_CreateThrustController);

    // WaitFor(manipulator) — real implementation with yield/resume
    state.register_function("WaitFor", l_WaitFor);
    state.register_function("CreateProp", l_CreateProp);
    state.register_function("CreatePropHPR", l_CreatePropHPR);
    state.register_function("SplitProp", l_SplitProp);

    // Economy events — real implementations
    state.register_function("CreateEconomyEvent", l_CreateEconomyEvent);
    state.register_function("EconomyEventIsDone", l_EconomyEventIsDone);
    state.register_function("RemoveEconomyEvent", l_RemoveEconomyEvent);

    // Army — real implementations
    state.register_function("SetAlliance", l_SetAlliance);
    state.register_function("SetAllianceOneWay", l_SetAllianceOneWay);
    state.register_function("GenerateArmyStart", l_GenerateArmyStart);
    state.register_function("SetIgnorePlayableRect", l_SetIgnorePlayableRect);
    state.register_function("SetCommandSource", l_SetCommandSource);
    // ArmyInitializePrebuiltUnits(army): the army's brain spawns the lobby's
    // prebuilt units (Moho runs its OnSpawnPreBuiltUnits).
    state.register_function("ArmyInitializePrebuiltUnits", [](lua_State* L) -> int {
        auto* sim = get_sim(L);
        const i32 army = resolve_army(L, 1, sim);
        auto* brain = sim && army >= 0 ? sim->get_army(army) : nullptr;
        if (!brain || brain->lua_table_ref() < 0) return 0;
        lua_rawgeti(L, LUA_REGISTRYINDEX, brain->lua_table_ref());
        const int self = lua_gettop(L);
        lua_pushstring(L, "OnSpawnPreBuiltUnits");
        lua_gettable(L, self);
        if (lua_isfunction(L, -1)) {
            lua_pushvalue(L, self);
            lua_call(L, 1, 0); // a script error is the caller's, as in Moho
        } else {
            lua_pop(L, 1);
        }
        lua_pop(L, 1);
        return 0;
    });
    state.register_function("SetArmyUnitCap", l_SetArmyUnitCap);
    state.register_function("GetArmyUnitCap", l_GetArmyUnitCap);
    state.register_function("GetArmyUnitCostTotal", l_GetArmyUnitCostTotal);
    state.register_function("SetArmyOutOfGame", l_SetArmyOutOfGame);
    state.register_function("SetArmyEconomy", l_SetArmyEconomy);
    state.register_function("SetArmyColor", l_SetArmyColor);
    state.register_function("ChangeUnitArmy", l_ChangeUnitArmy);
    state.register_function("AddBuildRestriction", [](lua_State* L) -> int {
        restrict_army_builds(L, true);
        return 0;
    });
    state.register_function("RemoveBuildRestriction", [](lua_State* L) -> int {
        restrict_army_builds(L, false);
        return 0;
    });
    state.register_function("SetArmyShowScore", l_SetArmyShowScore);
    state.register_function("SetAlliedVictory", l_SetAlliedVictory);

    // Damage
    state.register_function("Damage", l_Damage);
    state.register_function("DamageArea", l_DamageArea);
    state.register_function("DamageRing", l_DamageRing);

    // Orders (all stubs)
    state.register_function("IsCommandDone", l_IsCommandDone);
    state.register_function("IssueMove", l_IssueMove);
    state.register_function("IssueAggressiveMove", l_IssueAggressiveMove);
    state.register_function("IssuePatrol", l_IssuePatrol);
    state.register_function("IssueAttack", l_IssueAttack);
    state.register_function("IssueGuard", l_IssueGuard);
    state.register_function("IssueCapture", l_IssueCapture);
    state.register_function("IssueReclaim", l_IssueReclaim);
    state.register_function("IssueRepair", l_IssueRepair);
    state.register_function("IssueBuildFactory", l_IssueBuildFactory);
    state.register_function("IssueBuildMobile", l_IssueBuildMobile);
    state.register_function("IssueBuildAllMobile", l_IssueBuildMobile);
    state.register_function("IssueClearCommands", l_IssueClearCommands);
    state.register_function("IssueStop", l_IssueStop);
    state.register_function("IssueMoveOffFactory", l_IssueMoveOffFactory);
    state.register_function("IssueFactoryRallyPoint", l_IssueFactoryRallyPoint);
    state.register_function("IssueClearFactoryCommands", l_IssueClearFactoryCommands);
    state.register_function("IssueTransportLoad", l_IssueTransportLoad);
    state.register_function("IssueTransportUnload", l_IssueTransportUnload);
    state.register_function("IssueTransportUnloadSpecific", l_IssueTransportUnloadSpecific);
    state.register_function("IssueFerry", l_IssueFerry);
    state.register_function("IssueNuke", l_IssueNuke);
    state.register_function("IssueTactical", l_IssueTactical);
    state.register_function("IssueSiloBuildNuke", l_IssueSiloBuildNuke);
    state.register_function("IssueSiloBuildTactical", l_IssueSiloBuildTactical);
    state.register_function("IssueOvercharge", l_IssueOvercharge);
    state.register_function("IssueSacrifice", l_IssueSacrifice);
    state.register_function("IssueTeleport", l_IssueTeleport);
    state.register_function("IssueUpgrade", l_IssueUpgrade);
    state.register_function("IssueKillSelf", l_IssueKillSelf);
    state.register_function("IssuePause", l_IssuePause);
    state.register_function("IssueScript", l_IssueScript);
    state.register_function("IssueDive", l_IssueDive);
    state.register_function("IssueEnhancement", l_IssueEnhancement);

    // Temporary vision (scrying, Eye of Rhianne)
    state.register_function("CreateVisibleAreaAtPoint", l_CreateVisibleAreaAtPoint);

    // Single-unit variants (used by AI code)
    state.register_function("IssueToUnitClearCommands", l_IssueToUnitClearCommands);
    state.register_function("IssueToUnitStop", l_IssueToUnitStop);
    state.register_function("IssueToUnitMove", l_IssueToUnitMove);
    state.register_function("IssueToUnitMoveOffFactory", l_IssueToUnitMoveOffFactory);

    // Spatial queries
    state.register_function("GetUnitsInRect", l_GetUnitsInRect);
    state.register_function("GetReclaimablesInRect", l_GetReclaimablesInRect);
    state.register_function("GetUnitBlueprintByName", l_GetUnitBlueprintByName);

    // Audio
    state.register_function("AudioSetLanguage", stub_noop);

    // Misc stubs
    state.register_function("ResetSyncTable", stub_noop);
    state.register_function("EndGame", [](lua_State* L) -> int {
        auto* sim = get_sim(L);
        if (sim) {
            sim->set_game_ended(true);
            spdlog::info("EndGame called — game ended at tick {}",
                         sim->tick_count());
        }
        return 0;
    });
    state.register_function("GetVersion", l_GetVersion);
    state.register_function("GetMapSize", [](lua_State* L) -> int {
        auto* sim = get_sim(L);
        if (sim && sim->terrain()) {
            lua_pushnumber(L, sim->terrain()->map_width());
            lua_pushnumber(L, sim->terrain()->map_height());
        } else {
            lua_pushnumber(L, 512);
            lua_pushnumber(L, 512);
        }
        return 2;
    });
    state.register_function("SpecFootprints", stub_noop);
    state.register_function("BlueprintLoaderUpdateProgress", stub_noop);
    state.register_function("ShouldCreateInitialArmyUnits", l_ShouldCreateInitialArmyUnits);

    // Engine globals
    lua_pushstring(L, "us");
    lua_setglobal(L, "__language");

    // HasLocalizedVO — check if localized voice-over exists for a language
    state.register_function("HasLocalizedVO", [](lua_State* Ls) -> int {
        const char* lang = lua_tostring(Ls, 1);
        lua_pushboolean(Ls, lang && std::string(lang) == "us");
        return 1;
    });

    // Session/network
    state.register_function("SessionIsActive", l_SessionIsActive);
    state.register_function("SessionIsReplay", l_SessionIsReplay);
    state.register_function("GetDepositsAroundPoint", l_GetDepositsAroundPoint);
    state.register_function("SessionGetScenarioInfo", l_SessionGetScenarioInfo);
    state.register_function("GetCurrentCommandSource", l_GetCurrentCommandSource);
    state.register_function("RequestPause", l_sim_RequestPause);
    state.register_function("SimConExecute", stub_noop);
    state.register_function("MetaImpact", l_MetaImpact);
    state.register_function("ResumeSim", l_sim_ResumeSim);

    // Time/profiling
    state.register_function("GetSystemTimeSecondsOnlyUseForProfileUseRealClock",
                            l_GetGameTimeSeconds);
    state.register_function("GetSystemTimeSecondsOnlyForProfileUse",
                            l_GetGameTimeSeconds);

    // Army init functions
    state.register_function("InternalCreateArmy", l_InternalCreateArmy);
    state.register_function("InitializeArmyAI", l_InitializeArmyAI);
    state.register_function("SetArmyStart", l_SetArmyStart);
    state.register_function("SetArmyPlans", l_SetArmyPlans);
    state.register_function("SetArmyFactionIndex", l_SetArmyFactionIndex);
    state.register_function("SetArmyColorIndex", l_SetArmyColorIndex);
    state.register_function("SetArmyAIPersonality", l_SetArmyAIPersonality);
    state.register_function("SetIgnoreArmyUnitCap", l_SetIgnoreArmyUnitCap);
    state.register_function("CreateResourceDeposit", l_CreateResourceDeposit);
    state.register_function("ArmyIsCivilian", l_ArmyIsCivilian);
    state.register_function("ArmyIsOutOfGame", l_ArmyIsOutOfGame);

    // The game's mods, which its launch set before the blueprints loaded
    // (none if it didn't)
    ensure_active_mods(L);

    // Empty tables needed by various init scripts
    state.set_global_table("__modules");
    state.set_global_table("__diskwatch");
    state.set_global_table("Sync");
    state.set_global_table("UnitData");

    // ScenarioInfo — populated with real data if terrain loaded, else defaults.
    // The scenario loader may have already set ScenarioInfo (from _scenario.lua).
    // Only create a stub if it doesn't exist yet.
    lua_getglobal(L, "ScenarioInfo");
    if (lua_isnil(L, -1)) {
        lua_pop(L, 1);
        lua_newtable(L);
        lua_pushstring(L, "name");
        lua_pushstring(L, "OpenSupCom Test");
        lua_rawset(L, -3);
        lua_pushstring(L, "type");
        lua_pushstring(L, "skirmish");
        lua_rawset(L, -3);
        lua_pushstring(L, "size");
        lua_newtable(L);
        u32 w = 512, h = 512;
        if (sim.terrain()) {
            w = sim.terrain()->map_width();
            h = sim.terrain()->map_height();
        }
        lua_pushnumber(L, 1);
        lua_pushnumber(L, w);
        lua_settable(L, -3);
        lua_pushnumber(L, 2);
        lua_pushnumber(L, h);
        lua_settable(L, -3);
        lua_rawset(L, -3);
        lua_setglobal(L, "ScenarioInfo");
    } else {
        // ScenarioInfo already exists — update size if terrain is loaded
        if (sim.terrain()) {
            int si_idx = lua_gettop(L);
            lua_pushstring(L, "size");
            lua_gettable(L, si_idx);
            if (lua_istable(L, -1)) {
                int size_idx = lua_gettop(L);
                lua_pushnumber(L, 1);
                lua_pushnumber(L, sim.terrain()->map_width());
                lua_settable(L, size_idx);
                lua_pushnumber(L, 2);
                lua_pushnumber(L, sim.terrain()->map_height());
                lua_settable(L, size_idx);
            }
            lua_pop(L, 1); // size
        }
        lua_pop(L, 1); // ScenarioInfo
    }

    spdlog::info("Registered sim bindings");
}

} // namespace osc::lua
