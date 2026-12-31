#include "lua/moho_bindings.hpp"
#include "lua/moho_bindings_internal.hpp"
#include "lua/arg_count.hpp"

#include "core/color.hpp"
#include "core/console_output.hpp"
#include "core/dmath.hpp"
#include "sim/blueprint_categories.hpp"
#include "lua/category_utils.hpp"
#include "video/video_decoder.hpp"
#include "map/scmap_parser.hpp"
#include "lua/factory_queue.hpp"
#include "ui/console.hpp"
#include "lua/order_helpers.hpp"
#include "lua/lua_state.hpp"
#include "lua/sim_bindings.hpp"
#include "sim/army_brain.hpp"
#include "sim/build_placement.hpp"
#include "sim/bone_data.hpp"
#include "sim/collision.hpp"
#include "sim/lua_bytes.hpp"
#include "sim/lua_keys.hpp"
#include "sim/entity.hpp"
#include "sim/entity_registry.hpp"
#include "sim/ieffect.hpp"
#include "sim/manipulator.hpp"
#include "core/test_status.hpp"
#include "sim/category_expr.hpp"
#include "sim/prop.hpp"
#include "sim/prop_script.hpp"
#include "sim/script_class.hpp"
#include "sim/sim_state.hpp"
#include "sim/collision_beam.hpp"
#include "sim/projectile_script.hpp"
#include "sim/thread_manager.hpp"
#include "sim/unit.hpp"
#include "sim/navigator.hpp"
#include "sim/platoon.hpp"
#include "sim/projectile.hpp"
#include "sim/shield.hpp"
#include "sim/unit_command.hpp"
#include "map/pathfinder.hpp"
#include "map/pathfinding_grid.hpp"
#include "sim/weapon.hpp"
#include "sim/world_snapshot.hpp"
#include "blueprints/blueprint_store.hpp"
#include "audio/sound_manager.hpp"
#include "ui/ui_control.hpp"
#include "ui/world_view.hpp"
#include "ui/font_metrics_provider.hpp"
#include "ui/keymap.hpp"
#include "ui/wld_ui_provider.hpp"
#include "sim/sim_callback_queue.hpp"
#include "map/terrain.hpp"
#include "vfs/virtual_file_system.hpp"
#include "core/front_end_data.hpp"
#include "core/game_state.hpp"
#include "core/localization.hpp"
#include "core/preferences.hpp"
#include "lua/beat_system.hpp"
#include "lua/mp_net_state.hpp"
#include "lua/net_lobby.hpp"
#include "lua/gpgnet_session.hpp"
#include "lua/session_clients.hpp"
#include "lua/sim_sync.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <cctype>
#include <cstdint>
#include <map>
#include <chrono>
#include <cmath>
#include <cstring>
#include <optional>
#include <set>
#include <sstream>
#include <initializer_list>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>
#include <fmt/format.h>
#include <spdlog/spdlog.h>

extern "C" {
#include <lua.h>
#include <lauxlib.h>
}

namespace osc::lua {

// ====================================================================
// Helper: extract C++ pointers from Lua self tables
// ====================================================================

bool osc_get_cobject(lua_State* L, int idx, CObjectFields& out) {
    out = {};
    uint64_t gen = 0;
    const unsigned int flags = lua_get_cobject(L, idx, &out.c_object, &gen, &out.c_unit);
    if ((flags & LUA_COBJECT_TABLE) == 0) return false;
    out.has_c_object = (flags & LUA_COBJECT_OBJ) != 0;
    out.has_sim_gen = (flags & LUA_COBJECT_SIMGEN) != 0;
    if (out.has_sim_gen) out.sim_gen = static_cast<u32>(gen);
    return true;
}

sim::Entity* check_entity(lua_State* L, int idx) {
    if (idx < 0 && idx > LUA_REGISTRYINDEX) idx = lua_gettop(L) + idx + 1;
    void* c_object = nullptr;
    void* c_unit = nullptr;
    uint64_t sim_gen = 0;
    const unsigned int flags = lua_get_cobject(L, idx, &c_object, &sim_gen, &c_unit);
    if ((flags & LUA_COBJECT_TABLE) == 0 || c_unit != nullptr) return nullptr;

    // Check sim generation — stale handles from a previous SimState return nullptr
    if ((flags & LUA_COBJECT_SIMGEN) != 0 &&
        static_cast<u32>(sim_gen) != sim::SimState::sim_generation()) {
        return nullptr; // Stale handle from old SimState
    }

    if ((flags & LUA_COBJECT_OBJ) != 0) {
        return static_cast<sim::Entity*>(c_object);
    }

    // A handle by id (the UI state's unit objects): those outlive their
    // entity -- scripts keep avatars, idle lists and selections -- so each
    // call resolves the id; the registry stops listing an entity as soon as
    // it is unregistered, long before its memory is freed.
    sim::rawget_key(L, idx, sim::LuaKey::CEntityId);
    const bool by_id = lua_isnumber(L, -1);
    const sim::EntityId id = sim::to_entity_key(L, -1);
    lua_pop(L, 1);
    if (!by_id) return nullptr;
    auto* sim = get_sim(L);
    return sim ? sim->entity_registry().find(id) : nullptr;
}

const sim::ReconBlip* check_blip_handle(lua_State* L, int idx) {
    auto* sim = get_sim(L);
    if (!sim || !lua_istable(L, idx)) {
        return nullptr;
    }
    lua_pushstring(L, "_c_blip");
    lua_rawget(L, idx < 0 && idx > LUA_REGISTRYINDEX ? idx - 1 : idx);
    const sim::EntityId id = sim::to_entity_key(L, -1);
    lua_pop(L, 1);
    return id ? sim->find_blip(id) : nullptr;
}

sim::Unit* check_unit(lua_State* L, int idx) {
    auto* e = check_entity(L, idx);
    if (e && e->is_unit())
        return static_cast<sim::Unit*>(e);
    return nullptr;
}

sim::Weapon* check_weapon(lua_State* L, int idx) {
    void* obj = osc_rawget_cobject(L, idx);
    return sim::Weapon::is_live_instance(obj) ? static_cast<sim::Weapon*>(obj) : nullptr;
}

sim::Platoon* check_platoon(lua_State* L, int idx) {
    void* obj = osc_rawget_cobject(L, idx);
    if (!sim::Platoon::is_live_instance(obj)) return nullptr;
    auto* p = static_cast<sim::Platoon*>(obj);
    return !p->destroyed() ? p : nullptr;
}

audio::SoundManager* get_sound_mgr(lua_State* L) {
    lua_pushstring(L, "osc_sound_manager");
    lua_rawget(L, LUA_REGISTRYINDEX);
    auto* mgr = static_cast<audio::SoundManager*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    return mgr;
}

static osc::FrontEndData* get_front_end_data(lua_State* L) {
    lua_pushstring(L, "__osc_front_end_data");
    lua_rawget(L, LUA_REGISTRYINDEX);
    auto* d = static_cast<osc::FrontEndData*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    return d;
}

/// Extract Bank and Cue strings from a sound table at the given stack index.
/// Returns false if the table is missing or lacks Bank/Cue keys.
bool extract_sound_table(lua_State* L, int idx, std::string& bank, std::string& cue,
                         std::string* lod_cutoff) {
    const char* bank_p = nullptr;
    const char* cue_p = nullptr;
    const char* lod_p = nullptr;
    size_t bank_len = 0;
    size_t cue_len = 0;
    size_t lod_len = 0;
    if (lua_read_sound_table(L, idx, &bank_p, &bank_len, &cue_p, &cue_len,
                             lod_cutoff ? &lod_p : nullptr, lod_cutoff ? &lod_len : nullptr)) {
        bank.assign(bank_p, bank_len);
        cue.assign(cue_p, cue_len);
        if (lod_cutoff) lod_cutoff->assign(lod_p, lod_len);
        return true;
    }
    if (!lua_istable(L, idx)) return false;
    if (idx < 0 && idx > LUA_REGISTRYINDEX) idx = lua_gettop(L) + idx + 1;
    lua_pushstring(L, "Bank");
    lua_rawget(L, idx);
    const char* b = lua_tostring(L, -1);
    lua_pop(L, 1);
    if (!b) return false;
    lua_pushstring(L, "Cue");
    lua_rawget(L, idx);
    const char* c = lua_tostring(L, -1);
    lua_pop(L, 1);
    if (!c) return false;
    bank = b;
    cue = c;
    if (lod_cutoff) {
        lua_pushstring(L, "LodCutoff");
        lua_rawget(L, idx);
        const char* l = lua_tostring(L, -1);
        *lod_cutoff = l ? l : "";
        lua_pop(L, 1);
    }
    return true;
}

void osc_pushvec3(lua_State* L, f32 x, f32 y, f32 z) {
    lua_pushvec3(L, static_cast<double>(x), static_cast<double>(y), static_cast<double>(z));
}

// Push a Vector3 as a Lua table {[1]=x, [2]=y, [3]=z}
void push_vector3(lua_State* L, const sim::Vector3& v) {
    osc_pushvec3(L, v.x, v.y, v.z);
}

void push_vector2(lua_State* L, f32 x, f32 y) {
    osc_createtable(L, 2, 0);
    lua_pushnumber(L, x);
    lua_rawseti(L, -2, 1);
    lua_pushnumber(L, y);
    lua_rawseti(L, -2, 2);
    push_vector_metatable(L);
    lua_setmetatable(L, -2);
}

// Push a direction as the three separate numbers retail's bindings return, for
// the calls retail's Lua destructures (`local x, y, z = GetBoneDirection(b)`).
// Returns 3, for the caller's return statement.
int push_direction(lua_State* L, const sim::Vector3& v) {
    lua_pushnumber(L, v.x);
    lua_pushnumber(L, v.y);
    lua_pushnumber(L, v.z);
    return 3;
}

// ====================================================================
// Threat helper
// ====================================================================

/// Map a threat type string to the appropriate cached threat value on a unit.
/// Returns 0 if the type doesn't apply (e.g. "Commander" for a non-COMMAND unit).
f32 get_unit_threat_for_type(const sim::Unit* unit, const char* type) {
    if (!type || !unit) return 0;

    if (std::strcmp(type, "AntiSurface") == 0 ||
        std::strcmp(type, "Surface") == 0 ||
        std::strcmp(type, "Land") == 0) {
        return unit->surface_threat();
    }
    if (std::strcmp(type, "AntiAir") == 0 ||
        std::strcmp(type, "Air") == 0) {
        return unit->air_threat();
    }
    if (std::strcmp(type, "Sub") == 0 ||
        std::strcmp(type, "SubSurface") == 0) {
        return unit->sub_threat();
    }
    if (std::strcmp(type, "Economy") == 0) {
        return unit->economy_threat();
    }
    if (std::strcmp(type, "Commander") == 0) {
        return unit->has_category("COMMAND") ? unit->surface_threat() : 0;
    }
    if (std::strcmp(type, "Structures") == 0) {
        return unit->has_category("STRUCTURE") ? unit->surface_threat() : 0;
    }
    if (std::strcmp(type, "StructuresNotMex") == 0) {
        return (unit->has_category("STRUCTURE") &&
                !unit->has_category("MASSEXTRACTION"))
                   ? unit->surface_threat()
                   : 0;
    }
    if (std::strcmp(type, "Overall") == 0) {
        return unit->surface_threat() + unit->air_threat() +
               unit->sub_threat() + unit->economy_threat();
    }
    // Unknown type — return overall as fallback
    return unit->surface_threat() + unit->air_threat() +
           unit->sub_threat() + unit->economy_threat();
}

// ====================================================================
// Sound methods
// ====================================================================

/// Queue a one-shot world sound at `e` for the audio side (Moho's
/// SAudioRequest): whether it plays is the player's view's business, never
/// the sim's.
void request_world_sound(lua_State* L, const sim::Entity& e, std::string_view bank,
                         std::string_view cue, std::string_view lod_cutoff) {
    auto* sim = get_sim(L);
    if (!sim) return;
    bool underwater = false;
    if (e.is_unit()) {
        const auto layer = static_cast<const sim::Unit&>(e).layer_enum();
        underwater = layer == sim::UnitLayer::Sub || layer == sim::UnitLayer::Seabed;
    }
    sim->request_sound({InternedString(bank), InternedString(cue), InternedString(lod_cutoff),
                        e.position(), underwater, e.entity_id()});
}

namespace {

/// Per-thread O(1) cache mapping InternedString address (&e->blueprint_id()) ->
/// BlueprintEntry::lua_ref once post-beat-1 blueprints are frozen. Eliminates
/// std::string alloc + tolower + string-hash lookup across millions of GetBlueprint calls.
struct EntityBlueprintRefCache {
    struct FastSlot {
        const std::string* key = nullptr;
        int lua_ref = -2;
    };
    static constexpr size_t kFastMask = 255;

    const sim::SimState* sim = nullptr;
    const blueprints::BlueprintStore* store = nullptr;
    const lua_State* store_lua = nullptr;
    size_t store_count = 0;
    u32 sim_generation = 0;
    u32 last_beat = 0;
    std::array<FastSlot, 256> fast{};
    std::unordered_map<const std::string*, int> refs;

    static size_t fast_slot(const std::string* key) noexcept {
        const auto h = reinterpret_cast<std::uintptr_t>(key);
        return ((h >> 5u) ^ (h >> 13u)) & kFastMask;
    }

    void clear() {
        refs.clear();
        fast.fill({});
    }
};

EntityBlueprintRefCache& entity_blueprint_ref_cache() {
    thread_local EntityBlueprintRefCache cache;
    return cache;
}

struct BoneIndexCache {
    struct Slot {
        const sim::BoneData* bd = nullptr;
        const void* ts = nullptr;
        i32 bone_idx = -1;
    };
    static constexpr size_t kMask = 63;

    const void* reg_key = nullptr;
    u64 gc_epoch = 0;
    std::array<Slot, 64> slots{};

