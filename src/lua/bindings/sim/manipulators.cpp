// Manipulators: rotators, animators, aim controllers, sliders and the rest.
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

// entity:CreateProjectile(bp, dx, dy, dz) -> projectile Lua table
// Creates a projectile at entity position with optional velocity direction
// --- Base manipulator methods ---

static sim::ThreadManager* thread_manager(lua_State* L) {
    lua_pushstring(L, "osc_thread_mgr");
    lua_rawget(L, LUA_REGISTRYINDEX);
    auto* mgr =
        lua_isuserdata(L, -1) ? static_cast<sim::ThreadManager*>(lua_touserdata(L, -1)) : nullptr;
    lua_pop(L, 1);
    return mgr;
}

static void wake_waiter(lua_State* L, sim::Manipulator& m) {
    if (!m.has_waiting_thread()) {
        return;
    }
    if (auto* mgr = thread_manager(L)) {
        auto* ss = get_sim(L);
        u32 tick = ss ? ss->tick_count() : 0;
        mgr->wake(m, tick);
    }
    m.clear_waiting_thread();
}

// Moho's setters signal the manipulator's event as they set it (CTaskEvent::EventSetSignaled).
static void signal_now(lua_State* L, sim::Manipulator* m) {
    if (m && m->is_done()) {
        wake_waiter(L, *m);
    }
}

static int manip_Destroy(lua_State* L) {
    if (!lua_istable(L, 1)) return 0;
    // Its handle reads as gone at once (IsDestroyed), not only once its
    // unit's next step frees it.
    lua_pushhostkey(L, LUA_HOSTKEY_DESTROYED, "_destroyed");
    lua_pushboolean(L, 1);
    lua_rawset(L, 1);
    auto* m = static_cast<sim::Manipulator*>(osc_rawget_cobject(L, 1));
    if (m) {
        m->mark_destroyed();
        if (auto* mgr = m->has_waiting_thread() ? thread_manager(L) : nullptr) {
            mgr->kill_waiters(*m);
        }
    }
    return 0;
}

static int manip_Enable(lua_State* L) {
    auto* m = check_manip_base(L);
    if (m) m->set_enabled(true);
    lua_pushvalue(L, 1); // setters return self for chaining
    return 1;
}

static int manip_Disable(lua_State* L) {
    auto* m = check_manip_base(L);
    if (m) m->set_enabled(false);
    lua_pushvalue(L, 1); // setters return self for chaining
    return 1;
}

static int manip_SetEnabled(lua_State* L) {
    auto* m = check_manip_base(L);
    if (m) m->set_enabled(lua_toboolean(L, 2) != 0);
    lua_pushvalue(L, 1); // setters return self for chaining
    return 1;
}

static int manip_SetPrecedence(lua_State* L) {
    auto* m = check_manip_base(L);
    if (m) m->set_precedence(static_cast<i32>(lua_tonumber(L, 2)));
    lua_pushvalue(L, 1); // setters return self for chaining
    return 1;
}

static int manip_IsEnabled(lua_State* L) {
    auto* m = check_manip_base(L);
    lua_pushboolean(L, m && m->enabled() ? 1 : 0);
    return 1;
}

// --- RotateManipulator methods ---

static int rotate_SetGoal(lua_State* L) {
    auto* m = check_manip_base(L);
    if (m) {
        static_cast<sim::RotateManipulator*>(m)->set_goal(
            static_cast<f32>(lua_tonumber(L, 2)));
        signal_now(L, m);
    }
    lua_pushvalue(L, 1);
    return 1;
}

static int rotate_SetSpeed(lua_State* L) {
    auto* m = check_manip_base(L);
    if (m) {
        static_cast<sim::RotateManipulator*>(m)->set_speed(
            static_cast<f32>(lua_tonumber(L, 2)));
    }
    lua_pushvalue(L, 1);
    return 1;
}

static int rotate_SetAccel(lua_State* L) {
    auto* m = check_manip_base(L);
    if (m) {
        static_cast<sim::RotateManipulator*>(m)->set_accel(
            static_cast<f32>(lua_tonumber(L, 2)));
    }
    lua_pushvalue(L, 1);
    return 1;
}

