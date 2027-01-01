// Weapons: moho.weapon_methods.
// Split out of moho_bindings.cpp by class (M191 step 2); what the files
// share is declared in lua/moho_bindings_internal.hpp.

#include "lua/moho_bindings.hpp"
#include "lua/moho_bindings_internal.hpp"
#include "lua/lua_stubs.hpp"
#include "core/dmath.hpp"
#include "sim/blueprint_categories.hpp"
#include "lua/category_utils.hpp"
#include "video/video_decoder.hpp"
#include "map/scmap_parser.hpp"
#include "lua/factory_queue.hpp"
#include "lua/order_helpers.hpp"
#include "lua/lua_state.hpp"
#include "lua/sim_bindings.hpp"
#include "sim/army_brain.hpp"
#include "sim/build_placement.hpp"
#include "sim/bone_data.hpp"
#include "sim/collision.hpp"
#include "sim/entity.hpp"
#include "sim/entity_registry.hpp"
#include "sim/ieffect.hpp"
#include "sim/manipulator.hpp"
#include "core/test_status.hpp"
#include "sim/category_expr.hpp"
#include "sim/prop.hpp"
#include "sim/prop_script.hpp"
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
#include "lua/sim_sync.hpp"
#include <algorithm>
#include <cctype>
#include <map>
#include <chrono>
#include <cmath>
#include <cstring>
#include <optional>
#include <set>
#include <sstream>
#include <string_view>
#include <vector>
#include <spdlog/spdlog.h>
#include <lua.h>
#include <lauxlib.h>

#include <utility>

extern "C" {
#include <lua.h>
#include <lauxlib.h>
}