    static size_t slot_of(const sim::BoneData* bd, const void* ts) noexcept {
        const auto h = (reinterpret_cast<std::uintptr_t>(bd) >> 5u) ^
                       (reinterpret_cast<std::uintptr_t>(ts) >> 4u);
        return (h ^ (h >> 6u)) & kMask;
    }
};

BoneIndexCache& bone_index_cache() {
    thread_local BoneIndexCache cache;
    return cache;
}

} // namespace

/// Push the entity's blueprint table from the blueprint store (what
/// GetBlueprint returns). Engine code reads blueprints this way, never through
/// self.Blueprint: that is a field FAF's scripts set and retail's do not.
/// Pushes nothing and returns false when the entity has no blueprint.
bool push_entity_blueprint(lua_State* L, const sim::Entity* e) {
    if (!e) return false;
    const std::string& bp_id = e->blueprint_id();
    if (bp_id.empty()) return false;

    const sim::SimState* sim = get_sim(L);
    blueprints::BlueprintStore* store = sim ? sim->blueprint_store() : nullptr;
    if (!store) store = LuaState::get_blueprint_store(L);
    if (!store) return false;

    // Gate caching strictly on post-beat-1 frozen blueprints so pre-beat-1
    // mods and standalone Lua tests never observe stale cached refs.
    if (sim && sim->beat_count() >= 1 && sim->blueprint_store() == store) {
        auto& cache = entity_blueprint_ref_cache();
        const u32 gen = sim::SimState::sim_generation();
        const u32 beat = sim->beat_count();
        const size_t total = store->total_count();
        const lua_State* store_L = store->lua_state();
        if (cache.sim != sim || cache.store != store || cache.store_lua != store_L ||
            cache.store_count != total || cache.sim_generation != gen || beat < cache.last_beat) {
            cache.clear();
            cache.sim = sim;
            cache.store = store;
            cache.store_lua = store_L;
            cache.store_count = total;
            cache.sim_generation = gen;
        }
        cache.last_beat = beat;

        const std::string* key = &bp_id; // InternedString unique pointer identity
        auto& fslot = cache.fast[EntityBlueprintRefCache::fast_slot(key)];
        if (fslot.key == key) {
            if (fslot.lua_ref < 0) return false;
            if (lua_push_reg_table_fast(L, fslot.lua_ref)) return true;
            fslot = {};
            cache.refs.erase(key);
        }
        if (const auto it = cache.refs.find(key); it != cache.refs.end()) {
            if (it->second < 0) {
                fslot = {key, -1};
                return false;
            }
            if (lua_push_reg_table_fast(L, it->second)) {
                fslot = {key, it->second};
                return true;
            }
            cache.refs.erase(it);
        }
        const auto* entry = store->find(bp_id);
        if (!entry) {
            cache.refs.emplace(key, -1);
            fslot = {key, -1};
            return false;
        }
        cache.refs.emplace(key, entry->lua_ref);
        fslot = {key, entry->lua_ref};
        store->push_lua_table(*entry, L);
        if (lua_istable(L, -1)) return true;
        lua_pop(L, 1);
        return false;
    }

    const auto* entry = store->find(bp_id);
    if (!entry) return false;
    store->push_lua_table(*entry, L);
    if (lua_istable(L, -1)) return true;
    lua_pop(L, 1);
    return false;
}

// --- Bone helper functions ---

static int unknown_bone_error(lua_State* L, int arg, const char* name, UnknownBone error) {
    switch (error) {
    case UnknownBone::Actor: return luaL_error(L, "Arg %d: unit has no bone \"%s\".", arg, name);
    case UnknownBone::Animator: return luaL_error(L, "Unknown bone %s", name);
    case UnknownBone::Entity: break;
    }
    return luaL_error(L, "Invalid bone name \"%s\".", name);
}

i32 named_bone_arg(lua_State* L, int arg, const sim::BoneData& bones, i32 fallback,
                   UnknownBone error) {
    const char* name = nullptr;
    const void* ts = lua_string_identity(L, arg, &name, nullptr);
    if (!ts) {
        return fallback;
    }
    auto& cache = bone_index_cache();
    const void* rk = lua_topointer(L, LUA_REGISTRYINDEX);
    const u64 ep = osc_lua_gc_epoch(L);
    if (cache.reg_key != rk || cache.gc_epoch != ep) {
        cache.slots.fill({});
        cache.reg_key = rk;
        cache.gc_epoch = ep;
    }
    auto& slot = cache.slots[BoneIndexCache::slot_of(&bones, ts)];
    // A new Lua state or skeleton may be where an old one was.
    if (slot.bd == &bones && slot.ts == ts && bones.is_valid(slot.bone_idx) &&
        bones.bones[static_cast<size_t>(slot.bone_idx)].name == name) {
        return slot.bone_idx;
    }
    const i32 bone = bones.find_bone(name);
    if (bone >= 0) {
        slot = {&bones, ts, bone};
        return bone;
    }
    if (!bones.stand_in) {
        unknown_bone_error(L, arg, name, error);
    }
    return fallback;
}

i32 resolve_bone_index(const sim::Entity* e, lua_State* L, int arg, UnknownBone error) {
    auto* bd = e->bone_data();
    if (!bd) return 0; // fallback root

    if (lua_type(L, arg) == LUA_TSTRING) {
        return named_bone_arg(L, arg, *bd, 0, error);
    }
    if (lua_type(L, arg) == LUA_TNUMBER) {
        i32 idx = static_cast<i32>(lua_tonumber(L, arg));
        return bd->is_valid(idx) ? idx : 0;
    }
    return 0; // default to root
}

/// Compute world-space bone position for an entity: a unit's as posed by
/// its manipulators (turrets, rotators), anything else's from its mesh's rest bone.
sim::Vector3 bone_world_position(const sim::Entity* e, i32 bone_idx) {
    if (e->is_unit()) {
        return static_cast<const sim::Unit*>(e)->bone_world_position(bone_idx);
    }
    return e->bone_world_transform(bone_idx).position;
}

/// Whether a point is under the map's water (a projectile's OnCreate(inWater)).
bool under_water(const sim::SimState* sim, const sim::Vector3& p) {
    const auto* t = sim ? sim->terrain() : nullptr;
    return t && t->has_water() && p.y < t->water_elevation();
}

/// A projectile a script creates takes its blueprint's Physics, falling at
/// Moho's gravity unless that says not (debris and cluster bomblets fall).
f32 apply_script_projectile_physics(lua_State* L, sim::Projectile& p) {
    sim::SimState* sim = get_sim(L);
    const sim::Projectile::BlueprintPhysics physics =
        p.apply_blueprint_physics(L, sim ? &sim->entity_registry().sim_random() : nullptr);
    if (physics.use_gravity.value_or(true)) p.ballistic_accel = -sim::Projectile::GRAVITY;
    p.set_lifetime(physics.lifetime, sim ? sim->tick_count() : 0);
    return physics.initial_speed;
}

std::string lowercase_arg(lua_State* L, int idx) {
    if (lua_type(L, idx) != LUA_TSTRING) return {};
    std::string s = lua_tostring(L, idx);
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

// ====================================================================
// Manipulator method implementations
// ====================================================================

/// Extract Manipulator* from self table's _c_object.
sim::Manipulator* check_manip_base(lua_State* L) {
    auto* m = static_cast<sim::Manipulator*>(osc_rawget_cobject(L, 1));
    if (!m || m->is_destroyed()) {
        return nullptr;
    }
    if (m->owner()) {
        m->owner()->run_waiting_manipulators();
    }
    return m;
}

// Destroy/BeenDestroyed for tracked objects (IEffect, CollisionBeam, decal)
// Sets _destroyed = true on the Lua self table
static int destroy_tracked_object(lua_State* L) {
    if (lua_istable(L, 1)) {
        lua_pushhostkey(L, LUA_HOSTKEY_DESTROYED, "_destroyed");
        lua_pushboolean(L, 1);
        lua_rawset(L, 1);
    }
    return 0;
}

// Checks _destroyed field on self
int been_destroyed_check(lua_State* L) {
    if (lua_istable(L, 1)) {
        lua_pushhostkey(L, LUA_HOSTKEY_DESTROYED, "_destroyed");
        lua_rawget(L, 1);
        bool destroyed = lua_toboolean(L, -1) != 0;
        lua_pop(L, 1);
        lua_pushboolean(L, destroyed ? 1 : 0);
    } else {
        lua_pushboolean(L, 0);
    }
    return 1;
}

// CollisionManipulator: WatchBone(boneName)
static int coldet_WatchBone(lua_State* L) {
    auto* m = check_manip_base(L);
    if (!m || !m->owner()) return 0;
    auto* cd = static_cast<sim::CollisionDetectorManipulator*>(m);
    i32 bone_idx = resolve_bone_index(m->owner(), L, 2, UnknownBone::Actor);
    cd->watch_bone(bone_idx);
    // Return self for chaining
    lua_pushvalue(L, 1);
    return 1;
}

// detector:EnableTerrainCheck(bool): test the watched bones against the
// surface (OnAnimTerrainCollision) instead of the unit's own frame.
static int coldet_EnableTerrainCheck(lua_State* L) {
    auto* m = check_manip_base(L);
    if (!m) return 0;
    static_cast<sim::CollisionDetectorManipulator*>(m)->set_terrain_check(lua_toboolean(L, 2) != 0);
    lua_pushvalue(L, 1);
    return 1;
}

// clang-format off
static const MethodEntry collision_manipulator_methods[] = {
    {"WatchBone",               coldet_WatchBone},
    {"EnableTerrainCheck",      coldet_EnableTerrainCheck},
    {nullptr, nullptr},
};
// clang-format on

static int thrust_SetThrustingParam(lua_State* L) {
    const int n = lua_gettop(L);
    if (n != 9) {
        return arg_count_error(L,
                               "ThrustManipulator:SetThrustingParam(xCapMin, xCapMax, yCapMin, "
                               "yCapMax, zCapMin, zCapMax, turnForceMult, turnSpeed)",
                               9, n);
    }
    auto* m = check_manip_base(L);
    if (!m) {
        return 0;
    }
    f32 v[8] = {};
    for (int arg = 9; arg >= 2; --arg) {
        v[arg - 2] = static_cast<f32>(luaL_checknumber(L, arg));
    }
    static_cast<sim::ThrustManipulator*>(m)->set_thrusting_param({v[0], v[2], v[4]},
                                                                 {v[1], v[3], v[5]}, v[6], v[7]);
    return 0;
}

static int slaver_SetMaxRate(lua_State* L) {
    const int n = lua_gettop(L);
    if (n != 2) {
        return arg_count_error(L, "SlaveManipulator:SetMaxRate(self, degrees_per_second)", 2, n);
    }
    auto* m = check_manip_base(L);
    if (!m) {
        return 0;
    }
    static_cast<sim::SlaverManipulator*>(m)->set_max_rate(static_cast<f32>(luaL_checknumber(L, 2)));
    lua_settop(L, 1);
    return 1;
}

// clang-format off
static const MethodEntry slave_manipulator_methods[] = {
    {"SetMaxRate", slaver_SetMaxRate},
    {nullptr, nullptr},
};
// clang-format on

// Minimal entries for other classes
// clang-format off
static const MethodEntry thrust_manipulator_methods[] = {
    {"SetThrustingParam", thrust_SetThrustingParam},
    {nullptr, nullptr},
};
// clang-format on

// clang-format off
static const MethodEntry empty_methods[] = {
    {nullptr, nullptr},
};
// clang-format on

// clang-format off
static const MethodEntry decal_handle_methods[] = {
    {"Destroy",                 destroy_tracked_object},
    {"BeenDestroyed",           been_destroyed_check},
    {nullptr, nullptr},
};
// clang-format on

// ====================================================================
// UI Control methods (M71)
// ====================================================================

ui::UIControlRegistry* get_ui_registry(lua_State* L) {
    lua_pushstring(L, "osc_ui_registry");
    lua_rawget(L, LUA_REGISTRYINDEX);
    auto* reg = static_cast<ui::UIControlRegistry*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    return reg;
}

ui::UIControl* check_control(lua_State* L, int idx) {
    return static_cast<ui::UIControl*>(osc_rawget_cobject(L, idx));
}

// clang-format off
static const MethodEntry ui_group_methods[] = {
    // Group has no extra methods beyond control_methods
    {nullptr, nullptr},
};
// clang-format on

// --- Bitmap methods (M72) ---

/// Helper: read DDS width/height from VFS file data.
/// DDS header: bytes 12-15 = height, bytes 16-19 = width.
std::pair<i32, i32> read_dds_dimensions(lua_State* L, const std::string& path) {
    auto* reg = get_ui_registry(L);
    if (reg) {
        const auto& cache = reg->dds_dim_cache();
        if (const auto it = cache.find(path); it != cache.end()) {
            return it->second;
        }
    }
    auto* vfs = lua::LuaState::get_vfs(L);
    if (!vfs) return {0, 0};
    auto data = vfs->read_file(path);
    std::pair<i32, i32> result{0, 0};
    if (data && data->size() >= 128) {
        // Validate DDS magic "DDS " = 0x20534444
        u32 magic = 0;
        std::memcpy(&magic, data->data(), 4);
        if (magic == 0x20534444u) {
            u32 h_raw = 0;
            u32 w_raw = 0;
            std::memcpy(&h_raw, data->data() + 12, 4);
            std::memcpy(&w_raw, data->data() + 16, 4);
            if (h_raw <= 65536 && w_raw <= 65536) {
                result = {static_cast<i32>(w_raw), static_cast<i32>(h_raw)};
            }
        }
    }
    if (reg) {
        reg->dds_dim_cache().emplace(path, result);
    }
    return result;
}

std::pair<i32, i32> ui_texture_dimensions(lua_State* L, const std::string& path, i32 border) {
    const auto [w, h] = read_dds_dimensions(L, path);
    if (w == 0 && h == 0) {
        return {0, 0};
    }
    return {std::max(1, w - 2 * border), std::max(1, h - 2 * border)};
}

// ====================================================================
// Text methods (M73)
// ====================================================================

/// Helper: parse a hex color string like "ff00ff00" or "AARRGGBB" to u32.
u32 check_color(lua_State* L, int idx) {
    // Moho's SCR_DecodeColor: a colour name or 6/8 hex digits, else an error.
    const char* text = lua_tostring(L, idx);
    if (!text) {
        luaL_error(L, "Invalid color, must be a string.");
        return 0;
    }
    if (const auto color = decode_color(std::string_view(text, lua_strlen(L, idx)))) return *color;
    luaL_error(L, "Unknown color: %s", text);
    return 0;
}

/// Helper: update font metrics on a control as GDI gives Moho them, in whole
/// pixels (FontMetricsProvider). Falls back to heuristics without the font file.
void update_font_metrics(ui::UIControl* ctrl) {
    f32 ps = static_cast<f32>(ctrl->font_pointsize());
    auto& fmp = ui::FontMetricsProvider::instance();
    ui::FontMetricsProvider::Metrics m;
    if (fmp.get_metrics(ctrl->font_family(), ctrl->font_pointsize(), m)) {
        ctrl->set_font_ascent(m.ascent);
        ctrl->set_font_descent(m.descent);
        ctrl->set_font_external_leading(m.external_leading);
    } else {
        // Heuristic fallback
        ctrl->set_font_ascent(ps * 0.8f);
        ctrl->set_font_descent(ps * 0.2f);
        ctrl->set_font_external_leading(ps * 0.05f);
    }
}

/// Helper: update text advance (width) for the current text content.
/// Uses stb_truetype per-glyph advances; falls back to heuristic.
void update_text_advance(ui::UIControl* ctrl) {
    auto& fmp = ui::FontMetricsProvider::instance();
    f32 adv = fmp.string_advance(ctrl->font_family(), ctrl->font_pointsize(),
                                  ctrl->text_content());
    if (adv >= 0.0f) {
        ctrl->set_text_advance(adv);
    } else {
        f32 ps = static_cast<f32>(ctrl->font_pointsize());
        ctrl->set_text_advance(ps * 0.6f * ctrl->text_content().size());
    }
}

/// Helper: call LazyVar:Set(value) on self[name].
/// Uses lua_gettable (not lua_rawget) to find Set through metatables.
void set_lazyvar_value(lua_State* L, int self_idx, const char* name, f32 value) {
    if (self_idx < 0) self_idx = lua_gettop(L) + self_idx + 1;
    int top = lua_gettop(L);
    lua_pushstring(L, name);
    lua_rawget(L, self_idx);
    if (lua_istable(L, -1)) {
        lua_pushstring(L, "Set");
        lua_gettable(L, -2); // use gettable to check metatables
        if (lua_isfunction(L, -1)) {
            lua_pushvalue(L, -2); // LazyVar self
            lua_pushnumber(L, value);
            if (lua_pcall(L, 2, 0, 0) != 0) {
                lua_pop(L, 1); // pop error message
            }
        } else {
            lua_pop(L, 1);
        }
    }
    lua_settop(L, top); // restore stack cleanly
}

/// Helper: update FontAscent/FontDescent/FontExternalLeading/TextAdvance LazyVars
/// on the Lua self table after font metrics change.
void push_font_lazyvars(lua_State* L, int self_idx, ui::UIControl* ctrl) {
    if (self_idx < 0) self_idx = lua_gettop(L) + self_idx + 1;
    set_lazyvar_value(L, self_idx, "FontAscent", ctrl->font_ascent());
    set_lazyvar_value(L, self_idx, "FontDescent", ctrl->font_descent());
    set_lazyvar_value(L, self_idx, "FontExternalLeading", ctrl->font_external_leading());
    set_lazyvar_value(L, self_idx, "TextAdvance", ctrl->text_advance());
}

// --- Factory functions (registered as globals) ---

namespace {

/// LazyVar.Create of the lazyvar module the scripts' own import holds
/// (__modules): a lazy var depends on another only within one module, and
/// userInit's globalInit starts an import of its own, with a fresh
/// __modules, after the bindings cached theirs. Imported here if no script
/// has yet; the cached one if there is no import. Pushes it, or nil.
void push_lazyvar_create(lua_State* L) {
    const int top = lua_gettop(L);
    lua_pushstring(L, "__modules");
    lua_rawget(L, LUA_GLOBALSINDEX);
    if (lua_istable(L, -1)) {
        lua_pushstring(L, "/lua/lazyvar.lua");
        lua_rawget(L, -2);
        if (!lua_istable(L, -1)) {
            lua_pop(L, 1);
            lua_pushstring(L, "import");
            lua_rawget(L, LUA_GLOBALSINDEX);
            lua_pushstring(L, "/lua/lazyvar.lua");
            if (!lua_isfunction(L, -2) || lua_pcall(L, 1, 1, 0) != 0) {
                lua_pushnil(L);
            }
        }
        if (lua_istable(L, -1)) {
            lua_pushstring(L, "Create");
            lua_rawget(L, -2);
            if (lua_isfunction(L, -1)) {
                lua_replace(L, top + 1);
                lua_settop(L, top + 1);
                return;
            }
        }
    }
    lua_settop(L, top);
    lua_pushstring(L, "__osc_lazyvar_create");
    lua_rawget(L, LUA_REGISTRYINDEX);
}

} // namespace

/// Helper: create a LazyVar for a control and store it as self[name].
/// Calls LazyVar.Create(0) from /lua/lazyvar.lua.
void create_lazyvar(lua_State* L, int self_idx, const char* name) {
    // Normalize to absolute index before pushing anything
    if (self_idx < 0) self_idx = lua_gettop(L) + self_idx + 1;

    // Get the LazyVar Create function from the lazyvar module
    push_lazyvar_create(L);
    if (lua_isfunction(L, -1)) {
        lua_pushnumber(L, 0);
        lua_call(L, 1, 1); // returns LazyVar table
    } else {
        lua_pop(L, 1);
        // Fallback: create a simple table with __call that returns [1]
        lua_newtable(L);
        lua_pushnumber(L, 0);
        lua_rawseti(L, -2, 1);
    }
    lua_pushstring(L, name);
    lua_pushvalue(L, -2); // dup LazyVar
    lua_rawset(L, self_idx);
    lua_pop(L, 1); // pop LazyVar
}

void call_on_init(lua_State* L, int self_idx, const char* what) {
    lua_pushstring(L, "OnInit");
    lua_gettable(L, self_idx);
    if (!lua_isfunction(L, -1)) {
        lua_pop(L, 1);
        return;
    }
    lua_pushvalue(L, self_idx);
    if (lua_pcall(L, 1, 0, 0) != 0) {
        spdlog::warn("{}: OnInit error: {}", what, lua_tostring(L, -1));
        lua_pop(L, 1);
    }
}

/// InternalCreateGroup(self, parent)
static int l_InternalCreateGroup(lua_State* L) {
    auto* reg = get_ui_registry(L);
    if (!reg) return luaL_error(L, "InternalCreateGroup: no UIControlRegistry");

    if (!lua_istable(L, 1))
        return luaL_error(L, "InternalCreateGroup: arg 1 must be self table");

    u32 id = reg->create();
    auto* ctrl = reg->get(id);
    if (!ctrl) return luaL_error(L, "InternalCreateGroup: failed to create control");

    // Store Lua table reference
    lua_pushvalue(L, 1);
    int ref = luaL_ref(L, LUA_REGISTRYINDEX);
    ctrl->set_lua_table_ref(ref);

    // Set _c_object lightuserdata
    sim::push_key(L, sim::LuaKey::CObject);
    lua_pushlightuserdata(L, ctrl);
    lua_rawset(L, 1);

    // Set parent if provided
    if (lua_istable(L, 2)) {
        auto* parent = check_control(L, 2);
        if (parent) attach_to_parent(L, *ctrl, *parent);
    }

    // Create 7 LazyVars: Left, Top, Right, Bottom, Width, Height, Depth
    create_lazyvar(L, 1, "Left");
    create_lazyvar(L, 1, "Top");
    create_lazyvar(L, 1, "Right");
    create_lazyvar(L, 1, "Bottom");
    create_lazyvar(L, 1, "Width");
    create_lazyvar(L, 1, "Height");
    create_lazyvar(L, 1, "Depth");

    call_on_init(L, 1, "InternalCreateGroup");

    spdlog::debug("InternalCreateGroup: control #{}", id);
    return 0;
}

/// InternalCreateFrame(self)
static int l_InternalCreateFrame(lua_State* L) {
    auto* reg = get_ui_registry(L);
    if (!reg) return luaL_error(L, "InternalCreateFrame: no UIControlRegistry");

    if (!lua_istable(L, 1))
        return luaL_error(L, "InternalCreateFrame: arg 1 must be self table");

    u32 id = reg->create();
    auto* ctrl = reg->get(id);
    if (!ctrl) return luaL_error(L, "InternalCreateFrame: failed to create control");

    // Store Lua table reference
    lua_pushvalue(L, 1);
    int ref = luaL_ref(L, LUA_REGISTRYINDEX);
    ctrl->set_lua_table_ref(ref);

    // Set _c_object lightuserdata
    sim::push_key(L, sim::LuaKey::CObject);
    lua_pushlightuserdata(L, ctrl);
    lua_rawset(L, 1);

    // Frame has no parent (it IS the root)

    // Create 7 LazyVars
    create_lazyvar(L, 1, "Left");
    create_lazyvar(L, 1, "Top");
    create_lazyvar(L, 1, "Right");
    create_lazyvar(L, 1, "Bottom");
    create_lazyvar(L, 1, "Width");
    create_lazyvar(L, 1, "Height");
    create_lazyvar(L, 1, "Depth");

    call_on_init(L, 1, "InternalCreateFrame");

    spdlog::debug("InternalCreateFrame: control #{}", id);
    return 0;
}

/// InternalCreateBitmap(self, parent)
static int l_InternalCreateBitmap(lua_State* L) {
    auto* reg = get_ui_registry(L);
    if (!reg) return luaL_error(L, "InternalCreateBitmap: no UIControlRegistry");

    if (!lua_istable(L, 1))
        return luaL_error(L, "InternalCreateBitmap: arg 1 must be self table");

    u32 id = reg->create();
    auto* ctrl = reg->get(id);
    if (!ctrl) return luaL_error(L, "InternalCreateBitmap: failed to create control");

    // Store Lua table reference
    lua_pushvalue(L, 1);
    int ref = luaL_ref(L, LUA_REGISTRYINDEX);
    ctrl->set_lua_table_ref(ref);

    // Set _c_object lightuserdata
    sim::push_key(L, sim::LuaKey::CObject);
    lua_pushlightuserdata(L, ctrl);
    lua_rawset(L, 1);

    // Set parent if provided
    if (lua_istable(L, 2)) {
        auto* parent = check_control(L, 2);
        if (parent) attach_to_parent(L, *ctrl, *parent);
    }

    // Create 7 LazyVars
    create_lazyvar(L, 1, "Left");
    create_lazyvar(L, 1, "Top");
    create_lazyvar(L, 1, "Right");
    create_lazyvar(L, 1, "Bottom");
    create_lazyvar(L, 1, "Width");
    create_lazyvar(L, 1, "Height");
    create_lazyvar(L, 1, "Depth");
    // Its texture's size (Moho's mBitmapWidthLV/mBitmapHeightLV): retail's
    // ResetLayout sizes a bitmap by them, so a new texture resizes it
    // unless a script has sized it itself
    create_lazyvar(L, 1, "BitmapWidth");
    create_lazyvar(L, 1, "BitmapHeight");

    call_on_init(L, 1, "InternalCreateBitmap");

    spdlog::debug("InternalCreateBitmap: control #{}", id);
    return 0;
}

/// InternalCreateText(self, parent)
static int l_InternalCreateText(lua_State* L) {
    auto* reg = get_ui_registry(L);
    if (!reg) return luaL_error(L, "InternalCreateText: no UIControlRegistry");

    if (!lua_istable(L, 1))
        return luaL_error(L, "InternalCreateText: arg 1 must be self table");

    u32 id = reg->create();
    auto* ctrl = reg->get(id);
    if (!ctrl) return luaL_error(L, "InternalCreateText: failed to create control");

    // Store Lua table reference
    lua_pushvalue(L, 1);
    int ref = luaL_ref(L, LUA_REGISTRYINDEX);
    ctrl->set_lua_table_ref(ref);

    // Set _c_object lightuserdata
    sim::push_key(L, sim::LuaKey::CObject);
    lua_pushlightuserdata(L, ctrl);
    lua_rawset(L, 1);

    // Set parent if provided
    if (lua_istable(L, 2)) {
        auto* parent = check_control(L, 2);
        if (parent) attach_to_parent(L, *ctrl, *parent);
    }

    // Create 7 layout LazyVars
    create_lazyvar(L, 1, "Left");
    create_lazyvar(L, 1, "Top");
    create_lazyvar(L, 1, "Right");
    create_lazyvar(L, 1, "Bottom");
    create_lazyvar(L, 1, "Width");
    create_lazyvar(L, 1, "Height");
    create_lazyvar(L, 1, "Depth");

    // Create 4 font metric LazyVars
    create_lazyvar(L, 1, "FontAscent");
    create_lazyvar(L, 1, "FontDescent");
    create_lazyvar(L, 1, "FontExternalLeading");
    create_lazyvar(L, 1, "TextAdvance");

    // Set initial font metrics from defaults
    update_font_metrics(ctrl);
    update_text_advance(ctrl);
    push_font_lazyvars(L, 1, ctrl);

    call_on_init(L, 1, "InternalCreateText");

    spdlog::debug("InternalCreateText: control #{}", id);
    return 0;
}

/// InternalCreateEdit(self, parent)
static int l_InternalCreateEdit(lua_State* L) {
    auto* reg = get_ui_registry(L);
    if (!reg) return luaL_error(L, "InternalCreateEdit: no UIControlRegistry");

    if (!lua_istable(L, 1))
        return luaL_error(L, "InternalCreateEdit: arg 1 must be self table");

    u32 id = reg->create();
    auto* ctrl = reg->get(id);
    if (!ctrl) return luaL_error(L, "InternalCreateEdit: failed to create control");
    ctrl->set_control_type(ui::UIControl::ControlType::Edit);
    ctrl->set_needs_frame_update(true);

    // Store Lua table reference
    lua_pushvalue(L, 1);
    int ref = luaL_ref(L, LUA_REGISTRYINDEX);
    ctrl->set_lua_table_ref(ref);

    // Set _c_object lightuserdata
    sim::push_key(L, sim::LuaKey::CObject);
    lua_pushlightuserdata(L, ctrl);
    lua_rawset(L, 1);

    // Set parent if provided
    if (lua_istable(L, 2)) {
        auto* parent = check_control(L, 2);
        if (parent) attach_to_parent(L, *ctrl, *parent);
    }

    // Create 7 LazyVars
    create_lazyvar(L, 1, "Left");
    create_lazyvar(L, 1, "Top");
    create_lazyvar(L, 1, "Right");
    create_lazyvar(L, 1, "Bottom");
    create_lazyvar(L, 1, "Width");
    create_lazyvar(L, 1, "Height");
    create_lazyvar(L, 1, "Depth");

    call_on_init(L, 1, "InternalCreateEdit");

    spdlog::debug("InternalCreateEdit: control #{}", id);
    return 0;
}

/// InternalCreateItemList(self, parent)
static int l_InternalCreateItemList(lua_State* L) {
    auto* reg = get_ui_registry(L);
    if (!reg) return luaL_error(L, "InternalCreateItemList: no UIControlRegistry");

    if (!lua_istable(L, 1))
        return luaL_error(L, "InternalCreateItemList: arg 1 must be self table");

    u32 id = reg->create();
    auto* ctrl = reg->get(id);
    if (!ctrl) return luaL_error(L, "InternalCreateItemList: failed to create control");
    ctrl->set_control_type(ui::UIControl::ControlType::ItemList);
    // Moho's ItemList, before a script sets one: Arial 16, 19 high rows
    ctrl->set_font_pointsize(16);

    // Store Lua table reference
    lua_pushvalue(L, 1);
    int ref = luaL_ref(L, LUA_REGISTRYINDEX);
    ctrl->set_lua_table_ref(ref);

    // Set _c_object lightuserdata
    sim::push_key(L, sim::LuaKey::CObject);
    lua_pushlightuserdata(L, ctrl);
    lua_rawset(L, 1);

    // Set parent if provided
    if (lua_istable(L, 2)) {
        auto* parent = check_control(L, 2);
        if (parent) attach_to_parent(L, *ctrl, *parent);
    }

    // Create 7 LazyVars
    create_lazyvar(L, 1, "Left");
    create_lazyvar(L, 1, "Top");
    create_lazyvar(L, 1, "Right");
    create_lazyvar(L, 1, "Bottom");
    create_lazyvar(L, 1, "Width");
    create_lazyvar(L, 1, "Height");
    create_lazyvar(L, 1, "Depth");

    call_on_init(L, 1, "InternalCreateItemList");

    spdlog::debug("InternalCreateItemList: control #{}", id);
    return 0;
}

/// InternalCreateScrollbar(self, parent, axis)
static int l_InternalCreateScrollbar(lua_State* L) {
    auto* reg = get_ui_registry(L);
    if (!reg) return luaL_error(L, "InternalCreateScrollbar: no UIControlRegistry");

    if (!lua_istable(L, 1))
        return luaL_error(L, "InternalCreateScrollbar: arg 1 must be self table");

    u32 id = reg->create();
    auto* ctrl = reg->get(id);
    if (!ctrl) return luaL_error(L, "InternalCreateScrollbar: failed to create control");
    ctrl->set_control_type(ui::UIControl::ControlType::Scrollbar);

    // Store Lua table reference
    lua_pushvalue(L, 1);
    int ref = luaL_ref(L, LUA_REGISTRYINDEX);
    ctrl->set_lua_table_ref(ref);

    // Set _c_object lightuserdata
    sim::push_key(L, sim::LuaKey::CObject);
    lua_pushlightuserdata(L, ctrl);
    lua_rawset(L, 1);

    // Set parent if provided
    if (lua_istable(L, 2)) {
        auto* parent = check_control(L, 2);
        if (parent) attach_to_parent(L, *ctrl, *parent);
    }

    // Set scroll axis (arg 3)
    if (lua_type(L, 3) == LUA_TSTRING)
        ctrl->set_scroll_axis(lua_tostring(L, 3));

    // Create 7 LazyVars
    create_lazyvar(L, 1, "Left");
    create_lazyvar(L, 1, "Top");
    create_lazyvar(L, 1, "Right");
    create_lazyvar(L, 1, "Bottom");
    create_lazyvar(L, 1, "Width");
    create_lazyvar(L, 1, "Height");
    create_lazyvar(L, 1, "Depth");

    call_on_init(L, 1, "InternalCreateScrollbar");

    spdlog::debug("InternalCreateScrollbar: control #{}", id);
    return 0;
}

/// GetTextureDimensions(filename, border) → width, height
static int l_GetTextureDimensions(lua_State* L) {
    if (lua_type(L, 1) != LUA_TSTRING) {
        lua_pushnil(L);
        lua_pushnil(L);
        return 2;
    }
    std::string path = lua_tostring(L, 1);
    const i32 border = lua_isnumber(L, 2) ? static_cast<i32>(lua_tonumber(L, 2)) : 1;
    auto [w, h] = ui_texture_dimensions(L, path, border);
    if (w == 0 && h == 0) {
        lua_pushnil(L);
        lua_pushnil(L);
    } else {
        lua_pushnumber(L, w);
        lua_pushnumber(L, h);
    }
    return 2;
}

static int l_InternalCreateBorder(lua_State* L) {
    auto* reg = get_ui_registry(L);
    if (!reg) return luaL_error(L, "InternalCreateBorder: no UIControlRegistry");
    if (!lua_istable(L, 1))
        return luaL_error(L, "InternalCreateBorder: arg 1 must be self table");

    u32 id = reg->create();
    auto* ctrl = reg->get(id);
    if (!ctrl) return luaL_error(L, "InternalCreateBorder: failed to create control");

    lua_pushvalue(L, 1);
    int ref = luaL_ref(L, LUA_REGISTRYINDEX);
    ctrl->set_lua_table_ref(ref);

    sim::push_key(L, sim::LuaKey::CObject);
    lua_pushlightuserdata(L, ctrl);
    lua_rawset(L, 1);

    if (lua_istable(L, 2)) {
        auto* parent = check_control(L, 2);
        if (parent) attach_to_parent(L, *ctrl, *parent);
    }

    create_lazyvar(L, 1, "Left");
    create_lazyvar(L, 1, "Top");
    create_lazyvar(L, 1, "Right");
    create_lazyvar(L, 1, "Bottom");
    create_lazyvar(L, 1, "Width");
    create_lazyvar(L, 1, "Height");
    create_lazyvar(L, 1, "Depth");
    // Border-specific LazyVars
    create_lazyvar(L, 1, "BorderWidth");
    create_lazyvar(L, 1, "BorderHeight");

    call_on_init(L, 1, "InternalCreateBorder");

    spdlog::debug("InternalCreateBorder: control #{}", id);
    return 0;
}

static int l_InternalCreateDragger(lua_State* L) {
    auto* reg = get_ui_registry(L);
    if (!reg) return luaL_error(L, "InternalCreateDragger: no UIControlRegistry");
    if (!lua_istable(L, 1))
        return luaL_error(L, "InternalCreateDragger: arg 1 must be self table");

    u32 id = reg->create();
    auto* ctrl = reg->get(id);
    if (!ctrl) return luaL_error(L, "InternalCreateDragger: failed to create control");

    lua_pushvalue(L, 1);
    int ref = luaL_ref(L, LUA_REGISTRYINDEX);
    ctrl->set_lua_table_ref(ref);

    sim::push_key(L, sim::LuaKey::CObject);
    lua_pushlightuserdata(L, ctrl);
    lua_rawset(L, 1);

    // Dragger has no parent — it's a standalone drag-tracking object
    spdlog::debug("InternalCreateDragger: control #{}", id);
    return 0;
}

/// PostDragger(originFrame, keycode, dragger)
/// Registers a dragger to receive mouse events until release/cancel.
/// For now, we just store the dragger ref so Lua side can call OnMove/OnRelease/OnCancel.
static int l_PostDragger(lua_State* L) {
    int key = 0;
    if (lua_type(L, 2) == LUA_TNUMBER) {
        key = static_cast<int>(lua_tonumber(L, 2));
    } else if (lua_type(L, 2) == LUA_TSTRING) {
        const std::string_view name = lua_tostring(L, 2);
        key = name == "LBUTTON" ? 1 : name == "MBUTTON" ? 2 : name == "RBUTTON" ? 3 : 0;
    }
    if (key < 1 || key > 3) {
        return luaL_error(L, "Invalid key specified. Must be LBUTTON or RBUTTON or MBUTTON");
    }
    const bool posted = lua_istable(L, 3);
    lua_pushstring(L, "__osc_active_dragger");
    if (posted) {
        lua_pushvalue(L, 3);
    } else {
        lua_pushnil(L);
    }
    lua_rawset(L, LUA_REGISTRYINDEX);
    lua_pushstring(L, "__osc_active_dragger_key");
    lua_pushnumber(L, posted ? key : 0);
    lua_rawset(L, LUA_REGISTRYINDEX);
    return 0;
}

/// _c_CreateCursor(self, parent_or_nil)
static int l_c_CreateCursor(lua_State* L) {
    auto* reg = get_ui_registry(L);
    if (!reg) return luaL_error(L, "_c_CreateCursor: no UIControlRegistry");
    if (!lua_istable(L, 1))
        return luaL_error(L, "_c_CreateCursor: arg 1 must be self table");

    u32 id = reg->create();
    auto* ctrl = reg->get(id);
    if (!ctrl) return luaL_error(L, "_c_CreateCursor: failed to create control");

    lua_pushvalue(L, 1);
    int ref = luaL_ref(L, LUA_REGISTRYINDEX);
    ctrl->set_lua_table_ref(ref);

    sim::push_key(L, sim::LuaKey::CObject);
    lua_pushlightuserdata(L, ctrl);
    lua_rawset(L, 1);

    // Cursor has no parent (standalone)
    spdlog::debug("_c_CreateCursor: control #{}", id);
    return 0;
}

static int l_InternalCreateMovie(lua_State* L) {
    auto* reg = get_ui_registry(L);
    if (!reg) return luaL_error(L, "InternalCreateMovie: no UIControlRegistry");
    if (!lua_istable(L, 1))
        return luaL_error(L, "InternalCreateMovie: arg 1 must be self table");

    u32 id = reg->create();
    auto* ctrl = reg->get(id);
    if (!ctrl) return luaL_error(L, "InternalCreateMovie: failed to create control");

    lua_pushvalue(L, 1);
    int ref = luaL_ref(L, LUA_REGISTRYINDEX);
    ctrl->set_lua_table_ref(ref);

    sim::push_key(L, sim::LuaKey::CObject);
    lua_pushlightuserdata(L, ctrl);
    lua_rawset(L, 1);

    if (lua_istable(L, 2)) {
        auto* parent = check_control(L, 2);
        if (parent) attach_to_parent(L, *ctrl, *parent);
    }

    create_lazyvar(L, 1, "Left");
    create_lazyvar(L, 1, "Top");
    create_lazyvar(L, 1, "Right");
    create_lazyvar(L, 1, "Bottom");
    create_lazyvar(L, 1, "Width");
    create_lazyvar(L, 1, "Height");
    create_lazyvar(L, 1, "Depth");
    // Movie-specific LazyVars
    create_lazyvar(L, 1, "MovieWidth");
    create_lazyvar(L, 1, "MovieHeight");

    ctrl->set_control_type(ui::UIControl::ControlType::Movie);
    // Hit-tested as any control is (Moho's default): a movie that takes
    // clicks -- the campaign's timeline, skipped by one -- has them, and
    // retail disables a background movie's itself (DisableHitTest).

    call_on_init(L, 1, "InternalCreateMovie");

    spdlog::debug("InternalCreateMovie: control #{}", id);
    return 0;
}

static void set_map_preview_metatable(lua_State* L, int self_idx) {
    lua_newtable(L);

    lua_pushstring(L, "__index");
    lua_newtable(L);

    lua_pushstring(L, "moho");
    lua_rawget(L, LUA_GLOBALSINDEX);
    if (lua_istable(L, -1)) {
        const char* method_tables[] = {"control_methods", "ui_map_preview_methods"};
        for (const char* table_name : method_tables) {
            lua_pushstring(L, table_name);
            lua_rawget(L, -2);
            if (lua_istable(L, -1)) {
                lua_pushnil(L);
                while (lua_next(L, -2) != 0) {
                    lua_pushvalue(L, -2);
                    lua_pushvalue(L, -2);
                    lua_rawset(L, -7);
                    lua_pop(L, 1);
                }
            }
            lua_pop(L, 1);
        }
    }
    lua_pop(L, 1);

    lua_rawset(L, -3);
    lua_setmetatable(L, self_idx);
}

static int create_map_preview_control(lua_State* L, int self_idx, int parent_idx) {
    auto* reg = get_ui_registry(L);
    if (!reg) return luaL_error(L, "InternalCreateMapPreview: no UIControlRegistry");
    if (!lua_istable(L, self_idx))
        return luaL_error(L, "InternalCreateMapPreview: self must be a table");

    u32 id = reg->create();
    auto* ctrl = reg->get(id);
    if (!ctrl) return luaL_error(L, "InternalCreateMapPreview: failed to create control");

    lua_pushvalue(L, self_idx);
    int ref = luaL_ref(L, LUA_REGISTRYINDEX);
    ctrl->set_lua_table_ref(ref);

    sim::push_key(L, sim::LuaKey::CObject);
    lua_pushlightuserdata(L, ctrl);
    lua_rawset(L, self_idx);

    if (parent_idx > 0 && lua_istable(L, parent_idx)) {
        auto* parent = check_control(L, parent_idx);
        if (parent) attach_to_parent(L, *ctrl, *parent);
    }

    create_lazyvar(L, self_idx, "Left");
    create_lazyvar(L, self_idx, "Top");
    create_lazyvar(L, self_idx, "Right");
    create_lazyvar(L, self_idx, "Bottom");
    create_lazyvar(L, self_idx, "Width");
    create_lazyvar(L, self_idx, "Height");
    create_lazyvar(L, self_idx, "Depth");

    call_on_init(L, self_idx, "InternalCreateMapPreview");

    spdlog::debug("MapPreview: control #{}", id);
    return 0;
}

static int l_InternalCreateMapPreview(lua_State* L) {
    return create_map_preview_control(L, 1, 2);
}

static int l_MapPreview(lua_State* L) {
    const int parent_idx = lua_istable(L, 1) ? 1 : 0;
    lua_newtable(L);
    const int self_idx = lua_gettop(L);

    create_map_preview_control(L, self_idx, parent_idx);
    set_map_preview_metatable(L, self_idx);

    return 1;
}

static int l_InternalCreateHistogram(lua_State* L) {
    auto* reg = get_ui_registry(L);
    if (!reg) return luaL_error(L, "InternalCreateHistogram: no UIControlRegistry");
    if (!lua_istable(L, 1))
        return luaL_error(L, "InternalCreateHistogram: arg 1 must be self table");

    u32 id = reg->create();
    auto* ctrl = reg->get(id);
    if (!ctrl) return luaL_error(L, "InternalCreateHistogram: failed to create control");

    lua_pushvalue(L, 1);
    int ref = luaL_ref(L, LUA_REGISTRYINDEX);
    ctrl->set_lua_table_ref(ref);

    sim::push_key(L, sim::LuaKey::CObject);
    lua_pushlightuserdata(L, ctrl);
    lua_rawset(L, 1);

    if (lua_istable(L, 2)) {
        auto* parent = check_control(L, 2);
        if (parent) attach_to_parent(L, *ctrl, *parent);
    }

    create_lazyvar(L, 1, "Left");
    create_lazyvar(L, 1, "Top");
    create_lazyvar(L, 1, "Right");
    create_lazyvar(L, 1, "Bottom");
    create_lazyvar(L, 1, "Width");
    create_lazyvar(L, 1, "Height");
    create_lazyvar(L, 1, "Depth");

    call_on_init(L, 1, "InternalCreateHistogram");

    spdlog::debug("InternalCreateHistogram: control #{}", id);
    return 0;
}

static int l_InternalCreateWorldMesh(lua_State* L) {
    auto* reg = get_ui_registry(L);
    if (!reg) return luaL_error(L, "InternalCreateWorldMesh: no UIControlRegistry");
    if (!lua_istable(L, 1))
        return luaL_error(L, "InternalCreateWorldMesh: arg 1 must be self table");

    u32 id = reg->create();
    auto* ctrl = reg->get(id);
    if (!ctrl) return luaL_error(L, "InternalCreateWorldMesh: failed to create control");

    lua_pushvalue(L, 1);
    int ref = luaL_ref(L, LUA_REGISTRYINDEX);
    ctrl->set_lua_table_ref(ref);

    sim::push_key(L, sim::LuaKey::CObject);
    lua_pushlightuserdata(L, ctrl);
    lua_rawset(L, 1);

    spdlog::debug("InternalCreateWorldMesh: control #{}", id);
    return 0;
}

/// InternalCreateDiscoveryService(serviceClass) -> instance
static int l_InternalCreateDiscoveryService(lua_State* L) {
    if (!lua_istable(L, 1))
        return luaL_error(L, "InternalCreateDiscoveryService: arg 1 must be class table");

    // Create instance table
    lua_newtable(L);

    // Set class as metatable with __index
    lua_newtable(L); // mt
    lua_pushstring(L, "__index");
    lua_pushvalue(L, 1); // class
    lua_rawset(L, -3);   // mt.__index = class
    lua_setmetatable(L, -2); // setmetatable(instance, mt)

    // It asks the LAN for games (M218b)
    make_net_discovery(L, -1);

    spdlog::debug("InternalCreateDiscoveryService: created");
    return 1; // return instance
}

/// InternalCreateSteamDiscoveryService(serviceClass): the Steam build's
/// game finder. With no Steam, an object of the class that finds nothing.
static int l_InternalCreateSteamDiscoveryService(lua_State* L) {
    if (!lua_istable(L, 1))
        return luaL_error(L, "InternalCreateSteamDiscoveryService: arg 1 must be class table");
    lua_newtable(L);
    lua_newtable(L);
    lua_pushstring(L, "__index");
    lua_pushvalue(L, 1);
    lua_rawset(L, -3);
    lua_setmetatable(L, -2);
    return 1;
}

/// InternalStartSteamDiscoveryService(): retail's LAN screen calls it
/// whether Steam is used or not; RefreshSteamGames(friendsOnly) refreshes
/// the Steam list. No Steam here: nothing to start or find.
static int l_InternalStartSteamDiscoveryService(lua_State* /*L*/) {
    return 0;
}
static int l_RefreshSteamGames(lua_State* /*L*/) {
    return 0;
}

/// IsSignedInToSteam(): no Steam here.
static int l_IsSignedInToSteam(lua_State* L) {
    lua_pushboolean(L, 0);
    return 1;
}

/// ValidateIPAddress("host:port") -> "a.b.c.d:port", or nil for no address
/// (Moho's, for the LAN screen's direct connect). A dotted address or
/// "localhost"; names aren't looked up.
static int l_ValidateIPAddress(lua_State* L) {
    const std::string text = lua_type(L, 1) == LUA_TSTRING ? lua_tostring(L, 1) : "";
    const size_t colon = text.rfind(':');
    if (colon == std::string::npos) {
        lua_pushnil(L);
        return 1;
    }
    std::string host = text.substr(0, colon);
    const std::string port = text.substr(colon + 1);
    if (host == "localhost") host = "127.0.0.1";
    // Four parts of one to three digits, each at most 255
    int parts[4] = {};
    size_t count = 0;
    bool dotted = true;
    for (size_t start = 0; dotted && start <= host.size();) {
        const size_t dot = std::min(host.find('.', start), host.size());
        const std::string part = host.substr(start, dot - start);
        dotted = count < 4 && !part.empty() && part.size() <= 3 &&
                 part.find_first_not_of("0123456789") == std::string::npos &&
                 std::stoi(part) <= 255;
        if (dotted) parts[count++] = std::stoi(part);
        start = dot + 1;
    }
    dotted = dotted && count == 4;
    const bool port_ok = !port.empty() && port.size() <= 5 &&
                         port.find_first_not_of("0123456789") == std::string::npos &&
                         std::stoi(port) > 0 && std::stoi(port) <= 65535;
    if (!dotted || !port_ok) {
        lua_pushnil(L);
        return 1;
    }
    lua_pushstring(
        L, fmt::format("{}.{}.{}.{}:{}", parts[0], parts[1], parts[2], parts[3], std::stoi(port))
               .c_str());
    return 1;
}

/// InternalCreateLobby(lobbyComClass, protocol, port, maxConns, name, uid, nat) -> instance
static int l_InternalCreateLobby(lua_State* L) {
    if (!lua_istable(L, 1))
        return luaL_error(L, "InternalCreateLobby: arg 1 must be class table");

    // The instance, as Moho's CLobby (a CScriptObject) makes it: the class
    // called, running its __init and __post_init (FAF's auto-lobby sets its
    // GameOptions there), before it has a C object.
    lua_pushvalue(L, 1);
    sim::push_new_script_object(L, "Lobby");

    // _c_object dummy
    sim::push_key(L, sim::LuaKey::CObject);
    lua_pushlightuserdata(L, reinterpret_cast<void*>(static_cast<uintptr_t>(0x3)));
    lua_rawset(L, -3);

    // A LAN lobby ("UDP", or "TCP") is networked (M218a); "None", the
    // single-player lobby's, loops back to itself.
    const std::string protocol = lua_type(L, 2) == LUA_TSTRING ? lua_tostring(L, 2) : "None";
    if (protocol == "UDP" || protocol == "TCP") {
        const double port = lua_type(L, 3) == LUA_TNUMBER ? lua_tonumber(L, 3) : 0.0;
        const double max_connections = lua_type(L, 4) == LUA_TNUMBER ? lua_tonumber(L, 4) : 8.0;
        const std::string name = lua_type(L, 5) == LUA_TSTRING ? lua_tostring(L, 5) : "Player";
        // The player's uid, a matchmaking client's (GPGNet: "42"); retail's
        // LAN screens give none, and the host numbers its players (M220b)
        std::optional<u32> uid;
        if (lua_isnumber(L, 6)) { // a number, or a string of one
            const double v = lua_tonumber(L, 6);
            if (v >= 0 && v < 4294967295.0 && v == static_cast<double>(static_cast<u32>(v)))
                uid = static_cast<u32>(v);
        }
        make_net_lobby(L, -1, protocol, static_cast<u16>(std::clamp(port, 0.0, 65535.0)),
                       static_cast<u32>(std::max(0.0, max_connections)), name, uid);
    }

    spdlog::debug("InternalCreateLobby: created ({})", protocol);
    return 1; // return instance
}

// --- UI bootstrap globals (M76) ---

/// The root frame's lazy vars, made with the lazyvar module the scripts
/// import now, at the values they had: the engine makes the frame before
/// the scripts' import.lua starts its modules afresh, and a lazy var made
/// by one copy of the module does not tell another's of its changes (a
/// splash movie laid out on the frame kept the size it was first given).
static void renew_root_lazyvars(lua_State* L, int frame_idx) {
    const int top = lua_gettop(L);
    push_lazyvar_create(L);
    lua_pushstring(L, "__osc_root_lazyvar_create");
    lua_rawget(L, LUA_REGISTRYINDEX);
    const bool renew = lua_isfunction(L, -2) && !lua_rawequal(L, -1, -2);
    lua_pop(L, 1);
    if (!renew) {
        lua_settop(L, top);
        return;
    }
    static const char* const kRenew =
        "return function(frame, create)\n"
        "    for _, k in { 'Left', 'Top', 'Right', 'Bottom', 'Width', 'Height', 'Depth' } do\n"
        "        local old = rawget(frame, k)\n"
        "        rawset(frame, k, create(old and old() or 0))\n"
        "    end\n"
        "end\n";
    if (luaL_loadbuffer(L, kRenew, std::strlen(kRenew), "the root frame's lazy vars") != 0 ||
        lua_pcall(L, 0, 1, 0) != 0) {
        spdlog::warn("Renewing the root frame's lazy vars: {}", lua_tostring(L, -1));
        lua_settop(L, top);
        return;
    }
    lua_pushvalue(L, frame_idx);
    lua_pushvalue(L, top + 1); // Create
    if (lua_pcall(L, 2, 0, 0) != 0) {
        spdlog::warn("Renewing the root frame's lazy vars: {}", lua_tostring(L, -1));
        lua_settop(L, top);
        return;
    }
    lua_pushstring(L, "__osc_root_lazyvar_create");
    lua_pushvalue(L, top + 1);
    lua_rawset(L, LUA_REGISTRYINDEX);
    lua_settop(L, top);
}

/// GetFrame(head) -> root frame table (only head 0 supported)
static int l_GetFrame(lua_State* L) {
    int head = static_cast<int>(luaL_optnumber(L, 1, 0));
    if (head != 0) { lua_pushnil(L); return 1; }
    lua_pushstring(L, "__osc_root_frame");
    lua_rawget(L, LUA_REGISTRYINDEX);
    if (lua_istable(L, -1)) {
        renew_root_lazyvars(L, lua_gettop(L));
    }
    return 1;
}

/// GetNumRootFrames() -> 1
static int l_GetNumRootFrames(lua_State* L) {
    lua_pushnumber(L, 1);
    return 1;
}

/// SetCursor(cursor) — store active cursor in registry
static int l_SetCursor(lua_State* L) {
    lua_pushstring(L, "__osc_active_cursor");
    lua_pushvalue(L, 1);
    lua_rawset(L, LUA_REGISTRYINDEX);
    return 0;
}

/// Run `code` in the UI state, warning (as Moho does) if it errors.
static void run_ui_chunk(lua_State* L, const char* code, const char* what) {
    if (luaL_loadbuffer(L, code, std::strlen(code), what) != 0 || lua_pcall(L, 0, 0, 0) != 0) {
        spdlog::warn("Error running {}: {}", what, lua_tostring(L, -1));
        lua_pop(L, 1);
    }
}

/// Moho's StartUIMainEntry, in this Lua state: the UI state becomes
/// `state`, the input capture and the dragger let go and the root frame is
/// emptied, as Moho's new frames start, then `code` runs uimain.lua's entry.
static void start_ui_main_entry(lua_State* L, osc::UIState state, const char* code,
                                const char* what) {
    osc::set_ui_state(state);
    if (auto* reg = get_ui_registry(L)) reg->clear_input_capture();
    lua_pushstring(L, "__osc_active_dragger");
    lua_pushnil(L);
    lua_rawset(L, LUA_REGISTRYINDEX);
    run_ui_chunk(L, "moho.control_methods.Destroy(GetFrame(0))", "the root frame's reset");
    run_ui_chunk(L, code, what);
}

/// EngineStartFrontEndUI(): Moho's UI_StartFrontEnd (the splash screen
/// leaves through it): uimain.lua's StartFrontEndUI shows the main menu.
static int l_EngineStartFrontEndUI(lua_State* L) {
    if (lua_gettop(L) != 0) {
        return arg_count_error(L,
                               "EngineStartFrontEndUI() - kill current UI and start main menu "
                               "from top",
                               0, lua_gettop(L));
    }
    start_ui_main_entry(L, osc::UIState::FrontEnd, "import('/lua/ui/uimain.lua').StartFrontEndUI()",
                        "'/lua/ui/uimain.lua:StartFrontEndUI'");
    return 0;
}

/// EngineStartSplashScreens(): Moho's UI_StartSplashScreens, as
/// EngineStartFrontEndUI but for the splash state and uimain.lua's
/// StartSplashScreen, which the game starts with (faf-re
/// func_EngineStartSplashScreens). No retail script calls it.
static int l_EngineStartSplashScreens(lua_State* L) {
    if (lua_gettop(L) != 0) {
        return arg_count_error(L,
                               "EngineStartSplashScreens() - kill current UI and start splash "
                               "screens",
                               0, lua_gettop(L));
    }
    start_ui_main_entry(L, osc::UIState::Splash, "import('/lua/ui/uimain.lua').StartSplashScreen()",
                        "'/lua/ui/uimain.lua:StartSplashScreen'");
    return 0;
}

/// AddInputCapture(control): the control takes the input first -- the
/// mouse hit-tests under it, and it has the keys no control has focus for.
static int l_AddInputCapture(lua_State* L) {
    auto* reg = get_ui_registry(L);
    auto* ctrl = check_control(L, 1);
    if (reg && ctrl && !ctrl->destroyed()) reg->push_input_capture(ctrl);
    return 0;
}

/// RemoveInputCapture(control): drop its last entry on the capture stack.
static int l_RemoveInputCapture(lua_State* L) {
    auto* reg = get_ui_registry(L);
    auto* ctrl = check_control(L, 1);
    if (reg && ctrl) reg->remove_input_capture(ctrl);
    return 0;
}

/// AnyInputCapture() -> whether a live control is on the capture stack.
static int l_AnyInputCapture(lua_State* L) {
    auto* reg = get_ui_registry(L);
    lua_pushboolean(L, reg && reg->input_capture() ? 1 : 0);
    return 1;
}

/// GetInputCapture() -> the top capture control, or nil.
static int l_GetInputCapture(lua_State* L) {
    auto* reg = get_ui_registry(L);
    auto* ctrl = reg ? reg->input_capture() : nullptr;
    if (ctrl && ctrl->lua_table_ref() >= 0)
        lua_rawgeti(L, LUA_REGISTRYINDEX, ctrl->lua_table_ref());
    else lua_pushnil(L);
    return 1;
}

static int l_GetCursor(lua_State* L) {
    lua_pushstring(L, "__osc_active_cursor");
    lua_rawget(L, LUA_REGISTRYINDEX);
    if (lua_isnil(L, -1)) {
        // Return a dummy table with Hide/Show if no cursor set
        lua_pop(L, 1);
        lua_newtable(L);
        lua_pushstring(L, "Hide");
        lua_pushcfunction(L, [](lua_State*) -> int { return 0; });
        lua_rawset(L, -3);
        lua_pushstring(L, "Show");
        lua_pushcfunction(L, [](lua_State*) -> int { return 0; });
        lua_rawset(L, -3);
    }
    return 1;
}


/// Read {x, y, z} (array or vector table) at idx into x/z.
bool read_xz(lua_State* L, int idx, f32& x, f32& z) {
    if (!lua_istable(L, idx)) return false;
    lua_rawgeti(L, idx, 1);
    lua_rawgeti(L, idx, 3);
    bool ok = lua_isnumber(L, -2) && lua_isnumber(L, -1);
    if (ok) {
        x = static_cast<f32>(lua_tonumber(L, -2));
        z = static_cast<f32>(lua_tonumber(L, -1));
    }
    lua_pop(L, 2);
    return ok;
}


// ====================================================================
// Registration
// ====================================================================

struct MohoClassDef {
    const char* name;
    const MethodEntry* methods;
    const char*
        base; // Name of base class (array entry [1]), or nullptr
};

// clang-format off
static const MohoClassDef moho_classes[] = {
    // Base classes (no inheritance)
    {"entity_methods",          entity_methods,          nullptr},
    {"manipulator_methods",     manipulator_methods,     nullptr},
    {"weapon_methods",          weapon_methods,          nullptr},
    {"blip_methods",            blip_methods,            nullptr},
    {"aibrain_methods",         aibrain_methods,         nullptr},
    {"platoon_methods",         platoon_methods,         nullptr},
    {"navigator_methods",       navigator_methods,       nullptr},
    {"aipersonality_methods",   aipersonality_methods,   nullptr},
    {"CAiAttackerImpl_methods", empty_methods,           nullptr},
    {"ScriptTask_Methods",      script_task_methods,     nullptr},
    {"sound_methods",           empty_methods,           nullptr},
    {"CDamage",                 empty_methods,           nullptr},
    {"CDecalHandle",            decal_handle_methods,    nullptr},
    {"EconomyEvent",            empty_methods,           nullptr},
    {"EntityCategory",          entity_category_methods, nullptr},
    {"CPrefetchSet",            empty_methods,           nullptr},
    {"MotorFallDown",           motor_falldown_methods,  nullptr},
    {"PathDebugger_methods",    empty_methods,           nullptr},

    // Inherit from entity_methods
    {"unit_methods",            unit_methods,           "entity_methods"},
    // The UI's unit objects (no base: Moho's UserEntity adds no methods)
    {"user_unit_methods",       user_unit_methods,      nullptr},
    {"projectile_methods",      projectile_methods,     "entity_methods"},
    {"prop_methods",            prop_methods,           "entity_methods"},
    {"shield_methods",          shield_methods,         "entity_methods"},
    {"CollisionBeamEntity",     collision_beam_methods, "entity_methods"},

    // IEffect (no base)
    {"IEffect",                 ieffect_methods,         nullptr},

    // Manipulators (inherit from manipulator_methods)
    {"AimManipulator",          aim_manipulator_methods,        "manipulator_methods"},
    {"AnimationManipulator",    animation_manipulator_methods,  "manipulator_methods"},
    {"BuilderArmManipulator",   builder_arm_methods,            "manipulator_methods"},
    {"RotateManipulator",       rotate_manipulator_methods,     "manipulator_methods"},
    {"SlideManipulator",        slide_manipulator_methods,      "manipulator_methods"},
    {"SlaveManipulator",        slave_manipulator_methods,      "manipulator_methods"},
    {"ThrustManipulator",       thrust_manipulator_methods,     "manipulator_methods"},
    {"BoneEntityManipulator",   empty_methods,                  "manipulator_methods"},
    {"StorageManipulator",      empty_methods,                  "manipulator_methods"},
    {"FootPlantManipulator",    empty_methods,                  "manipulator_methods"},
    {"CollisionManipulator",    collision_manipulator_methods,   "manipulator_methods"},

    // UI classes. As in Moho, the controls derive from control_methods
    // ([1] = base, per FAF's engine annotations): globalInit's class
    // conversion (retail ConvertCClassToLuaClass, FAF's flattening
    // ConvertCClassToLuaSimplifiedClass) folds the base in, and both class
    // systems resolve Class(moho.bitmap_methods, Control) through the
    // hierarchy -- Control's Lua overrides win over the C base's.
    {"control_methods",         ui_control_methods, nullptr},
    {"group_methods",           ui_group_methods,  "control_methods"},
    {"frame_methods",           ui_frame_methods,  "control_methods"},
    {"bitmap_methods",          ui_bitmap_methods,  "control_methods"},
    {"border_methods",          ui_border_methods,  "control_methods"},
    {"cursor_methods",          ui_cursor_methods,  nullptr},
    {"discovery_service_methods", ui_discovery_methods, nullptr},
    // The Steam build's (retail FA 3599 on Steam): lobbyComm.lua subclasses
    // it as the module loads. No Steam here: a service that finds nothing.
    {"steam_discovery_service_methods", ui_discovery_methods, nullptr},
    {"dragger_methods",         ui_dragger_methods,  nullptr},
    {"edit_methods",            ui_edit_methods,  "control_methods"},
    {"histogram_methods",       ui_histogram_methods,  "control_methods"},
    {"item_list_methods",       ui_item_list_methods,  "control_methods"},
    {"lobby_methods",           ui_lobby_methods,  nullptr},
    {"mesh_methods",            empty_methods,  "control_methods"},
    {"movie_methods",           ui_movie_methods,  "control_methods"},
    {"ui_map_preview_methods",  ui_map_preview_methods, "control_methods"},
    {"scrollbar_methods",       ui_scrollbar_methods,  "control_methods"},
    {"text_methods",            ui_text_methods,  "control_methods"},
    {"UIWorldView",             ui_worldview_methods,  "control_methods"},
    {"camera_methods",          camera_methods,  nullptr},
    {"userDecal_methods",       empty_methods,  nullptr},
    {"WldUIProvider_methods",   ui_wlduiprovider_methods,  nullptr},
    {"world_mesh_methods",      ui_world_mesh_methods,  nullptr},

    {nullptr, nullptr, nullptr}, // sentinel
};
// clang-format on

void register_moho_bindings(LuaState& state, sim::SimState& sim) {
    lua_State* L = state.raw();

    // Prime the cached vector metatable for lua_pushvec3
    push_vector_metatable(L);
    lua_pop(L, 1);

    // Store sim state pointer in registry
    sim::set_sim(L, &sim);

    // Create the moho global table
    lua_newtable(L);

    // First pass: register all base classes (no inheritance)
    for (const auto* def = moho_classes; def->name != nullptr; def++) {
        if (def->base != nullptr) continue; // skip derived classes in first pass

        lua_pushstring(L, def->name);
        lua_newtable(L);

        for (const auto* m = def->methods; m->name != nullptr; m++) {
            lua_pushstring(L, m->name);
            lua_pushcfunction(L, m->func);
            lua_rawset(L, -3);
        }

        lua_rawset(L, -3); // moho[name] = class_table
    }

    // Second pass: register derived classes (with base reference as [1])
    for (const auto* def = moho_classes; def->name != nullptr; def++) {
        if (def->base == nullptr) continue; // skip base classes

        lua_pushstring(L, def->name);
        lua_newtable(L);

        // Set [1] = moho[base_name] for Flatten to find
        lua_pushstring(L, def->base);
        lua_rawget(L, -4); // get moho[base_name]
        lua_rawseti(L, -2, 1);

        // Add this class's own methods
        for (const auto* m = def->methods; m->name != nullptr; m++) {
            lua_pushstring(L, m->name);
            lua_pushcfunction(L, m->func);
            lua_rawset(L, -3);
        }

        lua_rawset(L, -3); // moho[name] = class_table
    }

    lua_setglobal(L, "moho"); // set the moho global

    spdlog::info("Registered moho bindings");
}

// ====================================================================
// Localization helpers: LOC / LOCF
// ====================================================================

static osc::core::Localization* get_loc(lua_State* L) {
    lua_pushstring(L, "__osc_loc_cache");
    lua_rawget(L, LUA_REGISTRYINDEX);
    auto* loc = static_cast<osc::core::Localization*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    return loc;
}

static int l_LOC(lua_State* L) {
    const char* key = luaL_checkstring(L, 1);
    auto* loc = get_loc(L);
    if (loc) {
        const auto& result = loc->lookup(key);
        lua_pushstring(L, result.c_str());
    } else {
        lua_pushvalue(L, 1); // return key as-is
    }
    return 1;
}

static int l_LOCF(lua_State* L) {
    const char* key = luaL_checkstring(L, 1);
    auto* loc = get_loc(L);
    if (!loc) { lua_pushvalue(L, 1); return 1; }

    int top = lua_gettop(L);
    int nargs = top - 1;
    std::vector<std::string> args;
    args.reserve(static_cast<size_t>(nargs));
    for (int i = 2; i <= top; ++i) {
        const char* s = lua_tostring(L, i);
        args.push_back(s ? s : "");
    }

    auto result = loc->format(key, args);
    lua_pushstring(L, result.c_str());
    return 1;
}

// ====================================================================
// Preferences helpers: GetPreference / SetPreference
// ====================================================================

static osc::core::Preferences* get_prefs(lua_State* L) {
    lua_pushstring(L, "__osc_preferences");
    lua_rawget(L, LUA_REGISTRYINDEX);
    auto* p = static_cast<osc::core::Preferences*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    return p;
}

/// GetPreference(key [, default]) -> a copy of the preference at the dotted
/// key (any Lua value: retail keeps whole profile tables), else `default`.
static int l_GetPreference(lua_State* L) {
    const char* key = luaL_checkstring(L, 1);
    if (auto* prefs = get_prefs(L)) prefs->push(key, L);
    else lua_pushnil(L);
    if (lua_isnil(L, -1) && lua_gettop(L) >= 3) {
        lua_pop(L, 1);
        lua_pushvalue(L, 2);
    }
    return 1;
}

/// DebugFacilitiesEnabled(): the preference debug.enable_debug_facilities,
/// false unless it is set true (Moho's USER_DebugFacilitiesEnabled, faf-re
/// StartupHelpers.cpp 0x008CAE20). Retail's key mapper adds the debug keys
/// with it, and its uimain and lobby read it.
static int l_DebugFacilitiesEnabled(lua_State* L) {
    if (const int n = lua_gettop(L); n != 0)
        return arg_count_error(
            L, "bool DebugFacilitiesEnabled() - returns true if debug facilities are enabled.", 0,
            n);
    const auto* prefs = get_prefs(L);
    lua_pushboolean(L, prefs && prefs->debug_facilities() ? 1 : 0);
    return 1;
}

/// SetPreference(key, value) -- stores a copy; nil removes the key.
static int l_SetPreference(lua_State* L) {
    const char* key = luaL_checkstring(L, 1);
    lua_settop(L, 2);
    if (auto* prefs = get_prefs(L)) prefs->set(key, L, 2);
    return 0;
}

/// SavePreferences() -- write Game.prefs (a no-op when preferences are kept
/// in memory, as in tests).
static int l_SavePreferences(lua_State* L) {
    if (auto* prefs = get_prefs(L)) prefs->save();
    return 0;
}

/// GetOptions(key) -> the current profile's option, or nil (retail's
/// Prefs.GetOption falls back to the option's default).
static int l_GetOptions(lua_State* L) {
    const char* key = lua_type(L, 1) == LUA_TSTRING ? lua_tostring(L, 1) : "";
    if (auto* prefs = get_prefs(L)) prefs->push_option(key, L);
    else lua_pushnil(L);
    return 1;
}

// ====================================================================
// UI-side thread/coroutine system
// ====================================================================

static sim::ThreadManager* get_ui_threads(lua_State* L) {
    lua_pushstring(L, "__osc_ui_thread_manager");
    lua_rawget(L, LUA_REGISTRYINDEX);
    auto* tm = static_cast<sim::ThreadManager*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    return tm;
}

static int l_ui_ForkThread(lua_State* L) {
    auto* tm = get_ui_threads(L);
    if (!tm) { lua_pushnil(L); return 1; }
    return tm->fork_thread(L);
}

static int l_ui_KillThread(lua_State* L) {
    if (auto* tm = get_ui_threads(L)) {
        tm->kill_handle(L, 1);
    }
    return 0;
}

/// WaitSeconds(n): convert seconds to frame count, yield with frame count.
/// ThreadManager::resume_all() interprets yielded numbers as RELATIVE wait counts.
static constexpr f64 UI_FRAMES_PER_SECOND = 60.0;

static int l_ui_WaitSeconds(lua_State* L) {
    f64 seconds = luaL_checknumber(L, 1);
    if (seconds < 0.0) seconds = 0.0;
    u32 frames = static_cast<u32>(std::llround(seconds * UI_FRAMES_PER_SECOND));
    if (frames < 1) frames = 1;
    lua_pushnumber(L, static_cast<lua_Number>(frames));
    return lua_yield(L, 1);
}

/// WaitTicks(n): in UI context, 1 tick = 1 frame.
static int l_ui_WaitTicks(lua_State* L) {
    int ticks = static_cast<int>(luaL_checknumber(L, 1));
    if (ticks < 1) ticks = 1;
    lua_pushnumber(L, static_cast<lua_Number>(ticks));
    return lua_yield(L, 1);
}

// ====================================================================
// Selection↔Lua bridge (M137)
// ====================================================================


static osc::GameStateManager* get_game_state_mgr(lua_State* L) {
    lua_pushstring(L, "__osc_game_state_mgr");
    lua_rawget(L, LUA_REGISTRYINDEX);
    auto* mgr = static_cast<osc::GameStateManager*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    return mgr;
}

/// Push a unit table for the UI Lua state: a handle by id with EntityId and
/// Army fields, whose methods are UserUnit's (moho.user_unit_methods, M191
/// step 3), which read the UI's snapshot of the tick. Cached metatable:
/// __osc_ui_unit_mt.
void push_unit_for_ui(lua_State* L, sim::Entity* entity) {
    push_user_unit(L, entity->entity_id(), entity->army());
}

namespace {

constexpr const char* kUiUnitsKey = "__osc_ui_units";
constexpr const char* kUiUnitsGenerationKey = "__osc_ui_units_generation";
constexpr const char* kUiUnitsTickKey = "__osc_ui_units_tick";

lua_Number registry_number(lua_State* L, const char* key) {
    lua_pushstring(L, key);
    lua_rawget(L, LUA_REGISTRYINDEX);
    const lua_Number value = lua_isnumber(L, -1) ? lua_tonumber(L, -1) : -1;
    lua_pop(L, 1);
    return value;
}

void set_registry_number(lua_State* L, const char* key, lua_Number value) {
    lua_pushstring(L, key);
    lua_pushnumber(L, value);
    lua_rawset(L, LUA_REGISTRYINDEX);
}

/// The session's unit objects by id, as Moho's UserUnit keeps one Lua object: pushed, and its
/// stack index returned. Those of units gone from the sim are dropped once a tick.
int push_ui_units(lua_State* L) {
    const auto generation = static_cast<lua_Number>(sim::SimState::sim_generation());
    lua_pushstring(L, kUiUnitsKey);
    lua_rawget(L, LUA_REGISTRYINDEX);
    if (!lua_istable(L, -1) || registry_number(L, kUiUnitsGenerationKey) != generation) {
        lua_pop(L, 1);
        lua_newtable(L);
        lua_pushstring(L, kUiUnitsKey);
        lua_pushvalue(L, -2);
        lua_rawset(L, LUA_REGISTRYINDEX);
        set_registry_number(L, kUiUnitsGenerationKey, generation);
    }
    const int units = lua_gettop(L);
    const auto* sim = get_sim(L);
    const auto tick = sim ? static_cast<lua_Number>(sim->tick_count()) : -1;
    if (!sim || sim->ticking_elsewhere() || registry_number(L, kUiUnitsTickKey) == tick) {
        return units;
    }
    set_registry_number(L, kUiUnitsTickKey, tick);
    lua_pushnil(L);
    while (lua_next(L, units) != 0) {
        lua_pop(L, 1);
        const sim::EntityId id = sim::to_entity_key(L, -1);
        if (!sim->entity_registry().find(id) && !sim->find_blip(id)) {
            lua_pushvalue(L, -1);
            lua_pushnil(L);
            lua_rawset(L, units);
        }
    }
    return units;
}

} // namespace

void push_user_unit(lua_State* L, sim::EntityId id, i32 army) {
    const int units = push_ui_units(L);
    sim::push_entity_key(L, id);
    lua_rawget(L, units);
    if (lua_istable(L, -1)) {
        lua_remove(L, units);
        return;
    }
    lua_pop(L, 1);
    lua_newtable(L);
    int tbl = lua_gettop(L);
    sim::push_entity_key(L, id);
    lua_pushvalue(L, tbl);
    lua_rawset(L, units);

    // A handle by id, never a raw pointer: UI scripts keep these across
    // beats (avatars, idle lists, selections), and check_entity resolves the
    // id on every call. The sim generation rejects handles from an earlier
    // game, whose ids a new sim reuses.
    lua_pushstring(L, "_c_entity_id");
    sim::push_entity_key(L, id);
    lua_rawset(L, tbl);
    lua_pushstring(L, "_c_sim_gen");
    lua_pushnumber(L, static_cast<lua_Number>(sim::SimState::sim_generation()));
    lua_rawset(L, tbl);

    // EntityId
    lua_pushstring(L, "EntityId");
    sim::push_entity_id(L, id);
    lua_rawset(L, tbl);

    // Army (1-based for Lua)
    lua_pushstring(L, "Army");
    lua_pushnumber(L, static_cast<lua_Number>(army + 1));
    lua_rawset(L, tbl);

    // Set metatable: get or create cached __osc_ui_unit_mt
    lua_pushstring(L, "__osc_ui_unit_mt");
    lua_rawget(L, LUA_REGISTRYINDEX);
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        // Build: { __index = moho.user_unit_methods }
        lua_newtable(L); // mt
        lua_pushstring(L, "__index");
        lua_pushstring(L, "moho");
        lua_rawget(L, LUA_GLOBALSINDEX);
        if (lua_istable(L, -1)) {
            lua_pushstring(L, "user_unit_methods");
            lua_rawget(L, -2);
            lua_remove(L, -2); // remove moho table
        }
        lua_rawset(L, -3); // mt.__index = user_unit_methods (or nil if moho missing)

        // Cache it
        lua_pushstring(L, "__osc_ui_unit_mt");
        lua_pushvalue(L, -2);
        lua_rawset(L, LUA_REGISTRYINDEX);
    }
    lua_setmetatable(L, tbl);
    lua_remove(L, units);
}


void push_units_for_ui(lua_State* L, const std::vector<sim::EntityId>& ids) {
    lua_newtable(L);
    int result = lua_gettop(L);
    auto* sim = get_sim(L);
    if (!sim) return;
    int idx = 1;
    for (sim::EntityId eid : ids) {
        auto* entity = sim->entity_registry().find(eid);
        if (entity && entity->is_unit() && !entity->destroyed()) {
            push_unit_for_ui(L, entity);
            lua_rawseti(L, result, idx++);
        }
    }
}


static int l_AddOnSelectionChangedCallback(lua_State* L) {
    if (!lua_isfunction(L, 1)) return 0;

    // Get or create the callbacks table at __osc_sel_changed_cbs
    lua_pushstring(L, "__osc_sel_changed_cbs");
    lua_rawget(L, LUA_REGISTRYINDEX);
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1); // pop nil/non-table
        lua_newtable(L);
        lua_pushstring(L, "__osc_sel_changed_cbs");
        lua_pushvalue(L, -2); // dup table
        lua_rawset(L, LUA_REGISTRYINDEX);
    }
    // table is on top; append the function
    int idx = luaL_getn(L, -1) + 1; // Lua 5.0: no lua_objlen
    lua_pushvalue(L, 1); // dup function arg
    lua_rawseti(L, -2, idx);
    lua_pop(L, 1); // pop table
    return 0;
}