static int rotate_SetCurrentAngle(lua_State* L) {
    auto* m = check_manip_base(L);
    if (m) {
        static_cast<sim::RotateManipulator*>(m)->set_current_angle(
            static_cast<f32>(lua_tonumber(L, 2)));
    }
    lua_pushvalue(L, 1); // setters return self for chaining
    return 1;
}

static int rotate_GetCurrentAngle(lua_State* L) {
    auto* m = check_manip_base(L);
    if (m) {
        lua_pushnumber(L, static_cast<sim::RotateManipulator*>(m)->current_angle());
    } else {
        lua_pushnumber(L, 0);
    }
    return 1;
}

static int rotate_SetSpinDown(lua_State* L) {
    auto* m = check_manip_base(L);
    if (m) {
        static_cast<sim::RotateManipulator*>(m)->set_spin_down(
            lua_toboolean(L, 2) != 0);
    }
    lua_pushvalue(L, 1); // setters return self for chaining
    return 1;
}

static int rotate_SetTargetSpeed(lua_State* L) {
    auto* m = check_manip_base(L);
    if (m) {
        static_cast<sim::RotateManipulator*>(m)->set_target_speed(
            static_cast<f32>(lua_tonumber(L, 2)));
        signal_now(L, m);
    }
    lua_pushvalue(L, 1); // setters return self for chaining
    return 1;
}

static int rotate_ClearGoal(lua_State* L) {
    auto* m = check_manip_base(L);
    if (m) {
        static_cast<sim::RotateManipulator*>(m)->clear_goal();
    }
    lua_pushvalue(L, 1); // setters return self for chaining
    return 1;
}

// --- AnimationManipulator methods ---

static int anim_PlayAnim(lua_State* L) {
    auto* m = check_manip_base(L);
    if (m) {
        const char* path = lua_type(L, 2) == LUA_TSTRING
                               ? lua_tostring(L, 2) : "";
        bool loop = lua_toboolean(L, 3) != 0;
        auto* sim = get_sim(L);
        auto* cache = sim ? sim->anim_cache() : nullptr;
        static_cast<sim::AnimManipulator*>(m)->play_anim(path, loop, cache);
        signal_now(L, m);
    }
    lua_pushvalue(L, 1); // return self for chaining
    return 1;
}

static int anim_SetRate(lua_State* L) {
    auto* m = check_manip_base(L);
    if (m) {
        static_cast<sim::AnimManipulator*>(m)->set_rate(
            static_cast<f32>(lua_tonumber(L, 2)));
        signal_now(L, m);
    }
    lua_pushvalue(L, 1);
    return 1;
}

/// SetDirectionalAnim(bool): play backward while the unit backs up.
static int anim_SetDirectionalAnim(lua_State* L) {
    auto* m = check_manip_base(L);
    if (m) static_cast<sim::AnimManipulator*>(m)->set_directional(lua_toboolean(L, 2) != 0);
    lua_pushvalue(L, 1);
    return 1;
}

static int anim_SetOverwriteMode(lua_State* L) {
    auto* m = check_manip_base(L);
    if (m) {
        static_cast<sim::AnimManipulator*>(m)->set_overwrite_mode(lua_toboolean(L, 2) != 0);
    }
    lua_pushvalue(L, 1);
    return 1;
}

static int anim_SetDisableOnSignal(lua_State* L) {
    auto* m = check_manip_base(L);
    if (m) {
        static_cast<sim::AnimManipulator*>(m)->set_disable_on_signal(lua_toboolean(L, 2) != 0);
    }
    lua_pushvalue(L, 1);
    return 1;
}

/// GetRate(): the animator's playback rate (1 until SetRate changes it).
static int anim_GetRate(lua_State* L) {
    auto* m = check_manip_base(L);
    lua_pushnumber(L, m ? static_cast<sim::AnimManipulator*>(m)->rate() : 0.0);
    return 1;
}

static int anim_SetAnimationFraction(lua_State* L) {
    auto* m = check_manip_base(L);
    if (m) {
        f32 fraction = static_cast<f32>(lua_tonumber(L, 2));
        fraction = fraction > 1.0f ? 1.0f : fraction;
        fraction = fraction > 0.0f ? fraction : 0.0f;
        static_cast<sim::AnimManipulator*>(m)->set_animation_fraction(fraction);
    }
    lua_settop(L, 2);
    return 1;
}

