#include "sim/prop_collision.hpp"
#include "core/test_status.hpp"
#include "sim/collision.hpp"
#include "sim/entity_registry.hpp"
#include "sim/prop.hpp"
#include "sim/unit.hpp"

extern "C" {
#include <lua.h>
}

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <string>
#include <vector>

namespace osc::sim {

namespace {

void call_on_collision(lua_State* L, Prop& prop, const Unit& unit, const BoxContact& contact) {
    if (prop.lua_table_ref() < 0) {
        return;
    }
    const int top = lua_gettop(L);
    lua_rawgeti(L, LUA_REGISTRYINDEX, prop.lua_table_ref());
    const int self = lua_gettop(L);
    lua_pushstring(L, "OnCollision");
    lua_gettable(L, self);
    if (lua_isfunction(L, -1)) {
        lua_pushvalue(L, self);
        if (unit.lua_table_ref() >= 0) {
            lua_rawgeti(L, LUA_REGISTRYINDEX, unit.lua_table_ref());
        } else {
            lua_pushnil(L);
        }
        lua_pushnumber(L, contact.normal.x);
        lua_pushnumber(L, contact.normal.y);
        lua_pushnumber(L, contact.normal.z);
        lua_pushnumber(L, contact.depth);
        if (lua_pcall(L, 6, 0, 0) != 0) {
            const char* err = lua_tostring(L, -1);
            const std::string message =
                std::string("OnCollision error: ") + (err ? err : "(unknown)");
            spdlog::warn("{}", message);
            if (test_status::count_lua_failures()) {
                test_status::record_failure(message);
            }
        }
    }
    lua_settop(L, top);
}

} // namespace

void collide_with_props(Unit& unit, EntityRegistry& registry, lua_State* L, u32 tick,
                        bool moho_pathing) {
    static const CategoryName kNaval{"NAVAL"};
    if (!L || EntityRegistry::moho_id(unit.entity_id()) % 5 != tick % 5 ||
        !(unit.size_x() * unit.size_z() > 0.2f)) {
        return;
    }
    if (moho_pathing) {
        if (!unit.has_motion()) {
            return;
        }
        const Vector3& mv = unit.motion_velocity();
        if (!(mv.x * mv.x + mv.y * mv.y + mv.z * mv.z > 0.000001f) && !unit.surface_collision())
            return;
        if (unit.pushed()) return;
    } else {
        const Vector3& v = unit.velocity();
        if (!((v.x * v.x + v.y * v.y + v.z * v.z) * 0.01f > 1e-6f)) {
            return;
        }
    }
    if (unit.is_dying() || unit.is_being_built() || unit.can_fly() || unit.transport_id() ||
        unit.parent_entity_id() || unit.layer_enum() == UnitLayer::Air ||
        unit.layer_enum() == UnitLayer::Sub || unit.has_category(kNaval) || unit.destroyed()) {
        return;
    }
    const OrientedBox box =
        oriented_box(unit.position(), unit.orientation(),
                     {unit.size_x() * 0.5f, unit.size_y(), unit.size_z() * 0.5f});
    f32 reach_x = 0;
    f32 reach_y = 0;
    f32 reach_z = 0;
    for (size_t i = 0; i < 3; ++i) {
        reach_x += std::abs(box.axis[i].x) * box.extent[i];
        reach_y += std::abs(box.axis[i].y) * box.extent[i];
        reach_z += std::abs(box.axis[i].z) * box.extent[i];
    }
    const f32 lo_x = box.centre.x - reach_x;
    const f32 lo_y = box.centre.y - reach_y;
    const f32 lo_z = box.centre.z - reach_z;
    const f32 hi_x = box.centre.x + reach_x;
    const f32 hi_y = box.centre.y + reach_y;
    const f32 hi_z = box.centre.z + reach_z;
    thread_local std::vector<Entity*> scratch_near;
    registry.props_touching(lo_x, lo_z, hi_x, hi_z, scratch_near);
    const size_t count = scratch_near.size();
    if (count == 0) return;
    // Snapshot candidates into stack storage (or a local vector only when >16) before invoking
    // Lua OnCollision callbacks so scratch_near is re-entrancy safe with zero heap allocs on
    // the common path.
    std::array<Entity*, 16> stack_near{};
    std::vector<Entity*> overflow_near;
    Entity* const* near_ptr = stack_near.data();
    if (count <= stack_near.size()) {
        std::copy_n(scratch_near.data(), count, stack_near.data());
    } else {
        overflow_near = scratch_near;
        near_ptr = overflow_near.data();
    }
    for (size_t i = 0; i < count; ++i) {
        Entity* e = near_ptr[i];
        if (e->destroyed()) {
            continue;
        }
        Vector3 pmin, pmax;
        if (e->has_reliable_world_aabb_y() && e->cached_world_aabb(pmin, pmax)) {
            if (pmax.x < lo_x - 1e-4f || pmin.x > hi_x + 1e-4f || pmax.y < lo_y - 1e-4f ||
                pmin.y > hi_y + 1e-4f || pmax.z < lo_z - 1e-4f || pmin.z > hi_z + 1e-4f) {
                continue;
            }
        }
        const auto shape = collision_box(*e);
        if (!shape) {
            continue;
        }
        const auto contact = box_contact(*shape, box);
        if (!contact || contact->depth < 0.001f) {
            continue;
        }
        call_on_collision(L, static_cast<Prop&>(*e), unit, *contact);
    }
}

} // namespace osc::sim