static int l_ValidateUnitsList(lua_State* L) {
    auto* sim = get_sim(L);
    lua_newtable(L);
    int result = lua_gettop(L);
    int out_idx = 1;

    if (!lua_istable(L, 1) || !sim) return 1;

    int n = luaL_getn(L, 1);
    for (int i = 1; i <= n; i++) {
        lua_rawgeti(L, 1, i);
        auto* e = check_entity(L, lua_gettop(L));
        if ((e && !e->destroyed()) || user_blip_record(L, lua_gettop(L))) {
            lua_rawseti(L, result, out_idx++);
            continue;
        }
        lua_pop(L, 1);
    }
    return 1;
}

// ====================================================================
// SimCallback UI→Sim bridge (M138a)
// ====================================================================

// Helper: get SimCallbackQueue from registry
sim::SimCallbackQueue* get_callback_queue(lua_State* L) {
    lua_pushstring(L, "__osc_sim_callback_queue");
    lua_rawget(L, LUA_REGISTRYINDEX);
    auto* q = static_cast<sim::SimCallbackQueue*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    return q;
}

/// GetFocusArmy() -> the army the player watches, 1-based, or -1 for an
/// observer. Moho counts its arguments (faf-re cfunc_GetFocusArmyUserL), as
/// it does the session's other queries below.
static int l_GetFocusArmy(lua_State* L) {
    if (lua_gettop(L) != 0) return arg_count_error(L, "GetFocusArmy()", 0, lua_gettop(L));
    lua_pushstring(L, "__osc_focus_army");
    lua_rawget(L, LUA_REGISTRYINDEX);
    if (lua_isnumber(L, -1)) {
        const int stored = static_cast<int>(lua_tonumber(L, -1));
        lua_pushnumber(L, stored >= 0 ? stored + 1 : -1);
        lua_remove(L, -2);
        return 1;
    }
    lua_pop(L, 1);
    lua_pushnumber(L, 1); // default army 1
    return 1;
}