static int anim_GetAnimationFraction(lua_State* L) {
    auto* m = check_manip_base(L);
    if (m) {
        lua_pushnumber(L, static_cast<sim::AnimManipulator*>(m)->animation_fraction());
    } else {
        lua_pushnumber(L, 0);
    }
    return 1;
}

static int anim_GetAnimationDuration(lua_State* L) {
    auto* m = check_manip_base(L);
    if (m) {
        lua_pushnumber(L, static_cast<sim::AnimManipulator*>(m)->animation_duration());
    } else {
        lua_pushnumber(L, 1);
    }
    return 1;
}

static int anim_GetAnimationTime(lua_State* L) {
    auto* m = check_manip_base(L);
    if (m) {
        lua_pushnumber(L, static_cast<sim::AnimManipulator*>(m)->animation_time());
    } else {
        lua_pushnumber(L, 0);
    }
    return 1;
}

static int anim_SetAnimationTime(lua_State* L) {
    auto* m = check_manip_base(L);
    if (m) {
        static_cast<sim::AnimManipulator*>(m)->set_animation_time(
            static_cast<f32>(lua_tonumber(L, 2)));
    }
    lua_settop(L, 2);
    return 1;
}

// --- SlideManipulator methods ---

/// BeenDestroyed(): CSlideManipulator's (build effects check it before
/// moving a slider again): its Destroy has run, or its unit took it along.
static int slide_BeenDestroyed(lua_State* L) {
    lua_pushboolean(L, check_manip_base(L) == nullptr ? 1 : 0);
    return 1;
}

static int slide_SetGoal(lua_State* L) {
    auto* m = check_manip_base(L);
    if (m) {
        static_cast<sim::SlideManipulator*>(m)->set_goal(
            static_cast<f32>(lua_tonumber(L, 2)),
            static_cast<f32>(lua_tonumber(L, 3)),
            static_cast<f32>(lua_tonumber(L, 4)));
        signal_now(L, m);
    }
    lua_pushvalue(L, 1);
    return 1;
}

static int slide_SetSpeed(lua_State* L) {
    auto* m = check_manip_base(L);
    if (m) {
        static_cast<sim::SlideManipulator*>(m)->set_speed(
            static_cast<f32>(lua_tonumber(L, 2)));
    }
    lua_pushvalue(L, 1);
    return 1;
}

static int slide_SetAcceleration(lua_State* L) {
    auto* m = check_manip_base(L);
    if (m) {
        static_cast<sim::SlideManipulator*>(m)->set_acceleration(
            static_cast<f32>(lua_tonumber(L, 2)));
    }
    lua_pushvalue(L, 1);
    return 1;
}

static int slide_SetDeceleration(lua_State* L) {
    auto* m = check_manip_base(L);
    if (m) {
        static_cast<sim::SlideManipulator*>(m)->set_deceleration(
            static_cast<f32>(lua_tonumber(L, 2)));
    }
    lua_pushvalue(L, 1);
    return 1;
}

static int slide_SetWorldUnits(lua_State* L) {
    auto* m = check_manip_base(L);
    if (m) {
        static_cast<sim::SlideManipulator*>(m)->set_world_units(
            lua_toboolean(L, 2) != 0);
    }
    lua_pushvalue(L, 1);
    return 1;
}

// --- AimManipulator methods ---

static int aim_SetFiringArc(lua_State* L) {
    auto* m = check_manip_base(L);
    if (m) {
        static_cast<sim::AimManipulator*>(m)->set_firing_arc(
            static_cast<f32>(lua_tonumber(L, 2)),
            static_cast<f32>(lua_tonumber(L, 3)),
            static_cast<f32>(lua_tonumber(L, 4)),
            static_cast<f32>(lua_tonumber(L, 5)),
            static_cast<f32>(lua_tonumber(L, 6)),
            static_cast<f32>(lua_tonumber(L, 7)));
    }
    lua_pushvalue(L, 1); // setters return self for chaining
    return 1;
}