namespace osc::lua {

static sim::Unit* check_weapon_unit(lua_State* L, int idx = 1) {
    void* c_unit = nullptr;
    const unsigned int flags = lua_get_cobject(L, idx, nullptr, nullptr, &c_unit);
    return (flags & LUA_COBJECT_CUNIT) ? static_cast<sim::Unit*>(c_unit) : nullptr;
}

/// Moho's UnitWeapon::SetTarget lists the weapon's unit among its new target's shooters at once.
static void target_changed(lua_State* L, sim::Weapon& w, const sim::Weapon::TargetMark& previous,
                           int idx = 1) {
    auto* sim = get_sim(L);
    sim::Unit* u = check_weapon_unit(L, idx);
    if (sim && u) {
        w.script_target_changed(*u, sim->entity_registry(), L, previous, sim);
    }
}

/// UnitWeapon::SetTarget's MaintainTargetBlip, ahead of its PickNewTargetAimSpot.
static void keep_target_blip(lua_State* L, sim::Weapon& w, int idx = 1) {
    auto* sim = get_sim(L);
    sim::Unit* u = check_weapon_unit(L, idx);
    if (sim && u) {
        w.keep_target_blip(*u, sim->entity_registry(), sim);
    }
}

/// weapon:PlaySound(sound) -- a one-shot at the weapon's unit
static int weapon_PlaySound(lua_State* L) {
    auto* unit = check_weapon_unit(L);
    if (!unit || unit->destroyed()) return 0;

    const char* bank_p = nullptr;
    const char* cue_p = nullptr;
    const char* lod_p = nullptr;
    size_t bank_len = 0;
    size_t cue_len = 0;
    size_t lod_len = 0;
    if (lua_read_sound_table(L, 2, &bank_p, &bank_len, &cue_p, &cue_len, &lod_p, &lod_len)) {
        request_world_sound(L, *unit, std::string_view(bank_p, bank_len),
                            std::string_view(cue_p, cue_len), std::string_view(lod_p, lod_len));
        return 0;
    }
    std::string bank, cue, lod;
    if (!extract_sound_table(L, 2, bank, cue, &lod)) return 0;
    request_world_sound(L, *unit, bank, cue, lod);
    return 0;
}

// ====================================================================
// weapon_methods — real implementations
// ====================================================================

static int weapon_GetBlueprint(lua_State* L) {
    auto* w = check_weapon(L);
    if (!w || w->blueprint_ref < 0) { lua_pushnil(L); return 1; }
    lua_rawgeti(L, LUA_REGISTRYINDEX, w->blueprint_ref);
    return 1;
}

static int weapon_GetCurrentTarget(lua_State* L) {
    auto* w = check_weapon(L);
    auto* sim = get_sim(L);
    if (!w || !sim) {
        lua_pushnil(L);
        return 1;
    }
    if (w->held_blip(sim->entity_registry())) {
        sim->push_blip(L, w->target_blip);
        return 1;
    }
    if (!w->target_entity_id) {
        lua_pushnil(L);
        return 1;
    }
    auto* target = sim->entity_registry().find(w->target_entity_id);
    if (!target || target->destroyed() || target->lua_table_ref() < 0) {
        lua_pushnil(L);
        return 1;
    }
    lua_rawgeti(L, LUA_REGISTRYINDEX, target->lua_table_ref());
    return 1;
}

// Where it aims (Moho's GetTargetPosGun): on a unit, its aim spot.
static int weapon_GetCurrentTargetPos(lua_State* L) {
    auto* w = check_weapon(L);
    auto* sim = get_sim(L);
    auto at = w && sim ? w->target_point(sim->entity_registry()) : std::nullopt;
    if (!at) { lua_pushnil(L); return 1; }
    if (const sim::ReconBlip* blip = w->held_blip(sim->entity_registry())) {
        at = sim->blip_target_point(*blip, w->current_aim_spot());
    } else if (w->target_entity_id) {
        const auto* target = sim->entity_registry().find(w->target_entity_id);
        if (target && target->is_unit())
            at = static_cast<const sim::Unit*>(target)->target_point(w->current_aim_spot());
    }
    push_vector3(L, *at);
    return 1;
}

static int weapon_WeaponHasTarget(lua_State* L) {
    auto* w = check_weapon(L);
    lua_pushboolean(L, w && (w->has_target() || w->target_held));
    return 1;
}

// Moho's firing condition (a target, enabled, the unit not Busy, ...), not
// the fire clock: retail's reload state asks it while its unit is Busy.
static int weapon_CanFire(lua_State* L) {
    auto* w = check_weapon(L);
    auto* sim = get_sim(L);
    bool can = false;
    if (w && sim) {
        auto* owner = sim->entity_registry().find(w->owner_entity_id);
        if (owner && !owner->destroyed() && owner->is_unit()) {
            auto& unit = static_cast<sim::Unit&>(*owner);
            unit.run_waiting_manipulators();
            can = w->can_fire(unit, sim->entity_registry(), sim);
        }
    }
    lua_pushboolean(L, can);
    return 1;
}

static int weapon_SetEnabled(lua_State* L) {
    auto* w = check_weapon(L);
    if (w) w->enabled = lua_toboolean(L, 2) != 0;
    return 0;
}

static int weapon_GetMaxRadius(lua_State* L) {
    auto* w = check_weapon(L);
    lua_pushnumber(L, w ? w->max_range : 0);
    return 1;
}

static int weapon_GetMinRadius(lua_State* L) {
    auto* w = check_weapon(L);
    lua_pushnumber(L, w ? w->min_range : 0);
    return 1;
}

// weapon:SetTargetEntity(unit): its target now if it can attack it, a target point picked on
// it (Moho's CAiTarget::UpdateTarget), then the aim's if it is a new one (UnitWeapon::SetTarget).
static int weapon_SetTargetEntity(lua_State* L) {
    auto* w = check_weapon(L);
    if (!w) return 0;
    auto* target = check_entity(L, 2);
    auto* sim = get_sim(L);
    if (!target || target->destroyed() || !target->is_unit() ||
        !w->can_attack(*target, sim, sim ? &sim->entity_registry().sim_random() : nullptr)) {
        return 0;
    }
    const sim::Weapon::TargetMark previous = w->target_mark();
    if (sim) {
        const auto& unit = static_cast<const sim::Unit&>(*target);
        (void)unit.pick_target_point(sim->entity_registry().sim_random());
    }
    w->set_target_entity(target->entity_id());
    keep_target_blip(L, *w);
    if (sim && w->aim_spot_target != w->target_key()) {
        w->pick_aim_spot(sim->entity_registry(), sim);
    }
    target_changed(L, *w, previous);
    return 0;
}

static int weapon_ResetTarget(lua_State* L) {
    auto* w = check_weapon(L);
    if (w) {
        const sim::Weapon::TargetMark previous = w->target_mark();
        w->set_target_entity(sim::EntityId());
        target_changed(L, *w, previous);
    }
    return 0;
}

static int weapon_GetFireClockPct(lua_State* L) {
    auto* w = check_weapon(L);
    if (!w) { lua_pushnumber(L, 1); return 1; }
    const f64 pct = 1.0 - static_cast<f64>(w->fire_clock) / w->fire_period();
    lua_pushnumber(L, std::clamp(pct, 0.0, 1.0));
    return 1;
}

static int weapon_ChangeMaxRadius(lua_State* L) {
    auto* w = check_weapon(L);
    if (w) w->max_range = static_cast<f32>(luaL_checknumber(L, 2));
    return 0;
}

static int weapon_ChangeMinRadius(lua_State* L) {
    auto* w = check_weapon(L);
    if (w) w->min_range = static_cast<f32>(luaL_checknumber(L, 2));
    return 0;
}

static int weapon_ChangeDamage(lua_State* L) {
    auto* w = check_weapon(L);
    if (w) w->damage = static_cast<f32>(luaL_checknumber(L, 2));
    return 0;
}

static int weapon_ChangeRateOfFire(lua_State* L) {
    auto* w = check_weapon(L);
    if (w) w->rate_of_fire = static_cast<f32>(luaL_checknumber(L, 2));
    return 0;
}

// CreateProjectile — weapon creates a projectile entity and returns its Lua table.
// FA calls this from the weapon state machine; for M10 we already create projectiles
// in C++ auto-fire, but this allows Lua to manually create them too.
static int weapon_CreateProjectile(lua_State* L) {
    void* c_obj = nullptr;
    void* c_unit = nullptr;
    const unsigned int flags = lua_get_cobject(L, 1, &c_obj, nullptr, &c_unit);
    auto* w = ((flags & LUA_COBJECT_OBJ) && sim::Weapon::is_live_instance(c_obj))
                  ? static_cast<sim::Weapon*>(c_obj)
                  : nullptr;
    auto* unit = (flags & LUA_COBJECT_CUNIT) ? static_cast<sim::Unit*>(c_unit) : nullptr;
    // Allow firing during the unit's death tick while it awaits end-of-tick deletion.
    if (!w || !unit) {
        lua_pushnil(L);
        return 1;
    }

    auto* sim = get_sim(L);
    if (!sim) { lua_pushnil(L); return 1; }

    // From the muzzle bone the script names (retail's CreateProjectileAtMuzzle
    // passes it), else the weapon's own first muzzle, else the unit.
    i32 bone = -1;
    if (!lua_isnoneornil(L, 2)) bone = resolve_bone_index(unit, L, 2);
    else if (!w->muzzle_bone_name.empty() && unit->bone_data())
        bone = unit->bone_data()->find_bone(w->muzzle_bone_name.str());
    sim::Vector3 spawn = unit->position();
    std::optional<sim::Quaternion> muzzle;
    if (bone >= 0) {
        const auto* bd = unit->bone_data();
        if (bd && bd->is_valid(bone)) {
            const sim::BonePose pose = unit->bone_world_transform(bone);
            spawn = pose.position;
            muzzle = pose.rotation;
        } else {
            spawn = unit->pending_position();
            if (bd) muzzle = unit->pending_orientation();
        }
    }

    const sim::Entity* target = nullptr;
    if (w->target_entity_id) {
        target = sim->entity_registry().find(w->target_entity_id);
        if (target && target->destroyed()) target = nullptr;
    }
    auto* proj =
        w->launch(*unit, spawn, target, sim->entity_registry(), L, under_water(sim, spawn), muzzle);
    if (!proj || proj->lua_table_ref() < 0) {
        lua_pushnil(L);
        return 1;
    }
    lua_rawgeti(L, LUA_REGISTRYINDEX, proj->lua_table_ref());
    return 1;
}

static int weapon_SetFiringRandomness(lua_State* L) {
    auto* w = check_weapon(L);
    if (w) w->firing_randomness = static_cast<f32>(lua_tonumber(L, 2));
    return 0;
}

static int weapon_GetFiringRandomness(lua_State* L) {
    auto* w = check_weapon(L);
    lua_pushnumber(L, w ? w->firing_randomness : 0);
    return 1;
}

static int weapon_SetFireTargetLayerCaps(lua_State* L) {
    auto* w = check_weapon(L);
    if (!w) return 0;
    if (lua_type(L, 2) != LUA_TSTRING) {
        w->fire_target_layer_caps = 0xFF; // no string → reset to all layers
        return 0;
    }
    w->fire_target_layer_caps = sim::parse_layer_caps(lua_tostring(L, 2));
    return 0;
}

static int weapon_ChangeDamageRadius(lua_State* L) {
    auto* w = check_weapon(L);
    if (w) w->damage_radius = static_cast<f32>(luaL_checknumber(L, 2));
    return 0;
}

static int weapon_ChangeDamageType(lua_State* L) {
    auto* w = check_weapon(L);
    if (!w) return 0;
    if (lua_type(L, 2) == LUA_TSTRING)
        w->damage_type = lua_tostring(L, 2);
    return 0;
}

static int weapon_ChangeMaxHeightDiff(lua_State* L) {
    auto* w = check_weapon(L);
    if (w) w->max_height_diff = static_cast<f32>(luaL_checknumber(L, 2));
    return 0;
}

static int weapon_ChangeFiringTolerance(lua_State* L) {
    auto* w = check_weapon(L);
    if (w) w->firing_tolerance = static_cast<f32>(luaL_checknumber(L, 2));
    return 0;
}

static int weapon_ChangeProjectileBlueprint(lua_State* L) {
    auto* w = check_weapon(L);
    if (!w) return 0;
    if (lua_type(L, 2) == LUA_TSTRING)
        w->projectile_bp_id = lua_tostring(L, 2);
    return 0;
}

static int weapon_SetOnTransport(lua_State* L) {
    auto* w = check_weapon(L);
    if (w) w->enabled = !(lua_toboolean(L, 2) != 0);
    return 0;
}

// --- Weapon targeting + control ---

static int weapon_GetProjectileBlueprint(lua_State* L) {
    auto* w = check_weapon(L);
    if (!w || !blueprints::push_blueprint(L, w->projectile_bp_id.str())) lua_pushnil(L);
    return 1;
}

/// SetTargetGround(position): aim at a point on the ground.
static int weapon_SetTargetGround(lua_State* L) {
    auto* w = check_weapon(L);
    if (!w || !lua_istable(L, 2)) return 0;
    lua_rawgeti(L, 2, 1);
    lua_rawgeti(L, 2, 2);
    lua_rawgeti(L, 2, 3);
    const sim::Vector3 at{static_cast<f32>(lua_tonumber(L, -3)),
                          static_cast<f32>(lua_tonumber(L, -2)),
                          static_cast<f32>(lua_tonumber(L, -1))};
    lua_pop(L, 3);
    auto* sim = get_sim(L);
    if (!w->can_attack_ground(at, sim ? sim->terrain() : nullptr)) {
        return 0;
    }
    const sim::Weapon::TargetMark previous = w->target_mark();
    w->set_target_ground(at);
    target_changed(L, *w, previous);
    return 0;
}

// weapon:SetFireControl(label): the aim controller of that label gates
// firing (OnTarget) instead of the first one created.
static int weapon_SetFireControl(lua_State* L) {
    auto* w = check_weapon(L);
    if (w) w->fire_control_label = lua_type(L, 2) == LUA_TSTRING ? lua_tostring(L, 2) : "";
    return 0;
}

// weapon:IsFireControl(label): whether that aim controller gates firing.
static int weapon_IsFireControl(lua_State* L) {
    void* c_obj = nullptr;
    void* c_unit = nullptr;
    const unsigned int flags = lua_get_cobject(L, 1, &c_obj, nullptr, &c_unit);
    auto* w = ((flags & LUA_COBJECT_OBJ) && sim::Weapon::is_live_instance(c_obj))
                  ? static_cast<sim::Weapon*>(c_obj)
                  : nullptr;
    bool is = false;
    if (w && lua_type(L, 2) == LUA_TSTRING) {
        const auto* unit =
            (flags & LUA_COBJECT_CUNIT) ? static_cast<const sim::Unit*>(c_unit) : nullptr;
        const sim::AimManipulator* aim = unit ? w->fire_control(*unit) : nullptr;
        is = aim && aim->label() == lua_tostring(L, 2);
    }
    lua_pushboolean(L, is ? 1 : 0);
    return 1;
}

// weapon:TransferTarget(other): `other` takes this one's target, ground
// or unit, picks its own aim spot on it and counts its shots afresh
// (Moho's cfunc_UnitWeaponTransferTarget).
static int weapon_TransferTarget(lua_State* L) {
    auto* src = check_weapon(L);
    auto* dst = check_weapon(L, 2);
    auto* sim = get_sim(L);
    if (!src || !dst) return 0;
    const sim::Weapon::TargetMark previous = dst->target_mark();
    if (!src->target_entity_id && src->has_ground_target) {
        dst->set_target_ground(src->ground_target);
    } else {
        dst->set_target_entity(src->target_entity_id, src->target_blip);
    }
    dst->shots_at_target = 0;
    keep_target_blip(L, *dst, 2);
    if (sim) dst->pick_aim_spot(sim->entity_registry(), sim);
    target_changed(L, *dst, previous, 2);
    return 0;
}

// weapon:SetTargetingPriorities({category, ...}): compiled now, as Moho
// copies them (FAF clears the table it passes right after the call).
static int weapon_SetTargetingPriorities(lua_State* L) {
    auto* w = check_weapon(L);
    if (!w) return 0;
    std::vector<sim::CategoryExpr> priorities;
    if (lua_istable(L, 2)) {
        for (int i = 1;; ++i) {
            lua_rawgeti(L, 2, i);
            if (lua_isnil(L, -1)) {
                lua_pop(L, 1);
                break;
            }
            sim::CategoryExpr priority = lua_type(L, -1) == LUA_TSTRING
                                             ? sim::parse_category_list(lua_tostring(L, -1))
                                             : sim::compile_category(L, -1);
            lua_pop(L, 1);
            if (!priority.empty()) priorities.push_back(std::move(priority));
        }
    }
    w->target_priorities = sim::CategoryList(std::move(priorities));
    w->note_target_priorities_changed();
    return 0;
}

static int weapon_SetWeaponPriorities(lua_State* L) {
    auto* w = check_weapon(L);
    if (!w) return 0;
    if (w->weapon_priorities_ref >= 0)
        luaL_unref(L, LUA_REGISTRYINDEX, w->weapon_priorities_ref);
    if (lua_istable(L, 2)) {
        lua_pushvalue(L, 2);
        w->weapon_priorities_ref = luaL_ref(L, LUA_REGISTRYINDEX);
    } else {
        w->weapon_priorities_ref = -2;
    }
    return 0;
}

// ---- M51: weapon fire + control bindings ----

// weapon:FireWeapon() — trigger weapon fire cycle
static int weapon_FireWeapon(lua_State* L) {
    auto* w = check_weapon(L);
    if (!w) { lua_pushboolean(L, 0); return 1; }
    auto* sim = get_sim(L);
    if (!sim) { lua_pushboolean(L, 0); return 1; }
    auto* owner = sim->entity_registry().find(w->owner_entity_id);
    if (!owner || owner->destroyed() || !owner->is_unit()) {
        lua_pushboolean(L, 0); return 1;
    }
    auto& unit = static_cast<sim::Unit&>(*owner);
    // A stunned unit's weapons don't fire (Moho's UnitWeapon::Fire).
    if (unit.is_stunned()) {
        lua_pushboolean(L, 0);
        return 1;
    }
    // Each shot counts toward a ground attack's AttackGroundTries, as
    // Moho's FireWeapon counts it.
    ++w->shots_at_target;
    // A weapon its script fires hears OnFire, as the fire clock would give
    // it (the Othuy's beam fires this way); the engine fires the rest.
    if (w->fires_through_script() && w->lua_table_ref >= 0) {
        lua_pushstring(L, "OnFire");
        lua_gettable(L, 1);
        bool fired = false;
        if (lua_isfunction(L, -1)) {
            lua_pushvalue(L, 1);
            fired = lua_pcall(L, 1, 0, 0) == 0;
            if (!fired) {
                spdlog::warn("FireWeapon OnFire error: {}", lua_tostring(L, -1));
                lua_pop(L, 1);
            }
        } else {
            lua_pop(L, 1);
        }
        lua_pushboolean(L, fired ? 1 : 0);
        return 1;
    }
    bool fired = w->try_fire(unit, sim->entity_registry(), L, sim);
    lua_pushboolean(L, fired ? 1 : 0);
    return 1;
}

// weapon:DoInstaHit(target_bone, target_entity, damage_amount, [damage_type])
// Applies damage directly to target without projectile
static int weapon_DoInstaHit(lua_State* L) {
    auto* w = check_weapon(L);
    if (!w) return 0;
    // arg2 = target bone (string, ignored)
    // arg3 = target entity (table with _c_object)
    // arg4 = damage amount (number, optional — defaults to weapon damage)
    // FA actually calls: DoInstaHit(self, 0, target, damageAmount, damageTable)
    // Find the entity argument (first table arg after self)
    int target_idx = 0;
    for (int i = 2; i <= lua_gettop(L); ++i) {
        if (lua_istable(L, i)) {
            lua_pushstring(L, "_c_object");
            lua_rawget(L, i);
            if (lua_isuserdata(L, -1)) {
                target_idx = i;
                lua_pop(L, 1);
                break;
            }
            lua_pop(L, 1);
        }
    }
    if (target_idx == 0) return 0;

    auto* target_e = check_entity(L, target_idx);
    if (!target_e || target_e->destroyed()) return 0;

    f32 amount = w->damage;
    // Check if there's a number after the target table for damage amount
    if (target_idx + 1 <= lua_gettop(L) && lua_isnumber(L, target_idx + 1))
        amount = static_cast<f32>(lua_tonumber(L, target_idx + 1));

    if (amount <= 0) return 0;

    // Apply armor multiplier if target is a unit
    auto* sim = get_sim(L);
    if (sim && target_e->is_unit()) {
        auto* target_unit = static_cast<sim::Unit*>(target_e);
        amount *= sim->armor_definition().get_multiplier(
            target_unit->armor_type(), w->damage_type);
        if (amount <= 0) return 0;
    }

    // Call OnDamage on target
    lua_pushstring(L, "OnDamage");
    lua_gettable(L, target_idx);
    if (lua_isfunction(L, -1)) {
        lua_pushvalue(L, target_idx); // self
        // Find instigator (owner unit)
        if (sim) {
            auto* owner = sim->entity_registry().find(w->owner_entity_id);
            if (owner && owner->lua_table_ref() >= 0) {
                lua_rawgeti(L, LUA_REGISTRYINDEX, owner->lua_table_ref());
            } else {
                lua_pushnil(L);
            }
        } else {
            lua_pushnil(L);
        }
        lua_pushnumber(L, amount);
        lua_pushnil(L); // vector (unused)
        lua_pushstring(L, w->damage_type.c_str());
        if (lua_pcall(L, 5, 0, 0) != 0) { lua_pop(L, 1); }
    } else {
        lua_pop(L, 1);
        // Fallback: direct HP reduction
        target_e->set_health(target_e->health() - amount);
    }
    return 0;
}

// weapon:SetValidTargetsForCurrentLayer(layer)
// Sets fire_target_layer_caps from the weapon blueprint's FireTargetLayerCapsTable
static int weapon_SetValidTargetsForCurrentLayer(lua_State* L) {
    auto* w = check_weapon(L);
    if (!w) return 0;
    // arg2 = layer string (e.g. "Land", "Water")
    const char* layer = (lua_type(L, 2) == LUA_TSTRING) ? lua_tostring(L, 2) : nullptr;
    if (!layer) return 0;

    // Look up bp.FireTargetLayerCapsTable[layer]
    if (w->blueprint_ref >= 0) {
        lua_rawgeti(L, LUA_REGISTRYINDEX, w->blueprint_ref);
        lua_pushstring(L, "FireTargetLayerCapsTable");
        lua_rawget(L, -2);
        if (lua_istable(L, -1)) {
            lua_pushstring(L, layer);
            lua_rawget(L, -2);
            if (lua_type(L, -1) == LUA_TSTRING) {
                w->fire_target_layer_caps = sim::parse_layer_caps(lua_tostring(L, -1));
            }
            lua_pop(L, 1);
        }
        lua_pop(L, 2); // FireTargetLayerCapsTable + bp table
    }
    return 0;
}

// weapon:BeenDestroyed() — returns true if weapon's owner unit is destroyed
static int weapon_BeenDestroyed(lua_State* L) {
    auto* w = check_weapon(L);
    if (!w) { lua_pushboolean(L, 1); return 1; }
    auto* sim = get_sim(L);
    if (!sim) { lua_pushboolean(L, 1); return 1; }
    auto* owner = sim->entity_registry().find(w->owner_entity_id);
    lua_pushboolean(L, (!owner || owner->destroyed()) ? 1 : 0);
    return 1;
}

// clang-format off
const MethodEntry weapon_methods[] = {
    // Real implementations
    {"GetBlueprint",                weapon_GetBlueprint},
    {"GetCurrentTarget",            weapon_GetCurrentTarget},
    {"GetCurrentTargetPos",         weapon_GetCurrentTargetPos},
    {"WeaponHasTarget",             weapon_WeaponHasTarget},
    {"CanFire",                     weapon_CanFire},
    {"SetEnabled",                  weapon_SetEnabled},
    {"GetMaxRadius",                weapon_GetMaxRadius},
    {"GetMinRadius",                weapon_GetMinRadius},
    {"SetTargetEntity",             weapon_SetTargetEntity},
    {"ResetTarget",                 weapon_ResetTarget},
    {"GetFireClockPct",             weapon_GetFireClockPct},
    {"ChangeMaxRadius",             weapon_ChangeMaxRadius},
    {"ChangeMinRadius",             weapon_ChangeMinRadius},
    {"ChangeDamage",                weapon_ChangeDamage},
    {"ChangeRateOfFire",            weapon_ChangeRateOfFire},
    {"CreateProjectile",            weapon_CreateProjectile},
    // Stubs (still needed by FA Lua but not critical for M10)
    {"GetProjectileBlueprint",      weapon_GetProjectileBlueprint},
    {"FireWeapon",                  weapon_FireWeapon},
    {"DoInstaHit",                  weapon_DoInstaHit},
    {"SetTargetGround",             weapon_SetTargetGround},
    {"SetTargetingPriorities",      weapon_SetTargetingPriorities},
    {"TransferTarget",              weapon_TransferTarget},
    {"SetFireControl",              weapon_SetFireControl},
    {"IsFireControl",               weapon_IsFireControl},
    {"SetFiringRandomness",         weapon_SetFiringRandomness},
    {"GetFiringRandomness",         weapon_GetFiringRandomness},
    {"SetFireTargetLayerCaps",      weapon_SetFireTargetLayerCaps},
    {"ChangeDamageRadius",          weapon_ChangeDamageRadius},
    {"ChangeDamageType",            weapon_ChangeDamageType},
    {"ChangeMaxHeightDiff",         weapon_ChangeMaxHeightDiff},
    {"ChangeFiringTolerance",       weapon_ChangeFiringTolerance},
    {"ChangeProjectileBlueprint",   weapon_ChangeProjectileBlueprint},
    {"BeenDestroyed",               weapon_BeenDestroyed},
    {"PlaySound",                   weapon_PlaySound},
    {"SetValidTargetsForCurrentLayer", weapon_SetValidTargetsForCurrentLayer},
    {"SetWeaponPriorities",         weapon_SetWeaponPriorities},
    {"SetOnTransport",              weapon_SetOnTransport},
    {nullptr, nullptr},
};
// clang-format on

} // namespace osc::lua