/// The focus army's live units matching `pred`, in entity-id order.
/// Empty when there is no sim or the player is observing.
template <typename Pred>
static std::vector<sim::Entity*> focus_army_units(lua_State* L, Pred pred) {
    std::vector<sim::Entity*> out;
    auto* sim = get_sim(L);
    if (!sim) return out;
    int focus = 0;
    lua_pushstring(L, "__osc_focus_army");
    lua_rawget(L, LUA_REGISTRYINDEX);
    if (lua_isnumber(L, -1)) focus = static_cast<int>(lua_tonumber(L, -1));
    lua_pop(L, 1);
    if (focus < 0) return out;
    sim->entity_registry().for_each_army_unit(focus, [&](sim::Unit& u) {
        if (!u.destroyed() && pred(u)) {
            out.push_back(&u);
        }
    });
    std::sort(out.begin(), out.end(), [](const sim::Entity* a, const sim::Entity* b) {
        return a->entity_id() < b->entity_id();
    });
    return out;
}

/// Push units as an array of UI unit objects; `nil_if_empty` pushes nil for
/// none (the idle lists: avatars.lua takes a table as "show the idle tab").
static void push_ui_unit_array(lua_State* L, const std::vector<sim::Entity*>& units,
                               bool nil_if_empty) {
    if (units.empty() && nil_if_empty) { lua_pushnil(L); return; }
    lua_newtable(L);
    int idx = 1;
    for (auto* e : units) {
        push_unit_for_ui(L, e);
        lua_rawseti(L, -2, idx++);
    }
}

void notify_focus_army_damage(lua_State* uiL, sim::SimState& sim) {
    // Per sim, told apart by generation: a new SimState can reuse the old
    // one's address, and its entity ids restart.
    static u32 last_generation = 0;
    static std::vector<std::pair<u64, f32>> last_health;
    static std::vector<std::pair<u64, f32>> health;
    if (last_generation != sim::SimState::sim_generation()) {
        last_generation = sim::SimState::sim_generation();
        last_health.clear();
    }
    lua_pushstring(uiL, "__osc_focus_army");
    lua_rawget(uiL, LUA_REGISTRYINDEX);
    const int focus = lua_isnumber(uiL, -1) ? static_cast<int>(lua_tonumber(uiL, -1)) : -1;
    lua_pop(uiL, 1);

    std::vector<sim::Entity*> damaged;
    health.clear();
    if (focus >= 0) {
        size_t old = 0;
        sim.entity_registry().for_each_army_unit(focus, [&](sim::Unit& u) {
            if (u.destroyed()) {
                return;
            }
            const u64 seq = u.registry_seq();
            health.emplace_back(seq, u.health());
            while (old < last_health.size() && last_health[old].first < seq) {
                ++old;
            }
            if (old < last_health.size() && last_health[old].first == seq &&
                u.health() < last_health[old].second) {
                damaged.push_back(&u);
            }
        });
    }
    last_health.swap(health);
    std::sort(damaged.begin(), damaged.end(), [](const sim::Entity* a, const sim::Entity* b) {
        return a->entity_id() < b->entity_id();
    });
    for (auto* e : damaged) {
        push_unit_for_ui(uiL, e);
        core::call_ui_callback(uiL, core::kGameMainModule, "OnFocusArmyUnitDamaged", 1);
    }
}

std::function<bool(const sim::Unit&)> user_idle_test(lua_State* L) {
    auto* sim = get_sim(L);
    std::map<sim::EntityId, sim::SimState::QueueWithPending> pending;
    if (sim && !sim->playback()) {
        pending = sim->queues_with_pending();
    }
    return [pending = std::move(pending)](const sim::Unit& u) {
        const auto it = pending.find(u.entity_id());
        return it == pending.end() ? unit_is_idle(u)
                                   : it->second.orders.empty() && unit_is_idle_but_orders(u);
    };
}

template <typename Pred>
static std::vector<sim::Entity*> idle_focus_army_units(lua_State* L, Pred pred) {
    const auto idle = user_idle_test(L);
    return focus_army_units(L, [&](const sim::Unit& u) { return pred(u) && idle(u); });
}

/// GetArmyAvatars() -> the focus army's commander units (the avatars the
/// game UI shows and zooms to at game start), or nil when it has none (an
/// observer has none): retail's gamemain and avatars.lua test for nil, as for
/// GetIdleEngineers.
static int l_GetArmyAvatars(lua_State* L) {
    push_ui_unit_array(L,
                       focus_army_units(L,
                                        [](const sim::Unit& u) {
                                            static const sim::CategoryName kCommand{"COMMAND"};
                                            return u.has_category(kCommand);
                                        }),
                       true);
    return 1;
}

/// GetIdleEngineers() -> the focus army's idle engineers, as Moho's UserUnit
/// counts them, or nil if there are none.
static int l_GetIdleEngineers(lua_State* L) {
    push_ui_unit_array(
        L,
        idle_focus_army_units(L,
                              [](const sim::Unit& u) {
                                  static const sim::CategoryName kEngineer{"ENGINEER"};
                                  static const sim::CategoryName kCommand{"COMMAND"};
                                  static const sim::CategoryName kScout{"SCOUT"};
                                  static const sim::CategoryName kUntargetable{"UNTARGETABLE"};
                                  return u.has_category(kEngineer) && !u.has_category(kCommand) &&
                                         !u.has_category(kScout) && !u.has_category(kUntargetable);
                              }),
        true);
    return 1;
}

/// GetIdleFactories() -> the focus army's idle factories, as Moho's UserUnit
/// counts them, or nil.
static int l_GetIdleFactories(lua_State* L) {
    push_ui_unit_array(
        L,
        idle_focus_army_units(L,
                              [](const sim::Unit& u) {
                                  static const sim::CategoryName kFactory{"FACTORY"};
                                  static const sim::CategoryName kStructure{"STRUCTURE"};
                                  return u.has_category(kFactory) && u.has_category(kStructure);
                              }),
        true);
    return 1;
}

/// Live units in the Lua array at stack index `idx` (UI unit objects).
static std::vector<sim::Unit*> ui_unit_list(lua_State* L, int idx) {
    std::vector<sim::Unit*> units;
    if (!lua_istable(L, idx)) return units;
    const int n = luaL_getn(L, idx);
    for (int i = 1; i <= n; ++i) {
        lua_rawgeti(L, idx, i);
        auto* e = check_entity(L, lua_gettop(L));
        if (e && e->is_unit() && !e->destroyed()) units.push_back(static_cast<sim::Unit*>(e));
        lua_pop(L, 1);
    }
    return units;
}

/// True when `units` is non-empty and every unit satisfies `pred`.
template <typename Pred>
static bool all_units(const std::vector<sim::Unit*>& units, Pred pred) {
    if (units.empty()) return false;
    for (auto* u : units)
        if (!pred(*u)) return false;
    return true;
}

// The orders panel's per-selection state queries (UserUnit lists).

/// GetFireState(units) -> the shared fire state (0 return fire, 1 hold
/// fire, 2 hold ground), -1 when the units differ.
static int l_GetFireState(lua_State* L) {
    const auto units = ui_unit_list(L, 1);
    int state = units.empty() ? 0 : units.front()->fire_state();
    for (auto* u : units)
        if (u->fire_state() != state) { state = -1; break; }
    lua_pushnumber(L, state);
    return 1;
}

/// GetScriptBit(units, bit) -> whether every unit has the toggle bit set.
static int l_GetScriptBit(lua_State* L) {
    const auto bit = static_cast<i32>(luaL_checknumber(L, 2));
    lua_pushboolean(L, all_units(ui_unit_list(L, 1), [&](const sim::Unit& u) {
        return u.get_script_bit(bit);
    }));
    return 1;
}

static int l_GetIsPaused(lua_State* L) {
    lua_pushboolean(L, all_units(ui_unit_list(L, 1),
                                 [](const sim::Unit& u) { return u.is_paused(); }));
    return 1;
}

static int l_GetIsAutoMode(lua_State* L) {
    lua_pushboolean(L, all_units(ui_unit_list(L, 1),
                                 [](const sim::Unit& u) { return u.auto_mode(); }));
    return 1;
}

/// GetIsSubmerged(units) -> -1 all submerged, 1 all surfaced, 0 mixed/none.
static int l_GetIsSubmerged(lua_State* L) {
    const auto units = ui_unit_list(L, 1);
    const auto sub = [](const sim::Unit& u) { return u.layer() == "Sub"; };
    int state = 0;
    if (all_units(units, sub)) state = -1;
    else if (all_units(units, [&](const sim::Unit& u) { return !sub(u); })) state = 1;
    lua_pushnumber(L, state);
    return 1;
}

/// GetIsAutoSurfaceMode(units) -> whether every unit surfaces by itself.
static int l_GetIsAutoSurfaceMode(lua_State* L) {
    lua_pushboolean(
        L, all_units(ui_unit_list(L, 1), [](const sim::Unit& u) { return u.auto_surface_mode(); }));
    return 1;
}

// The orders panel's unit settings. Each is a request the sim applies
// in a beat, like an order: in multiplayer every peer applies it in the
// same beat. A toggle is resolved here, from the state the UI shows, to the
// value it sets, so every unit in a mixed selection ends up alike.

/// Queue `setting` = `value` (plus the script bit, if any) for the units in
/// the array at index 1.
static void queue_unit_setting(lua_State* L, const char* setting, sim::SimCallbackArg value,
                               std::optional<f64> bit = std::nullopt) {
    auto* queue = get_callback_queue(L);
    if (!queue) return;
    sim::SimCallbackEntry entry;
    entry.func_name = sim::kUnitSettingCallback;
    entry.args["Setting"] = std::string(setting);
    entry.args["Value"] = std::move(value);
    if (bit) entry.args["Bit"] = *bit;
    for (auto* u : ui_unit_list(L, 1)) entry.unit_ids.push_back(u->entity_id());
    if (!entry.unit_ids.empty()) queue->push(std::move(entry));
}

/// SetPaused(units, paused)
static int l_SetPaused(lua_State* L) {
    queue_unit_setting(L, "Paused", lua_toboolean(L, 2) != 0);
    return 0;
}

/// SetAutoMode(units, on) -- a factory's or silo's automatic building.
static int l_SetAutoMode(lua_State* L) {
    queue_unit_setting(L, "AutoMode", lua_toboolean(L, 2) != 0);
    return 0;
}

/// SetAutoSurfaceMode(units, on)
static int l_SetAutoSurfaceMode(lua_State* L) {
    queue_unit_setting(L, "AutoSurfaceMode", lua_toboolean(L, 2) != 0);
    return 0;
}

/// SetFireState(units, state): the orders panel passes 'ReturnFire',
/// 'HoldFire' or 'HoldGround'; 0, 1 or 2 is taken too.
static int l_SetFireState(lua_State* L) {
    f64 state = -1;
    if (lua_type(L, 2) == LUA_TNUMBER) {
        state = lua_tonumber(L, 2);
    } else if (lua_type(L, 2) == LUA_TSTRING) {
        const std::string name = lua_tostring(L, 2);
        if (name == "ReturnFire") state = 0;
        else if (name == "HoldFire") state = 1;
        else if (name == "HoldGround") state = 2;
    }
    if (state != 0 && state != 1 && state != 2) {
        return luaL_error(L, "SetFireState: unknown fire state");
    }
    queue_unit_setting(L, "FireState", state);
    return 0;
}

/// ToggleFireState(units, current) -> the next state after `current`
/// (GetFireState's -1 for a mixed selection starts over at return fire).
static int l_ToggleFireState(lua_State* L) {
    const int current = static_cast<int>(luaL_checknumber(L, 2));
    queue_unit_setting(L, "FireState", static_cast<f64>(current < 0 ? 0 : (current + 1) % 3));
    return 0;
}

/// ToggleScriptBit(units, bit, current): every unit's bit becomes `not
/// current`, where current is the state the button shows.
static int l_ToggleScriptBit(lua_State* L) {
    const auto bit = static_cast<i32>(luaL_checknumber(L, 2));
    if (bit < 0 || bit > 8) return luaL_error(L, "ToggleScriptBit: bit %d out of range", bit);
    queue_unit_setting(L, "ScriptBit", lua_toboolean(L, 3) == 0, static_cast<f64>(bit));
    return 0;
}

/// GetAssistingUnitsList(units) -> the units guarding/assisting any of them.
static int l_GetAssistingUnitsList(lua_State* L) {
    const auto targets = ui_unit_list(L, 1);
    std::unordered_set<sim::EntityId> ids;
    for (auto* u : targets) ids.insert(u->entity_id());
    push_ui_unit_array(L,
                       focus_army_units(L,
                                        [&](const sim::Unit& u) {
                                            return u.guarded_unit_id() &&
                                                   ids.count(u.guarded_unit_id()) > 0;
                                        }),
                       false);
    return 1;
}

// The session's extra select list: units the UI highlights besides the
// selection (construction.lua marks a hovered factory's queue owner). Kept
// as entity ids in the UI registry; nothing draws them yet.
static constexpr const char* kExtraSelectKey = "__osc_extra_select";

static void push_extra_select_table(lua_State* L) {
    lua_pushstring(L, kExtraSelectKey);
    lua_rawget(L, LUA_REGISTRYINDEX);
    if (lua_istable(L, -1)) return;
    lua_pop(L, 1);
    lua_newtable(L);
    lua_pushstring(L, kExtraSelectKey);
    lua_pushvalue(L, -2);
    lua_rawset(L, LUA_REGISTRYINDEX);
}

static int extra_select_set(lua_State* L, bool add) {
    auto* e = check_entity(L, 1);
    if (!e) return 0;
    push_extra_select_table(L);
    sim::push_entity_key(L, e->entity_id());
    if (add) lua_pushboolean(L, 1);
    else lua_pushnil(L);
    lua_rawset(L, -3);
    lua_pop(L, 1);
    return 0;
}

static int l_AddToSessionExtraSelectList(lua_State* L) { return extra_select_set(L, true); }
static int l_RemoveFromSessionExtraSelectList(lua_State* L) { return extra_select_set(L, false); }
static int l_ClearSessionExtraSelectList(lua_State* L) {
    lua_pushstring(L, kExtraSelectKey);
    lua_newtable(L);
    lua_rawset(L, LUA_REGISTRYINDEX);
    return 0;
}

/// SessionGetLocalCommandSource() -> this client's command source (1-based).
/// Command sources are the players' clients; single player has one, and a
/// replay's viewer none (0).
static int l_SessionGetLocalCommandSource(lua_State* L) {
    if (lua_gettop(L) != 0)
        return arg_count_error(L,
                               "Return the local command source.  Returns 0 if the local client "
                               "can't issue commands.",
                               0, lua_gettop(L));
    const auto* sim = get_sim(L);
    if (sim && sim->playback() && !sim->resuming()) {
        lua_pushnumber(L, 0);
        return 1;
    }
    const auto& mp = mp_net_state();
    lua_pushnumber(L, mp.active() ? static_cast<lua_Number>(mp.local_source + 1) : 1);
    return 1;
}

/// SessionGetCommandSourceNames() -> player name per command source: the
/// human armies' nicknames in army order (AIs have no command source).
static int l_SessionGetCommandSourceNames(lua_State* L) {
    // (Moho's usage has the two spaces; faf-re SessionStartup.cpp)
    if (lua_gettop(L) != 0)
        return arg_count_error(L, "Return a table of  command sources.", 0, lua_gettop(L));
    // A network game's: its clients', by source (M218d)
    if (push_network_source_names(L)) return 1;
    lua_newtable(L);
    auto* sim = get_sim(L);
    if (!sim) return 1;
    int idx = 1;
    for (size_t i = 0; i < sim->army_count(); ++i) {
        auto* brain = sim->army_at(i);
        if (!brain || !brain->is_human()) continue;
        lua_pushstring(L, brain->nickname().c_str());
        lua_rawseti(L, -2, idx++);
    }
    return 1;
}

/// AddConsoleOutputReciever(fn) -> handle (Moho's spelling): `fn` hears
/// each console line.
static int l_AddConsoleOutputReciever(lua_State* L) {
    if (lua_gettop(L) != 1) {
        return arg_count_error(L, "handler AddConsoleOutputReciever(func(text))", 1, lua_gettop(L));
    }
    if (!lua_isfunction(L, 1)) {
        spdlog::warn("AddConsoleOutputReciever received an object that was not a function!");
        return 0;
    }
    lua_pushnumber(L, core::add_console_receiver(L, 1));
    return 1;
}

static int l_RemoveConsoleOutputReciever(lua_State* L) {
    if (lua_gettop(L) != 1) {
        return arg_count_error(L, "RemoveConsoleOutputReciever(handler)", 1, lua_gettop(L));
    }
    if (lua_isnumber(L, 1)) {
        core::remove_console_receiver(L, static_cast<int>(lua_tonumber(L, 1)));
    }
    return 0;
}

/// print(...) in the user state: a console line (Moho's cfunc_printUser).
static int l_print_user(lua_State* L) {
    core::concat_print_args(L, '\t',
                            [L](const std::string& line) { core::console_print(L, line); });
    return 0;
}

namespace {

/// Moho's CWldSession::IsObservingAllowed: a replay's watcher may, else
/// the game's AllowObservers option (as Lua takes it true).
bool observing_allowed(const sim::SimState& sim) {
    if (sim.playback()) return true;
    for (const auto& [key, value] : sim.recorded_replay().setup.options.values) {
        if (key != "AllowObservers") continue;
        return value.type != sim::GameOptionValue::Type::Boolean || value.bool_value;
    }
    return false;
}

/// Moho's CWldSession::ValidateFocusArmyRequest: a player may watch an army
/// that takes their commands; anyone, with cheats on or the game over; a
/// replay's watcher, any; and, where observing is allowed, a player with no
/// army left in the game, any. On FAF's data, a player with no army taking
/// their commands at all, in the game or out.
bool focus_request_allowed(sim::SimState& sim, int army) {
    if (!sim.command_sources_known()) return true; // nothing numbers the players
    const auto& mp = mp_net_state();
    if (sim.playback() || sim.cheats_option() || sim.game_ended()) return true;
    const u32 local = mp.active() ? mp.local_source : 0;
    if (army >= 0 && sim.army_has_command_source(army, local)) return true;
    if (!observing_allowed(sim)) return false;
    // FAF's patched exe refuses while an army out of the game takes them
    // too (FA-Binary-Patches hooks/ObserverFix.cpp: the out-of-game test's
    // `je` made a `jmp`); FAF's victory scripts take a defeated player's
    // command sources away once their allies are out as well.
    for (size_t i = 0; i < sim.army_count(); ++i) {
        const auto* brain = sim.army_at(i);
        if (brain && (sim.faf_exe() || !brain->is_defeated()) &&
            sim.army_has_command_source(static_cast<i32>(i), local))
            return false;
    }
    return true;
}

/// Moho's CWldSession::RequestFocusArmy(index): 0-based, -1 an observer;
/// the next sim beat applies it, if allowed.
void request_focus_army(lua_State* L, int army) {
    auto* sim = get_sim(L);
    const int last = sim ? static_cast<int>(sim->army_count()) - 1 : -1;
    if (army < -1 || army > last) {
        spdlog::info("CWldSession::RequestFocusArmy(): invalid army index {}.  Must be between -1 "
                     "and {} inclusive",
                     army, last);
        return;
    }
    if (sim && !focus_request_allowed(*sim, army)) return;
    lua_pushstring(L, kFocusArmyRequestKey);
    lua_pushnumber(L, army);
    lua_rawset(L, LUA_REGISTRYINDEX);
}

} // namespace

/// SessionIsObservingAllowed() -> whether the session lets a player with no
/// army left in the game watch as an observer (Moho's
/// cfunc_SessionIsObservingAllowedL 0x008980C0: the active session's
/// IsObservingAllowed, observing_allowed here). Retail's DoGameResult turns
/// a finished player into an observer only when it is. As Moho's, it takes
/// no argument, and raises with no world session.
static int l_SessionIsObservingAllowed(lua_State* L) {
    if (lua_gettop(L) != 0)
        return arg_count_error(L, "Return true iff observing is allowed in the active session.", 0,
                               lua_gettop(L));
    if (!session_active(L)) return luaL_error(L, "no active session.");
    lua_pushboolean(L, observing_allowed(*get_sim(L)) ? 1 : 0);
    return 1;
}

/// SessionIsBeingRecorded() -> whether the session is being recorded
/// (Moho's cfunc_SessionIsBeingRecordedL 0x00897EE0: the session's
/// IsBeingRecorded): the sim's recording, but false in a game loaded from a
/// save, whose session Moho starts unrecorded. The engine records that one
/// on, as a later save carries its whole history. As Moho's, it takes no
/// argument, and raises with no world session.
static int l_SessionIsBeingRecorded(lua_State* L) {
    if (lua_gettop(L) != 0)
        return arg_count_error(L, "Return true iff the active session is a being recorded.", 0,
                               lua_gettop(L));
    if (!session_active(L)) return luaL_error(L, "no active session.");
    const auto* sim = get_sim(L);
    lua_pushboolean(L, sim->recording() && !sim->loaded_from_save() ? 1 : 0);
    return 1;
}

/// Whether the session can start again from its launch (Moho's: it has
/// launch info, as every launched game has). A network game can't: one peer
/// can't start a lockstep game again alone.
static bool session_restartable(lua_State* L) {
    return session_active(L) && !session_is_multiplayer();
}