static int builder_SetAimingArc(lua_State* L) {
    auto* m = check_manip_base(L);
    if (m) {
        // The slews are degrees a second: Moho's thunk turns each into
        // radians times 0.1 for a tick's step (cfunc_CBuilderArmManipulator-
        // SetAimingArcL), so retail's 360 turns an arm 36 degrees a tick, as
        // the original's engineers do.
        static_cast<sim::AimManipulator*>(m)->set_firing_arc(
            static_cast<f32>(lua_tonumber(L, 2)), static_cast<f32>(lua_tonumber(L, 3)),
            static_cast<f32>(lua_tonumber(L, 4)), static_cast<f32>(lua_tonumber(L, 5)),
            static_cast<f32>(lua_tonumber(L, 6)), static_cast<f32>(lua_tonumber(L, 7)));
    }
    lua_pushvalue(L, 1);
    return 1;
}

static int aim_SetHeadingPitch(lua_State* L) {
    auto* m = check_manip_base(L);
    if (m) {
        static_cast<sim::AimManipulator*>(m)->set_heading_pitch(
            static_cast<f32>(lua_tonumber(L, 2)),
            static_cast<f32>(lua_tonumber(L, 3)));
    }
    return 0;
}

static int aim_GetHeadingPitch(lua_State* L) {
    auto* m = check_manip_base(L);
    if (m) {
        auto* aim = static_cast<sim::AimManipulator*>(m);
        lua_pushnumber(L, aim->heading());
        lua_pushnumber(L, aim->pitch());
    } else {
        lua_pushnumber(L, 0);
        lua_pushnumber(L, 0);
    }
    return 2;
}

static int aim_OnTarget(lua_State* L) {
    auto* m = check_manip_base(L);
    lua_pushboolean(L, m && static_cast<sim::AimManipulator*>(m)->on_target() ? 1 : 0);
    return 1;
}

static int aim_SetResetPoseTime(lua_State* L) {
    auto* m = check_manip_base(L);
    if (m) {
        static_cast<sim::AimManipulator*>(m)->set_reset_pose_ticks(
            static_cast<i32>(static_cast<f32>(lua_tonumber(L, 2)) * 10.0f));
    }
    lua_pushvalue(L, 1); // setters return self for chaining
    return 1;
}

static int aim_SetAimHeadingOffset(lua_State* L) {
    auto* m = check_manip_base(L);
    if (m) {
        static_cast<sim::AimManipulator*>(m)->set_aim_heading_offset(
            static_cast<f32>(lua_tonumber(L, 2)));
    }
    lua_pushvalue(L, 1); // setters return self for chaining
    return 1;
}

// --- Method tables ---

// clang-format off
const MethodEntry manipulator_methods[] = {
    {"Destroy",                 manip_Destroy},
    {"Enable",                  manip_Enable},
    {"Disable",                 manip_Disable},
    {"SetEnabled",              manip_SetEnabled},
    {"SetPrecedence",           manip_SetPrecedence},
    {"IsEnabled",               manip_IsEnabled},
    {nullptr, nullptr},
};
// clang-format on

// clang-format off
const MethodEntry aim_manipulator_methods[] = {
    {"SetFiringArc",            aim_SetFiringArc},
    {"SetAimingArc",            builder_SetAimingArc},
    {"SetHeadingPitch",         aim_SetHeadingPitch},
    {"GetHeadingPitch",         aim_GetHeadingPitch},
    {"OnTarget",                aim_OnTarget},
    {"SetEnabled",              manip_SetEnabled},
    {"SetResetPoseTime",        aim_SetResetPoseTime},
    {"SetAimHeadingOffset",     aim_SetAimHeadingOffset},
    {nullptr, nullptr},
};
// clang-format on

/// Whether the argument names a bone `e` has: resolve_bone_index may take another for the root.
static bool names_bone(const sim::Entity& e, lua_State* L, int arg) {
    const sim::BoneData* bd = e.bone_data();
    if (!bd) {
        return false;
    }
    if (lua_type(L, arg) == LUA_TSTRING) {
        return bd->find_bone(std::string_view(lua_tostring(L, arg), lua_strlen(L, arg))) >= 0;
    }
    return lua_type(L, arg) == LUA_TNUMBER && bd->is_valid(static_cast<i32>(lua_tonumber(L, arg)));
}