/// RestartSession(): the game in play starts again from its launch, as
/// Moho's cfunc_RestartSessionL (0x0083F420) requests the CreateSession
/// frame action while a session is active and has launch info. The window
/// takes the request between frames (take_restart_request). As Moho's, it
/// raises its argument-count error given any argument, and does nothing
/// with no session.
static int l_RestartSession(lua_State* L) {
    if (lua_gettop(L) != 0)
        return arg_count_error(L, "RestartSession() - Restart the current mission/skirmish/etc", 0,
                               lua_gettop(L));
    if (!session_restartable(L)) {
        if (session_active(L)) spdlog::warn("RestartSession: a network game can't be restarted");
        return 0;
    }
    lua_pushstring(L, core::kRestartRequestKey);
    lua_pushboolean(L, 1);
    lua_rawset(L, LUA_REGISTRYINDEX);
    return 0;
}

/// SessionCanRestart() -> whether RestartSession would start the session
/// again (Moho's cfunc_SessionCanRestartL 0x008981B0: it has launch info).
/// Moho's argument-count error given any argument, and "no active session."
/// with none.
static int l_SessionCanRestart(lua_State* L) {
    if (lua_gettop(L) != 0)
        return arg_count_error(L, "Return true iff the active session can be restarted.", 0,
                               lua_gettop(L));
    if (!session_active(L)) return luaL_error(L, "no active session.");
    lua_pushboolean(L, session_restartable(L) ? 1 : 0);
    return 1;
}

/// SetFocusArmy(army) -- 1-based, -1 = observer. While FA's game interface
/// runs it is a request the next sim beat applies (SyncQueue), as Moho's
/// session does, so the sim and the UI's OnSync see the change together --
/// if the player may watch that army (request_focus_army); before it (a
/// game loading) there is nothing to wait for, so it applies at once. With
/// no session at all, Moho's error (faf-re cfunc_SetFocusArmyUserL).
static int l_SetFocusArmy(lua_State* L) {
    if (lua_gettop(L) != 1)
        return arg_count_error(L, "SetFocusArmy(armyIndex or -1)", 1, lua_gettop(L));
    if (!session_active(L)) return luaL_error(L, kNoSessionStarted);
    int army = static_cast<int>(luaL_checknumber(L, 1));
    lua_pushstring(L, core::kWorldUiActiveKey);
    lua_rawget(L, LUA_REGISTRYINDEX);
    const bool in_session = lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);
    if (in_session) {
        const auto* sim = get_sim(L);
        const int armies = sim ? static_cast<int>(sim->army_count()) : 0;
        if (army != -1 && (army < 1 || army > armies))
            return luaL_error(L, "Invalid army index of %d; must be between 1 and %d inclusive.",
                              army, armies);
        request_focus_army(L, army > 0 ? army - 1 : army);
        return 0;
    }
    lua_pushstring(L, "__osc_focus_army");
    lua_pushnumber(L, army > 0 ? army - 1 : army);
    lua_rawset(L, LUA_REGISTRYINDEX);
    return 0;
}

// ====================================================================
// Command data + issuance globals (M138b)
// ====================================================================

/// GetUnitCommandData(units) → availableOrders, availableToggles, buildableCategories
/// A unit blueprint's Economy.BuildableCategory strings ("BUILTBYCOMMANDER
/// UEF", ...), read from the blueprint store.
static std::vector<std::string> buildable_category_strings(lua_State* L,
                                                           const std::string& blueprint_id) {
    std::vector<std::string> out;
    auto* store = LuaState::get_blueprint_store(L);
    const auto* entry = store ? store->find(blueprint_id) : nullptr;
    if (!entry) {
        return out;
    }
    store->push_lua_table(*entry, L);
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        return out;
    }
    lua_pushstring(L, "Economy");
    lua_rawget(L, -2);
    if (lua_istable(L, -1)) {
        lua_pushstring(L, "BuildableCategory");
        lua_rawget(L, -2);
        if (lua_istable(L, -1)) {
            const int n = luaL_getn(L, -1);
            for (int i = 1; i <= n; ++i) {
                lua_rawgeti(L, -1, i);
                if (lua_type(L, -1) == LUA_TSTRING) out.emplace_back(lua_tostring(L, -1));
                lua_pop(L, 1);
            }
        }
        lua_pop(L, 1); // BuildableCategory
    }
    lua_pop(L, 2); // Economy + blueprint
    return out;
}

/// A unit's buildable categories, and what it may not build
struct UnitBuildable {
    std::vector<std::string> lists;
    sim::CategoryExpr restriction;
    bool operator==(const UnitBuildable&) const = default;
};

static sim::CategoryExpr union_of_blueprints(const std::set<std::string>& ids) {
    sim::CategoryExpr all;
    for (const auto& id : ids) {
        auto one = sim::CategoryExpr::name(id);
        all = all.empty() ? std::move(one)
                          : sim::CategoryExpr::combine(sim::CategoryExpr::Op::Union, std::move(all),
                                                       std::move(one));
    }
    return all;
}

/// Moho's GetUnitCommandData: the blueprint's buildable categories, within
/// its army's allowed set, less the unit's own restriction
static sim::CategoryExpr
unit_build_restriction(sim::SimState& sim, const sim::Unit& unit,
                       std::map<i32, sim::CategoryExpr>& army_restrictions) {
    auto it = army_restrictions.find(unit.army());
    if (it == army_restrictions.end()) {
        const auto* brain = sim.get_army(unit.army());
        it = army_restrictions
                 .emplace(unit.army(), brain ? union_of_blueprints(brain->restricted_blueprints())
                                             : sim::CategoryExpr{})
                 .first;
    }
    if (it->second.empty()) {
        return unit.build_restriction();
    }
    if (unit.build_restriction().empty()) {
        return it->second;
    }
    return sim::CategoryExpr::combine(sim::CategoryExpr::Op::Union, unit.build_restriction(),
                                      it->second);
}

/// Push the category of what a selection can build: per unit the union of
/// its BuildableCategory entries (each "A B" meaning A and B), less its build
/// restriction; across the selection the intersection -- the options every
/// selected unit has. A selection that builds nothing gets a category no unit
/// is in.
static void push_buildable_category(lua_State* L, const std::vector<UnitBuildable>& per_unit) {
    using sim::CategoryExpr;
    CategoryExpr result;
    for (auto unit = per_unit.begin(); unit != per_unit.end(); ++unit) {
        if (unit->lists.empty()) { // it builds nothing, so nothing is common to all
            result = {};
            break;
        }
        // One like another takes nothing more away
        if (std::find(per_unit.begin(), unit, *unit) != unit) continue;
        CategoryExpr builds = parse_entity_category(L, unit->lists.front());
        for (size_t i = 1; i < unit->lists.size(); ++i)
            builds = CategoryExpr::combine(CategoryExpr::Op::Union, std::move(builds),
                                           parse_entity_category(L, unit->lists[i]));
        if (!unit->restriction.empty())
            builds = CategoryExpr::combine(CategoryExpr::Op::Difference, std::move(builds),
                                           unit->restriction);
        result = unit == per_unit.begin()
                     ? std::move(builds)
                     : CategoryExpr::combine(CategoryExpr::Op::Intersection, std::move(result),
                                             std::move(builds));
    }
    sim::push_category_userdata(L,
                                result.empty() ? CategoryExpr::name("OSC_BUILDS_NOTHING") : result);
    evict_cached_category_matcher(L, lua_topointer(L, -1));
}

static int l_GetUnitCommandData(lua_State* L) {
    auto* sim = get_sim(L);

    // Push the three return tables up front so their stack indices are stable.
    lua_newtable(L); // index: top-2  (orders)
    lua_newtable(L); // index: top-1  (toggles)
    lua_newtable(L); // index: top    (buildable, replaced below)

    if (!sim || !lua_istable(L, 1)) return 3;

    u32 orders = 0;
    u32 toggles = 0;
    std::vector<UnitBuildable> buildable;
    std::map<i32, sim::CategoryExpr> army_restrictions;

    int n = luaL_getn(L, 1);
    for (int i = 1; i <= n; i++) {
        lua_rawgeti(L, 1, i);
        auto* entity = check_entity(L, lua_gettop(L));
        if (!entity || !entity->is_unit() || entity->destroyed()) {
            lua_pop(L, 1); // unit table
            continue;
        }
        auto* unit = static_cast<sim::Unit*>(entity);
        const sim::UnitCommand* upgrade = nullptr;
        for (const sim::UnitCommand& c : unit->command_queue()) {
            if (c.type == sim::CommandType::Upgrade) {
                upgrade = &c;
            }
        }
        sim::CategoryExpr restriction = unit_build_restriction(*sim, *unit, army_restrictions);
        if (upgrade) {
            sim::CategoryExpr target = sim::CategoryExpr::name(upgrade->blueprint_id);
            restriction =
                restriction.empty()
                    ? std::move(target)
                    : sim::CategoryExpr::combine(sim::CategoryExpr::Op::Union,
                                                 std::move(restriction), std::move(target));
        }
        buildable.push_back(
            {buildable_category_strings(L, upgrade ? upgrade->blueprint_id : unit->blueprint_id()),
             std::move(restriction)});

        for (size_t cap = 0; cap < sim::kCommandCapCount; ++cap) {
            if (unit->has_command_cap(static_cast<sim::CommandCap>(cap))) {
                orders |= u32{1} << cap;
            }
        }
        toggles |= unit->toggle_cap_bits();
        lua_pop(L, 1); // unit table
    }

    // The 3 return tables are at stack positions (top-2), (top-1), (top).
    // lua_gettop(L) == orders_idx + 2.
    int orders_tbl   = lua_gettop(L) - 2;
    int toggles_tbl  = lua_gettop(L) - 1;

    // Moho's cfunc_GetUnitCommandDataL: the caps of any unit selected, in their bits' order, the
    // orders stopping short of RULEUCC_Script
    int oidx = 1;
    for (size_t cap = 0; cap < static_cast<size_t>(sim::CommandCap::Script); ++cap) {
        if ((orders & (u32{1} << cap)) != 0) {
            const std::string_view name = sim::kCommandCapNames[cap];
            lua_pushlstring(L, name.data(), name.size());
            lua_rawseti(L, orders_tbl, oidx++);
        }
    }
    int tidx = 1;
    for (size_t cap = 0; cap < sim::kToggleCapCount; ++cap) {
        if ((toggles & (u32{1} << cap)) != 0) {
            const std::string_view name = sim::kToggleCapNames[cap];
            lua_pushlstring(L, name.data(), name.size());
            lua_rawseti(L, toggles_tbl, tidx++);
        }
    }

    if (!buildable.empty()) {
        const int buildable_tbl = lua_gettop(L);
        push_buildable_category(L, buildable);
        lua_replace(L, buildable_tbl);
    }
    return 3;
}

/// GetUnitCommandDataOfUnit(unit) — single-unit variant for command mode
static int l_GetUnitCommandDataOfUnit(lua_State* L) {
    // Wrap the single unit into a 1-element array table and delegate
    // to the existing GetUnitCommandData implementation
    lua_newtable(L);
    lua_pushnumber(L, 1);
    lua_pushvalue(L, 1); // copy the unit table
    lua_rawset(L, -3);   // {[1] = unit}

    // Replace arg 1 with the wrapped table
    lua_replace(L, 1);
    return l_GetUnitCommandData(L);
}


// The UI's orders. Each is the local player's order, routed as human input
// like the input handler's clicks: a command on the sim's input that it
// applies in its next beat, and that a networked match broadcasts.

/// Route `cmd` for `ids` as the local player's order.
void issue_player_order(lua_State* L, const std::vector<sim::EntityId>& ids,
                        const sim::UnitCommand& cmd, bool clear) {
    auto* sim = get_sim(L);
    if (!sim || ids.empty()) return;
    sim->set_human_input_active(true);
    sim->route_player_command(ids, cmd, clear);
    sim->set_human_input_active(false);
}

static std::vector<sim::EntityId> ui_unit_ids(lua_State* L, int idx) {
    std::vector<sim::EntityId> ids;
    for (auto* u : ui_unit_list(L, idx)) ids.push_back(u->entity_id());
    return ids;
}


/// "UNITCOMMAND_Stop" or "Stop" -> "Stop".
std::string ui_command_name(const char* name) {
    static constexpr std::string_view kPrefix = "UNITCOMMAND_";
    std::string_view n(name);
    if (n.substr(0, kPrefix.size()) == kPrefix) n.remove_prefix(kPrefix.size());
    return std::string(n);
}

/// An order with no target: Stop, Dive, a silo build, Pause, or a Script
/// order (M206w: the construction panel's enhancements, as EnhanceTask).
/// `data` is the order's table.
bool issue_targetless_order(lua_State* L, const std::vector<sim::EntityId>& ids,
                            const std::string& name, int data, bool clear, bool tell,
                            const std::string& blueprint) {
    sim::UnitCommand cmd;
    if (name == "Stop") {
        cmd.type = sim::CommandType::Stop;
    } else if (name == "Dive") {
        cmd.type = sim::CommandType::Dive;
    } else if (name == "BuildSiloNuke" || name == "BuildSiloTactical") {
        // The orders panel's silo build: one missile more (its silo takes
        // it, not its queue, so `clear` does nothing).
        cmd.type = name == "BuildSiloNuke" ? sim::CommandType::SiloBuildNuke
                                           : sim::CommandType::SiloBuildTactical;
    } else if (name == "DestroySelf") {
        cmd.type = sim::CommandType::DestroySelf;
    } else if (name == "Pause") {
        cmd.type = sim::CommandType::Pause;
    } else if (name == "Script" && data != 0 && lua_istable(L, data)) {
        auto bytes = sim::lua_to_bytes(L, data);
        if (!bytes) {
            spdlog::warn("IssueCommand: a Script order's table can't be carried");
            return false;
        }
        cmd.type = sim::CommandType::Script;
        cmd.script_args = std::move(*bytes);
    } else {
        spdlog::warn("IssueCommand: unsupported order '{}'", name);
        return false;
    }
    issue_player_order(L, ids, cmd, clear);
    if (tell) {
        report_script_order(L, name, ids, clear, data, blueprint);
    }
    return true;
}

/// IssueUnitCommand(units, command [, data [, clear]]), as Moho's
/// cfunc_IssueUnitCommandL
static int l_IssueUnitCommand(lua_State* L) {
    const int argc = lua_gettop(L);
    if (argc < 1 || argc > 4) {
        return arg_range_error(L, "IssueUnitCommand(unitList,command,[string],[clear])", 1, 4,
                               argc);
    }
    if (!get_sim(L)) {
        spdlog::warn("Attempt to call IssueCommand before world sessions exists.");
        return 0;
    }
    if (!lua_istable(L, 1)) {
        return luaL_error(L, "Unit list expected as first argument");
    }
    std::vector<sim::EntityId> ids;
    lua_pushnil(L);
    while (lua_next(L, 1) != 0) {
        const sim::Entity* e = check_entity(L, lua_gettop(L));
        if (!e) {
            return luaL_error(L, "Expected a game object. (Did you call with '.' instead of ':'?)");
        }
        if (e->is_unit() && !e->destroyed()) {
            ids.push_back(e->entity_id());
        }
        lua_pop(L, 1);
    }
    if (!lua_tostring(L, 2)) {
        return arg_type_error(L, 2, "string");
    }
    const std::string name = ui_command_name(lua_tostring(L, 2));
    issue_targetless_order(L, ids, name, 3, argc < 4 || arg_boolean(L, 4));
    return 0;
}

/// IssueUnitCommandToUnit(unit, command)
static int l_IssueUnitCommandToUnit(lua_State* L) {
    const std::string name = ui_command_name(luaL_checkstring(L, 2));
    auto* e = check_entity(L, 1);
    if (!e || !e->is_unit() || e->destroyed()) return 0;
    issue_targetless_order(L, {e->entity_id()}, name, 3, true);
    return 0;
}


/// IssueBuildMobile(units, position, blueprint)
static int l_IssueBuildMobile(lua_State* L) {
    if (!lua_istable(L, 2)) return 0;
    sim::UnitCommand cmd;
    cmd.type = sim::CommandType::BuildMobile;
    lua_rawgeti(L, 2, 1);
    lua_rawgeti(L, 2, 2);
    lua_rawgeti(L, 2, 3);
    cmd.target_pos = {static_cast<f32>(lua_tonumber(L, -3)), static_cast<f32>(lua_tonumber(L, -2)),
                      static_cast<f32>(lua_tonumber(L, -1))};
    lua_pop(L, 3);
    cmd.blueprint_id = luaL_checkstring(L, 3);
    issue_player_order(L, ui_unit_ids(L, 1), cmd, false);
    return 0;
}

// Forward declarations (defined later in file, needed by functions below)
static sim::Entity* extract_ui_entity(lua_State* L, int idx);

// ====================================================================
// Construction panel globals
// ====================================================================


/// GetAttachedUnitsList(units) — for each unit, collect its cargo/attached units.
static int l_GetAttachedUnitsList(lua_State* L) {
    auto* sim = get_sim(L);
    lua_newtable(L);
    int result = lua_gettop(L);
    int out_idx = 1;

    if (!sim || !lua_istable(L, 1)) return 1;

    auto& reg = sim->entity_registry();
    int n = luaL_getn(L, 1);
    for (int i = 1; i <= n; i++) {
        lua_rawgeti(L, 1, i);
        auto* entity = extract_ui_entity(L, lua_gettop(L));
        lua_pop(L, 1);

        if (!entity || !entity->is_unit() || entity->destroyed()) continue;
        auto* unit = static_cast<sim::Unit*>(entity);

        for (sim::EntityId cargo_id : unit->cargo_ids()) {
            auto* cargo = reg.find(cargo_id);
            if (cargo && !cargo->destroyed() && cargo->is_unit()) {
                push_unit_for_ui(L, cargo);
                lua_rawseti(L, result, out_idx++);
            }
        }
    }
    return 1;
}

/// ClearCommands(units) — clear command queues for all units in the table.
static int l_ClearCommands(lua_State* L) {
    sim::UnitCommand stop;
    stop.type = sim::CommandType::Stop;
    issue_player_order(L, ui_unit_ids(L, 1), stop, true);
    return 0;
}

// ====================================================================
// Build mode / command mode globals (M139)
// ====================================================================

/// ClearBuildTemplates() — called when exiting build mode; clears build ghost.
static int l_ClearBuildTemplates(lua_State* L) {
    auto* sim = get_sim(L);
    if (sim) sim->clear_build_ghost();
    return 0;
}

/// AddCommandFeedbackBlip(meshInfo, duration): an order's mark. The UI state
/// beside a renderer has user_bindings.cpp's, which draws it; this one stands
/// in where there is none (a headless run).
static int l_AddCommandFeedbackBlip(lua_State* /*L*/) {
    return 0;
}

/// GetUnitById(id): Moho's cfunc_GetUnitByIdUserL, a unit the session holds.
static int l_GetUnitById(lua_State* L) {
    if (lua_gettop(L) != 1) {
        return arg_count_error(L, "GetUnitById(id)", 1, lua_gettop(L));
    }
    auto* sim = get_sim(L);
    if (!sim) {
        lua_pushnil(L);
        return 1;
    }
    const char* text = lua_tostring(L, 1);
    if (!text) {
        return arg_type_error(L, 1, "string");
    }
    const auto id = static_cast<i32>(
        std::clamp<long long>(std::strtoll(text, nullptr, 10), INT32_MIN, INT32_MAX));
    const sim::EntityRegistry& registry = sim->entity_registry();
    const sim::EntityId unit_id = registry.live_id(static_cast<u32>(id));
    sim::Entity* entity = registry.find(unit_id);
    const int focus = focus_army(L);
    if (!entity) {
        const sim::WorldSnapshot* world = unit_id ? ui_world(L) : nullptr;
        const sim::EntityRecord* blip = world ? world->find_blip(unit_id) : nullptr;
        if (blip && session_holds(*world, *blip, focus)) {
            push_user_unit(L, unit_id, blip->army);
            return 1;
        }
    }
    if (!entity || !entity->is_unit() || entity->destroyed() ||
        (focus >= 0 && entity->army() != focus)) {
        lua_pushnil(L);
        return 1;
    }
    push_unit_for_ui(L, entity);
    return 1;
}


/// IN_AddKeyMapTable(keymap): each key's action (a console command) into
/// the key map, over any the key had.
static int l_IN_AddKeyMapTable(lua_State* L) {
    if (!lua_istable(L, 1)) return 0;
    lua_pushstring(L, "__osc_keymap_registry");
    lua_rawget(L, LUA_REGISTRYINDEX);
    auto* reg = static_cast<osc::ui::KeyMapRegistry*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    if (reg) reg->add(L, 1);
    return 0;
}

/// IN_RemoveKeyMapTable(keymap): the table's keys are unbound.
static int l_IN_RemoveKeyMapTable(lua_State* L) {
    if (!lua_istable(L, 1)) return 0;
    lua_pushstring(L, "__osc_keymap_registry");
    lua_rawget(L, LUA_REGISTRYINDEX);
    auto* reg = static_cast<osc::ui::KeyMapRegistry*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    if (reg) reg->remove(L, 1);
    return 0;
}

static int l_IN_ClearKeyMap(lua_State* L) {
    lua_pushstring(L, "__osc_keymap_registry");
    lua_rawget(L, LUA_REGISTRYINDEX);
    auto* reg = static_cast<osc::ui::KeyMapRegistry*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    if (reg) {
        reg->clear();
    }
    return 0;
}

/// EntityCategoryGetUnitList(category) — ui_L version (M140a)
/// Returns an array of blueprint IDs whose categories match the given category expression.
static int l_ui_EntityCategoryGetUnitList(lua_State* L) {
    auto* store = lua::LuaState::get_blueprint_store(L);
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

/// Helper: extract Entity* from a ui_L unit table (has _c_object lightuserdata).
/// Returns nullptr if table is missing or entity is invalid.
static sim::Entity* extract_ui_entity(lua_State* L, int idx) {
    if (idx < 0) idx = lua_gettop(L) + idx + 1;
    return check_entity(L, idx);
}

/// ui_L category filter helper. If keep_matches is true, keeps units matching
/// the category (FilterDown). If false, keeps non-matching (FilterOut).
/// Match a UI list item (a unit object or a blueprint id string) against
/// `category`. Returns nullopt for anything else or a dead unit.
static std::optional<bool> ui_item_matches(lua_State* L, int idx,
                                           const osc::lua::CategoryMatcher& category,
                                           const sim::BlueprintCategoryIndex* bp_index) {
    if (lua_type(L, idx) == LUA_TSTRING) {
        if (!bp_index) return std::nullopt;
        const char* s = lua_tostring(L, idx);
        const auto* entry = s ? bp_index->find(std::string_view(s, lua_strlen(L, idx))) : nullptr;
        if (!entry) return std::nullopt;
        return category.matches(entry->bits, true);
    }
    if (!lua_istable(L, idx)) return std::nullopt;
    auto* entity = extract_ui_entity(L, idx);
    if (!entity) {
        const sim::EntityRecord* blip = user_blip_record(L, idx);
        const auto* entry = blip && bp_index ? bp_index->find(blip->blueprint_id.str()) : nullptr;
        if (!entry) {
            return std::nullopt;
        }
        return category.matches(entry->bits, true);
    }
    if (!entity->is_unit() || entity->destroyed()) {
        return std::nullopt;
    }
    return category.matches(static_cast<const sim::Unit*>(entity)->category_bits());
}

static int ui_category_filter(lua_State* L, bool keep_matches) {
    lua_newtable(L);
    int result = lua_gettop(L);
    int out_idx = 1;

    if (!osc::lua::is_category_arg(L, 1) || !lua_istable(L, 2)) return 1;

    const auto* bp_index =
        sim::get_blueprint_category_index(L, lua::LuaState::get_blueprint_store(L));
    const osc::lua::CategoryMatcher category(L, 1);
    for (int i = 1; ; i++) {
        lua_rawgeti(L, 2, i);
        if (lua_isnil(L, -1)) { lua_pop(L, 1); break; }

        const int item = lua_gettop(L);
        const auto matches = ui_item_matches(L, item, category, bp_index);
        if (matches && *matches == keep_matches) {
            lua_pushvalue(L, item);
            lua_rawseti(L, result, out_idx++);
        }
        lua_pop(L, 1); // item
    }
    return 1;
}

/// EntityCategoryContains(category, unit) — check if a single unit matches (ui_L).
/// It and the two filters take two arguments and a session, as Moho's user
/// versions do (faf-re cfunc_EntityCategoryContainsUserL and the filters').
static int l_ui_EntityCategoryContains(lua_State* L) {
    if (lua_gettop(L) != 2)
        return arg_count_error(L, "See if a unit category contains this unit", 2, lua_gettop(L));
    if (!session_active(L)) return luaL_error(L, "EntityCategoryContains: no session loaded");
    bool matches = false;
    if (osc::lua::is_category_arg(L, 1)) {
        const auto* bp_index =
            sim::get_blueprint_category_index(L, lua::LuaState::get_blueprint_store(L));
        const osc::lua::CategoryMatcher category(L, 1);
        matches = ui_item_matches(L, 2, category, bp_index).value_or(false);
    }
    lua_pushboolean(L, matches ? 1 : 0);
    return 1;
}

/// EntityCategoryFilterDown(category, unitList) — keep matching units (ui_L)
static int l_ui_EntityCategoryFilterDown(lua_State* L) {
    if (lua_gettop(L) != 2)
        return arg_count_error(L, "Filter a list of units to only those found in the category", 2,
                               lua_gettop(L));
    if (!session_active(L)) return luaL_error(L, "EntityCategoryFilterDown: no session loaded");
    return ui_category_filter(L, true);
}

/// EntityCategoryFilterOut(category, unitList) — keep non-matching units (ui_L)
static int l_ui_EntityCategoryFilterOut(lua_State* L) {
    if (lua_gettop(L) != 2)
        return arg_count_error(L, "Filter a list of units to exclude those found in the category",
                               2, lua_gettop(L));
    if (!session_active(L)) return luaL_error(L, "EntityCategoryFilterOut: no session loaded");
    return ui_category_filter(L, false);
}

/// GetBlueprintIconPath(bpId) — resolve a blueprint's icon DDS path (M140b)
static int l_GetBlueprintIconPath(lua_State* L) {
    const char* bp_id = luaL_checkstring(L, 1);
    auto* store = lua::LuaState::get_blueprint_store(L);
    if (store) {
        const auto* entry = store->find(bp_id);
        if (entry) {
            store->push_lua_table(*entry, L);
            if (lua_istable(L, -1)) {
                lua_pushstring(L, "Display");
                lua_rawget(L, -2);
                if (lua_istable(L, -1)) {
                    lua_pushstring(L, "IconPath");
                    lua_rawget(L, -2);
                    if (lua_type(L, -1) == LUA_TSTRING) {
                        std::string path(lua_tostring(L, -1));
                        lua_pop(L, 3); // IconPath, Display, bp table
                        lua_pushstring(L, path.c_str());
                        return 1;
                    }
                    lua_pop(L, 1); // nil IconPath
                }
                lua_pop(L, 1); // Display or nil
            }
            lua_pop(L, 1); // bp table
        }
    }
    // Default path convention
    std::string path = std::string("/textures/ui/common/icons/units/") + bp_id + "_icon.dds";
    lua_pushstring(L, path.c_str());
    return 1;
}

// ====================================================================
// Factory queue display bindings (M140c)
// ====================================================================

static lua::FactoryQueueDisplay* get_factory_queue(lua_State* L) {
    lua_pushstring(L, "__osc_factory_queue");
    lua_rawget(L, LUA_REGISTRYINDEX);
    auto* fq = static_cast<lua::FactoryQueueDisplay*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    return fq;
}

static int l_SetCurrentFactoryForQueueDisplay(lua_State* L) {
    auto* fq = get_factory_queue(L);
    if (fq) {
        fq->set_current(L, check_unit(L, 1));
    } else {
        lua_pushnil(L);
    }
    return 1;
}

static int l_PeekCurrentFactoryForQueueDisplay(lua_State* L) {
    auto* fq = get_factory_queue(L);
    auto* unit = check_unit(L, 1);
    if (fq && unit) {
        fq->peek(L, unit);
    } else {
        lua_newtable(L);
    }
    return 1;
}

static int l_ClearCurrentFactoryForQueueDisplay(lua_State* L) {
    auto* fq = get_factory_queue(L);
    if (fq) fq->clear();
    return 0;
}

static f64 pending_decrease(const sim::SimState& sim, const sim::SimCallbackQueue& queue,
                            u32 command) {
    f64 fewer = 0;
    const auto add = [&](const sim::SimCallbackEntry& cb) {
        if (cb.func_name != sim::kDecreaseCommandCountCallback) {
            return;
        }
        const auto number = [&](const char* key) {
            const auto it = cb.args.find(key);
            const auto* v = it != cb.args.end() ? std::get_if<f64>(&it->second) : nullptr;
            return v ? *v : 0.0;
        };
        if (number("Command") == static_cast<f64>(command)) {
            fewer += number("Count");
        }
    };
    for (const auto& cb : queue.waiting()) {
        add(cb);
    }
    if (!sim.ticking_elsewhere()) {
        for (const auto& scheduled : sim.command_scheduler().pending()) {
            if (scheduled.callback) {
                add(*scheduled.callback);
            }
        }
    }
    return fewer;
}

static void push_decrease_command_count(sim::SimCallbackQueue& queue, u32 command, f64 count) {
    sim::SimCallbackEntry entry;
    entry.func_name = sim::kDecreaseCommandCountCallback;
    entry.args["Command"] = static_cast<f64>(command);
    entry.args["Count"] = count;
    queue.push(std::move(entry));
}

/// DecreaseBuildCountInQueue(index, count): the queue display's
/// right-click (fewer of one of the factory's queued units). Both take two
/// arguments and a session (faf-re cfunc_DecreaseBuildCountInQueueL), and
/// both give the Decrease usage, as Moho's binary does.
static int l_DecreaseBuildCountInQueue(lua_State* L) {
    if (lua_gettop(L) != 2) {
        return arg_count_error(L, "DecreaseBuildCountInQueue(queueIndex, count)", 2, lua_gettop(L));
    }
    if (!session_active(L)) {
        return luaL_error(L, "No active session!");
    }
    for (const int arg : {1, 2}) {
        if (lua_type(L, arg) != LUA_TNUMBER) {
            return arg_type_error(L, arg, "integer");
        }
    }
    const lua_Number index = lua_tonumber(L, 1);
    const lua_Number count = lua_tonumber(L, 2);
    const auto* fq = get_factory_queue(L);
    auto* queue = get_callback_queue(L);
    const auto* sim = get_sim(L);
    if (!fq || !queue || !sim || !(index >= 1 && index < 2147483648.0) ||
        !(count >= 1 && count < 2147483648.0)) {
        return 0;
    }
    const auto item = static_cast<size_t>(index) - 1;
    if (item >= fq->shown().size()) {
        return 0;
    }
    const auto& orders = fq->shown()[item].orders;
    f64 left = std::floor(count);
    for (auto it = orders.rbegin(); it != orders.rend() && left > 0; ++it) {
        const f64 take = std::min(left, it->count - pending_decrease(*sim, *queue, it->command_id));
        if (take > 0) {
            push_decrease_command_count(*queue, it->command_id, take);
            left -= take;
        }
    }
    return 0;
}

/// IncreaseBuildCountInQueue(index, count): its left-click (more of one), as
/// Moho's ISSUE_IncreaseCommandCount: `count` orders put in before the group's last.
static int l_IncreaseBuildCountInQueue(lua_State* L) {
    if (lua_gettop(L) != 2) {
        return arg_count_error(L, "DecreaseBuildCountInQueue(queueIndex, count)", 2, lua_gettop(L));
    }
    if (!session_active(L)) {
        return luaL_error(L, "No active session!");
    }
    const lua_Number index_arg = luaL_checknumber(L, 1);
    const lua_Number count_arg = luaL_checknumber(L, 2);
    auto* fq = get_factory_queue(L);
    auto* sim = get_sim(L);
    if (!fq || !sim || !(index_arg >= 1 && index_arg < 2147483648.0) ||
        !(count_arg >= 1 && count_arg < 2147483648.0)) {
        return 0;
    }
    const sim::Entity* e = sim->entity_registry().find(fq->current_factory_id());
    if (!e || e->destroyed() || !e->is_unit()) {
        return 0;
    }
    const auto& factory = static_cast<const sim::Unit&>(*e);
    const auto last = factory.group_factory_build(static_cast<int>(index_arg));
    if (!last) {
        return 0;
    }
    sim::UnitCommand cmd;
    cmd.type = sim::CommandType::BuildFactory;
    cmd.blueprint_id = factory.command_queue()[*last].blueprint_id;
    cmd.insert_before = factory.command_queue()[*last].command_id;
    std::vector<sim::EntityId> ids;
    sim->entity_registry().for_each_unit([&](const sim::Entity& u) {
        const auto& queue = static_cast<const sim::Unit&>(u).command_queue();
        if (!u.destroyed() &&
            std::any_of(queue.begin(), queue.end(), [&](const sim::UnitCommand& c) {
                return c.command_id == cmd.insert_before;
            })) {
            ids.push_back(u.entity_id());
        }
    });
    for (int i = 0; i < static_cast<int>(count_arg); ++i) {
        issue_player_order(L, ids, cmd, false);
        report_script_order(L, "BuildFactory", ids, false, 0, cmd.blueprint_id);
    }
    return 0;
}

/// DeleteCommand(id): order `id` one fewer, as Moho's sends
/// DecreaseCommandCount(id, 1) to the sim (faf-re cfunc_DeleteCommandL):
/// through the command stream, so every peer and a replay apply it in the
/// same beat. "No active session!" without a session. (Moho sends nothing
/// for an id its UI never saw issued; here the sim finds no such order.)
static int l_DeleteCommand(lua_State* L) {
    if (lua_gettop(L) != 1) return arg_count_error(L, "DeleteCommand(id)", 1, lua_gettop(L));
    if (lua_type(L, 1) != LUA_TNUMBER) return luaL_typerror(L, 1, "integer");
    // (a NaN, or a number out of a command id's range, names no order: 0)
    const lua_Number id_arg = lua_tonumber(L, 1);
    const auto id = id_arg >= 0 && id_arg < 4294967296.0 ? static_cast<u32>(id_arg) : 0u;
    if (!session_active(L)) return luaL_error(L, "No active session!");
    if (auto* queue = get_callback_queue(L)) {
        push_decrease_command_count(*queue, id, 1.0);
    }
    return 0;
}

/// GetOrderBitmapNames(bitmapId) → 8 return values
static int l_GetOrderBitmapNames(lua_State* L) {
    const char* id = luaL_checkstring(L, 1);
    auto paths = lua::get_order_bitmap_paths(id);
    lua_pushstring(L, paths.up.c_str());
    lua_pushstring(L, paths.up_sel.c_str());
    lua_pushstring(L, paths.over.c_str());
    lua_pushstring(L, paths.over_sel.c_str());
    lua_pushstring(L, paths.dis.c_str());
    lua_pushstring(L, paths.dis_sel.c_str());
    lua_pushstring(L, paths.sound_click);
    lua_pushstring(L, paths.sound_rollover);
    return 8;
}


/// EnhancementCommon.GetEnhancements(entityId) → table of installed enhancements (M142c)
/// Returns: {Back="AdvancedEngineering", RCH="CoolingUpgrade", ...} (slot → enhName)
static int l_GetEnhancements(lua_State* L) {
    auto* sim = get_sim(L);
    luaL_checknumber(L, 1);
    lua_newtable(L);

    if (!sim) return 1;
    auto* entity = sim->entity_registry().find(sim::to_entity_id(L, 1, sim->entity_registry()));
    if (!entity || !entity->is_unit()) return 1;
    auto* unit = static_cast<osc::sim::Unit*>(entity);

    for (const auto& [slot, name] : unit->enhancements()) {
        lua_pushstring(L, slot.c_str());
        lua_pushstring(L, name.c_str());
        lua_rawset(L, -3);
    }
    return 1;
}

/// StartCursorText(x, y, text, color, time, flash) — floating text near cursor
/// Used for brief notifications like "Invalid target" or build placement feedback.
static int l_StartCursorText(lua_State* L) {
    f32 x = static_cast<f32>(luaL_optnumber(L, 1, 0));
    f32 y = static_cast<f32>(luaL_optnumber(L, 2, 0));
    const char* text = luaL_optstring(L, 3, "");
    // Color is a table {r, g, b, a} or string
    f32 r = 1, g = 1, b = 1, a = 1;
    if (lua_istable(L, 4)) {
        lua_rawgeti(L, 4, 1); r = static_cast<f32>(lua_tonumber(L, -1)); lua_pop(L, 1);
        lua_rawgeti(L, 4, 2); g = static_cast<f32>(lua_tonumber(L, -1)); lua_pop(L, 1);
        lua_rawgeti(L, 4, 3); b = static_cast<f32>(lua_tonumber(L, -1)); lua_pop(L, 1);
        lua_rawgeti(L, 4, 4); a = static_cast<f32>(lua_tonumber(L, -1)); lua_pop(L, 1);
    }
    f32 duration = static_cast<f32>(luaL_optnumber(L, 5, 2.0));
    // bool flash = lua_toboolean(L, 6) != 0;  // not used yet

    // Store cursor text in registry for overlay renderer to display
    lua_pushstring(L, "__osc_cursor_text");
    lua_newtable(L);
    lua_pushstring(L, "text"); lua_pushstring(L, text); lua_rawset(L, -3);
    lua_pushstring(L, "x"); lua_pushnumber(L, x); lua_rawset(L, -3);
    lua_pushstring(L, "y"); lua_pushnumber(L, y); lua_rawset(L, -3);
    lua_pushstring(L, "r"); lua_pushnumber(L, r); lua_rawset(L, -3);
    lua_pushstring(L, "g"); lua_pushnumber(L, g); lua_rawset(L, -3);
    lua_pushstring(L, "b"); lua_pushnumber(L, b); lua_rawset(L, -3);
    lua_pushstring(L, "a"); lua_pushnumber(L, a); lua_rawset(L, -3);
    lua_pushstring(L, "duration"); lua_pushnumber(L, duration); lua_rawset(L, -3);
    lua_pushstring(L, "time"); lua_pushnumber(L, 0); lua_rawset(L, -3);
    lua_rawset(L, LUA_REGISTRYINDEX);

    spdlog::debug("StartCursorText: '{}' at ({:.0f},{:.0f}) for {:.1f}s", text, x, y, duration);
    return 0;
}

static osc::lua::BeatFunctionRegistry* get_beat_registry(lua_State* L) {
    lua_pushstring(L, "__osc_beat_registry");
    lua_rawget(L, LUA_REGISTRYINDEX);
    auto* reg = static_cast<osc::lua::BeatFunctionRegistry*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    return reg;
}

/// AddBeatFunction(func, name) — register a per-frame callback
static int l_AddBeatFunction(lua_State* L) {
    auto* reg = get_beat_registry(L);
    if (!reg || !lua_isfunction(L, 1)) return 0;
    std::string name;
    if (lua_type(L, 2) == LUA_TSTRING) {
        name = lua_tostring(L, 2);
    }
    reg->add(L, 1, name);
    return 0;
}

/// RemoveBeatFunction(func_or_name) — unregister a per-frame callback
static int l_RemoveBeatFunction(lua_State* L) {
    auto* reg = get_beat_registry(L);
    if (!reg) return 0;
    if (lua_isfunction(L, 1)) {
        reg->remove(L, 1);
    } else if (lua_type(L, 1) == LUA_TSTRING) {
        reg->remove_by_name(lua_tostring(L, 1), L);
    }
    return 0;
}

// Engine state query bindings (M144c)

/// GetCurrentUIState() -> Moho's UI state's name: "none" until the first of
/// uimain.lua's entry points starts, then "splash", "frontend", "game" or
/// "lobby" (osc::ui_state). Not the game-state manager's, which the boot
/// publishes only after its UI entry points have run.
static int l_GetCurrentUIState(lua_State* L) {
    if (lua_gettop(L) != 0)
        return arg_count_error(L,
                               "state GetCurrentUIState() - returns 'splash', 'frontend' or "
                               "'game' depending on the current state of the ui",
                               0, lua_gettop(L));
    lua_pushstring(L, osc::ui_state_to_string(osc::ui_state()));
    return 1;
}

/// WorldIsLoading() → boolean
static int l_WorldIsLoading(lua_State* L) {
    auto* mgr = get_game_state_mgr(L);
    lua_pushboolean(L, mgr && mgr->current() == osc::GameState::LOADING ? 1 : 0);
    return 1;
}

bool session_active(lua_State* L) {
    auto* mgr = get_game_state_mgr(L);
    const auto state = mgr ? mgr->current() : osc::GameState::INIT;
    const bool in_session = state == osc::GameState::LOADING || state == osc::GameState::GAME ||
                            state == osc::GameState::SCORE;
    // ...and its sim made: SetupUI runs as a game is launched, before the
    // sim (and the scenario its UI reads, SessionGetScenarioInfo) exists,
    // and as the front end comes back, after the sim is gone. Either way
    // FAF's world border looked for a map that wasn't there (OE-145).
    return in_session && get_sim(L) != nullptr;
}

/// SessionIsActive() -> boolean: a game session exists -- loading, playing or
/// at its score screen -- and hasn't been ended (Moho: an active world
/// session). The front end has none. (Retail's UI gates Quick Save, the
/// camera zoom and more on it; a fallback had answered false in game too.)
static int l_ui_SessionIsActive(lua_State* L) {
    if (lua_gettop(L) != 0)
        return arg_count_error(L, "Return true iff there is a session currently running", 0,
                               lua_gettop(L));
    const auto* mgr = get_game_state_mgr(L);
    lua_pushboolean(L, session_active(L) && mgr && !mgr->sim_stopped() ? 1 : 0);
    return 1;
}

/// WorldIsPlaying() -> boolean: the world is running (Moho: its frame action
/// is Playing), not loading or gone.
static int l_WorldIsPlaying(lua_State* L) {
    auto* mgr = get_game_state_mgr(L);
    lua_pushboolean(L, mgr && mgr->current() == osc::GameState::GAME ? 1 : 0);
    return 1;
}

/// Moho's (mGameTick + mTimeSinceLastTick) * 0.1, the user side's three time functions'.
static f64 user_game_time(lua_State* L) {
    const auto* sim = get_sim(L);
    if (!sim) {
        return 0.0;
    }
    const auto* mgr = get_game_state_mgr(L);
    const u32 tick = sim->tick_count();
    return (tick + (mgr ? mgr->tick_part(tick) : 0.0)) * sim::SimState::SECONDS_PER_TICK;
}

/// GameTime() -> seconds of game time. With no session, Moho's error (faf-re
/// cfunc_GameTimeL), as the time queries below.
static int l_GameTime(lua_State* L) {
    if (lua_gettop(L) != 0)
        return arg_count_error(L,
                               "Get the current game time in seconds. The game time is the "
                               "simulation time, that stops when the game is paused.",
                               0, lua_gettop(L));
    if (!session_active(L)) return luaL_error(L, kNoActiveSession);
    lua_pushnumber(L, user_game_time(L));
    return 1;
}

/// SessionIsPaused() -> boolean
static int l_SessionIsPaused(lua_State* L) {
    bool paused = false;
    if (!session_is_paused(L, paused)) {
        auto* mgr = get_game_state_mgr(L);
        paused = mgr && mgr->paused();
    }
    lua_pushboolean(L, paused ? 1 : 0);
    return 1;
}

/// MapBorderClear() / MapBorderAdd(mesh): the decorative meshes around the
/// map's edge (the skin's "imager" mesh; retail's UpdateWorldBorderState).
/// Kept in order for the renderer, which draws each (map_border.hpp).
static int l_MapBorderClear(lua_State* L) {
    lua_pushstring(L, "__osc_map_border_meshes");
    lua_newtable(L);
    lua_rawset(L, LUA_REGISTRYINDEX);
    return 0;
}

static int l_MapBorderAdd(lua_State* L) {
    if (lua_type(L, 1) != LUA_TSTRING) return 0;
    lua_pushstring(L, "__osc_map_border_meshes");
    lua_rawget(L, LUA_REGISTRYINDEX);
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        l_MapBorderClear(L);
        lua_pushstring(L, "__osc_map_border_meshes");
        lua_rawget(L, LUA_REGISTRYINDEX);
    }
    lua_pushvalue(L, 1);
    lua_rawseti(L, -2, luaL_getn(L, -2) + 1);
    lua_pop(L, 1);
    return 0;
}

/// LaunchSinglePlayerSession(sessionConfig) — launch a game from lobby config.
/// Reads ScenarioFile from GameOptions or the legacy top-level field, stores
/// config in FrontEndData, signals main loop.
static int l_LaunchSinglePlayerSession(lua_State* L) {
    if (!lua_istable(L, 1)) {
        spdlog::warn("LaunchSinglePlayerSession: expected table arg");
        return 0;
    }

    // Read scenario file path. FA lobby configs carry this under GameOptions;
    // older tests and helpers may still pass a top-level ScenarioFile.
    std::string scenario;
    lua_pushstring(L, "GameOptions");
    lua_rawget(L, 1);
    if (lua_istable(L, -1)) {
        lua_pushstring(L, "ScenarioFile");
        lua_rawget(L, -2);
        if (lua_type(L, -1) == LUA_TSTRING) {
            scenario = lua_tostring(L, -1);
        }
        lua_pop(L, 1);
    }
    lua_pop(L, 1);

    lua_pushstring(L, "ScenarioFile");
    lua_rawget(L, 1);
    if (scenario.empty() && lua_type(L, -1) == LUA_TSTRING) {
        scenario = lua_tostring(L, -1);
    }
    lua_pop(L, 1);

    // SinglePlayerLaunch.lua's session (the campaign's, the tutorial's):
    // its scenarioInfo is MapUtil.LoadScenario's, which names its file
    if (scenario.empty()) {
        lua_pushstring(L, "scenarioInfo");
        lua_rawget(L, 1);
        if (lua_istable(L, -1)) {
            lua_pushstring(L, "file");
            lua_rawget(L, -2);
            if (lua_type(L, -1) == LUA_TSTRING) scenario = lua_tostring(L, -1);
            lua_pop(L, 1);
        }
        lua_pop(L, 1);
    }

    if (scenario.empty()) {
        spdlog::warn("LaunchSinglePlayerSession: no ScenarioFile in config");
        return 0;
    }

    // Normalize for reload/session code that still expects the legacy field.
    lua_pushstring(L, "ScenarioFile");
    lua_pushstring(L, scenario.c_str());
    lua_rawset(L, 1);

    // Store session config in FrontEndData for loader
    auto* fed = get_front_end_data(L);
    if (fed) {
        fed->set(L, "sessionConfig", 1);
        // Moho's WLD_SetupSessionInfo takes the preference, not the options
        const auto* prefs = get_prefs(L);
        lua_pushboolean(L, prefs && prefs->debug_facilities() ? 1 : 0);
        fed->set(L, kLaunchCheatsKey, lua_gettop(L));
        lua_pop(L, 1);
    }

    // Store scenario path in registry for main loop
    lua_pushstring(L, "__osc_launch_scenario");
    lua_pushstring(L, scenario.c_str());
    lua_rawset(L, LUA_REGISTRYINDEX);

    // Signal main loop to transition FRONT_END -> LOADING -> GAME
    lua_pushstring(L, "__osc_launch_requested");
    lua_pushboolean(L, 1);
    lua_rawset(L, LUA_REGISTRYINDEX);
    // A lobby game, not a replay a LaunchReplaySession asked for before it.
    lua_pushstring(L, "__osc_launch_replay");
    lua_pushnil(L);
    lua_rawset(L, LUA_REGISTRYINDEX);

    spdlog::info("LaunchSinglePlayerSession: scenario={}", scenario);
    return 0;
}

void mark_lobby_launch(lua_State* L) {
    if (auto* fed = get_front_end_data(L)) {
        lua_pushnil(L);
        fed->set(L, kLaunchCheatsKey, lua_gettop(L));
        lua_pop(L, 1);
    }
}

/// StartFrontEndUI() — transition to FRONT_END, call main.lua:CreateUI()
static int l_StartFrontEndUI(lua_State* L) {
    osc::set_ui_state(osc::UIState::FrontEnd);
    auto* mgr = get_game_state_mgr(L);
    if (mgr) mgr->transition_to(osc::GameState::FRONT_END, L);

    // Call CreateUI() from main.lua
    lua_pushstring(L, "CreateUI");
    lua_rawget(L, LUA_GLOBALSINDEX);
    if (lua_isfunction(L, -1)) {
        if (lua_pcall(L, 0, 0, 0) != 0) {
            spdlog::warn("CreateUI error: {}", lua_tostring(L, -1));
            lua_pop(L, 1);
        }
    } else {
        lua_pop(L, 1);
        spdlog::warn("StartFrontEndUI: CreateUI not found (main.lua not loaded?)");
    }
    return 0;
}

// ====================================================================
// Time query bindings (M145c)
// ====================================================================

/// GetGameTimeSeconds() → number (seconds since game start)
static int l_ui_GetGameTimeSeconds(lua_State* L) {
    if (lua_gettop(L) != 0)
        return arg_count_error(L, "float GetGameTimeSeconds() - returns game time in seconds", 0,
                               lua_gettop(L));
    if (!session_active(L)) return luaL_error(L, kNoActiveSession);
    lua_pushnumber(L, user_game_time(L));
    return 1;
}

/// GameTick() → integer (current sim tick). Called with an argument, Moho's
/// count error (faf-re cfunc_GameTickL), as the other time queries here;
/// then, with no session (the front end), its "No active session".
static int l_ui_GameTick(lua_State* L) {
    if (lua_gettop(L) != 0)
        return arg_count_error(L,
                               "Get the current game time in ticks. The game time is the "
                               "simulation time, that stops when the game is paused.",
                               0, lua_gettop(L));
    if (!session_active(L)) return luaL_error(L, kNoActiveSession);
    auto* sim = get_sim(L);
    lua_pushnumber(L, sim ? sim->tick_count() : 0);
    return 1;
}

/// Moho's clock text: wx 2.6's wxTimeSpan(0, 0, seconds).Format("%H:%M:%S").
static void push_clock_text(lua_State* L, double seconds) {
    const auto total = static_cast<long long>(seconds);
    char text[64];
    std::snprintf(text, sizeof(text), "%02lld:%02lld:%02lld", total / 3600, total / 60 % 60,
                  total % 60);
    lua_pushstring(L, text);
}

static int l_GetGameTime(lua_State* L) {
    if (lua_gettop(L) != 0)
        return arg_count_error(L,
                               "string GetGameTime() - returns a formatted string displaying the "
                               "time the game has been played",
                               0, lua_gettop(L));
    if (!session_active(L)) return luaL_error(L, kNoSessionStarted);
    push_clock_text(L, user_game_time(L));
    return 1;
}

/// CurrentTime() → number (wall-clock seconds for UI animations)
// The UI clock: seconds of UI frame time, advanced once per UI frame by
// advance_ui_clock(). CurrentTime() reads it, so UI scripts' timing (retail
// userInit's WaitSeconds polls CurrentTime) follows frames: real time in the
// window, a fixed step in headless pumps, which outrun the wall clock.
static constexpr const char* kUiClockKey = "__osc_ui_clock";

void advance_ui_clock(lua_State* L, double dt) {
    lua_pushstring(L, kUiClockKey);
    lua_rawget(L, LUA_REGISTRYINDEX);
    const double now = lua_isnumber(L, -1) ? lua_tonumber(L, -1) : 0.0;
    lua_pop(L, 1);
    lua_pushstring(L, kUiClockKey);
    lua_pushnumber(L, now + dt);
    lua_rawset(L, LUA_REGISTRYINDEX);
}

static int l_CurrentTime(lua_State* L) {
    lua_pushstring(L, kUiClockKey);
    lua_rawget(L, LUA_REGISTRYINDEX);
    if (lua_isnumber(L, -1)) return 1;
    lua_pop(L, 1);
    // No frames yet: time since start.
    using namespace std::chrono;
    static const auto start = steady_clock::now();
    lua_pushnumber(L, duration<double>(steady_clock::now() - start).count());
    return 1;
}

/// GetSystemTimeSeconds() → seconds since the program started, as Moho's system timer
/// (faf-re cfunc_GetSystemTimeSecondsL)
static const auto kSystemTimerStart = std::chrono::steady_clock::now();

static int l_GetSystemTimeSeconds(lua_State* L) {
    using namespace std::chrono;
    lua_pushnumber(L, duration<double>(steady_clock::now() - kSystemTimerStart).count());
    return 1;
}

/// FormatTime(seconds) → "HH:MM:SS" (FAF's logger and replay UI). Moho's
/// asks for a session too (faf-re cfunc_FormatTimeL).
static int l_FormatTime(lua_State* L) {
    if (lua_gettop(L) != 1)
        return arg_count_error(L,
                               "string FormatTime(seconds) - format a string displaying the time "
                               "specified in seconds",
                               1, lua_gettop(L));
    if (!session_active(L)) return luaL_error(L, kNoSessionStarted);
    push_clock_text(L, luaL_checknumber(L, 1));
    return 1;
}

/// GetSystemTime() → GetSystemTimeSeconds() as "HH:MM:SS".
static int l_GetSystemTime(lua_State* L) {
    l_GetSystemTimeSeconds(L);
    const double seconds = lua_tonumber(L, -1);
    lua_pop(L, 1);
    push_clock_text(L, seconds);
    return 1;
}

// ====================================================================
// SessionGetScenarioInfo (M145c2)
// ====================================================================

/// SessionGetScenarioInfo() → table with scenario metadata
static int l_ui_SessionGetScenarioInfo(lua_State* L) {
    auto* sim = get_sim(L);
    if (!sim) { lua_newtable(L); return 1; }

    lua_newtable(L);
    auto set_text = [&](const char* k, const char* v) {
        lua_pushstring(L, k);
        lua_pushstring(L, v);
        lua_rawset(L, -3);
    };
    auto set_num = [&](const char* k, f64 v) {
        lua_pushstring(L, k); lua_pushnumber(L, v); lua_rawset(L, -3);
    };

    // Read scenario path from registry
    lua_pushstring(L, "__osc_scenario_path");
    lua_rawget(L, LUA_REGISTRYINDEX);
    const char* path = lua_isnil(L, -1) ? "" : lua_tostring(L, -1);
    lua_pop(L, 1);

    set_text("name", path);
    set_text("file", path);

    // Map size from terrain
    auto* terrain = sim->terrain();
    if (terrain) {
        set_num("size_x", terrain->map_width());
        set_num("size_z", terrain->map_height());
    }

    // Armies subtable
    lua_pushstring(L, "Armies");
    lua_newtable(L);
    for (size_t i = 0; i < sim->army_count(); ++i) {
        auto* brain = sim->army_at(i);
        if (brain) {
            lua_newtable(L);
            lua_pushstring(L, "name");
            lua_pushstring(L, brain->name().c_str());
            lua_rawset(L, -3);
            lua_rawseti(L, -2, static_cast<int>(i + 1));
        }
    }
    lua_rawset(L, -3);

    return 1;
}

// ====================================================================
// Speed/pause control bindings (M145d)
// ====================================================================

/// A network game is held to its lockstep's limit instead.
static i32 max_game_speed(lua_State* L) {
    const auto* sim = get_sim(L);
    const bool retail = sim && !sim->faf_exe() && !session_is_multiplayer();
    return retail ? osc::GameStateManager::kRetailMaxSimRate : osc::GameStateManager::kMaxSimRate;
}

/// Ask for game speed `rate`: in a network game, of the lockstep (M218i);
/// else this game's own.
static void set_game_speed(lua_State* L, i32 rate) {
    if (session_request_speed(rate)) return;
    if (auto* mgr = get_game_state_mgr(L)) {
        mgr->request_sim_rate(rate, max_game_speed(L));
    }
    if (session_active(L)) {
        note_local_speed_change(L, rate);
    }
}

/// The game speed asked for: a network game's, or this game's own.
static i32 game_speed(lua_State* L) {
    i32 rate = 0;
    if (session_speed(rate)) return rate;
    auto* mgr = get_game_state_mgr(L);
    return mgr ? mgr->requested_sim_rate() : 0;
}

/// SetGameSpeed(rate): the sim rate asked for (Moho's: an integer game speed,
/// kept as given; retail's cutscenes set 0, normal speed).
static int l_SetGameSpeed(lua_State* L) {
    set_game_speed(L, static_cast<i32>(luaL_checknumber(L, 1)));
    return 0;
}

/// GetGameSpeed() -> the sim rate asked for.
static int l_GetGameSpeed(lua_State* L) {
    if (lua_gettop(L) != 0)
        return arg_count_error(L, "Return the current game speed", 0, lua_gettop(L));
    lua_pushnumber(L, game_speed(L));
    return 1;
}

/// GetSimRate() -> the game speed the sim runs at (Moho's client manager's
/// GetSimRate): GetGameSpeed's, lowered to any slower client's rate
/// (GetSessionClients' maxSP). A single-player game's one client runs at its
/// data's limit (max_game_speed). (Not the sim's ticks per second:
/// GetSimTicksPerSecond answers those.)
static int l_GetSimRate(lua_State* L) {
    if (lua_gettop(L) != 0) return arg_count_error(L, "number GetSimRate()", 0, lua_gettop(L));
    if (!session_active(L)) return luaL_error(L, kNoSessionStarted);
    i32 rate = 0;
    if (!session_pace(rate)) {
        rate = get_game_state_mgr(L)->sim_rate();
    }
    lua_pushnumber(L, rate);
    return 1;
}