// animator:SetBoneEnabled(bone, enabled[, alone]): Moho reads the last inverted, against the
// name its help gives it (include_decscendants).
static int anim_SetBoneEnabled(lua_State* L) {
    auto* m = check_manip_base(L);
    if (!m || !m->owner()) { lua_pushvalue(L, 1); return 1; }
    auto* anim = static_cast<sim::AnimManipulator*>(m);
    i32 bone_idx = resolve_bone_index(m->owner(), L, 2, UnknownBone::Animator);
    bool enabled = lua_toboolean(L, 3) != 0;
    const bool alone = lua_toboolean(L, 4) != 0 || !names_bone(*m->owner(), L, 2);
    anim->set_bone_enabled(bone_idx, enabled, !alone);
    lua_pushvalue(L, 1); // setters return self for chaining
    return 1;
}

static int anim_SetBlendTime(lua_State* L) {
    auto* m = check_manip_base(L);
    if (m) {
        f32 seconds = static_cast<f32>(luaL_checknumber(L, 2));
        if (seconds < 0.0f) seconds = 0.0f;
        static_cast<sim::AnimManipulator*>(m)->set_blend_time(seconds);
    }
    lua_pushvalue(L, 1); // setters return self for chaining
    return 1;
}

// clang-format off
const MethodEntry animation_manipulator_methods[] = {
    {"PlayAnim",                anim_PlayAnim},
    {"SetRate",                 anim_SetRate},
    {"SetDirectionalAnim",      anim_SetDirectionalAnim},
    {"SetOverwriteMode",        anim_SetOverwriteMode},
    {"SetDisableOnSignal",      anim_SetDisableOnSignal},
    {"GetRate",                 anim_GetRate},
    {"SetAnimationFraction",    anim_SetAnimationFraction},
    {"GetAnimationFraction",    anim_GetAnimationFraction},
    {"GetAnimationDuration",    anim_GetAnimationDuration},
    {"GetAnimationTime",        anim_GetAnimationTime},
    {"SetAnimationTime",        anim_SetAnimationTime},
    {"SetBoneEnabled",          anim_SetBoneEnabled},
    {"SetBlendTime",            anim_SetBlendTime},
    {nullptr, nullptr},
};
// clang-format on

// clang-format off
const MethodEntry rotate_manipulator_methods[] = {
    {"SetGoal",                 rotate_SetGoal},
    {"SetSpeed",                rotate_SetSpeed},
    {"SetAccel",                rotate_SetAccel},
    {"SetCurrentAngle",         rotate_SetCurrentAngle},
    {"GetCurrentAngle",         rotate_GetCurrentAngle},
    {"SetSpinDown",             rotate_SetSpinDown},
    {"SetTargetSpeed",          rotate_SetTargetSpeed},
    {"ClearGoal",               rotate_ClearGoal},
    {nullptr, nullptr},
};
// clang-format on

// clang-format off
const MethodEntry slide_manipulator_methods[] = {
    {"SetGoal",                 slide_SetGoal},
    {"SetSpeed",                slide_SetSpeed},
    {"SetAcceleration",         slide_SetAcceleration},
    {"SetDeceleration",         slide_SetDeceleration},
    {"SetWorldUnits",           slide_SetWorldUnits},
    {"BeenDestroyed",           slide_BeenDestroyed},
    {nullptr, nullptr},
};
// clang-format on

// BuilderArmManipulator — FA scripts cache moho.BuilderArmManipulator.SetAimingArc
// clang-format off
const MethodEntry builder_arm_methods[] = {
    {"SetAimingArc",            builder_SetAimingArc},
    {nullptr, nullptr},
};
// clang-format on

int sequence_count(lua_State* L, int table_idx) {
    if (table_idx < 0) table_idx = lua_gettop(L) + table_idx + 1;
    int count = 0;
    for (int i = 1;; ++i) {
        lua_rawgeti(L, table_idx, i);
        const bool present = !lua_isnil(L, -1);
        lua_pop(L, 1);
        if (!present) break;
        count = i;
    }
    return count;
}

} // namespace osc::lua