static ui::Console* get_console(lua_State* L) {
    lua_pushstring(L, "__osc_console");
    lua_rawget(L, LUA_REGISTRYINDEX);
    auto* console = static_cast<ui::Console*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    return console;
}

/// ConExecute(line): run a console line (Moho's CON_Execute).
static int l_ConExecute(lua_State* L) {
    const char* line = luaL_checkstring(L, 1);
    if (auto* console = get_console(L)) console->execute(L, line);
    return 0;
}

/// ConExecuteSave(line): the line saved for CON_ExecuteLastCommand, then run
/// (Moho's CON_ExecuteSave; retail's console and create-unit dialogs use it).
static int l_ConExecuteSave(lua_State* L) {
    const char* line = luaL_checkstring(L, 1);
    if (auto* console = get_console(L)) console->execute_save(L, line);
    return 0;
}

static int l_ConTextMatches(lua_State* L) {
    const char* prefix = luaL_checkstring(L, 1);
    lua_newtable(L);
    if (auto* console = get_console(L)) {
        int i = 0;
        for (const std::string& name : console->matches(prefix)) {
            lua_pushstring(L, name.c_str());
            lua_rawseti(L, -2, ++i);
        }
    }
    return 1;
}

/// Call `module`'s function `fn` with string arguments, in the UI state,
/// warning if it fails.
static void call_module_function(lua_State* L, const char* module, const char* fn,
                                 std::initializer_list<std::string_view> args) {
    const int top = lua_gettop(L);
    lua_pushstring(L, "import");
    lua_rawget(L, LUA_GLOBALSINDEX);
    lua_pushstring(L, module);
    if (!lua_isfunction(L, -2) || lua_pcall(L, 1, 1, 0) != 0 || !lua_istable(L, -1)) {
        spdlog::warn("Error running '{}:{}': the module didn't load", module, fn);
        lua_settop(L, top);
        return;
    }
    lua_pushstring(L, fn);
    lua_gettable(L, -2);
    for (const auto& a : args) lua_pushlstring(L, a.data(), a.size());
    if (lua_pcall(L, static_cast<int>(args.size()), 0, 0) != 0)
        spdlog::warn("Error running '{}:{}': {}", module, fn, lua_tostring(L, -1));
    lua_settop(L, top);
}

void register_console_commands(ui::Console& console) {
    using Args = std::vector<std::string>;
    // UI_Lua code...: the tokens after the name, joined by spaces, run in
    // the UI state.
    console.add("UI_Lua", [](lua_State* L, const Args& args) {
        if (args.size() < 2) return;
        std::string code;
        for (size_t i = 1; i < args.size(); ++i) {
            if (i > 1) code += ' ';
            code += args[i];
        }
        if (luaL_loadbuffer(L, code.data(), code.size(), "UI_Lua") != 0 ||
            lua_pcall(L, 0, 0, 0) != 0) {
            spdlog::warn("UI_Lua: {}", lua_tostring(L, -1));
            lua_pop(L, 1);
        }
    });
    console.add("UI_MakeSelectionSet", [](lua_State* L, const Args& args) {
        if (args.size() != 2) {
            spdlog::info("Usage: UI_MakeSelectionSet name");
            return;
        }
        call_module_function(L, "/lua/ui/game/selection.lua", "AddCurrentSelectionSet", {args[1]});
    });
    console.add("UI_ApplySelectionSet", [](lua_State* L, const Args& args) {
        if (args.size() != 2) {
            spdlog::info("Usage: UI_ApplySelectionSet name");
            return;
        }
        call_module_function(L, "/lua/ui/game/selection.lua", "ApplySelectionSet", {args[1]});
    });
    console.add("UI_SetSkin", [](lua_State* L, const Args& args) {
        if (args.size() >= 2)
            call_module_function(L, "/lua/ui/uiutil.lua", "SetCurrentSkin", {args[1]});
    });
    console.add("UI_RotateSkin", [](lua_State* L, const Args& args) {
        call_module_function(L, "/lua/ui/uiutil.lua", "RotateSkin",
                             {args.size() >= 2 ? std::string_view(args[1]) : "+"});
    });
    console.add("UI_RotateLayout", [](lua_State* L, const Args& args) {
        call_module_function(L, "/lua/ui/uiutil.lua", "RotateLayout",
                             {args.size() >= 2 ? std::string_view(args[1]) : "+"});
    });
    console.add("UI_ToggleGamePanels", [](lua_State* L, const Args&) {
        call_module_function(L, "/lua/ui/game/gamemain.lua", "HideGameUI", {});
    });
    // CON_ExecuteLastCommand: the last line ConExecuteSave saved, run again
    // (the debug key map's Ctrl-Shift-X)
    console.add("CON_ExecuteLastCommand",
                [&console](lua_State* L, const Args&) { console.execute_last(L); });
    // ShowStats [section]: retail's engine statistics window, the section
    // given (or all) open, toggled (Moho's ShowStats, 0x00834F90)
    console.add("ShowStats", [](lua_State* L, const Args& args) {
        call_module_function(L, "/lua/debug/EngineStats.lua", "Toggle",
                             {args.size() >= 2 ? std::string_view(args[1]) : "all"});
    });
    // SetFocusArmy <index>: 0-based, -1 an observer, as the score board asks
    // for an army it was clicked on (Moho's: RequestFocusArmy).
    console.add("SetFocusArmy", [](lua_State* L, const Args& args) {
        if (args.size() != 2) {
            spdlog::info("SetFocusArmy <index>");
            return;
        }
        lua_pushstring(L, core::kWorldUiActiveKey);
        lua_rawget(L, LUA_REGISTRYINDEX);
        const bool in_session = lua_toboolean(L, -1) != 0;
        lua_pop(L, 1);
        if (!in_session) {
            spdlog::info("SetFocusArmy: no session");
            return;
        }
        request_focus_army(
            L, static_cast<i32>(std::strtol(args[1].c_str(), nullptr, 10))); // Moho: atoi
    });
    // The sim rate (Moho's WLD_* commands).
    console.add("WLD_GameSpeed", [](lua_State* L, const Args& args) {
        if (args.size() != 2) {
            core::console_print(L, "WLD_GameSpeed <int> - set current game speed");
            return;
        }
        const auto rate = static_cast<i32>(std::strtod(args[1].c_str(), nullptr)); // Moho: atof
        set_game_speed(L, std::clamp(rate, osc::GameStateManager::kMinSimRate, max_game_speed(L)));
    });
    // As Moho's: one step, within -10..+10 (FAF's +50); asking for the speed it has is nothing
    console.add("WLD_IncreaseSimRate", [](lua_State* L, const Args&) {
        if (const i32 rate = game_speed(L); rate < max_game_speed(L)) {
            set_game_speed(L, rate + 1);
        }
    });
    console.add("WLD_DecreaseSimRate", [](lua_State* L, const Args&) {
        if (const i32 rate = game_speed(L); rate > -10) set_game_speed(L, rate - 1);
    });
    console.add("WLD_ResetSimRate", [](lua_State* L, const Args&) {
        if (game_speed(L) != 0) set_game_speed(L, 0);
    });
    console.add("WLD_SingleStep", [](lua_State* L, const Args&) { session_single_step(L); });
}

void load_key_mappings(lua_State* L, ui::KeyMapRegistry& key_map) {
    const int top = lua_gettop(L);
    const auto import = [&](const char* module) {
        lua_pushstring(L, "import");
        lua_rawget(L, LUA_GLOBALSINDEX);
        lua_pushstring(L, module);
        if (!lua_isfunction(L, -2) || lua_pcall(L, 1, 1, 0) != 0 || !lua_istable(L, -1)) {
            lua_settop(L, top);
            return false;
        }
        return true;
    };
    if (!import("/lua/keymap/keyNames.lua")) {
        spdlog::warn("CUIKeyHandler::LoadKeyMappings unable to open default key names file.");
        return;
    }
    lua_pushstring(L, "keyNames");
    lua_gettable(L, -2);
    key_map.set_key_names(L, -1);
    lua_settop(L, top);

    if (!import("/lua/keymap/keymapper.lua")) {
        spdlog::warn("CUIKeyHandler::LoadKeyMappings unable to load keymapper.lua.");
        return;
    }
    lua_pushstring(L, "GetKeyMappings");
    lua_gettable(L, -2);
    if (lua_pcall(L, 0, 1, 0) != 0 || !lua_istable(L, -1)) {
        spdlog::warn("CUIKeyHandler::LoadKeyMappings unable to map keys, requires table.");
        lua_settop(L, top);
        return;
    }
    key_map.add(L, -1);
    lua_settop(L, top);
    spdlog::info("Key map: {} bindings", key_map.size());
}

/// SessionRequestPause(): this player asks to pause. A game's request is a
/// command to its sim (session_request_pause). A replay's holds its
/// playback here and sends the sim nothing, as Moho's CWldSession's does
/// (mReplayIsPaused). Either way the player hears it as Moho's
/// PauseListener tells them, gamemain.OnUserPause(true), and not OnPause,
/// which UserSync.lua calls once the sim's Sync.PausedBy says it paused.
static int l_SessionRequestPause(lua_State* L) {
    // A network game's pause goes through the lockstep (M218f): pausing
    // alone would stop this player's frames and drop them from the game
    if (session_request_pause(L)) return 0;
    if (auto* mgr = get_game_state_mgr(L)) mgr->set_paused(true);
    call_on_user_pause(L, true);
    return 0;
}

/// SessionResume(): this player asks to resume, as SessionRequestPause
/// asks to pause: OnUserPause(false), not OnResume.
static int l_SessionResume(lua_State* L) {
    if (session_resume(L)) return 0;
    if (auto* mgr = get_game_state_mgr(L)) mgr->set_paused(false);
    call_on_user_pause(L, false);
    return 0;
}

// ── Score screen data (M146b) ────────────────────────────────────────────────


/// GetArmyScore(armyIndex): as Moho's, it checks its one argument and the
/// session and answers nothing (faf-re cfunc_GetArmyScoreL); the score
/// screen reads the armies' stats instead.
static int l_GetArmyScore(lua_State* L) {
    if (lua_gettop(L) != 1)
        return arg_count_error(L, "int GetArmyScore(armyIndex)", 1, lua_gettop(L));
    if (!session_active(L)) return luaL_error(L, kNoSessionStarted);
    return 0;
}

/// IsObserver() → boolean (true if focus army is -1)
static int l_IsObserver(lua_State* L) {
    if (lua_gettop(L) != 0) return arg_count_error(L, "IsObserver()", 0, lua_gettop(L));
    if (!session_active(L)) return luaL_error(L, kNoSessionStarted);
    lua_pushstring(L, "__osc_focus_army");
    lua_rawget(L, LUA_REGISTRYINDEX);
    int army = lua_isnil(L, -1) ? 0 : static_cast<int>(lua_tonumber(L, -1));
    lua_pop(L, 1);
    lua_pushboolean(L, army < 0 ? 1 : 0);
    return 1;
}

// ── Escape handler / HideGameUI (M146c) ──────────────────────────────────────

/// EscapeHandler() — called when ESC is pressed
static int l_EscapeHandler(lua_State* L) {
    lua_pushstring(L, "__osc_escape_handler");
    lua_rawget(L, LUA_REGISTRYINDEX);
    if (lua_isfunction(L, -1)) {
        if (lua_pcall(L, 0, 0, 0) != 0) {
            spdlog::warn("EscapeHandler error: {}", lua_tostring(L, -1));
            lua_pop(L, 1);
        }
    } else {
        lua_pop(L, 1);
        spdlog::debug("EscapeHandler: no handler registered");
    }
    return 0;
}

/// SetEscapeHandler(func) — register the ESC key handler
static int l_SetEscapeHandler(lua_State* L) {
    if (!lua_isfunction(L, 1)) return 0;
    lua_pushstring(L, "__osc_escape_handler");
    lua_pushvalue(L, 1);
    lua_rawset(L, LUA_REGISTRYINDEX);
    return 0;
}

/// HideGameUI(hide) — show/hide the game HUD panels
static int l_HideGameUI(lua_State* L) {
    bool hide = lua_toboolean(L, 1) != 0;
    lua_pushstring(L, "__osc_hide_game_ui");
    lua_pushboolean(L, hide ? 1 : 0);
    lua_rawset(L, LUA_REGISTRYINDEX);
    spdlog::debug("HideGameUI: {}", hide ? "hidden" : "visible");
    return 0;
}

static void push_sound_handle(lua_State* L, osc::audio::SoundHandle h) {
    if (h == osc::audio::INVALID_SOUND) lua_pushnil(L);
    else lua_pushnumber(L, static_cast<lua_Number>(h));
}

/// A UI sound, or with `prepare_only` one prepared and waiting for
/// StartSound (Moho's ScriptPlaySound, preloadOnly). UI sounds are 2D.
static osc::audio::SoundHandle play_ui_sound(osc::audio::SoundManager& mgr, const std::string& bank,
                                             const std::string& cue, bool prepare_only) {
    return prepare_only ? mgr.prepare(bank, cue) : mgr.play(bank, cue, nullptr);
}

/// PlaySound(sound [, prepareOnly]) -> handle, or nil when nothing plays
/// (unknown cue, or over its instance limits).
static int l_PlaySound(lua_State* L) {
    auto* mgr = get_sound_mgr(L);
    std::string bank, cue;
    if (!mgr || !sound_arg(L, 1, bank, cue)) {
        lua_pushnil(L);
        return 1;
    }
    push_sound_handle(L, play_ui_sound(*mgr, bank, cue, lua_toboolean(L, 2) != 0));
    return 1;
}

/// SoundIsPrepared(handle) -> whether its cue has finished preparing: Moho's
/// asks the cue's XACT state for XACT_CUESTATE_PREPARING (0x2), and answers
/// true for nil or a handle without a cue (faf-re cfunc_SoundIsPreparedL,
/// SoundHandleCueIsPrepared). The engine reads a cue's waves as it prepares
/// it, so no cue is ever preparing: true. The engine's handles are numbers.
static int l_SoundIsPrepared(lua_State* L) {
    if (lua_gettop(L) != 1) {
        return arg_count_error(L, "bool = SoundIsPrepared(handle)", 1, lua_gettop(L));
    }
    if (!lua_isnil(L, 1) && lua_type(L, 1) != LUA_TNUMBER) {
        return game_object_error(L, 1);
    }
    lua_pushboolean(L, 1);
    return 1;
}

/// StartSound(handle): start a prepared sound.
static int l_StartSound(lua_State* L) {
    auto* mgr = get_sound_mgr(L);
    if (mgr && lua_type(L, 1) == LUA_TNUMBER)
        mgr->start(static_cast<osc::audio::SoundHandle>(lua_tonumber(L, 1)));
    return 0;
}

/// StopSound(handle [, immediate]): fade out (the cue's fade or release
/// curve), or stop at once.
static int l_StopSound(lua_State* L) {
    auto* mgr = get_sound_mgr(L);
    if (mgr && lua_type(L, 1) == LUA_TNUMBER) {
        mgr->stop(static_cast<osc::audio::SoundHandle>(lua_tonumber(L, 1)), lua_toboolean(L, 2) != 0);
    }
    return 0;
}

/// PlayVoice(sound [, duck [, prepareOnly]]) -> handle. With `duck`, the
/// rest of the mix dips while it speaks (the Duck variable, read by FA's
/// RPC curves) -- from the start, prepared or not, as Moho's does.
static int l_PlayVoice(lua_State* L) {
    auto* mgr = get_sound_mgr(L);
    std::string bank, cue;
    if (!mgr || !sound_arg(L, 1, bank, cue)) {
        lua_pushnil(L);
        return 1;
    }
    const auto h = play_ui_sound(*mgr, bank, cue, lua_toboolean(L, 3) != 0);
    if (h != osc::audio::INVALID_SOUND && lua_toboolean(L, 2)) {
        // The duck ramps in over DuckLength; it ramps out when the last
        // ducking voice ends. Moho pops it only for StopSound(h, true) and
        // leaves it up after a voice that ends by itself (faf-re); here its
        // end pops it too, as retail's discarded VO handles would otherwise
        // leave the mix ducked (M216b design doc, open question 4).
        mgr->push_duck();
        mgr->on_finished(h, [mgr, generation = mgr->duck_generation()] {
            if (mgr->duck_generation() == generation) mgr->pop_duck();
        });
    }
    push_sound_handle(L, h);
    return 1;
}

/// The error of Moho's func_GetCObj_CSndParams for what isn't a sound.
static int sound_params_error(lua_State* L, int idx) {
    int type = lua_type(L, idx);
    if (type == LUA_TTABLE) {
        lua_pushstring(L, "_c_object");
        lua_rawget(L, idx);
        type = lua_type(L, -1);
        lua_pop(L, 1);
    }
    if (type == LUA_TUSERDATA || type == LUA_TLIGHTUSERDATA) {
        return luaL_error(L, "type error: can't convert CScriptObject* to CSndParams*");
    }
    return luaL_error(L, "attempt to get as UserData a %s value", lua_typename(L, type));
}

/// PlayTutorialVO(sound) -> handle, or nil: a tutorial's voice cue. Moho's
/// plays it on its ambient engine, neither prepared first nor ducking
/// (faf-re cfunc_PlayTutorialVOL); the engine has one engine for all.
static int l_PlayTutorialVO(lua_State* L) {
    if (lua_gettop(L) != 1) {
        return arg_count_error(L, "PlayTutorialVO(params)", 1, lua_gettop(L));
    }
    std::string bank, cue;
    if (!extract_sound_table(L, 1, bank, cue)) {
        return sound_params_error(L, 1);
    }
    auto* mgr = get_sound_mgr(L);
    if (!mgr) {
        lua_pushnil(L);
        return 1;
    }
    push_sound_handle(L, play_ui_sound(*mgr, bank, cue, false));
    return 1;
}

/// StopAllSounds()
static int l_StopAllSounds(lua_State* L) {
    if (auto* mgr = get_sound_mgr(L)) mgr->stop_all();
    return 0;
}

/// SetVolume(category, volume 0..1): the player's volume for a category
/// (retail's options: Global, World, Interface, Music, VO).
static int l_SetVolume(lua_State* L) {
    auto* mgr = get_sound_mgr(L);
    if (mgr && lua_type(L, 1) == LUA_TSTRING)
        mgr->set_category_volume(lua_tostring(L, 1), static_cast<f32>(luaL_checknumber(L, 2)));
    return 0;
}

// AudioSetLanguage(la): load the language's voice banks (EVA, campaign and
// briefing VO, the movies' voices), as Moho makes its VO engines from
// /sounds/voice/<la>. Retail's Localization.lua calls it at start.
static int l_AudioSetLanguage(lua_State* L) {
    if (auto* mgr = get_sound_mgr(L); mgr && lua_type(L, 1) == LUA_TSTRING)
        mgr->set_voice_language(lua_tostring(L, 1));
    return 0;
}

// HasLocalizedVO(la): whether the data holds the language's voice banks.
static int l_HasLocalizedVO(lua_State* L) {
    const auto* mgr = get_sound_mgr(L);
    const bool has =
        lua_type(L, 1) == LUA_TSTRING && (mgr ? mgr->has_voice_language(lua_tostring(L, 1))
                                              : std::string_view(lua_tostring(L, 1)) == "us");
    lua_pushboolean(L, has ? 1 : 0);
    return 1;
}

/// GetVolume(category) -> 0..1
static int l_GetVolume(lua_State* L) {
    auto* mgr = get_sound_mgr(L);
    lua_pushnumber(L, mgr && lua_type(L, 1) == LUA_TSTRING ? mgr->category_volume(lua_tostring(L, 1)) : 1.0);
    return 1;
}

/// PauseSound(category, pause) / PauseVoice(category, pause): hold or
/// release a category's sounds and its subtree's (retail: World and Music
/// with the game, VO in briefings and transmissions). One engine plays both
/// Moho's voice and VO engines' banks, so they are the same call.
static int l_PauseSound(lua_State* L) {
    if (auto* mgr = get_sound_mgr(L); mgr && lua_type(L, 1) == LUA_TSTRING)
        mgr->pause_category(lua_tostring(L, 1), lua_toboolean(L, 2) != 0);
    return 0;
}
static int l_PauseVoice(lua_State* L) {
    return l_PauseSound(L);
}

/// EnableWorldSounds() / DisableWorldSounds(): the World category on or
/// off (retail silences it for movies and the score screen).
static int l_EnableWorldSounds(lua_State* L) {
    if (auto* mgr = get_sound_mgr(L)) mgr->set_world_enabled(true);
    return 0;
}
static int l_DisableWorldSounds(lua_State* L) {
    if (auto* mgr = get_sound_mgr(L)) mgr->set_world_enabled(false);
    return 0;
}

/// What a UI thread waits on in WaitFor(sound): done when the sound ends.
struct SoundWait : sim::Waitable {
    bool done = false;
    bool is_done() const override { return done; }
    bool is_cancelled() const override { return false; }
};

/// WaitFor(handle) in the UI state: suspend the calling thread until the
/// sound ends (retail's music thread waits out a fade this way).
static int l_ui_WaitFor(lua_State* L) {
    // Another binding's waitable (the camera's move; M217g)
    if (lua_istable(L, 1)) {
        lua_pushstring(L, "__osc_ui_wait_hook");
        lua_rawget(L, LUA_REGISTRYINDEX);
        const lua_CFunction hook = lua_tocfunction(L, -1);
        lua_pop(L, 1);
        return hook ? hook(L) : 0;
    }
    auto* mgr = get_sound_mgr(L);
    auto* threads = get_ui_threads(L);
    if (!mgr || !threads || lua_type(L, 1) != LUA_TNUMBER) return 0;
    const auto h = static_cast<osc::audio::SoundHandle>(lua_tonumber(L, 1));
    if (!mgr->is_playing(h)) return 0;
    // The thread manager reads the waitable only when it parks the thread
    // (right after this yield); the callback keeps it alive until the wake.
    auto wait = std::make_shared<SoundWait>();
    mgr->on_finished(h, [wait, threads] {
        wait->done = true;
        threads->wake(*wait, 0); // only the thread that waited, if it still lives
    });
    lua_pushlightuserdata(L, static_cast<sim::Waitable*>(wait.get()));
    return lua_yield(L, 1);
}

void set_ui_wait_hook(lua_State* L, int (*hook)(lua_State*)) {
    lua_pushstring(L, "__osc_ui_wait_hook");
    lua_pushcfunction(L, hook);
    lua_rawset(L, LUA_REGISTRYINDEX);
}

// ====================================================================
// FrontEndData cross-state store (M147c)
// ====================================================================

/// GetFrontEndData(key) -> value
static int l_GetFrontEndData(lua_State* L) {
    const char* key = luaL_checkstring(L, 1);
    auto* fed = get_front_end_data(L);
    if (fed) {
        fed->get(L, key);
    } else {
        lua_pushnil(L);
    }
    return 1;
}

/// SetFrontEndData(key, value)
static int l_SetFrontEndData(lua_State* L) {
    const char* key = luaL_checkstring(L, 1);
    auto* fed = get_front_end_data(L);
    if (fed) fed->set(L, key, 2);
    return 0;
}

// ====================================================================
// HasCommandLineArg (M147d)
// ====================================================================

namespace {
/// The process's command line (set_process_command_line).
const std::vector<std::string>* g_process_command_line = nullptr;
} // namespace

void set_process_command_line(const std::vector<std::string>* args) {
    g_process_command_line = args;
}

/// Moho's CFG_GetArgOption over `args`: the `count` arguments after
/// `option` (the first time it is there, case aside, with that many after
/// it), or nothing.
static std::optional<std::vector<std::string>>
command_line_option_in(const std::vector<std::string>* args, const std::string& option,
                       size_t count) {
    if (!args || option.empty()) return std::nullopt;
    const auto same = [](const std::string& a, const std::string& b) {
        return a.size() == b.size() &&
               std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
                   return std::tolower(static_cast<unsigned char>(x)) ==
                          std::tolower(static_cast<unsigned char>(y));
               });
    };
    for (size_t i = 0; i < args->size(); ++i) {
        if (!same((*args)[i], option) || args->size() - i - 1 < count) continue;
        return std::vector<std::string>(args->begin() + static_cast<long>(i + 1),
                                        args->begin() + static_cast<long>(i + 1 + count));
    }
    return std::nullopt;
}

/// HasCommandLineArg and GetCommandLineArg's: the state's own command line
/// (`__osc_cmdline_args`, which only the UI state holds). The sim's scripts,
/// a map's or a mod's among them, see none of it.
static std::optional<std::vector<std::string>>
command_line_option(lua_State* L, const std::string& option, size_t count) {
    lua_pushstring(L, "__osc_cmdline_args");
    lua_rawget(L, LUA_REGISTRYINDEX);
    const auto* args = static_cast<const std::vector<std::string>*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    return command_line_option_in(args, option, count);
}

bool command_line_has(const char* option) {
    return command_line_option_in(g_process_command_line, option, 0).has_value();
}

/// HasCommandLineArg(option): whether it is on the command line (Moho's
/// CFG_GetArgOption, case aside).
static int l_HasCommandLineArg(lua_State* L) {
    lua_pushboolean(L, command_line_option(L, luaL_checkstring(L, 1), 0) ? 1 : 0);
    return 1;
}

/// GetCommandLineArg(option, count): the `count` arguments after it, as
/// strings, or false (not there, or with fewer after it). FAF's client
/// passes the lobby's /players, /team, /uef... this way (M220b).
static int l_GetCommandLineArg(lua_State* L) {
    const char* option = luaL_checkstring(L, 1);
    const double count = luaL_checknumber(L, 2);
    const auto values =
        command_line_option(L, option, count > 0 && count < 1024 ? static_cast<size_t>(count) : 0);
    if (!values) {
        lua_pushboolean(L, 0);
        return 1;
    }
    lua_newtable(L);
    for (size_t i = 0; i < values->size(); ++i) {
        lua_pushstring(L, (*values)[i].c_str());
        lua_rawseti(L, -2, static_cast<int>(i + 1));
    }
    return 1;
}

// ====================================================================
// Profile system — Prefs table (M149a)
// ====================================================================

/// Prefs.GetFromCurrentProfile(key [, default]) -> the current profile's
/// field (retail keeps these in /lua/user/prefs.lua; this global mirrors it).
static int l_GetFromCurrentProfile(lua_State* L) {
    const char* key = luaL_checkstring(L, 1);
    auto* prefs = get_prefs(L);
    const std::string profile = prefs ? prefs->current_profile_path() : std::string{};
    if (!prefs || profile.empty()) lua_pushnil(L);
    else prefs->push(profile + "." + key, L);
    if (lua_isnil(L, -1) && lua_gettop(L) >= 3) {
        lua_pop(L, 1);
        lua_pushvalue(L, 2);
    }
    return 1;
}

/// Prefs.SetToCurrentProfile(key, val)
static int l_SetToCurrentProfile(lua_State* L) {
    const char* key = luaL_checkstring(L, 1);
    lua_settop(L, 2);
    auto* prefs = get_prefs(L);
    const std::string profile = prefs ? prefs->current_profile_path() : std::string{};
    if (prefs && !profile.empty()) prefs->set(profile + "." + key, L, 2);
    return 0;
}

// ====================================================================
// Skin selection stub (M149b)
// ====================================================================

/// SetCurrentSkin(skinName)
static int l_SetCurrentSkin(lua_State* L) {
    const char* skin = luaL_checkstring(L, 1);
    lua_pushstring(L, "__osc_current_skin");
    lua_pushstring(L, skin);
    lua_rawset(L, LUA_REGISTRYINDEX);
    spdlog::debug("SetCurrentSkin: {}", skin);
    return 0;
}

/// GetCurrentSkin() -> string
static int l_GetCurrentSkin(lua_State* L) {
    lua_pushstring(L, "__osc_current_skin");
    lua_rawget(L, LUA_REGISTRYINDEX);
    if (lua_isnil(L, -1)) {
        lua_pop(L, 1);
        lua_pushstring(L, "uef"); // default skin
    }
    return 1;
}

// ====================================================================
// Key binding display (M149c)
// ====================================================================

/// GetKeyBindings() -> table of {action=key} pairs (read-only)
static int l_GetKeyBindings(lua_State* L) {
    lua_newtable(L);

    auto set = [&](const char* action, const char* key) {
        lua_pushstring(L, action);
        lua_pushstring(L, key);
        lua_rawset(L, -3);
    };

    set("attack", "A");
    set("move", "M");
    set("stop", "S");
    set("patrol", "P");
    set("guard", "G");
    set("reclaim", "R");
    set("repair", "E");
    set("capture", "C");
    set("select_all_on_screen", "Ctrl+A");
    set("select_all", "Ctrl+Shift+A");
    set("toggle_pause", "Pause");

    lua_pushstring(L, "__osc_key_bindings");
    lua_rawget(L, LUA_REGISTRYINDEX);
    if (lua_istable(L, -1)) {
        lua_pushnil(L);
        while (lua_next(L, -2) != 0) {
            lua_pushvalue(L, -2);
            lua_pushvalue(L, -2);
            lua_rawset(L, -6);
            lua_pop(L, 1);
        }
    }
    lua_pop(L, 1);

    return 1;
}

/// SetKeyBinding(action, key) -> boolean
static int l_SetKeyBinding(lua_State* L) {
    const char* action = luaL_checkstring(L, 1);
    const char* key = luaL_checkstring(L, 2);

    lua_pushstring(L, "__osc_key_bindings");
    lua_rawget(L, LUA_REGISTRYINDEX);
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        lua_newtable(L);
        lua_pushstring(L, "__osc_key_bindings");
        lua_pushvalue(L, -2);
        lua_rawset(L, LUA_REGISTRYINDEX);
    }

    lua_pushstring(L, action);
    lua_pushstring(L, key);
    lua_rawset(L, -3);
    lua_pop(L, 1);

    lua_pushboolean(L, 1);
    return 1;
}

// ====================================================================
// Layout preference (M149d)
// ====================================================================

/// SetLayoutPreference(layout) — store preferred panel layout
static int l_SetLayoutPreference(lua_State* L) {
    const char* layout = luaL_checkstring(L, 1);
    lua_pushstring(L, "__osc_layout_pref");
    lua_pushstring(L, layout);
    lua_rawset(L, LUA_REGISTRYINDEX);
    return 0;
}

/// GetLayoutPreference() -> string ("bottom" default)
static int l_GetLayoutPreference(lua_State* L) {
    lua_pushstring(L, "__osc_layout_pref");
    lua_rawget(L, LUA_REGISTRYINDEX);
    if (lua_isnil(L, -1)) {
        lua_pop(L, 1);
        lua_pushstring(L, "bottom");
    }
    return 1;
}

// ── Exit/return (M146d) ───────────────────────────────────────────────────────

/// ExitGame() — return from score screen to front-end menu
static void clear_chat_history(lua_State* L);

/// SessionIsGameOver() -> whether the session has ended (the sim called
/// EndGame, or the score screen ended it).
static int l_SessionIsGameOver(lua_State* L) {
    auto* sim = get_sim(L);
    auto* mgr = get_game_state_mgr(L);
    lua_pushboolean(L, (sim && sim->game_ended()) || (mgr && mgr->sim_stopped()) ? 1 : 0);
    return 1;
}

/// SessionEndGame() -- the score screen ends the session: this client's sim
/// stops. It is a local UI action, so it leaves sim state alone; writing it
/// there would diverge from the other peers.
static int l_SessionEndGame(lua_State* L) {
    if (auto* mgr = get_game_state_mgr(L)) mgr->stop_sim();
    return 0;
}

static int l_ExitGame(lua_State* L) {
    // Leaving a game (the score screen's Continue): tear the session down
    // and return to the front end, as ReturnToLobby does.
    if (get_sim(L)) {
        clear_chat_history(L);
        lua_pushstring(L, "__osc_return_to_lobby");
        lua_pushboolean(L, 1);
        lua_rawset(L, LUA_REGISTRYINDEX);
        return 0;
    }
    osc::set_ui_state(osc::UIState::FrontEnd);
    auto* mgr = get_game_state_mgr(L);
    if (mgr) mgr->transition_to(osc::GameState::FRONT_END, L);
    auto* beat = get_beat_registry(L);
    if (beat) beat->clear(L);
    spdlog::info("ExitGame: returning to front-end");

    // Call CreateUI() to rebuild the main menu
    lua_pushstring(L, "CreateUI");
    lua_rawget(L, LUA_GLOBALSINDEX);
    if (lua_isfunction(L, -1)) {
        if (lua_pcall(L, 0, 0, 0) != 0) {
            spdlog::warn("ExitGame CreateUI error: {}", lua_tostring(L, -1));
            lua_pop(L, 1);
        }
    } else {
        lua_pop(L, 1);
    }
    return 0;
}

/// ReturnToLobby() — score screen continue button signal.
static void clear_chat_history(lua_State* L) {
    lua_pushstring(L, "__osc_chat_history");
    lua_pushnil(L);
    lua_rawset(L, LUA_REGISTRYINDEX);
}

static int l_ReturnToLobby(lua_State* L) {
    clear_chat_history(L);
    lua_pushstring(L, "__osc_return_to_lobby");
    lua_pushboolean(L, 1);
    lua_rawset(L, LUA_REGISTRYINDEX);
    return 0;
}

/// ExitApplication() — clean shutdown
static int l_ExitApplication(lua_State* L) {
    lua_pushstring(L, "__osc_exit_requested");
    lua_pushboolean(L, 1);
    lua_rawset(L, LUA_REGISTRYINDEX);
    return 0;
}

// ── Chat stubs (M151a) ────────────────────────────────────────────────────────

/// RegisterChatFunc(func, name) — register a chat message handler.
/// In single-player, this receives system announcements.
static int l_RegisterChatFunc(lua_State* L) {
    if (!lua_isfunction(L, 1)) return 0;
    lua_pushstring(L, "__osc_chat_func");
    lua_pushvalue(L, 1);
    lua_rawset(L, LUA_REGISTRYINDEX);
    spdlog::debug("RegisterChatFunc: handler registered");
    return 0;
}

static void append_chat_history(lua_State* L, int msg_idx) {
    if (msg_idx < 0) msg_idx = lua_gettop(L) + msg_idx + 1;
    lua_pushstring(L, "__osc_chat_history");
    lua_rawget(L, LUA_REGISTRYINDEX);
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        lua_newtable(L);
        lua_pushstring(L, "__osc_chat_history");
        lua_pushvalue(L, -2);
        lua_rawset(L, LUA_REGISTRYINDEX);
    }

    int next = luaL_getn(L, -1) + 1;
    lua_pushvalue(L, msg_idx);
    lua_rawseti(L, -2, next);
    lua_pop(L, 1);
}

static void dispatch_chat_message(lua_State* L, int msg_idx, const char* warning_prefix) {
    if (msg_idx < 0) msg_idx = lua_gettop(L) + msg_idx + 1;
    lua_pushstring(L, "__osc_chat_func");
    lua_rawget(L, LUA_REGISTRYINDEX);
    if (lua_isfunction(L, -1)) {
        lua_pushvalue(L, msg_idx);
        if (lua_pcall(L, 1, 0, 0) != 0) {
            spdlog::warn("{} error: {}", warning_prefix, lua_tostring(L, -1));
            lua_pop(L, 1);
        }
    } else {
        lua_pop(L, 1);
    }
}

/// SessionSendChatMessage([clients,] msg) — Moho's (M218d): to every client
/// or those chosen, each receiving it through gamemain.lua's ReceiveChat.
/// The engine's own chat (RegisterChatFunc, GetChatHistory) hears it too.
static int l_SessionSendChatMessage(lua_State* L) {
    send_session_chat(L);
    const int msg = lua_gettop(L) >= 2 ? 2 : 1;
    if (!lua_istable(L, msg)) return 0;
    append_chat_history(L, msg);
    dispatch_chat_message(L, msg, "ChatFunc");
    return 0;
}

/// SendSystemMessage(text) — display a system announcement in chat.
/// Calls the registered chat function with sender = "System".
static int l_SendSystemMessage(lua_State* L) {
    const char* text = luaL_checkstring(L, 1);

    lua_newtable(L);
    int msg_idx = lua_gettop(L);
    lua_pushstring(L, "from"); lua_pushstring(L, "System"); lua_rawset(L, msg_idx);
    lua_pushstring(L, "text"); lua_pushstring(L, text); lua_rawset(L, msg_idx);

    append_chat_history(L, msg_idx);
    dispatch_chat_message(L, msg_idx, "SendSystemMessage");
    lua_pop(L, 1);
    return 0;
}

/// GetChatHistory() -> array of chat message tables.
static int l_GetChatHistory(lua_State* L) {
    lua_pushstring(L, "__osc_chat_history");
    lua_rawget(L, LUA_REGISTRYINDEX);
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        lua_newtable(L);
    }
    return 1;
}

/// GetSessionClients() → the game's clients (nil without a game), as
/// Moho's (M218d): name, uid, connected, ping, quiet, local, maxSP,
/// authorizedCommandSources, ejectedBy.
static int l_GetSessionClients(lua_State* L) {
    return push_session_clients(L);
}

/// EjectSessionClient(index) → the client's source dropped by the lockstep,
/// as the survivors agree (M218e).
static int l_EjectSessionClient(lua_State* L) {
    eject_session_client(L);
    return 0;
}

/// SessionIsMultiplayer() → a network game (a lobby's "UDP"/"TCP").
static int l_SessionIsMultiplayer(lua_State* L) {
    if (lua_gettop(L) != 0)
        return arg_count_error(L, "Return true iff the active session is a multiplayer session.", 0,
                               lua_gettop(L));
    lua_pushboolean(L, session_is_multiplayer() ? 1 : 0);
    return 1;
}

void register_ui_bindings(LuaState& state, ui::UIControlRegistry& registry) {
    lua_State* L = state.raw();
    clear_chat_history(L);

    // Prime the cached vector metatable for lua_pushvec3
    push_vector_metatable(L);
    lua_pop(L, 1);

    // Font metrics read this state's VFS, or none: an earlier state's may be gone
    ui::FontMetricsProvider::instance().set_vfs(LuaState::get_vfs(L));

    // Store UIControlRegistry pointer in Lua registry
    lua_pushstring(L, "osc_ui_registry");
    lua_pushlightuserdata(L, &registry);
    lua_rawset(L, LUA_REGISTRYINDEX);

    // Register factory globals
    state.register_function("InternalCreateGroup", l_InternalCreateGroup);
    state.register_function("InternalCreateFrame", l_InternalCreateFrame);
    state.register_function("InternalCreateBitmap", l_InternalCreateBitmap);
    state.register_function("InternalCreateText", l_InternalCreateText);
    state.register_function("InternalCreateEdit", l_InternalCreateEdit);
    state.register_function("InternalCreateItemList", l_InternalCreateItemList);
    state.register_function("InternalCreateScrollbar", l_InternalCreateScrollbar);
    state.register_function("InternalCreateBorder", l_InternalCreateBorder);
    state.register_function("InternalCreateDragger", l_InternalCreateDragger);
    state.register_function("PostDragger", l_PostDragger);
    state.register_function("_c_CreateCursor", l_c_CreateCursor);
    state.register_function("InternalCreateMovie", l_InternalCreateMovie);
    state.register_function("InternalCreateMapPreview", l_InternalCreateMapPreview);
    state.register_function("InternalCreateHistogram", l_InternalCreateHistogram);
    state.register_function("InternalCreateWorldMesh", l_InternalCreateWorldMesh);
    state.register_function("InternalCreateDiscoveryService", l_InternalCreateDiscoveryService);
    state.register_function("InternalCreateSteamDiscoveryService",
                            l_InternalCreateSteamDiscoveryService);
    state.register_function("InternalStartSteamDiscoveryService",
                            l_InternalStartSteamDiscoveryService);
    state.register_function("RefreshSteamGames", l_RefreshSteamGames);
    state.register_function("IsSignedInToSteam", l_IsSignedInToSteam);
    state.register_function("ValidateIPAddress", l_ValidateIPAddress);
    state.register_function("InternalCreateLobby", l_InternalCreateLobby);
    state.register_function("GetTextureDimensions", l_GetTextureDimensions);
    state.register_function("GetFrame", l_GetFrame);
    state.register_function("GetNumRootFrames", l_GetNumRootFrames);
    state.register_function("ClearFrame", l_ClearFrame);
    state.register_function("SetCursor", l_SetCursor);
    state.register_function("GetCursor", l_GetCursor);
    state.register_function("EngineStartFrontEndUI", l_EngineStartFrontEndUI);
    state.register_function("EngineStartSplashScreens", l_EngineStartSplashScreens);
    state.register_function("AddInputCapture", l_AddInputCapture);
    state.register_function("RemoveInputCapture", l_RemoveInputCapture);
    state.register_function("AnyInputCapture", l_AnyInputCapture);

    // The matchmaking client's link (M220a)
    register_gpgnet_bindings(state);
    state.register_function("GetInputCapture", l_GetInputCapture);

    // Localization globals
    state.register_function("LOC", l_LOC);
    state.register_function("LOCF", l_LOCF);

    // Preference globals
    state.register_function("GetPreference", l_GetPreference);
    state.register_function("SetPreference", l_SetPreference);
    state.register_function("SavePreferences", l_SavePreferences);
    state.register_function("DebugFacilitiesEnabled", l_DebugFacilitiesEnabled);
    state.register_function("GetOptions", l_GetOptions);

    // UI thread/coroutine globals
    state.register_function("ForkThread", l_ui_ForkThread);
    state.register_function("KillThread", l_ui_KillThread);
    state.register_function("WaitSeconds", l_ui_WaitSeconds);
    state.register_function("WaitTicks", l_ui_WaitTicks);

    // Selection↔Lua bridge globals (M137)
    state.register_function("AddOnSelectionChangedCallback", l_AddOnSelectionChangedCallback);
    state.register_function("ValidateUnitsList", l_ValidateUnitsList);
    state.register_function("SetFocusArmy", l_SetFocusArmy);
    state.register_function("GetFocusArmy", l_GetFocusArmy);
    state.register_function("GetArmyAvatars", l_GetArmyAvatars);
    state.register_function("SessionGetLocalCommandSource", l_SessionGetLocalCommandSource);
    state.register_function("GetFireState", l_GetFireState);
    state.register_function("AddToSessionExtraSelectList", l_AddToSessionExtraSelectList);
    state.register_function("RemoveFromSessionExtraSelectList", l_RemoveFromSessionExtraSelectList);
    state.register_function("ClearSessionExtraSelectList", l_ClearSessionExtraSelectList);
    state.register_function("GetScriptBit", l_GetScriptBit);
    state.register_function("GetIsPaused", l_GetIsPaused);
    state.register_function("GetIsAutoMode", l_GetIsAutoMode);
    state.register_function("GetIsSubmerged", l_GetIsSubmerged);
    state.register_function("GetIsAutoSurfaceMode", l_GetIsAutoSurfaceMode);
    state.register_function("SetPaused", l_SetPaused);
    state.register_function("SetAutoMode", l_SetAutoMode);
    state.register_function("SetAutoSurfaceMode", l_SetAutoSurfaceMode);
    state.register_function("SetFireState", l_SetFireState);
    state.register_function("ToggleFireState", l_ToggleFireState);
    state.register_function("ToggleScriptBit", l_ToggleScriptBit);
    state.register_function("GetAssistingUnitsList", l_GetAssistingUnitsList);
    state.register_function("SessionGetCommandSourceNames", l_SessionGetCommandSourceNames);
    state.register_function("GetIdleEngineers", l_GetIdleEngineers);
    state.register_function("GetIdleFactories", l_GetIdleFactories);
    state.register_function("AddConsoleOutputReciever", l_AddConsoleOutputReciever);
    state.register_function("RemoveConsoleOutputReciever", l_RemoveConsoleOutputReciever);
    state.register_function("print", l_print_user);

    // SimCallback UI→Sim bridge (M138a)

    // Command data + issuance globals (M138b)
    state.register_function("GetUnitCommandData",          l_GetUnitCommandData);
    state.register_function("GetUnitCommandDataOfUnit", l_GetUnitCommandDataOfUnit);
    state.register_function("IssueUnitCommand",            l_IssueUnitCommand);
    state.register_function("IssueUnitCommandToUnit", l_IssueUnitCommandToUnit);
    state.register_function("IssueBuildMobile", l_IssueBuildMobile);
    state.register_function("GetAttachedUnitsList",        l_GetAttachedUnitsList);
    state.register_function("ClearCommands",               l_ClearCommands);

    // Build mode / command mode globals (M139)
    state.register_function("ClearBuildTemplates",      l_ClearBuildTemplates);
    state.register_function("AddCommandFeedbackBlip",   l_AddCommandFeedbackBlip);
    state.register_function("GetUnitById", l_GetUnitById);
    state.register_function("IN_AddKeyMapTable",        l_IN_AddKeyMapTable);
    state.register_function("IN_RemoveKeyMapTable", l_IN_RemoveKeyMapTable);
    state.register_function("IN_ClearKeyMap", l_IN_ClearKeyMap);

    // Blueprint query globals (M140)
    state.register_function("EntityCategoryGetUnitList", l_ui_EntityCategoryGetUnitList);
    state.register_function("GetBlueprintIconPath",      l_GetBlueprintIconPath);

    // Category filter globals for ui_L (Phase 1 — construction panel needs these)
    state.register_function("EntityCategoryFilterOut",  l_ui_EntityCategoryFilterOut);
    state.register_function("EntityCategoryFilterDown", l_ui_EntityCategoryFilterDown);
    state.register_function("EntityCategoryContains",   l_ui_EntityCategoryContains);

    // Factory queue display globals (M140c)
    state.register_function("SetCurrentFactoryForQueueDisplay",   l_SetCurrentFactoryForQueueDisplay);
    state.register_function("PeekCurrentFactoryForQueueDisplay",  l_PeekCurrentFactoryForQueueDisplay);
    state.register_function("ClearCurrentFactoryForQueueDisplay", l_ClearCurrentFactoryForQueueDisplay);
    state.register_function("DecreaseBuildCountInQueue",          l_DecreaseBuildCountInQueue);
    state.register_function("IncreaseBuildCountInQueue", l_IncreaseBuildCountInQueue);
    state.register_function("DeleteCommand", l_DeleteCommand);

    // Order bitmap helpers (M141a)
    state.register_function("GetOrderBitmapNames", l_GetOrderBitmapNames);

    // Unit rollover info (M142a)

    // EnhancementCommon table (M142c)
    {
        lua_pushstring(L, "EnhancementCommon");
        lua_newtable(L);
        lua_pushstring(L, "GetEnhancements");
        lua_pushcfunction(L, l_GetEnhancements);
        lua_rawset(L, -3);          // table["GetEnhancements"] = cfunc
        lua_rawset(L, LUA_GLOBALSINDEX);  // _G["EnhancementCommon"] = table
    }

    // Tooltip/cursor text (M143a)
    state.register_function("StartCursorText", l_StartCursorText);

    // Beat functions (M145b)
    state.register_function("AddBeatFunction", l_AddBeatFunction);
    state.register_function("RemoveBeatFunction", l_RemoveBeatFunction);

    // Time queries (M145c)
    state.register_function("GetGameTimeSeconds", l_ui_GetGameTimeSeconds);
    state.register_function("GameTick", l_ui_GameTick);
    state.register_function("GetGameTime", l_GetGameTime);
    state.register_function("GetSimRate", l_GetSimRate);
    state.register_function("CurrentTime", l_CurrentTime);
    state.register_function("GetSystemTimeSeconds", l_GetSystemTimeSeconds);
    state.register_function("GetSystemTime", l_GetSystemTime);
    state.register_function("FormatTime", l_FormatTime);

    // Scenario info (M145c2)
    state.register_function("SessionGetScenarioInfo", l_ui_SessionGetScenarioInfo);

    // Speed/pause control (M145d)
    state.register_function("SetGameSpeed", l_SetGameSpeed);
    state.register_function("GetGameSpeed", l_GetGameSpeed);
    state.register_function("ConExecute", l_ConExecute);
    state.register_function("ConTextMatches", l_ConTextMatches);
    state.register_function("ConExecuteSave", l_ConExecuteSave);
    state.register_function("SessionRequestPause", l_SessionRequestPause);
    state.register_function("SessionResume", l_SessionResume);

    // Score screen data (M146b)
    state.register_function("IsObserver", l_IsObserver);
    state.register_function("GetArmyScore", l_GetArmyScore);

    // Escape handler / HideGameUI (M146c)
    state.register_function("EscapeHandler", l_EscapeHandler);
    state.register_function("SetEscapeHandler", l_SetEscapeHandler);
    state.register_function("HideGameUI", l_HideGameUI);

    // Exit/return (M146d)
    state.register_function("ExitGame", l_ExitGame);
    state.register_function("SessionIsGameOver", l_SessionIsGameOver);
    state.register_function("SessionEndGame", l_SessionEndGame);
    state.register_function("ReturnToLobby", l_ReturnToLobby);
    state.register_function("ExitApplication", l_ExitApplication);

    // FrontEndData cross-state store (M147c)
    state.register_function("GetFrontEndData", l_GetFrontEndData);
    state.register_function("SetFrontEndData", l_SetFrontEndData);

    // HasCommandLineArg (M147d)
    state.register_function("HasCommandLineArg", l_HasCommandLineArg);

    state.register_function("GetCommandLineArg", l_GetCommandLineArg);

    // MATH_Lerp is a core function: register_core_bindings (sim_bindings.cpp)

    // Map preview stub (M148d)
    state.register_function("MapPreview", l_MapPreview);

    // Sound(table) — identity constructor used by FA for sound descriptors
    state.register_function("Sound", [](lua_State* L) -> int {
        lua_pushvalue(L, 1);
        return 1;
    });

    // Audio globals (M147b)
    state.register_function("PlaySound", l_PlaySound);
    state.register_function("StopSound", l_StopSound);
    state.register_function("PlayVoice", l_PlayVoice);
    state.register_function("PlayTutorialVO", l_PlayTutorialVO);
    state.register_function("SoundIsPrepared", l_SoundIsPrepared);
    state.register_function("StartSound", l_StartSound);
    state.register_function("PauseSound", l_PauseSound);
    state.register_function("PauseVoice", l_PauseVoice);
    state.register_function("EnableWorldSounds", l_EnableWorldSounds);
    state.register_function("DisableWorldSounds", l_DisableWorldSounds);
    state.register_function("StopAllSounds", l_StopAllSounds);
    state.register_function("SetVolume", l_SetVolume);
    state.register_function("GetVolume", l_GetVolume);
    state.register_function("WaitFor", l_ui_WaitFor);
    state.register_function("AudioSetLanguage", l_AudioSetLanguage);
    state.register_function("HasLocalizedVO", l_HasLocalizedVO);

    // Prefs table (M149a)
    {
        lua_pushstring(L, "Prefs");
        lua_newtable(L);
        lua_pushstring(L, "GetFromCurrentProfile");
        lua_pushcfunction(L, l_GetFromCurrentProfile);
        lua_rawset(L, -3);
        lua_pushstring(L, "SetToCurrentProfile");
        lua_pushcfunction(L, l_SetToCurrentProfile);
        lua_rawset(L, -3);
        lua_rawset(L, LUA_GLOBALSINDEX);
    }

    // UIUtil table — skin and layout (M149b, M149d)
    {
        // Create or get existing UIUtil table
        lua_pushstring(L, "UIUtil");
        lua_rawget(L, LUA_GLOBALSINDEX);
        if (!lua_istable(L, -1)) {
            lua_pop(L, 1);
            lua_newtable(L);
        }
        lua_pushstring(L, "SetCurrentSkin");
        lua_pushcfunction(L, l_SetCurrentSkin);
        lua_rawset(L, -3);
        lua_pushstring(L, "GetCurrentSkin");
        lua_pushcfunction(L, l_GetCurrentSkin);
        lua_rawset(L, -3);
        lua_pushstring(L, "SetLayoutPreference");
        lua_pushcfunction(L, l_SetLayoutPreference);
        lua_rawset(L, -3);
        lua_pushstring(L, "GetLayoutPreference");
        lua_pushcfunction(L, l_GetLayoutPreference);
        lua_rawset(L, -3);
        lua_pushstring(L, "UIUtil");
        lua_pushvalue(L, -2);
        lua_rawset(L, LUA_GLOBALSINDEX);
        lua_pop(L, 1); // pop the table
    }

    // Key bindings (M149c)
    state.register_function("GetKeyBindings", l_GetKeyBindings);
    state.register_function("SetKeyBinding", l_SetKeyBinding);

    // Chat stubs (M151a-b)
    state.register_function("RegisterChatFunc", l_RegisterChatFunc);
    state.register_function("SessionSendChatMessage", l_SessionSendChatMessage);
    state.register_function("SendSystemMessage", l_SendSystemMessage);
    state.register_function("GetChatHistory", l_GetChatHistory);
    state.register_function("GetSessionClients", l_GetSessionClients);
    state.register_function("SessionIsMultiplayer", l_SessionIsMultiplayer);
    state.register_function("SessionIsObservingAllowed", l_SessionIsObservingAllowed);
    state.register_function("SessionIsBeingRecorded", l_SessionIsBeingRecorded);
    state.register_function("SessionCanRestart", l_SessionCanRestart);
    state.register_function("RestartSession", l_RestartSession);
    state.register_function("EjectSessionClient", l_EjectSessionClient);

    // Engine state queries (M144c)
    state.register_function("GetCurrentUIState", l_GetCurrentUIState);
    state.register_function("WorldIsLoading", l_WorldIsLoading);
    state.register_function("SessionIsActive", l_ui_SessionIsActive);
    state.register_function("WorldIsPlaying", l_WorldIsPlaying);
    state.register_function("GameTime", l_GameTime);
    state.register_function("SessionIsPaused", l_SessionIsPaused);
    state.register_function("MapBorderClear", l_MapBorderClear);
    state.register_function("MapBorderAdd", l_MapBorderAdd);
    state.register_function("LaunchSinglePlayerSession", l_LaunchSinglePlayerSession);
    state.register_function("StartFrontEndUI", l_StartFrontEndUI);

    // Cache the LazyVar.Create function in registry for fast access.
    // We import /lua/lazyvar.lua and grab its Create function.
    int top = lua_gettop(L);
    lua_pushstring(L, "import");
    lua_rawget(L, LUA_GLOBALSINDEX);
    if (lua_isfunction(L, -1)) {
        lua_pushstring(L, "/lua/lazyvar.lua");
        if (lua_pcall(L, 1, 1, 0) == 0 && lua_istable(L, -1)) {
            lua_pushstring(L, "Create");
            lua_rawget(L, -2);
            if (lua_isfunction(L, -1)) {
                lua_pushstring(L, "__osc_lazyvar_create");
                lua_pushvalue(L, -2);
                lua_rawset(L, LUA_REGISTRYINDEX);
                spdlog::info("Cached LazyVar.Create in registry");
            }
            lua_pop(L, 1); // Create function
        } else {
            if (lua_isstring(L, -1))
                spdlog::warn("LazyVar import failed: {}", lua_tostring(L, -1));
        }
    }
    lua_settop(L, top);

    // Create the root frame (GetFrame(0)) — a UIControl with frame_methods metatable
    {
        u32 id = registry.create();
        auto* root_ctrl = registry.get(id);
        if (root_ctrl) {
            // Create a Lua table for the root frame
            lua_newtable(L);

            // Set _c_object
            sim::push_key(L, sim::LuaKey::CObject);
            lua_pushlightuserdata(L, root_ctrl);
            lua_rawset(L, -3);

            // Set metatable to moho.frame_methods (which inherits control_methods)
            lua_getglobal(L, "moho");
            if (lua_istable(L, -1)) {
                lua_pushstring(L, "frame_methods");
                lua_rawget(L, -2);
                if (lua_istable(L, -1)) {
                    // Create metatable with __index = frame_methods
                    lua_newtable(L); // mt
                    lua_pushstring(L, "__index");
                    lua_pushvalue(L, -3); // frame_methods
                    lua_rawset(L, -3);    // mt.__index = frame_methods
                    lua_setmetatable(L, -4); // setmetatable(frame_table, mt)
                }
                lua_pop(L, 1); // frame_methods
            }
            lua_pop(L, 1); // moho

            // Store Lua table ref on the control
            lua_pushvalue(L, -1);
            int ref = luaL_ref(L, LUA_REGISTRYINDEX);
            root_ctrl->set_lua_table_ref(ref);
            root_ctrl->set_name("RootFrame");

            // Create LazyVars on the frame table
            create_lazyvar(L, -1, "Left");
            create_lazyvar(L, -1, "Top");
            create_lazyvar(L, -1, "Right");
            create_lazyvar(L, -1, "Bottom");
            create_lazyvar(L, -1, "Width");
            create_lazyvar(L, -1, "Height");
            create_lazyvar(L, -1, "Depth");
            // The module they were made with (see renew_root_lazyvars)
            lua_pushstring(L, "__osc_root_lazyvar_create");
            push_lazyvar_create(L);
            lua_rawset(L, LUA_REGISTRYINDEX);

            // Store in registry as __osc_root_frame
            lua_pushstring(L, "__osc_root_frame");
            lua_pushvalue(L, -2);
            lua_rawset(L, LUA_REGISTRYINDEX);

            lua_pop(L, 1); // pop frame table

            spdlog::info("Created root frame (GetFrame(0)) as UIControl #{}", id);
        }
    }

    spdlog::info("Registered UI bindings ({} controls available)",
                 registry.count());
}
} // namespace osc::lua
