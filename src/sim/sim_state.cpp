#include "sim/sim_state.hpp"
#include "sim/air_combat.hpp"
#include "sim/attach_transform.hpp"
#include "sim/lua_sim.hpp"
#include "sim/fnv.hpp"
#include "sim/lua_profile.hpp"
#include "blueprints/blueprint_store.hpp"
#include "sim/steering.hpp"
#include "sim/blueprint_categories.hpp"
#include "sim/collision.hpp"
#include "sim/collision_beam.hpp"
#include "sim/decal.hpp"
#include "sim/navigator.hpp"
#include "sim/path_search.hpp"
#include "sim/path_tables.hpp"
#include "sim/manipulator.hpp"
#include "sim/platoon.hpp"
#include "sim/build_info.hpp"
#include "sim/anim_cache.hpp"
#include "sim/bone_cache.hpp"
#include "audio/sound_manager.hpp"
#include "core/profiler.hpp"
#include "core/prefetch.hpp"
#include "core/test_status.hpp"
#include "map/pathfinder.hpp"
#include "map/pathfinding_grid.hpp"
#include "map/terrain.hpp"
#include "map/intel_grid.hpp"
#include "sim/entity.hpp"
#include "sim/projectile.hpp"
#include "sim/prop.hpp"
#include "sim/script_class.hpp"
#include "sim/shield.hpp"
#include "sim/unit.hpp"
#include "sim/weapon.hpp"
#include "sim/world_snapshot.hpp"

extern "C" {
#include <lua.h>
#include <lauxlib.h>
#include <lhost.h>
}

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <mutex>
#include <string_view>
#include <unordered_map>
#include <bit>
#include <ostream>
#include <string>
#include <cmath>
#include <limits>
#include <cctype>
#include <cstring>
#include <map>
#include <unordered_set>
#include <optional>
#include <span>
#include <utility>
#include <variant>
#include <vector>

namespace osc::sim {

namespace {

/// The registry key under which a Lua state holds its sim (lua_sim.hpp).
constexpr const char* kSimKey = "osc_sim_state";

/// Process-local registry -> SimState map (cold path: only probed once per Entity::set_registry,
/// then cached on Entity::sim_). Protected by a mutex for 100% TSan safety across multi-Sim tests.
std::mutex g_registry_sim_mutex;
std::unordered_map<const EntityRegistry*, SimState*> g_registry_to_sim;

} // namespace

// The state keeps the sim twice: as its host data, which get_sim reads on
// every binding call without a lookup, and in its registry, where a
// snapshot finds the host's singletons by name (sim_snapshot.cpp) and a
// load puts back the loading host's own -- the same pointer.
void set_sim(lua_State* L, SimState* sim) {
    lua_sethostdata(L, sim);
    lua_pushstring(L, kSimKey);
    if (sim) lua_pushlightuserdata(L, sim);
    else lua_pushnil(L);
    lua_rawset(L, LUA_REGISTRYINDEX);
}

SimState* get_sim(lua_State* L) {
    return static_cast<SimState*>(lua_gethostdata(L));
}

u32 SimState::s_sim_generation_ = 0;

SimState::SimState(lua_State* L, blueprints::BlueprintStore* store)
    : L_(L), thread_manager_(L), blueprint_store_(store) {
    ++s_sim_generation_;
    {
        std::lock_guard<std::mutex> lock(g_registry_sim_mutex);
        g_registry_to_sim[&entity_registry_] = this;
    }
    // Sim code (e.g. weapons) draws randomness from this seeded stream via the
    // registry, so every lockstep client rolls identically.
    entity_registry_.set_sim_random(&sim_random_);
    entity_registry_.set_tick_source(&tick_count_);
    entity_registry_.set_unregister_hook(
        [this](Entity& entity) { on_entity_unregistered(entity); });
    if (L_) {
        lua_setparallelfor(
            L_,
            [](void* ud, size_t count, size_t grain, lua_ParallelTaskFn fn, void* ctx) {
                static_cast<WorkerPool*>(ud)->parallel_for(
                    count, grain, [fn, ctx](size_t lo, size_t hi) { fn(ctx, lo, hi); });
            },
            &worker_pool(), static_cast<int>(worker_pool().workers()));
    }
}

SimState* SimState::from_registry(const EntityRegistry* reg) {
    if (!reg) return nullptr;
    std::lock_guard<std::mutex> lock(g_registry_sim_mutex);
    const auto it = g_registry_to_sim.find(reg);
    return it != g_registry_to_sim.end() ? it->second : nullptr;
}

void SimState::note_path_blocker_entity(const Entity& entity) noexcept {
    if (!path_speculator_.active() || !entity.is_unit()) return;
    Vector3 bmin{};
    Vector3 bmax{};
    if (!entity.cached_world_aabb(bmin, bmax) || !std::isfinite(bmin.x) || !std::isfinite(bmin.z) ||
        !std::isfinite(bmax.x) || !std::isfinite(bmax.z)) {
        path_speculator_.invalidate_blockers();
        return;
    }
    f32 min_x = bmin.x - 1.0f;
    f32 min_z = bmin.z - 1.0f;
    f32 max_x = bmax.x + 1.0f;
    f32 max_z = bmax.z + 1.0f;
    const Vector3& lp = entity.last_position();
    const Vector3& p = entity.position();
    if (lp.x != p.x || lp.z != p.z) {
        const f32 r = entity.shape_reach() + 1.0f;
        if (!std::isfinite(lp.x) || !std::isfinite(lp.z) || !std::isfinite(r)) {
            path_speculator_.invalidate_blockers();
            return;
        }
        min_x = std::min(min_x, lp.x - r);
        min_z = std::min(min_z, lp.z - r);
        max_x = std::max(max_x, lp.x + r);
        max_z = std::max(max_z, lp.z + r);
    }
    path_speculator_.note_blocker_rect(min_x, min_z, max_x, max_z);
}

void SimState::on_entity_registered(Entity& entity) {
    if (entity.is_unit()) {
        ++target_world_epoch_;
        note_proj_collider_changed(entity);
        ++intel_world_epoch_;
        ++order_work_epoch_;
        ++unit_step_world_epoch_;
        if (static_cast<const Unit&>(entity).has_raised_platforms()) {
            ++platform_world_epoch_;
        }
        units_by_army_dirty_ = true;
        raised_platforms_grid_dirty_ = true;
        note_path_blocker_entity(entity);
    } else if (entity.is_shield()) {
        note_proj_collider_changed(entity);
        if (!shields_dirty_ && !entity.destroyed()) {
            shields_.add(entity);
        }
    } else if (entity.is_prop()) {
        ++order_work_epoch_;
        ++prop_world_epoch_;
    } else {
        if (entity.collision_shape().type != CollisionShapeType::NONE) {
            note_proj_collider_changed(entity);
        }
    }
}

void SimState::on_entity_unlinking(Entity& entity) {
    if (entity.is_unit()) {
        ++target_world_epoch_;
        note_proj_collider_removed(entity.entity_id());
        ++intel_world_epoch_;
        ++order_work_epoch_;
        ++unit_step_world_epoch_;
        if (static_cast<const Unit&>(entity).has_raised_platforms()) {
            ++platform_world_epoch_;
        }
        units_by_army_dirty_ = true;
        raised_platforms_grid_dirty_ = true;
        note_path_blocker_entity(entity);
    } else if (entity.is_shield()) {
        note_proj_collider_removed(entity.entity_id());
        if (!shields_dirty_) {
            shields_.remove(entity);
        }
    } else if (entity.is_prop()) {
        ++order_work_epoch_;
        ++prop_world_epoch_;
    } else {
        if (entity.collision_shape().type != CollisionShapeType::NONE) {
            note_proj_collider_removed(entity.entity_id());
        }
    }
}

void SimState::on_entity_destroyed_flag(Entity& entity) {
    if (entity.is_unit()) {
        ++target_world_epoch_;
        note_proj_collider_removed(entity.entity_id());
        ++intel_world_epoch_;
        ++order_work_epoch_;
        ++unit_step_world_epoch_;
        if (static_cast<const Unit&>(entity).has_raised_platforms()) {
            ++platform_world_epoch_;
        }
        units_by_army_dirty_ = true;
        raised_platforms_grid_dirty_ = true;
        note_path_blocker_entity(entity);
    } else if (entity.is_shield()) {
        note_proj_collider_removed(entity.entity_id());
        if (!shields_dirty_) {
            shields_.remove(entity);
        }
    } else if (entity.is_prop()) {
        ++order_work_epoch_;
        ++prop_world_epoch_;
    } else {
        if (entity.collision_shape().type != CollisionShapeType::NONE) {
            note_proj_collider_removed(entity.entity_id());
        }
    }
}

void SimState::on_entity_army_changed(Entity& entity) {
    if (entity.is_unit()) {
        ++target_world_epoch_;
        note_proj_collider_changed(entity);
        ++intel_world_epoch_;
        ++unit_step_world_epoch_;
        units_by_army_dirty_ = true;
        if (path_speculator_.active()) path_speculator_.invalidate_blockers();
    } else if (entity.is_shield()) {
        note_proj_collider_changed(entity);
    } else if (!entity.is_prop()) {
        if (entity.collision_shape().type != CollisionShapeType::NONE) {
            note_proj_collider_changed(entity);
        }
    }
}

void SimState::on_entity_shape_changed(Entity& entity) {
    if (entity.is_unit()) {
        ++target_world_epoch_;
        note_proj_collider_changed(entity);
        ++unit_step_world_epoch_;
        if (static_cast<const Unit&>(entity).has_raised_platforms()) {
            ++platform_world_epoch_;
        }
        raised_platforms_grid_dirty_ = true;
        if (path_speculator_.active()) path_speculator_.invalidate_blockers();
    } else if (!entity.is_prop()) {
        note_proj_collider_changed(entity);
        if (entity.is_shield() && !shields_dirty_) {
            shields_.update(entity);
        }
    } else {
        ++order_work_epoch_;
        ++prop_world_epoch_;
    }
}

void SimState::on_entity_coords_advanced(Entity& entity) {
    if (entity.is_unit()) {
        ++target_world_epoch_;
        note_proj_collider_changed(entity);
        ++intel_world_epoch_;
        ++unit_step_world_epoch_;
        if (static_cast<const Unit&>(entity).has_raised_platforms()) {
            ++platform_world_epoch_;
        }
        raised_platforms_grid_dirty_ = true;
        note_path_blocker_entity(entity);
    } else if (entity.is_shield()) {
        note_proj_collider_changed(entity);
        if (!shields_dirty_) {
            shields_.update(entity);
        }
    } else if (entity.is_prop()) {
        ++order_work_epoch_;
        ++prop_world_epoch_;
    } else {
        if (entity.collision_shape().type != CollisionShapeType::NONE) {
            note_proj_collider_changed(entity);
        }
    }
}

u64 SimState::alliance_digest() const {
    u64 h = 14695981039346656037ull ^ static_cast<u64>(armies_.size());
    const auto mix = [&](u64 v) {
        h ^= v;
        h *= 1099511628211ull;
    };
    if (armies_.size() <= 32) {
        for (const auto& a : armies_) {
            mix((static_cast<u64>(a->enemy_mask()) << 32) | static_cast<u64>(a->ally_mask()));
            mix(static_cast<u64>(a->neutral_mask()) | (a->use_whole_map() ? (u64{1} << 63) : 0ull));
        }
    } else {
        const size_t n = armies_.size();
        for (size_t i = 0; i < n; ++i) {
            mix(armies_[i]->use_whole_map() ? 1ull : 0ull);
            for (size_t j = 0; j < n; ++j) {
                mix(static_cast<u64>(armies_[i]->get_alliance(static_cast<i32>(j))));
            }
        }
    }
    return h;
}

const ShieldIndex& SimState::shields() const {
    if (shields_dirty_) {
        shields_.clear();
        entity_registry_.for_each_non_prop([this](Entity& e) {
            if (e.is_shield() && !e.destroyed()) {
                shields_.add(e);
            }
        });
        shields_dirty_ = false;
    }
    return shields_;
}

void SimState::occupy_footprint(Unit& unit) {
    if (!pathfinding_grid_ || !unit.has_category("STRUCTURE") ||
        unit.footprint_size_x() <= 0 || unit.footprint_size_z() <= 0) {
        return;
    }
    const Footprint fp{unit.position().x, unit.position().z,
                       unit.footprint_size_x(), unit.footprint_size_z()};
    if (!occupied_footprints_.emplace(unit.entity_id(), fp).second) return;
    pathfinding_grid_->mark_obstacle(fp.x, fp.z, fp.size_x, fp.size_z);
}

void SimState::occupy_ground(EntityId id, GroundOccupant occupant) {
    ground_occupants_[id] = std::move(occupant);
    occupy_ground_again(id);
}

void SimState::occupy_ground_again(EntityId id) {
    const auto it = ground_occupants_.find(id);
    if (it == ground_occupants_.end()) return;
    ++occupancy_epoch_;
    for (const OccupancyRect& r : it->second.rects) {
        occupancy_.fill(it->second.caps, r, true);
        // Moho's ExecuteOccupy dirties the clusters even for no caps.
        if (path_tables_) path_tables_->dirty(r);
    }
}

void SimState::occupy_cells(u8 caps, const OccupancyRect& r, bool occupied) {
    ++occupancy_epoch_;
    occupancy_.fill(caps, r, occupied);
    if (path_tables_) {
        path_tables_->dirty(r);
    }
}

void SimState::release_ground(EntityId id) {
    const auto it = ground_occupants_.find(id);
    if (it == ground_occupants_.end()) return;
    ++occupancy_epoch_;
    const GroundOccupant gone = std::move(it->second);
    ground_occupants_.erase(it);
    for (const OccupancyRect& r : gone.rects) {
        occupancy_.fill(gone.caps, r, false);
        if (path_tables_) path_tables_->dirty(r);
    }
}

void SimState::release_ground(const Unit& unit) {
    release_ground(unit.entity_id(),
                   footprint_rect(unit.footprint(), unit.position().x, unit.position().z));
}

void SimState::release_ground(EntityId id, const OccupancyRect& cells) {
    const auto it = ground_occupants_.find(id);
    if (it == ground_occupants_.end()) return;
    ++occupancy_epoch_;
    const u8 caps = it->second.caps;
    ground_occupants_.erase(it);
    occupancy_.fill(caps, cells, false);
    if (path_tables_) path_tables_->dirty(cells);
}

OccupancyRect SimState::move_bounds(i32 army, bool whole_map_if_allowed) const {
    const OccupancyRect whole{0, 0, terrain_ ? static_cast<i32>(terrain_->map_width()) : 0,
                              terrain_ ? static_cast<i32>(terrain_->map_height()) : 0};
    if (!has_playable_rect_) return whole;
    if (whole_map_if_allowed) {
        const ArmyBrain* a = get_army(army);
        if (a && a->use_whole_map()) return whole;
    }
    return {static_cast<i32>(playable_x0_), static_cast<i32>(playable_z0_),
            static_cast<i32>(playable_x1_), static_cast<i32>(playable_z1_)};
}

u8 SimState::footprint_fits_at(const blueprints::Footprint& fp, f32 wx, f32 wz) const {
    if (!terrain_) return 0;
    if (path_tables_) {
        return path_tables_->caps_cache().footprint_fits_at(fp, *terrain_, occupancy_, wx, wz);
    }
    const OccupancyRect r = footprint_rect(fp, wx, wz);
    return footprint_fits(fp, *terrain_, occupancy_, r.x0, r.z0);
}

MoveArea SimState::move_area(i32 army) const {
    const ArmyBrain* a = get_army(army);
    return {move_bounds(army), a && a->use_whole_map()};
}

bool SimState::unit_wont_fit_at(const Unit& unit, f32 x, f32 z) const {
    if (!terrain_ || !move_area(unit.army()).contains(x, z)) {
        return true;
    }
    const blueprints::Footprint& fp = unit.footprint();
    const OccupancyRect r = footprint_rect(fp, x, z);
    u8 caps =
        mobile_caps(fp, *terrain_, r.x0, r.z0,
                    path_tables_ ? path_tables_->caps_cache().lookup(fp, *terrain_, r.x0, r.z0)
                                 : map_caps(fp, *terrain_, r.x0, r.z0));
    if (unit.layer_enum() == UnitLayer::Water) {
        caps &= static_cast<u8>(~blueprints::occupancy::kSub);
    }
    return footprint_fits(fp, *terrain_, occupancy_, r.x0, r.z0, caps) == 0;
}

void SimState::notify_script_destroy(Entity& entity) {
    if (!L_ || entity.script_destroy_notified() || entity.lua_table_ref() < 0) return;
    entity.set_script_destroy_notified();
    const int top = lua_gettop(L_);
    lua_rawgeti(L_, LUA_REGISTRYINDEX, entity.lua_table_ref());
    if (lua_istable(L_, -1)) {
        lua_pushstring(L_, "OnDestroy");
        lua_gettable(L_, -2);
        if (lua_isfunction(L_, -1)) {
            lua_pushvalue(L_, -2);
            if (lua_pcall(L_, 1, 0, 0) != 0) {
                spdlog::warn("OnDestroy error: {}", lua_tostring(L_, -1));
            }
        }
    }
    lua_settop(L_, top);
}

namespace {

void call_with(lua_State* L, Entity& self, const char* method, const Entity& other) {
    if (!L || self.lua_table_ref() < 0 || other.lua_table_ref() < 0) {
        return;
    }
    const int top = lua_gettop(L);
    lua_rawgeti(L, LUA_REGISTRYINDEX, self.lua_table_ref());
    lua_pushstring(L, method);
    lua_gettable(L, -2);
    if (lua_isfunction(L, -1)) {
        lua_pushvalue(L, top + 1);
        lua_rawgeti(L, LUA_REGISTRYINDEX, other.lua_table_ref());
        if (lua_pcall(L, 2, 0, 0) != 0) {
            spdlog::warn("{} error: {}", method, lua_tostring(L, -1));
        }
    }
    lua_settop(L, top);
}

bool script_says(lua_State* L, const Entity& self, const char* method) {
    if (!L || self.lua_table_ref() < 0) {
        return false;
    }
    const int top = lua_gettop(L);
    lua_rawgeti(L, LUA_REGISTRYINDEX, self.lua_table_ref());
    lua_pushstring(L, method);
    lua_gettable(L, -2);
    bool yes = false;
    if (lua_isfunction(L, -1)) {
        lua_pushvalue(L, top + 1);
        lua_pushvalue(L, top + 1);
        if (lua_pcall(L, 2, 1, 0) == 0) {
            yes = lua_toboolean(L, -1) != 0;
        } else {
            spdlog::warn("{} error: {}", method, lua_tostring(L, -1));
        }
    }
    lua_settop(L, top);
    return yes;
}

} // namespace

void SimState::on_destroy(Entity& entity) {
    if (entity.is_unit()) {
        auto& unit = static_cast<Unit&>(entity);
        unit.release_weapon_scripts(L_);
        if (!unit.is_dying()) {
            drop_adjacency(unit);
            detach_all_units(unit, false);
        } else {
            // A dying transport set down or killed what it carried as it died; what it still
            // holds are units it kept where they couldn't stand. Moho's link to a destroyed
            // parent goes with it: they are held no longer.
            unit.detach_cargo(unit.cargo_ids(), entity_registry_, L_, terrain_.get(), false);
        }
        if (!unit.transferred()) {
            const Vector3 pos = unit.position();
            const f32 scale = unit.footprint_size_x() > 0 ? unit.footprint_size_x() * 0.5f : 1.0f;
            add_death_event(pos.x, pos.y, pos.z, scale, unit.army());
        }
    }
    notify_script_destroy(entity);
}

void SimState::drop_adjacency(Unit& unit) {
    for (const EntityId id : unit.adjacent_unit_ids()) {
        if (Entity* e = entity_registry_.find(id); e && e->is_unit()) {
            static_cast<Unit*>(e)->remove_adjacent(unit.entity_id());
        }
    }
    unit.clear_adjacents();
    if (unit.is_mobile() || unit.is_being_built()) {
        return;
    }
    for (const EntityId id : unit.overlapping_structures(*this)) {
        Entity* e = entity_registry_.find(id);
        if (!e || e->destroyed()) {
            continue;
        }
        call_with(L_, unit, "OnNotAdjacentTo", *e);
        call_with(L_, *e, "OnNotAdjacentTo", unit);
    }
}

void SimState::detach_all_units(Unit& transport, bool destroy_some) {
    std::vector<EntityId> cargo;
    for (const EntityId id : transport.cargo_ids()) {
        Entity* e = entity_registry_.find(id);
        if (e && !e->destroyed() && e->is_unit() && !static_cast<Unit*>(e)->is_dying()) {
            cargo.push_back(id);
        }
    }
    std::sort(cargo.begin(), cargo.end()); // Moho's entity sets are in id order
    for (const EntityId id : cargo) {
        const bool taken = destroy_some && sim_random_.range(0.0f, 1.0f) < 0.99f;
        Entity* e = entity_registry_.find(id);
        if (!e || e->destroyed() || static_cast<Unit*>(e)->is_dying()) {
            continue;
        }
        auto& unit = static_cast<Unit&>(*e);
        if (taken) {
            if (script_says(L_, unit, "CheckCanBeKilled")) {
                if (L_ && unit.lua_table_ref() >= 0) {
                    const int top = lua_gettop(L_);
                    lua_rawgeti(L_, LUA_REGISTRYINDEX, unit.lua_table_ref());
                    lua_pushstring(L_, "Kill");
                    lua_gettable(L_, -2);
                    if (lua_isfunction(L_, -1)) {
                        lua_pushvalue(L_, top + 1);
                        if (transport.lua_table_ref() >= 0) {
                            lua_rawgeti(L_, LUA_REGISTRYINDEX, transport.lua_table_ref());
                        } else {
                            lua_pushnil(L_);
                        }
                        lua_pushstring(L_, "Damage");
                        lua_pushnumber(L_, 0);
                        if (lua_pcall(L_, 4, 0, 0) != 0) {
                            spdlog::warn("Kill error: {}", lua_tostring(L_, -1));
                        }
                    }
                    lua_settop(L_, top);
                } else {
                    transport.remove_cargo(id);
                    unit.set_transport_id(EntityId());
                    entity_registry_.destroy(unit);
                }
                continue;
            }
            static const CategoryName kCommand{"COMMAND"};
            if (unit.has_category(kCommand) && script_says(L_, unit, "CheckCanTakeDamage")) {
                if (L_ && unit.lua_table_ref() >= 0) {
                    const int top = lua_gettop(L_);
                    lua_rawgeti(L_, LUA_REGISTRYINDEX, unit.lua_table_ref());
                    lua_pushstring(L_, "OnDamage");
                    lua_gettable(L_, -2);
                    if (lua_isfunction(L_, -1)) {
                        lua_pushvalue(L_, top + 1);
                        if (transport.lua_table_ref() >= 0) {
                            lua_rawgeti(L_, LUA_REGISTRYINDEX, transport.lua_table_ref());
                        } else {
                            lua_pushnil(L_);
                        }
                        lua_pushnumber(L_, 10000);
                        lua_pushboolean(L_, 0);
                        lua_pushstring(L_, "Damage");
                        if (lua_pcall(L_, 5, 0, 0) != 0) {
                            spdlog::warn("OnDamage error: {}", lua_tostring(L_, -1));
                        }
                    }
                    lua_settop(L_, top);
                }
                continue;
            }
        }
        if (!unit.destroyed()) {
            transport_detach_unit(transport, unit, terrain_.get());
        }
    }
    const std::vector<EntityId> stored = transport.stored_ids();
    for (const EntityId id : stored) {
        Entity* e = entity_registry_.find(id);
        if (!e || e->destroyed() || !e->is_unit()) {
            continue;
        }
        auto& unit = static_cast<Unit&>(*e);
        transport.forget_stored(id);
        unit.set_transport_id(EntityId());
        unit.call_lua_method(L_, "DestroyedOnTransport");
        if (!unit.destroyed()) {
            unit.call_lua_method(L_, "Destroy");
        }
        if (!unit.destroyed()) {
            entity_registry_.destroy(unit);
        }
    }
}

void SimState::destroy_cargo(Unit& transport) {
    detach_all_units(transport, true);
    std::vector<EntityId> dead;
    for (const EntityId id : transport.cargo_ids()) {
        const Entity* e = entity_registry_.find(id);
        if (e && e->is_unit() && static_cast<const Unit*>(e)->is_dying()) {
            dead.push_back(id);
        }
    }
    if (!dead.empty()) {
        transport.detach_cargo(std::move(dead), entity_registry_, L_, terrain_.get(), false);
    }
}

void SimState::transport_detach_unit(Unit& transport, Unit& unit, const map::Terrain* terrain) {
    if (transport.is_air_unit() &&
        footprint_fits_at(unit.footprint(), unit.position().x, unit.position().z) == 0) {
        return;
    }
    if (transport.is_stored_unit(unit.entity_id())) {
        transport.forget_stored(unit.entity_id());
        unit.set_transport_id(EntityId());
        unit.set_unit_state("Attached", false);
        return;
    }
    transport.detach_cargo({unit.entity_id()}, entity_registry_, L_, terrain, true, false, true);
}

void SimState::record_unit_death(Unit& unit, i32 killer_army) {
    // Moho's Unit::Kill: the blueprint's cost, the part built of it while being built
    const BuildEconomy cost =
        L_ ? blueprint_build_economy(L_, unit.blueprint_id()) : BuildEconomy{};
    const f64 built = unit.is_being_built() ? unit.fraction_complete() : 1.0;
    const f64 mass = cost.mass * built;
    const f64 energy = cost.energy * built;
    if (auto* brain = get_army(unit.army())) {
        brain->record_unit_lost(unit.blueprint_id(), mass, energy);
    }
    if (killer_army < 0 || !is_enemy(unit.army(), killer_army)) {
        return;
    }
    if (auto* killer = get_army(killer_army)) {
        killer->record_enemy_killed(unit.blueprint_id(), mass, energy,
                                    unit.has_category("COMMAND"));
    }
}

void SimState::on_entity_unregistered(Entity& entity) {
    // Unregistered outside the deletion queue: its script's OnDestroy still runs, first.
    notify_script_destroy(entity);
    // Its ambient loops end with it: the audio side stops what no entity wants.
    entity.clear_ambient_sounds();

    // Its ground is free (Moho's ReleaseOccupyGround, a prop's destructor),
    // and any place it reserved. Each frees its blueprint's footprint where
    // it stands now: a fallen tree's may be a cell off the one it took, and
    // a structure with OccupyRects frees its whole footprint.
    if (entity.is_unit() && static_cast<const Unit&>(entity).transferred()) {
        drop_ground_claim(entity.entity_id());
    }
    const bool on_ground = ground_occupants_.count(entity.entity_id()) != 0;
    if (entity.is_unit()) {
        release_ground(static_cast<const Unit&>(entity));
    } else if (auto it = ground_occupants_.find(entity.entity_id());
               it != ground_occupants_.end() && it->second.rects.size() == 1) {
        const OccupancyRect& r = it->second.rects.front();
        const i32 w = r.x1 - r.x0;
        const i32 h = r.z1 - r.z0;
        const auto x0 =
            static_cast<i32>(std::lrint(entity.position().x - static_cast<f32>(w) * 0.5f));
        const auto z0 =
            static_cast<i32>(std::lrint(entity.position().z - static_cast<f32>(h) * 0.5f));
        release_ground(entity.entity_id(), {x0, z0, x0 + w, z0 + h});
    }
    release_ground(entity.entity_id());
    if (entity.is_unit()) {
        static_cast<Unit&>(entity).free_landing_reservation(*this);
        static_cast<Unit&>(entity).free_order_reservation(this);
    }
    if (entity.is_unit()) {
        auto& unit = static_cast<Unit&>(entity);
        if (ArmyBrain* army = get_army(unit.army())) {
            unit.hold_storage(*army, {});
        }
        // Moho's Unit::OnDestroy: a structure on the ground gives its reserved
        // cells back; unless it died, the structures they overlap take theirs again.
        if (unit.reserves_skirt() && on_ground) {
            const OccupancyRect gone = unit.skirt_cells();
            reserve_ground(gone, false);
            if (!unit.is_dying() && !unit.is_being_built()) {
                const f32 pad = std::max(entity_registry_.max_skirt_reach(), 16.0f);
                entity_registry_.for_each_in_rect(
                    static_cast<f32>(gone.x0) - pad, static_cast<f32>(gone.z0) - pad,
                    static_cast<f32>(gone.x1) + pad, static_cast<f32>(gone.z1) + pad, true,
                    [&](Entity& e) {
                        auto& other = static_cast<Unit&>(e);
                        if (&other == &unit || other.destroyed() || !other.reserves_skirt()) {
                            return;
                        }
                        const OccupancyRect r = other.skirt_cells();
                        if (r.x0 < gone.x1 && gone.x0 < r.x1 && r.z0 < gone.z1 && gone.z0 < r.z1) {
                            reserve_ground(r, true);
                        }
                    });
            }
        }
    }

    // A dead structure stops blocking paths (it used to block forever).
    if (auto it = occupied_footprints_.find(entity.entity_id());
        it != occupied_footprints_.end()) {
        if (pathfinding_grid_) {
            const auto& fp = it->second;
            pathfinding_grid_->clear_obstacle(fp.x, fp.z, fp.size_x, fp.size_z);
        }
        occupied_footprints_.erase(it);
    }

    // Its manipulators and weapons go with it; their Lua tables are detached.
    if (entity.is_unit()) {
        auto& unit = static_cast<Unit&>(entity);
        if (unit.has_painted_intel()) {
            // Preserve the unit's painted handles until the next sync_intel() pass rubs them out,
            // matching Moho's deletion timing and keeping end-of-tick intel_grids_/StateIO exact.
            painted_intel_[unit.entity_id()] = unit.painted_intel();
            unit.clear_painted_intel();
        }
        if (auto* brain = get_army(unit.army())) {
            brain->record_unit_removed(unit);
        }
        unit.release_manipulators(L_);
        unit.release_weapon_scripts(L_);
        unit.end_script_task(L_); // its OnDestroy, the unit still in reach (M206w)
        // A stored unit leaves its carrier's storage; a carrier's stored
        // units go with it (Moho's ~CAiTransportImpl), destroyed once this
        // unregistration is over (M206q).
        if (unit.transport_id()) {
            if (Entity* c = entity_registry_.find(unit.transport_id()); c && c->is_unit())
                static_cast<Unit*>(c)->forget_stored(unit.entity_id());
        }
        for (const EntityId id : unit.stored_ids()) {
            stored_to_destroy_.push_back(id);
        }
    }
}

void SimState::release_script_handle(Entity& entity) {
    if (!L_) return;
    // Handles its scripts made after it was unregistered go with it too:
    // the weapon tables quietly (they never saw OnCreate, so no OnDestroy).
    if (entity.is_unit()) {
        auto& unit = static_cast<Unit&>(entity);
        unit.release_manipulators(L_);
        unit.release_weapon_scripts(L_, /*run_on_destroy=*/false);
    }
    if (entity.lua_position_ref() >= 0) {
        luaL_unref(L_, LUA_REGISTRYINDEX, entity.lua_position_ref());
        entity.set_lua_position_ref(LUA_NOREF);
    }
    // The Lua table outlives the C++ object: null its _c_object so methods
    // called on a stale handle see "destroyed" instead of freed memory, and
    // release the registry reference.
    const int ref = entity.lua_table_ref();
    if (ref < 0) return;
    lua_rawgeti(L_, LUA_REGISTRYINDEX, ref);
    if (lua_istable(L_, -1)) {
        lua_pushstring(L_, "_c_object");
        lua_pushlightuserdata(L_, nullptr);
        lua_rawset(L_, -3);
    }
    lua_pop(L_, 1);
    luaL_unref(L_, LUA_REGISTRYINDEX, ref);
    entity.set_lua_table_ref(LUA_NOREF);
}

void SimState::kill_cleanup() {
    const std::vector<EntityId> pending = entity_registry_.take_pending_kill_cleanup();
    if (pending.empty()) {
        return;
    }
    struct Due {
        size_t army;
        u64 seq;
        EntityId id;
    };
    std::vector<Due> due;
    due.reserve(pending.size());
    for (const EntityId id : pending) {
        Entity* e = entity_registry_.find(id);
        if (!e || !e->is_unit()) {
            continue;
        }
        if (!static_cast<const Unit&>(*e).needs_kill_cleanup()) {
            continue;
        }
        const i32 army = e->army();
        const bool listed = army >= 0 && static_cast<size_t>(army) < armies_.size();
        due.push_back({listed ? static_cast<size_t>(army) : armies_.size(), e->registry_seq(), id});
    }
    if (due.empty()) {
        return;
    }
    std::sort(due.begin(), due.end(), [](const Due& a, const Due& b) {
        return a.army != b.army ? a.army < b.army : a.seq < b.seq;
    });
    EntityId prev_id{};
    for (const Due& d : due) {
        if (d.id == prev_id) {
            continue;
        }
        prev_id = d.id;
        if (Entity* e = entity_registry_.find(d.id); e && e->is_unit()) {
            auto* unit = static_cast<Unit*>(e);
            if (!unit->needs_kill_cleanup()) {
                continue;
            }
            unit->kill_cleanup(L_);
        }
    }
}

void SimState::run_deletion_queue() {
    std::vector<EntityId> purged;
    std::vector<EntityId> purged_blips;
    while (const EntityId id = entity_registry_.take_destroyed()) {
        if (Entity* e = entity_registry_.find(id)) {
            on_destroy(*e);
            purged.push_back(id);
            continue;
        }
        const ReconBlip* blip = find_blip(id);
        if (!blip) {
            continue;
        }
        purged_blips.push_back(id);
        if (L_ && blip->lua_ref >= 0) {
            const int top = lua_gettop(L_);
            lua_rawgeti(L_, LUA_REGISTRYINDEX, blip->lua_ref);
            lua_pushstring(L_, "OnDestroy");
            lua_gettable(L_, top + 1);
            if (lua_isfunction(L_, -1)) {
                lua_pushvalue(L_, top + 1);
                if (lua_pcall(L_, 1, 0, 0) != 0) {
                    spdlog::warn("Blip OnDestroy error: {}", lua_tostring(L_, -1));
                }
            }
            lua_settop(L_, top);
        }
    }
    SimContext ctx = sim_context();
    for (const EntityId id : purged) {
        if (Entity* e = entity_registry_.find(id); e && e->is_unit()) {
            auto& unit = static_cast<Unit&>(*e);
            unit.end_work(ctx);
            if (!unit.is_dying() && !unit.transferred()) {
                destroy_cargo(unit);
            }
        }
        entity_registry_.unregister_entity(id);
    }
    purge_blips(purged_blips);
    entity_registry_.update_id_pools();
}

u32 SimState::take_sim_command_id() {
    const u32 serial = sim_command_ids_.take();
    sim_commands_.insert(serial);
    const u32 id = 0x80000000u | serial;
    pending_command_checks_.push_back(id);
    return id;
}

void SimState::number_command(UnitCommand& command) {
    if (command.command_id == 0) {
        command.command_id = take_sim_command_id();
    } else if ((command.command_id & 0xFF000000u) != 0x80000000u) {
        player_commands_.insert(command.command_id);
        pending_command_checks_.push_back(command.command_id);
    }
    command.serial = next_command_serial_++;
}

void SimState::delete_unheld_commands() {
    if (sim_commands_.empty() && player_commands_.empty()) {
        pending_command_checks_.clear();
        prev_rally_held_.clear();
        entity_registry_.clear_released_command_ids();
        sim_command_ids_.update();
        return;
    }
    rally_held_scratch_.clear();
    for (const Unit* unit : entity_registry_.rally_units()) {
        if (unit->destroyed() || unit->is_dying()) {
            continue;
        }
        for (const UnitCommand& c : unit->rally_orders()) {
            rally_held_scratch_.push_back(c.command_id);
        }
    }
    if (rally_held_scratch_.size() > 1) {
        std::sort(rally_held_scratch_.begin(), rally_held_scratch_.end());
        rally_held_scratch_.erase(
            std::unique(rally_held_scratch_.begin(), rally_held_scratch_.end()),
            rally_held_scratch_.end());
    }
    const auto is_held = [&](u32 cmd_id) {
        if (entity_registry_.has_live_queue_command(cmd_id)) {
            return true;
        }
        return !rally_held_scratch_.empty() &&
               std::binary_search(rally_held_scratch_.begin(), rally_held_scratch_.end(), cmd_id);
    };
    if (command_gc_full_scan_ || entity_registry_.live_queue_command_refs_dirty()) {
        command_gc_full_scan_ = false;
        pending_command_checks_.clear();
        entity_registry_.clear_released_command_ids();
        for (auto it = sim_commands_.begin(); it != sim_commands_.end();) {
            if (is_held(0x80000000u | *it)) {
                ++it;
                continue;
            }
            sim_command_ids_.give_back(*it);
            it = sim_commands_.erase(it);
        }
        std::erase_if(player_commands_, [&](u32 id) { return !is_held(id); });
        std::erase_if(formations_, [&](const auto& f) { return !is_held(f.first); });
        prev_rally_held_ = rally_held_scratch_;
        sim_command_ids_.update();
        return;
    }

    // Event-driven fast path: only commands created, released from a unit's live queue,
    // or dropped from factory rally orders since last tick can become unheld.
    entity_registry_.take_released_command_ids(pending_command_checks_);
    if (!prev_rally_held_.empty()) {
        size_t i = 0;
        size_t j = 0;
        while (i < prev_rally_held_.size()) {
            const u32 old_id = prev_rally_held_[i];
            while (j < rally_held_scratch_.size() && rally_held_scratch_[j] < old_id) ++j;
            if (j >= rally_held_scratch_.size() || rally_held_scratch_[j] != old_id) {
                pending_command_checks_.push_back(old_id);
            }
            ++i;
        }
    }
    prev_rally_held_ = rally_held_scratch_;
    if (!pending_command_checks_.empty()) {
        std::sort(pending_command_checks_.begin(), pending_command_checks_.end());
        pending_command_checks_.erase(
            std::unique(pending_command_checks_.begin(), pending_command_checks_.end()),
            pending_command_checks_.end());
        for (const u32 cmd_id : pending_command_checks_) {
            if (is_held(cmd_id)) continue;
            formations_.erase(cmd_id);
            if ((cmd_id & 0xFF000000u) == 0x80000000u) {
                const u32 serial = cmd_id & ~0x80000000u;
                if (sim_commands_.erase(serial) > 0) {
                    sim_command_ids_.give_back(serial);
                }
            } else {
                player_commands_.erase(cmd_id);
            }
        }
        pending_command_checks_.clear();
    }
    sim_command_ids_.update();
}

void SimState::destroy_orphaned_stored_units() {
    while (!stored_to_destroy_.empty()) {
        const EntityId id = stored_to_destroy_.back();
        stored_to_destroy_.pop_back();
        Entity* e = entity_registry_.find(id);
        if (!e || e->destroyed() || !e->is_unit()) continue;
        auto* unit = static_cast<Unit*>(e);
        unit->set_transport_id(EntityId());
        if (L_) unit->call_lua_method(L_, "Destroy");
        e = entity_registry_.find(id);
        if (e && !e->destroyed()) { // no script object (or no Destroy)
            entity_registry_.destroy(*e);
        }
    }
}

SimState::~SimState() {
    destroying_ = true;
    // The Lua GC's parallel-for hook, set in the constructor, stays: it captures
    // nothing and reaches only WorkerPool::instance(), which outlives every sim,
    // so a Lua state that outlives this sim still marks safely through it. Not
    // touching L_ here also keeps this safe for an owner that closes its Lua
    // state before destroying the sim, as many test fixtures do.
    {
        std::lock_guard<std::mutex> lock(g_registry_sim_mutex);
        g_registry_to_sim.erase(&entity_registry_);
    }
    // The sim Lua state may outlive this sim; it must not keep reaching the
    // sound engine through it.
    if (L_ && sound_manager_) {
        lua_pushstring(L_, "osc_sound_manager");
        lua_pushnil(L_);
        lua_rawset(L_, LUA_REGISTRYINDEX);
    }
}

void SimState::clean_up_platoons() {
    if (!L_) return;
    // A unit leaves its platoon only as it is freed (Moho's ~Unit): a dying
    // one still counts; one destroyed last tick is gone by now.
    const auto alive_entity = [this](EntityId id) -> Entity* {
        Entity* e = entity_registry_.find(id);
        return (e && !e->destroyed()) ? e : nullptr;
    };
    // Moho's AssignedSquadsAreIdle: no unit in an assigned squad (Attack,
    // Artillery, Guard, Support or Scout), alive and not dying, has an
    // order at the head of its queue.
    const auto idle = [&](const Platoon& p) {
        for (const EntityId id : p.unit_ids()) {
            if (p.unit_squad_class(id) < 1) continue;
            const Entity* e = alive_entity(id);
            if (!e || !e->is_unit()) continue;
            const auto& unit = static_cast<const Unit&>(*e);
            if (!unit.is_dying() && !unit.command_queue().empty()) return false;
        }
        return true;
    };
    for (const auto& army : armies_) {
        Platoon* pool = army->army_pool();
        std::vector<Platoon*> doomed;
        for (Platoon* p : army->live_platoons()) {
            if (!p || p->destroyed()) continue;
            bool disband = false;
            // (Moho would disband even the pool so; the engine keeps it, as it
            // does through DisbandPlatoon: new units go to it.)
            if (p->disband_on_idle() && p != pool && idle(*p)) {
                // Its units go to the pool's unassigned squad first.
                if (pool) {
                    const int pool_ref = pool->lua_table_ref();
                    for (const EntityId id : p->unit_ids()) {
                        Entity* e = alive_entity(id);
                        if (!e) continue;
                        pool->add_unit(id);
                        pool->set_unit_squad(id, "Unassigned");
                        if (e->lua_table_ref() < 0 || pool_ref < 0) continue;
                        lua_rawgeti(L_, LUA_REGISTRYINDEX, e->lua_table_ref());
                        lua_pushstring(L_, "PlatoonHandle");
                        lua_rawgeti(L_, LUA_REGISTRYINDEX, pool_ref);
                        lua_rawset(L_, -3);
                        lua_pop(L_, 1);
                    }
                    p->clear_units();
                }
                disband = true;
            }
            if (!disband && p->unique_name().empty()) {
                bool any_alive = false;
                for (const EntityId id : p->unit_ids()) {
                    if (alive_entity(id) != nullptr) {
                        any_alive = true;
                        break;
                    }
                }
                if (!any_alive) disband = true;
            }
            if (!disband) continue;
            doomed.push_back(p);
        }
        // Out of the army's platoons first, then each one's OnDestroy.
        for (Platoon* p : doomed) {
            army->destroy_platoon(p);
        }
        for (Platoon* p : doomed) {
            const int ref = p->lua_table_ref();
            if (ref < 0) continue;
            p->set_lua_table_ref(-2); // LUA_NOREF
            const int top = lua_gettop(L_);
            lua_rawgeti(L_, LUA_REGISTRYINDEX, ref);
            const int table = lua_gettop(L_);
            lua_pushstring(L_, "OnDestroy");
            lua_gettable(L_, table);
            if (lua_isfunction(L_, -1)) {
                lua_pushvalue(L_, table);
                if (lua_pcall(L_, 1, 0, 0) != 0) {
                    const char* err = lua_tostring(L_, -1);
                    const std::string message =
                        std::string("Platoon OnDestroy error: ") + (err ? err : "(unknown)");
                    spdlog::warn("{}", message);
                    if (test_status::count_lua_failures()) test_status::record_failure(message);
                }
            }
            lua_settop(L_, top);
            // Scripts still holding it see a platoon that no longer exists.
            lua_rawgeti(L_, LUA_REGISTRYINDEX, ref);
            lua_pushstring(L_, "_c_object");
            lua_pushnil(L_);
            lua_rawset(L_, -3);
            lua_settop(L_, top);
            luaL_unref(L_, LUA_REGISTRYINDEX, ref);
        }
    }
}

Entity* SimState::attach_parent(const Entity& e) const {
    EntityId id = e.parent_entity_id();
    if (e.is_collision_beam()) {
        id = e.beam_launcher_id();
    } else if (e.is_unit() && static_cast<const Unit&>(e).transport_id()) {
        id = static_cast<const Unit&>(e).transport_id();
    }
    return id ? entity_registry_.find(id) : nullptr;
}

void SimState::follow_parent(Entity& e, const Entity& parent) {
    if (e.is_unit() && static_cast<const Unit&>(e).transport_id()) {
        if (parent.is_unit()) {
            static_cast<Unit&>(e).hang_from(static_cast<const Unit&>(parent));
        }
        return;
    }
    // Moho's CalculateAttachedTransform (M211k).
    const BonePose own =
        e.is_unit() ? unit_bone_local_transform(static_cast<const Unit&>(e), e.attached_bone())
                    : e.bone_local_transform(e.attached_bone());
    const BonePose at =
        attached_moho(own, compose_moho({e.parent_offset(), Quaternion{}},
                                        parent.bone_world_transform(e.parent_bone())));
    e.set_position(at.position);
    e.set_orientation(at.rotation);
    // Attaching is a jump, and so is following a parent that jumped since: the renderer pops it.
    if (e.followed_parent_snap() != parent.snap_serial()) {
        e.note_snap();
        e.set_followed_parent_snap(parent.snap_serial());
    }
}

void SimState::refollow_attached() {
    if (followed_.empty()) return;
    const bool pointers_valid = entity_registry_.destroy_epoch() == follow_destroy_epoch_;
    for (const Followed& f : followed_) {
        Entity* e = pointers_valid ? f.e_ptr : entity_registry_.find(f.id);
        const Entity* parent = pointers_valid ? f.parent_ptr : entity_registry_.find(f.parent);
        if (!e || !parent) {
            continue;
        }
        const Vector3& p = parent->pending_position();
        const Quaternion& q = parent->pending_orientation();
        if (p.x == f.at.x && p.y == f.at.y && p.z == f.at.z && q.x == f.facing.x &&
            q.y == f.facing.y && q.z == f.facing.z && q.w == f.facing.w) {
            continue;
        }
        if (attach_parent(*e) != parent) {
            continue;
        }
        if (e->is_collision_beam()) {
            repose_collision_beam(entity_registry_, *e);
        } else {
            follow_parent(*e, *parent);
        }
    }
}

void SimState::crash_impact(Unit& unit, const char* surface) {
    if (unit.destroyed()) {
        return;
    }
    const EntityId id = unit.entity_id();
    if (!L_ || unit.lua_table_ref() < 0) {
        entity_registry_.destroy(unit);
        return;
    }
    Entity* e = entity_registry_.find(id);
    if (!e || e->destroyed() || e->lua_table_ref() < 0) {
        return;
    }
    const int top = lua_gettop(L_);
    lua_rawgeti(L_, LUA_REGISTRYINDEX, e->lua_table_ref());
    lua_pushstring(L_, "OnImpact");
    lua_gettable(L_, -2);
    bool handled = false;
    if (lua_isfunction(L_, -1)) {
        lua_pushvalue(L_, top + 1);
        lua_pushstring(L_, surface);
        lua_pushnil(L_);
        if (lua_pcall(L_, 3, 0, 0) == 0) {
            handled = true;
        } else {
            const char* err = lua_tostring(L_, -1);
            const std::string message = std::string("OnImpact error: ") + (err ? err : "(unknown)");
            spdlog::warn("{}", message);
            if (test_status::count_lua_failures()) {
                test_status::record_failure(message);
            }
        }
    }
    lua_settop(L_, top);
    // Nothing will play this death out (no OnImpact, or it broke):
    // finish it, as Kill does when OnKilled fails, rather than leave
    // a dead unit lying there forever.
    // But one that isn't an aircraft plays its death out from OnKilled, wherever it is.
    e = entity_registry_.find(id);
    if (handled || !e || e->destroyed() || !static_cast<Unit*>(e)->can_fly()) {
        return;
    }
    if (e->lua_table_ref() >= 0) {
        lua_rawgeti(L_, LUA_REGISTRYINDEX, e->lua_table_ref());
        lua_pushstring(L_, "Destroy");
        lua_gettable(L_, -2);
        if (lua_isfunction(L_, -1)) {
            lua_pushvalue(L_, top + 1);
            if (lua_pcall(L_, 1, 0, 0) != 0) {
                spdlog::warn("Destroy error: {}", lua_tostring(L_, -1));
            }
        }
        lua_settop(L_, top);
    }
    e = entity_registry_.find(id);
    if (e && !e->destroyed()) {
        entity_registry_.destroy(*e);
    }
}

void SimState::rebuild_raised_platform_grid(const std::vector<Unit*>& platforms) const {
    raised_platform_boxes_.clear();
    raised_platform_cached_count_ = platforms.size();
    raised_platforms_grid_dirty_ = false;
    if (platforms.empty()) {
        raised_platform_cells_.clear();
        raised_platform_grid_w_ = 0;
        raised_platform_grid_h_ = 0;
        return;
    }
    const u32 map_w = terrain_ ? terrain_->map_width() : 512u;
    const u32 map_h = terrain_ ? terrain_->map_height() : 512u;
    constexpr u32 kCellShift = 5; // 32u cells
    constexpr f32 kInvCell = 1.0f / 32.0f;
    raised_platform_grid_w_ = std::max(1u, (map_w + 31u) >> kCellShift);
    raised_platform_grid_h_ = std::max(1u, (map_h + 31u) >> kCellShift);
    const size_t cell_count =
        static_cast<size_t>(raised_platform_grid_w_) * raised_platform_grid_h_;
    raised_platform_cells_.assign((cell_count + 63u) >> 6, 0ull);
    raised_platform_boxes_.reserve(platforms.size());

    const auto clamp_cell = [](f32 w, u32 limit) -> u32 {
        if (!std::isfinite(w) || w <= 0.0f) return 0u;
        const f32 c = std::floor(w * kInvCell);
        if (c >= static_cast<f32>(limit - 1u)) return limit - 1u;
        return static_cast<u32>(c);
    };

    for (const Unit* s : platforms) {
        if (!s || s->destroyed() || s->collision_shape().type == CollisionShapeType::NONE) {
            continue;
        }
        const f32 pad = std::max(EntityRegistry::COLLIDER_REACH, s->shape_reach());
        const Vector3& sp = s->position();
        const f32 min_x = sp.x - pad;
        const f32 max_x = sp.x + pad;
        const f32 min_z = sp.z - pad;
        const f32 max_z = sp.z + pad;
        raised_platform_boxes_.push_back({min_x, min_z, max_x, max_z, s});
        const u32 cx0 = clamp_cell(min_x, raised_platform_grid_w_);
        const u32 cx1 = clamp_cell(max_x, raised_platform_grid_w_);
        const u32 cz0 = clamp_cell(min_z, raised_platform_grid_h_);
        const u32 cz1 = clamp_cell(max_z, raised_platform_grid_h_);
        for (u32 cz = cz0; cz <= cz1; ++cz) {
            const size_t row = static_cast<size_t>(cz) * raised_platform_grid_w_;
            for (u32 cx = cx0; cx <= cx1; ++cx) {
                const size_t idx = row + cx;
                raised_platform_cells_[idx >> 6] |= (u64{1} << (idx & 63u));
            }
        }
    }
}

Entity::Walk SimState::step_entity(Entity& e, bool attached, SimContext& ctx,
                                   const ProjectileSpeculativeStep* proj_spec,
                                   const LineColliderGrid* line_grid, bool proj_spec_delta_verified,
                                   const Unit::StepPrepass* unit_prepass,
                                   const SurfaceCollisionHits* col_hits, bool unit_spatial_valid,
                                   bool unit_platform_valid, bool unit_prop_valid,
                                   bool unit_stationary_fast) {
    if (e.is_unit()) {
        auto& unit = static_cast<Unit&>(e);
        if (!unit_stationary_fast) {
            if (unit_prepass && unit_platform_valid && unit_prepass->has_platform_check &&
                !unit_prepass->platform_overflow) {
                if (unit_prepass->platform_hit_count > 0) {
                    std::vector<EntityId> met(unit_prepass->platform_hits.begin(),
                                              unit_prepass->platform_hits.begin() +
                                                  unit_prepass->platform_hit_count);
                    unit.set_raised_platform_candidates(std::move(met));
                } else if (!unit.raised_platform_candidates().empty()) {
                    unit.set_raised_platform_candidates({});
                }
            } else {
                const auto& platforms = entity_registry_.raised_platform_structures();
                if (platforms.empty()) {
                    if (!unit.raised_platform_candidates().empty() && unit.has_motion() &&
                        !unit.is_being_built()) {
                        const Vector3& ov = unit.motion_velocity();
                        if (ov.x * ov.x + ov.y * ov.y + ov.z * ov.z > 0.000001f ||
                            unit.surface_collision()) {
                            unit.set_raised_platform_candidates({});
                        }
                    }
                } else if (unit.has_motion() && !unit.is_being_built()) {
                    const Vector3& ov = unit.motion_velocity();
                    if (ov.x * ov.x + ov.y * ov.y + ov.z * ov.z > 0.000001f ||
                        unit.surface_collision()) {
                        if (raised_platforms_grid_dirty_ ||
                            raised_platform_cached_count_ != platforms.size()) {
                            rebuild_raised_platform_grid(platforms);
                        }
                        bool may_hit = false;
                        if (!raised_platform_boxes_.empty() && !surface_collision_off(unit)) {
                            const Vector3& up = unit.position();
                            if (!unit.has_reliable_world_aabb_y() || !std::isfinite(up.x) ||
                                !std::isfinite(up.z)) {
                                may_hit = true;
                            } else {
                                // Conservative upper bound on reach_x / reach_z for any unit
                                // quaternion.
                                const f32 u_reach = unit.size_x() * 0.5f + unit.size_y() +
                                                    unit.size_z() * 0.5f + 0.01f;
                                constexpr f32 kInvCell = 1.0f / 32.0f;
                                const auto clamp_cell = [](f32 w, u32 limit) -> u32 {
                                    if (w <= 0.0f) return 0u;
                                    const f32 c = std::floor(w * kInvCell);
                                    if (c >= static_cast<f32>(limit - 1u)) return limit - 1u;
                                    return static_cast<u32>(c);
                                };
                                const u32 cx0 = clamp_cell(up.x - u_reach, raised_platform_grid_w_);
                                const u32 cx1 = clamp_cell(up.x + u_reach, raised_platform_grid_w_);
                                const u32 cz0 = clamp_cell(up.z - u_reach, raised_platform_grid_h_);
                                const u32 cz1 = clamp_cell(up.z + u_reach, raised_platform_grid_h_);
                                for (u32 cz = cz0; cz <= cz1 && !may_hit; ++cz) {
                                    const size_t row =
                                        static_cast<size_t>(cz) * raised_platform_grid_w_;
                                    for (u32 cx = cx0; cx <= cx1; ++cx) {
                                        const size_t idx = row + cx;
                                        if ((raised_platform_cells_[idx >> 6u] &
                                             (u64{1} << (idx & 63u))) != 0) {
                                            may_hit = true;
                                            break;
                                        }
                                    }
                                }
                            }
                        }
                        if (!may_hit) {
                            if (!unit.raised_platform_candidates().empty()) {
                                unit.set_raised_platform_candidates({});
                            }
                        } else {
                            std::vector<EntityId> met;
                            const OrientedBox box = oriented_box(
                                unit.position(), unit.orientation(),
                                {unit.size_x() * 0.5f, unit.size_y(), unit.size_z() * 0.5f});
                            Vector3 qlo;
                            Vector3 qhi;
                            box_bounds(box, qlo, qhi);
                            const f32 qmin_x = qlo.x;
                            const f32 qmax_x = qhi.x;
                            const f32 qmin_z = qlo.z;
                            const f32 qmax_z = qhi.z;
                            for (const RaisedPlatformBox& pb : raised_platform_boxes_) {
                                if (pb.unit == &unit || pb.max_x < qmin_x || pb.min_x > qmax_x ||
                                    pb.max_z < qmin_z || pb.min_z > qmax_z) {
                                    continue;
                                }
                                if (pb.unit->destroyed() ||
                                    pb.unit->collision_shape().type == CollisionShapeType::NONE) {
                                    continue;
                                }
                                const auto shape = collision_box(*pb.unit);
                                if (shape && box_contact(*shape, box)) {
                                    met.push_back(pb.unit->entity_id());
                                }
                            }
                            // When two or more raised-platform structures overlap the same unit,
                            // re-collect in the collision cells' order for the tie-break.
                            const CollisionCells& cells = entity_registry_.collision_cells();
                            if (met.size() > 1 && cells.initialized()) {
                                met.clear();
                                const auto add = [&](const Entity& ce) {
                                    if (&ce == &unit || ce.destroyed()) {
                                        return;
                                    }
                                    const auto& cu = static_cast<const Unit&>(ce);
                                    if (cu.is_mobile() || !cu.has_raised_platforms()) {
                                        return;
                                    }
                                    const auto shape = collision_box(ce);
                                    if (shape && box_contact(*shape, box)) {
                                        met.push_back(ce.entity_id());
                                    }
                                };
                                const CollisionCells::Rect rect =
                                    CollisionCells::box_rect(qmin_x, qmin_z, qmax_x, qmax_z);
                                cells.for_each_in_rect(rect, true, false, false, add);
                            }
                            if (!met.empty() || !unit.raised_platform_candidates().empty()) {
                                unit.set_raised_platform_candidates(std::move(met));
                            }
                        }
                    }
                }
            }
            if (unit_spatial_valid && unit_prop_valid && unit_prepass &&
                unit_prepass->has_surface_collision) {
                if (unit_prepass->surface_collision_nonempty && col_hits) {
                    apply_surface_collision_hits(L_, sim_random_, unit, *col_hits);
                }
            } else {
                collide_surface(entity_registry_, L_, sim_random_, unit, tick_count(),
                                moho_pathing_);
            }
        }
        struct StepPrepassGuard {
            ~StepPrepassGuard() { Unit::set_step_prepass(nullptr); }
        } prepass_guard;
        Unit::set_step_prepass(unit_prepass);
        unit.update(SECONDS_PER_TICK, ctx, unit_stationary_fast);
        Unit::set_step_prepass(nullptr);
        unit.note_queue_head();
        return Entity::Walk::Stepping;
    }
    if (e.is_projectile()) {
        static_cast<Projectile&>(e).update(SECONDS_PER_TICK, entity_registry_, L_, terrain_.get(),
                                           tick_count(), line_grid, proj_spec, proj_world_epoch_,
                                           proj_spec_delta_verified);
        return Entity::Walk::Stepping;
    }
    if (e.is_collision_beam()) {
        return step_collision_beam(*this, L_, e) ? Entity::Walk::Stepping : Entity::Walk::Done;
    }
    // Moho's Entity::MotionTick.
    if (attached) {
        return Entity::Walk::Stepping;
    }
    if (!e.is_prop() || !static_cast<const Prop&>(e).has_motor()) {
        return Entity::Walk::Parked;
    }
    auto& prop = static_cast<Prop&>(e);
    prop.step_fall(terrain_.get());
    if (prop.sink_rate != 0) {
        Vector3 p = prop.pending_position();
        p.y += prop.sink_rate * static_cast<f32>(SECONDS_PER_TICK);
        prop.set_position(p);
    }
    return Entity::Walk::Stepping;
}

VictoryMode parse_victory_mode(const std::string& value) {
    std::string v;
    v.reserve(value.size());
    for (unsigned char c : value) v.push_back(static_cast<char>(std::tolower(c)));

    // Canonical FA option keys plus friendly aliases (lobby label text).
    if (v == "sandbox" || v == "none") return VictoryMode::Sandbox;
    if (v == "domination" || v == "supremacy" || v == "dominance")
        return VictoryMode::Domination;
    if (v == "eradication" || v == "annihilation")
        return VictoryMode::Eradication;
    // decapitation (a FAF condition) is ACU-kill, like demoralization.
    if (v == "demoralization" || v == "assassination" || v == "decapitation")
        return VictoryMode::Demoralization;
    return VictoryMode::Demoralization; // FA default
}

void SimState::set_victory_condition(std::string mode) {
    std::transform(mode.begin(), mode.end(), mode.begin(),
                   [](unsigned char c) {
                       return static_cast<char>(std::tolower(c));
                   });
    victory_mode_ = parse_victory_mode(mode);
    victory_condition_ = std::move(mode);
}

ShareMode parse_share_mode(const std::string& value) {
    std::string v;
    v.reserve(value.size());
    for (unsigned char c : value) v.push_back(static_cast<char>(std::tolower(c)));

    if (v == "fullshare" || v == "full") return ShareMode::FullShare;
    if (v == "civiliandeserter") return ShareMode::CivilianDeserter;
    if (v == "partialshare") return ShareMode::PartialShare;
    if (v == "transfertokiller") return ShareMode::TransferToKiller;
    if (v == "defectors") return ShareMode::Defectors;
    return ShareMode::ShareUntilDeath; // FA default
}

void SimState::set_share_condition(std::string mode) {
    std::transform(mode.begin(), mode.end(), mode.begin(),
                   [](unsigned char c) {
                       return static_cast<char>(std::tolower(c));
                   });
    share_mode_ = parse_share_mode(mode);
    share_condition_ = std::move(mode);
}

FogMode parse_fog_mode(const std::string& value) {
    std::string v;
    v.reserve(value.size());
    for (unsigned char c : value) v.push_back(static_cast<char>(std::tolower(c)));
    if (v == "none" || v == "off") return FogMode::None;
    return FogMode::Explored; // FA default (covers "explored")
}

void SimState::set_fog_of_war(const std::string& mode) {
    fog_mode_ = parse_fog_mode(mode);
    ++target_world_epoch_;
    ++intel_world_epoch_;
    // Without fog there are no sight grids (and with it, they're needed)
    if (intel_grids_ && intel_grids_->fog_of_war() != (fog_mode_ != FogMode::None))
        build_intel_grids();
}

void SimState::set_no_rush(f32 seconds, f32 radius) {
    no_rush_seconds_ = seconds > 0.0f ? seconds : 0.0f;
    if (radius > 0.0f) no_rush_radius_ = radius;
    ++target_world_epoch_;
}

Vector3 SimState::clamp_to_playable(const Vector3& pos, i32 army) const {
    const ArmyBrain* brain = army >= 0 ? army_at(static_cast<size_t>(army)) : nullptr;
    if (!brain || !brain->use_whole_map()) return clamp_to_playable(pos);
    return clamp_to_map(pos);
}

Vector3 SimState::keep_motion_target(const Vector3& target, i32 army) const {
    return has_playable_rect_ ? clamp_to_playable(target, army) : clamp_to_map(target);
}

Vector3 SimState::clamp_to_map(const Vector3& pos) const {
    if (!terrain_) {
        return pos;
    }
    Vector3 clamped = pos;
    const auto width = static_cast<f32>(terrain_->map_width());
    const auto height = static_cast<f32>(terrain_->map_height());
    clamped.x = std::clamp(clamped.x, 0.0f, width);
    clamped.z = std::clamp(clamped.z, 0.0f, height);
    return clamped;
}

bool SimState::is_valid_teleport_destination(
    const Unit& unit, const Vector3& destination) const {
    f32 half_x = std::max(unit.footprint_size_x(), 1.0f) * 0.5f;
    f32 half_z = std::max(unit.footprint_size_z(), 1.0f) * 0.5f;

    if (has_playable_rect_) {
        if (destination.x - half_x < playable_x0_ ||
            destination.x + half_x > playable_x1_ ||
            destination.z - half_z < playable_z0_ ||
            destination.z + half_z > playable_z1_) {
            return false;
        }
    }

    if (pathfinding_grid_) {
        u32 gx0, gz0, gx1, gz1;
        pathfinding_grid_->world_to_grid(destination.x - half_x,
                                         destination.z - half_z, gx0, gz0);
        pathfinding_grid_->world_to_grid(destination.x + half_x,
                                         destination.z + half_z, gx1, gz1);
        for (u32 gz = gz0; gz <= gz1; ++gz) {
            for (u32 gx = gx0; gx <= gx1; ++gx) {
                if (!pathfinding_grid_->is_passable_for(gx, gz,
                                                        unit.layer())) {
                    return false;
                }
            }
        }
    }

    auto nearby = entity_registry_.collect_in_rect(
        destination.x - half_x, destination.z - half_z,
        destination.x + half_x, destination.z + half_z);
    for (EntityId id : nearby) {
        if (id == unit.entity_id()) continue;
        auto* entity = entity_registry_.find(id);
        if (!entity || entity->destroyed() || !entity->is_unit()) continue;
        auto* other = static_cast<const Unit*>(entity);
        f32 other_half_x = std::max(other->footprint_size_x(), 1.0f) * 0.5f;
        f32 other_half_z = std::max(other->footprint_size_z(), 1.0f) * 0.5f;
        const auto& other_pos = other->position();
        bool overlaps_x = std::abs(destination.x - other_pos.x) <
                          (half_x + other_half_x);
        bool overlaps_z = std::abs(destination.z - other_pos.z) <
                          (half_z + other_half_z);
        if (overlaps_x && overlaps_z) return false;
    }

    return true;
}

void SimState::set_terrain(std::unique_ptr<map::Terrain> terrain) {
    ++terrain_epoch_;
    ++occupancy_epoch_;
    path_tables_.reset(); // they read the old map (build_pathfinding_grid makes new)
    prepare_move_cache_.clear();
    terrain_ = std::move(terrain);
    // One cell of the occupation grid a map cell, empty (the map's
    // structures and props claim theirs as they are made).
    occupancy_ =
        terrain_ ? OccupancyGrid(terrain_->map_width(), terrain_->map_height()) : OccupancyGrid();
    ground_occupants_.clear();
}

bool SimState::flatten_map_rect(i32 x, i32 z, i32 size_x, i32 size_z, f32 elevation) {
    if (!terrain_) {
        return false;
    }
    const auto flat = terrain_->flatten(x, z, size_x, size_z, elevation);
    if (!flat) {
        return false;
    }
    ++target_world_epoch_;
    ++proj_world_epoch_;
    ++terrain_epoch_;
    ++unit_step_world_epoch_;
    entity_registry_.note_favors_water_changed();
    const i32 lo_x = std::max(0, x - 1);
    const i32 lo_z = std::max(0, z - 1);
    // The default pathing's cells there are classed afresh (structures
    // stay marked on them).
    if (pathfinding_grid_) {
        pathfinding_grid_->refresh_terrain(terrain_->heightmap(), flat->x0, flat->z0, flat->x1,
                                           flat->z1);
    }
    const f32 mid_x = static_cast<f32>(lo_x + flat->x1) * 0.5f;
    const f32 mid_z = static_cast<f32>(lo_z + flat->z1) * 0.5f;
    const auto reach_x = static_cast<f32>(flat->x1 - lo_x);
    const auto reach_z = static_cast<f32>(flat->z1 - lo_z);
    const OrientedBox box =
        oriented_box({mid_x, 0.0f, mid_z}, Quaternion{}, {reach_x, 100.0f, reach_z});
    std::vector<EntityId> warped;
    const auto visit_unit = [&](Entity& e) {
        if (!e.is_unit()) return;
        auto& unit = static_cast<Unit&>(e);
        if (unit.destroyed() || unit.is_dying()) {
            return;
        }
        if (unit.layer() != "Land" && unit.layer() != "Seabed") {
            return;
        }
        if (!shape_meets_box(unit, box)) {
            return;
        }
        if (!unit.has_motion()) {
            warped.push_back(unit.entity_id());
        } else if (moho_pathing_) {
            unit.set_surface_collision(true);
        } else {
            Vector3 p = unit.pending_position();
            p.y = unit.ground_y(terrain_.get(), p.x, p.z);
            unit.set_position(p);
        }
    };
    const CollisionCells& cells = entity_registry_.collision_cells();
    if (cells.initialized()) {
        // Query only units whose collision bounds overlap the flattened box,
        // plus the tiny list of unindexed units (avoids an O(N) full-registry
        // walk across 17k-32k units on every TerrainUtils FlattenMapRect call).
        cells.for_each_in_rect(CollisionCells::box_rect(mid_x - reach_x, mid_z - reach_z,
                                                        mid_x + reach_x, mid_z + reach_z),
                               true, false, false, visit_unit);
        for (const Entity* ce : cells.unindexed_units()) {
            if (ce) {
                if (Entity* e = entity_registry_.find(ce->entity_id())) visit_unit(*e);
            }
        }
        if (warped.size() > 1) {
            std::sort(warped.begin(), warped.end());
            warped.erase(std::unique(warped.begin(), warped.end()), warped.end());
        }
    } else {
        entity_registry_.for_each_unit(visit_unit);
    }
    for (const EntityId id : warped) {
        auto* unit = static_cast<Unit*>(entity_registry_.find(id));
        if (unit && !unit->destroyed()) {
            unit->warp(terrain_.get(), unit->position(), L_);
        }
    }
    return true;
}

void SimState::set_sound_manager(audio::SoundManager* mgr) {
    sound_manager_ = mgr;
}

void SimState::set_bone_cache(std::unique_ptr<BoneCache> cache) {
    bone_cache_ = std::move(cache);
}

void SimState::set_anim_cache(std::unique_ptr<AnimCache> cache) {
    anim_cache_ = std::move(cache);
}

void SimState::build_pathfinding_grid() {
    if (!terrain_) return;
    // Reset pathfinder first — it holds a reference to the old grid
    pathfinder_.reset();
    pathfinding_grid_ = std::make_unique<map::PathfindingGrid>(
        terrain_->heightmap(), terrain_->water_elevation(),
        terrain_->has_water());
    pathfinder_ = std::make_unique<map::Pathfinder>(*pathfinding_grid_);
    spdlog::info("Built pathfinding grid: {}x{} cells (cell_size={})",
                 pathfinding_grid_->grid_width(),
                 pathfinding_grid_->grid_height(),
                 pathfinding_grid_->cell_size());
    reset_path_tables();
}

void SimState::reset_path_tables() {
    entity_registry_.invalidate_unit_indexes();
    prepare_move_cache_.clear();
    path_tables_.reset();
    if (!terrain_ || !blueprint_store_ || blueprint_store_->footprint_classes().empty()) return;
    path_tables_ =
        std::make_unique<PathTables>(blueprint_store_->footprint_classes(), *terrain_, occupancy_);
}

ArmyBrain& SimState::add_army(const std::string& name,
                               const std::string& nickname) {
    auto brain = std::make_unique<ArmyBrain>();
    brain->set_index(static_cast<i32>(armies_.size()));
    brain->set_name(name);
    brain->set_nickname(nickname);
    brain->bind_alliance_epochs(&alliance_epoch_, &target_world_epoch_, &proj_world_epoch_,
                                &intel_world_epoch_);
    armies_.push_back(std::move(brain));
    entity_registry_.set_active_recon_armies(static_cast<u32>(armies_.size()));
    return *armies_.back();
}

void SimState::generate_army_start(ArmyBrain& brain) {
    const f32 scale = std::bit_cast<f32>(0x2F4CCCCCu);
    const f32 fx = SimRandom::mul_word(scale, sim_random_.next_u32()) + 0.1f;
    const f32 fz = SimRandom::mul_word(scale, sim_random_.next_u32()) + 0.1f;
    const f32 x = terrain_ ? static_cast<f32>(terrain_->map_width()) * fx : 0.0f;
    const f32 z = terrain_ ? static_cast<f32>(terrain_->map_height()) * fz : 0.0f;
    const f32 y = terrain_ ? terrain_->get_surface_height(x, z) : 0.0f;
    brain.set_start_position({x, y, z});
}

ArmyBrain* SimState::get_army(i32 index) {
    if (index < 0 || index >= static_cast<i32>(armies_.size()))
        return nullptr;
    return armies_[index].get();
}

const ArmyBrain* SimState::get_army(i32 index) const {
    if (index < 0 || index >= static_cast<i32>(armies_.size())) {
        return nullptr;
    }
    return armies_[index].get();
}

ArmyBrain* SimState::get_army_by_name(const std::string& name) {
    for (auto& brain : armies_) {
        if (brain->name() == name) return brain.get();
    }
    return nullptr;
}

void SimState::set_alliance_one_way(i32 army, i32 other, Alliance alliance) {
    ArmyBrain* brain = get_army(army);
    if (!brain) {
        return;
    }
    brain->set_alliance(other, alliance);
    entity_registry_.coords_army_to_tail(army);
}

void SimState::set_alliance(i32 army1, i32 army2, Alliance alliance) {
    set_alliance_one_way(army1, army2, alliance);
    set_alliance_one_way(army2, army1, alliance);
    ++target_world_epoch_;
    ++proj_world_epoch_;
    ++terrain_epoch_;
    ++unit_step_world_epoch_;
    ++intel_world_epoch_;
}

namespace {

/// The armies as the decals' sight rules ask about them (M212c): "can
/// detect" is line of sight now over some part of the decal's bounds, the
/// army's or an ally's (M215g: by the decal's height, under the water the
/// water grid).
class SimDecalArmies final : public DecalArmies {
public:
    explicit SimDecalArmies(const SimState& sim) : sim_(sim) {}
    size_t count() const override { return sim_.army_count(); }
    bool exists(size_t index) const override { return sim_.army_at(index) != nullptr; }
    bool civilian(size_t index) const override {
        const ArmyBrain* brain = sim_.army_at(index);
        return brain && brain->is_civilian();
    }
    bool allied(size_t army, size_t other) const override {
        return sim_.is_ally(static_cast<i32>(army), static_cast<i32>(other));
    }
    bool detects(size_t observer, const DecalBounds& rect, f32 y) const override {
        return sim_.los_in(rect.min_x, rect.min_z, rect.max_x, rect.max_z, y,
                           static_cast<u32>(observer));
    }

private:
    const SimState& sim_;
};

inline bool any_in_vision_mask(const u8* mask, u32 width, u32 height, u32 cell, f32 x0, f32 z0,
                               f32 x1, f32 z1) {
    const auto g = static_cast<f32>(cell);
    const auto lo = [&](f32 w) { return static_cast<i64>(std::floor(std::floor(w) / g)); };
    const auto hi = [&](f32 w) { return static_cast<i64>(std::ceil(std::ceil(w) / g)); };
    const i64 gx0 = std::max<i64>(0, lo(x0));
    const i64 gz0 = std::max<i64>(0, lo(z0));
    const i64 gx1 = std::min<i64>(width, hi(x1));
    const i64 gz1 = std::min<i64>(height, hi(z1));
    for (i64 z = gz0; z < gz1; ++z) {
        const u8* row = mask + static_cast<size_t>(z) * width;
        for (i64 x = gx0; x < gx1; ++x)
            if (row[static_cast<size_t>(x)] != 0) return true;
    }
    return false;
}

} // namespace

u32 SimState::decal_sight(const DecalSpec& spec) const {
    return decal_sight_at_creation(spec, SimDecalArmies(*this));
}

void SimState::track_decal_if_unsettled(u32 effect_id, const DecalSpec& spec, u32 seen_by) {
    const SimDecalArmies armies(*this);
    const u32 lookers = decal_sight_lookers(armies);
    if (!decal_sight_settled(spec, seen_by, tick_count_, tick_count_ + 1, lookers)) {
        unsettled_decals_.push_back(effect_id);
    }
}

u32 SimState::init_decal_sight(u32 effect_id, const DecalSpec& spec) {
    const size_t count = armies_.size();
    u32 seen = 0;
    u32 lookers = 0;
    for (size_t i = 0; i < count && i < 32; ++i) {
        if (armies_[i] && !armies_[i]->is_civilian()) lookers |= (u32{1} << i);
    }
    if (spec.splat && spec.army >= 0 && static_cast<size_t>(spec.army) < count &&
        armies_[static_cast<size_t>(spec.army)]) {
        const size_t src = static_cast<size_t>(spec.army);
        const ArmyBrain& src_brain = *armies_[src];
        if (!src_brain.is_civilian()) {
            // Non-civilian splat: visible to all armies immediately and permanently settled.
            seen = count >= 32 ? ~u32{0} : ((u32{1} << count) - 1u);
            return seen;
        }
        // Civilian splat: visible to allies of source army.
        for (size_t i = 0; i < count && i < 32; ++i) {
            if (src_brain.is_ally(static_cast<i32>(i))) seen |= (u32{1} << i);
        }
    } else {
        seen = decal_sight_at_creation(spec, SimDecalArmies(*this));
    }
    if (!decal_sight_settled(spec, seen, tick_count_, tick_count_ + 1, lookers)) {
        unsettled_decals_.push_back(effect_id);
    }
    return seen;
}

void SimState::update_decal_sight() {
    if (unsettled_decals_.empty()) return;
    const SimDecalArmies armies(*this);
    const u32 lookers = decal_sight_lookers(armies);
    const size_t n = unsettled_decals_.size();
    const u32 cur_tick = tick_count_;
    const u32 next_tick = cur_tick + 1;
    const size_t count = army_count();
    const size_t turn = count > 0 ? (cur_tick % count) : 0;
    const bool turn_can_look =
        count > 0 && turn < 32 && armies.exists(turn) && !armies.civilian(turn);

    if (!turn_can_look) {
        // Seen masks cannot change on a civilian/invalid turn; only drop expired splats.
        size_t kept = 0;
        for (const u32 id : unsettled_decals_) {
            IEffect* fx = effect_registry_.find(id);
            if (!fx || !fx->decal()) continue;
            if (!decal_sight_settled(*fx->decal(), fx->seen_by(), fx->created_tick(), next_tick,
                                     lookers))
                unsettled_decals_[kept++] = id;
        }
        unsettled_decals_.resize(kept);
        return;
    }

    const u32 turn_bit = u32{1} << turn;
    u32 reveal_mask = 0;
    u32 valid_source_mask = 0;
    u32 allied_source_mask = 0;
    for (size_t j = 0; j < count; ++j) {
        if (!armies.exists(j)) continue;
        if (j < 32) {
            const u32 b = u32{1} << j;
            valid_source_mask |= b;
            if (armies.allied(j, turn)) reveal_mask |= b;
            if (armies.allied(turn, j)) allied_source_mask |= b;
        }
    }

    const bool has_grids = intel_grids_ && turn < intel_grids_->armies();
    const bool fog = has_grids ? intel_grids_->fog_of_war() : false;
    const f32 water_y = water_surface();
    const u32 sharers = has_grids ? intel_sharers(static_cast<u32>(turn)) : 0u;
    const u32 grid_armies = has_grids ? intel_grids_->armies() : 0u;

    std::array<const map::IntelGrid*, 32> vision_grids{};
    std::array<const map::IntelGrid*, 32> water_grids{};
    std::array<const map::IntelGrid*, 32> omni_grids{};
    size_t n_vision = 0;
    size_t n_water = 0;
    size_t n_omni = 0;
    const map::IntelGrid* vc_grid = nullptr;
    bool has_vc = false;

    if (has_grids) {
        vc_grid = &intel_grids_->grid(static_cast<u32>(turn), map::IntelLayer::VisionCounter);
        has_vc = vc_grid->has_sources();
        for (u32 a = 0; a < grid_armies && a < 32; ++a) {
            if ((sharers >> a & 1u) == 0) continue;
            if (fog) {
                const auto& vg = intel_grids_->grid(a, map::IntelLayer::Vision);
                if (vg.has_sources() && !vg.empty()) vision_grids[n_vision++] = &vg;
                const auto& wg = intel_grids_->grid(a, map::IntelLayer::Water);
                if (wg.has_sources() && !wg.empty()) water_grids[n_water++] = &wg;
            }
            if (has_vc) {
                const auto& og = intel_grids_->grid(a, map::IntelLayer::Omni);
                if (og.has_sources() && !og.empty()) omni_grids[n_omni++] = &og;
            }
        }
    }

    // For large unsettled decal sets shared across multiple allies, flatten all active
    // Vision grids into a single L2-resident boolean mask (1 byte/cell) so each splat
    // check performs 1 lookup instead of up to 16 grids.
    thread_local std::vector<u8> combined_vision;
    const u8* cv_ptr = nullptr;
    u32 cv_w = 0;
    u32 cv_h = 0;
    u32 cv_cell = 1;
    if (has_grids && fog && n_vision > 1 && n >= 256) {
        const auto& g0 = *vision_grids[0];
        const size_t cv_size = g0.cells().size();
        bool same_dims = cv_size > 0;
        for (size_t gi = 1; gi < n_vision && same_dims; ++gi) {
            const auto& g = *vision_grids[gi];
            if (g.cells().size() != cv_size || g.width() != g0.width() ||
                g.height() != g0.height() || g.cell_size() != g0.cell_size()) {
                same_dims = false;
            }
        }
        if (same_dims) {
            combined_vision.assign(cv_size, 0);
            u8* dst = combined_vision.data();
            for (size_t gi = 0; gi < n_vision; ++gi) {
                const i8* src = vision_grids[gi]->cells().data();
                for (size_t k = 0; k < cv_size; ++k) {
                    dst[k] |= static_cast<u8>(src[k] > 0);
                }
            }
            cv_ptr = dst;
            cv_w = g0.width();
            cv_h = g0.height();
            cv_cell = g0.cell_size();
        }
    }

    const auto fast_detects = [&](const DecalBounds& rect, f32 y) -> bool {
        if (!has_grids) return false;
        const bool below = water_y > y;
        bool has_los = !fog;
        if (fog) {
            if (!below) {
                if (cv_ptr) {
                    has_los = any_in_vision_mask(cv_ptr, cv_w, cv_h, cv_cell, rect.min_x,
                                                 rect.min_z, rect.max_x, rect.max_z);
                } else {
                    for (size_t gi = 0; gi < n_vision; ++gi) {
                        if (vision_grids[gi]->any_in(rect.min_x, rect.min_z, rect.max_x,
                                                     rect.max_z)) {
                            has_los = true;
                            break;
                        }
                    }
                }
            } else {
                for (size_t gi = 0; gi < n_water; ++gi) {
                    if (water_grids[gi]->any_in(rect.min_x, rect.min_z, rect.max_x, rect.max_z)) {
                        has_los = true;
                        break;
                    }
                }
            }
        }
        if (!has_los) return false;
        if (!has_vc || !vc_grid->any_in(rect.min_x, rect.min_z, rect.max_x, rect.max_z))
            return true;
        for (size_t gi = 0; gi < n_omni; ++gi) {
            if (omni_grids[gi]->any_in(rect.min_x, rect.min_z, rect.max_x, rect.max_z)) return true;
        }
        return false;
    };

    const auto eval_effect = [&](const DecalSpec& spec, u32 seen_by, u32 created) -> u32 {
        if ((seen_by & turn_bit) != 0) return seen_by;
        const bool new_splat = spec.remove_tick != 0 && created + 10 > cur_tick;
        if (spec.splat && !new_splat) return seen_by;
        if (spec.army >= 0 && static_cast<size_t>(spec.army) < count) {
            const size_t src = static_cast<size_t>(spec.army);
            const bool src_exists =
                (src < 32) ? ((valid_source_mask >> src & 1u) != 0) : armies.exists(src);
            if (src_exists) {
                const bool src_allied =
                    (src < 32) ? ((allied_source_mask >> src & 1u) != 0) : armies.allied(turn, src);
                if (!src_allied) {
                    const DecalBounds rect =
                        spec.has_bounds ? spec.cached_bounds : decal_bounds(spec);
                    if (!fast_detects(rect, spec.position.y)) return seen_by;
                }
            }
        }
        return seen_by | reveal_mask;
    };

    if (n >= 1024 && worker_pool().workers() > 0) {
        struct DecalTickResult {
            IEffect* fx = nullptr;
            u32 updated = 0;
            u8 keep = 0;
        };
        thread_local std::vector<DecalTickResult> results;
        results.resize(n);
        const u32* const ids_ptr = unsettled_decals_.data();
        DecalTickResult* const res_ptr = results.data();
        worker_pool().parallel_for(n, 256, [&](size_t lo, size_t hi) {
            for (size_t i = lo; i < hi; ++i) {
                IEffect* fx = effect_registry_.find(ids_ptr[i]);
                if (!fx || !fx->decal()) {
                    res_ptr[i] = {};
                    continue;
                }
                const DecalSpec& spec = *fx->decal();
                const u32 created = fx->created_tick();
                const u32 updated = eval_effect(spec, fx->seen_by(), created);
                const u8 keep =
                    decal_sight_settled(spec, updated, created, next_tick, lookers) ? 0u : 1u;
                res_ptr[i] = {fx, updated, keep};
            }
        });
        size_t kept = 0;
        for (size_t i = 0; i < n; ++i) {
            const DecalTickResult& r = results[i];
            if (!r.fx) continue;
            if (r.updated != r.fx->seen_by()) r.fx->set_seen_by(r.updated);
            if (r.keep) unsettled_decals_[kept++] = unsettled_decals_[i];
        }
        unsettled_decals_.resize(kept);
        return;
    }

    size_t kept = 0;
    for (const u32 id : unsettled_decals_) {
        IEffect* fx = effect_registry_.find(id);
        if (!fx || !fx->decal()) continue; // gone
        const DecalSpec& spec = *fx->decal();
        const u32 created = fx->created_tick();
        const u32 updated = eval_effect(spec, fx->seen_by(), created);
        if (updated != fx->seen_by()) fx->set_seen_by(updated);
        if (!decal_sight_settled(spec, updated, created, next_tick, lookers))
            unsettled_decals_[kept++] = id;
    }
    unsettled_decals_.resize(kept);
}

bool SimState::is_ally(i32 army1, i32 army2) const {
    if (army1 < 0 || army1 >= static_cast<i32>(armies_.size())) return false;
    return armies_[army1]->is_ally(army2);
}

bool SimState::is_enemy(i32 army1, i32 army2) const {
    if (army1 < 0 || army1 >= static_cast<i32>(armies_.size())) return false;
    return armies_[army1]->is_enemy(army2);
}

bool SimState::is_neutral(i32 army1, i32 army2) const {
    if (army1 < 0 || army1 >= static_cast<i32>(armies_.size())) return false;
    return armies_[army1]->is_neutral(army2);
}

void SimState::sync_unit_recon_masks() {
    static_assert(SimState::MAX_VIS_ARMIES == EntityRegistry::kReconVisArmies);
    entity_registry_.for_each([](Entity& e) {
        e.set_has_recon_entry(false);
        e.set_recon_gone_queued(false);
    });
    entity_registry_.for_each_unit([&](Entity& e) {
        auto& u = static_cast<Unit&>(e);
        u.clear_recon_vis();
        u32 any_mask = 0;
        u32 omni_mask = 0;
        if (const auto vis = prev_entity_vis_.find(e.entity_id()); vis != prev_entity_vis_.end()) {
            for (u32 a = 0; a < MAX_VIS_ARMIES; ++a) {
                const EntityVisSnapshot& f = vis->second[a];
                const u8 bits = static_cast<u8>((f.vision ? static_cast<u8>(kReconLOS) : u8{0}) |
                                                (f.radar ? static_cast<u8>(kReconRadar) : u8{0}) |
                                                (f.sonar ? static_cast<u8>(kReconSonar) : u8{0}) |
                                                (f.omni ? static_cast<u8>(kReconOmni) : u8{0}));
                if (bits != 0) {
                    u.set_recon_vis_bits(a, bits);
                    any_mask |= (u32{1} << a);
                }
                if (f.omni) omni_mask |= (u32{1} << a);
            }
        }
        u32 ever_mask = 0;
        if (const auto ever = los_ever_.find(e.entity_id()); ever != los_ever_.end()) {
            ever_mask = ever->second;
        }
        u.set_recon_masks(any_mask, omni_mask, ever_mask);
    });
    auto mark_recon = [&](EntityId id) {
        if (Entity* e = entity_registry_.find(id); e && !e->destroyed()) {
            e->set_has_recon_entry(true);
        }
    };
    for (const auto& [id, _] : prev_entity_vis_) mark_recon(id);
    for (const auto& [id, _] : los_ever_) mark_recon(id);
    for (u32 a = 0; a < MAX_VIS_ARMIES; ++a) {
        entity_registry_.clear_gone_recon_entities(a);
    }
    const bool any_recon = !prev_entity_vis_.empty() || !los_ever_.empty();
    gone_full_scan_mask_ = any_recon ? ((u32{1} << MAX_VIS_ARMIES) - 1u) : 0u;
}

void SimState::build_intel_grids() {
    ++target_world_epoch_;
    ++proj_world_epoch_;
    ++terrain_epoch_;
    ++unit_step_world_epoch_;
    ++intel_world_epoch_;
    shields_dirty_ = true;
    units_by_army_dirty_ = true;
    raised_platforms_grid_dirty_ = true;
    sync_unit_recon_masks();
    if (!terrain_) return;
    const auto armies =
        static_cast<u32>(std::min(army_count(), static_cast<size_t>(MAX_VIS_ARMIES)));
    intel_grids_ = std::make_unique<map::IntelGrids>(terrain_->map_width(), terrain_->map_height(),
                                                     armies, fog_mode_ != FogMode::None);
    // What is painted stays painted, where it was (Moho rebuilds its grids
    // from its handles so after a load).
    const auto paint_rec = [&](const PaintedIntel& rec) {
        for (size_t s = 0; s < kIntelSources; ++s)
            if (const IntelHandle& h = rec.handles[s]; h.enabled)
                paint_intel(rec.army, static_cast<IntelSource>(s), h.pos, h.radius, 1);
    };
    for (const auto& [id, rec] : painted_intel_) paint_rec(rec);
    entity_registry_.for_each_unit([&](Entity& e) {
        const auto& u = static_cast<const Unit&>(e);
        if (u.has_painted_intel()) paint_rec(u.painted_intel());
    });
    for (const TempVision& tv : temp_visions_)
        if (tv.painted)
            paint_intel(static_cast<i32>(tv.army), IntelSource::Vision, {tv.x, 0, tv.z},
                        static_cast<u32>(std::max(0.0f, tv.radius)), 1);
}

void SimState::build_spatial_grid() {
    if (!terrain_) return;
    entity_registry_.init_spatial_grid(
        terrain_->map_width(), terrain_->map_height());
}

const ReconBlip* SimState::find_blip(EntityId id) const {
    const auto it = blips_.find(id);
    return it != blips_.end() ? &it->second : nullptr;
}

ReconBlip* SimState::blip_at(EntityId id) {
    const auto it = blips_.find(id);
    return it != blips_.end() ? &it->second : nullptr;
}

std::vector<EntityId> SimState::held_blips(const Unit& u, u32 army) const {
    std::vector<EntityId> held;
    for (const bool fake : {false, true}) {
        for (const EntityId id : u.recon_blips()) {
            const ReconBlip* b = find_blip(id);
            if (b && b->fake == fake && b->used_by(army) &&
                (b->flags[army] & kReconMaybeDead) == 0) {
                held.push_back(id);
            }
        }
    }
    return held;
}

const ReconBlip* SimState::blip_of(const Unit& unit, u32 army) const {
    for (const EntityId id : unit.recon_blips()) {
        const ReconBlip* b = find_blip(id);
        if (b && !b->fake && b->used_by(army) && (b->flags[army] & kReconMaybeDead) == 0) {
            return b;
        }
    }
    return nullptr;
}

u32 SimState::schedule_command(u32 source, const std::vector<EntityId>& unit_ids,
                               const UnitCommand& command, bool clear_existing) {
    const u32 exec_beat = beat_count_ + 1 + command_delay_;
    ScheduledCommand sc;
    sc.exec_beat = exec_beat;
    sc.source = source;
    sc.command = command;
    sc.unit_ids = unit_ids;
    sc.clear_existing = clear_existing;
    command_scheduler_.submit(std::move(sc));
    return exec_beat;
}

u32 SimState::schedule_callback(u32 source, SimCallbackEntry callback) {
    ScheduledCommand sc;
    sc.exec_beat = beat_count_ + 1 + command_delay_;
    sc.source = source;
    sc.callback = std::move(callback);
    const u32 exec_beat = sc.exec_beat;
    command_scheduler_.submit(std::move(sc));
    return exec_beat;
}

void SimState::submit_callback(SimCallbackEntry callback) {
    if (playback_) return; // a replay plays only what it recorded
    if (local_callback_sink_) local_callback_sink_(std::move(callback));
    else schedule_callback(0, std::move(callback));
}

void SimState::schedule_post_load() {
    end_pause();
    SimCallbackEntry entry;
    entry.func_name = kPostLoadCallback;
    submit_callback(std::move(entry));
}

namespace {

/// A silo build order (IssueSiloBuildNuke/Tactical) goes to the unit's silo,
/// which ignores it without a weapon to build for; its command queue never
/// sees it. True if `cmd` was one.
bool apply_silo_build(Unit& unit, const UnitCommand& cmd) {
    if (cmd.type != CommandType::SiloBuildNuke && cmd.type != CommandType::SiloBuildTactical) {
        return false;
    }
    unit.order_silo_build(cmd.type == CommandType::SiloBuildNuke);
    return true;
}

} // namespace

u32 SimState::route_command(const std::vector<EntityId>& unit_ids, const UnitCommand& command,
                            bool clear_existing, UnitTarget target) {
    // A player's order is a command, applied in a beat as Moho applies it:
    // under a network session it is broadcast and every peer schedules it
    // for the same beat; in single-player it is scheduled for the next beat.
    // Either way a replay can record it.
    if (human_input_active_) {
        if (playback_) return 0; // a replay plays only what it recorded
        UnitCommand issued = command;
        issued.command_id = 0;
        if (issued.type != CommandType::Stop) {
            issued.command_id = next_player_command_id();
        }
        if (local_command_sink_) {
            local_command_sink_(unit_ids, issued, clear_existing);
        } else {
            schedule_command(0, unit_ids, issued, clear_existing);
        }
        return 0;
    }
    // An AI or script order, issued inside a tick: apply now. (AI runs
    // identically on every client, so its orders stay in sync without being
    // sent over the wire.)
    if (command.factory) {
        apply_factory_command(unit_ids, command, clear_existing);
        return 0;
    }
    // It goes into queues as one command its units share, as Moho's issue
    // returns the one CUnitCommand, numbered as the first of them takes it.
    UnitCommand issued = command;
    if (target == UnitTarget::Kept) {
        aim_at_blip(issued);
    }
    const std::vector<EntityId> issue_ids = issued.type == CommandType::TransportReverseLoad
                                                ? reverse_load_units(unit_ids, issued)
                                                : unit_ids;
    issued = with_formation(issue_ids, std::move(issued));
    std::optional<UnitCommand> made;
    bool queued = false;
    RepeatOrderBatch repeat_batch;
    for (const EntityId uid : issue_ids) {
        auto* e = entity_registry_.find(uid);
        if (!e || e->destroyed() || !e->is_unit()) continue;
        auto* unit = static_cast<Unit*>(e);
        if (unit->dead()) {
            continue;
        }
        if (issued.type == CommandType::Stop && clear_existing && !unit->is_being_built()) {
            stop_unit(*unit);
        } else if (!apply_silo_build(*unit, issued) &&
                   issue_takes(*unit, issued, clear_existing, issue_ids, &repeat_batch)) {
            if (!made) {
                made = make_command(issued, target);
            }
            if (clear_existing) {
                SimContext ctx = sim_context();
                unit->clear_commands(ctx, issued.type);
                if (unit->destroyed()) {
                    continue;
                }
            }
            unit->push_command(*made, false);
            queued = true;
        }
    }
    return queued ? made->command_id : 0;
}

namespace {

EntityId ferry_beacon_of(const Unit& unit) {
    return unit.command_queue().empty() ? EntityId{} : unit.command_queue().front().beacon_id;
}

enum class Boarding : u8 { Takes, Refuses, Rejects };

Boarding boarding(const EntityRegistry& registry, const Unit& unit, EntityId target_id) {
    const Entity* e = target_id ? registry.find(target_id) : nullptr;
    if (!e || !e->is_unit()) {
        return Boarding::Takes;
    }
    const auto& target = static_cast<const Unit&>(*e);
    if ((&target != &unit && !unit.has_command_cap("RULEUCC_CallTransport")) ||
        target.layer() == "Seabed") {
        return Boarding::Refuses;
    }
    if (target.has_category("FERRYBEACON") ||
        (target.has_category("FACTORY") && !target.has_category("AIRSTAGINGPLATFORM") &&
         !target.has_category("TELEPORTATION"))) {
        if (target.has_category("FERRYBEACON") && ferry_beacon_of(unit) == target.entity_id()) {
            return Boarding::Refuses;
        }
        return unit.is_mobile() && !unit.has_category("TRANSPORTATION") ? Boarding::Takes
                                                                        : Boarding::Refuses;
    }
    if (target.destroyed() || target.is_dying() || target.is_being_built() ||
        (!target.has_command_cap("RULEUCC_Transport") &&
         !target.has_category("PODSTAGINGPLATFORM"))) {
        return Boarding::Refuses;
    }
    if (&target == &unit) {
        return Boarding::Takes;
    }
    return const_cast<Unit&>(target).transport_can_carry(unit) ? Boarding::Takes
                                                               : Boarding::Rejects;
}

bool has_transport_ai(const Unit& unit) {
    return unit.has_transport_ai();
}

} // namespace

EntityId SimState::blip_target(EntityId id) const {
    const ReconBlip* blip = find_blip(id);
    return blip && !blip->fake && entity_registry_.find(blip->source) ? blip->source : id;
}

const Unit* SimState::blip_unit(const ReconBlip& blip) const {
    const Entity* e = entity_registry_.find(blip.source);
    return e && e->is_unit() ? static_cast<const Unit*>(e) : nullptr;
}

Vector3 SimState::blip_target_point(const ReconBlip& blip, i32 target_point) const {
    if (const Unit* unit = blip_unit(blip)) {
        const Vector3 at = unit->target_point(target_point);
        return {at.x + blip.jam_offset.x, at.y + blip.jam_offset.y, at.z + blip.jam_offset.z};
    }
    Vector3 anchor;
    f32 lift = 0.0f;
    if (lua_State* L = L_) {
        const int top = lua_gettop(L);
        if (blueprints::push_blueprint(L, blip.blueprint_id)) {
            const int bp = lua_gettop(L);
            const auto number = [L, bp](const char* key, f32 fallback) {
                lua_pushstring(L, key);
                lua_rawget(L, bp);
                const f32 v = lua_type(L, -1) == LUA_TNUMBER ? static_cast<f32>(lua_tonumber(L, -1))
                                                             : fallback;
                lua_pop(L, 1);
                return v;
            };
            lift = number("CollisionOffsetY", 0.0f) + number("SizeY", 1.0f) * 0.5f;
            anchor = quat_rotate(blip.orientation, {number("CollisionOffsetX", 0.0f), lift,
                                                    number("CollisionOffsetZ", 0.0f)});
        }
        lua_settop(L, top);
    }
    // Its root, Entity::GetBoneWorldTransform(-1), is lifted already: the lift counts twice
    return {blip.position.x + anchor.x, blip.position.y + anchor.y + lift,
            blip.position.z + anchor.z};
}

void SimState::jamming_blips(const Unit& unit, u32 army, std::vector<const ReconBlip*>& out) const {
    if (army >= ReconBlip::kArmies || !jams(unit)) {
        return;
    }
    for (const EntityId id : unit.recon_blips()) {
        const ReconBlip* blip = find_blip(id);
        if (blip && blip->used_by(army) && (blip->flags[army] & kReconKnownFake) == 0) {
            out.push_back(blip);
        }
    }
}

void SimState::aim_at_blip(UnitCommand& command) const {
    const ReconBlip* blip = find_blip(command.target_id);
    if (!blip) {
        return;
    }
    command.blip = blip->id;
    command.target_id = blip_target(blip->id);
    command.target_pos = blip->position;
}

void SimState::look_for_rebuilders(const Unit& fallen) {
    static const CategoryName kRebuilder{"REBUILDER"};
    entity_registry_.for_each_army_unit(fallen.army(), [&](Unit& u) {
        if (!u.destroyed() && !u.is_dying() && u.has_category(kRebuilder)) {
            u.queue_rebuild(fallen);
        }
    });
}

void SimState::pick_target_point(UnitCommand& command) {
    if (!command.target_id) {
        return;
    }
    const ReconBlip* blip = find_blip(command.target_id);
    const Entity* target = entity_registry_.find(blip ? blip->source : command.target_id);
    if (target && !target->destroyed() && target->is_unit()) {
        command.target_point = static_cast<const Unit*>(target)->pick_target_point(sim_random_);
    }
}

void SimState::aim_at_target_point(UnitCommand& command) {
    if (!command.target_id) {
        return;
    }
    pick_target_point(command);
    const ReconBlip* blip = find_blip(command.target_id);
    const Entity* target = entity_registry_.find(blip ? blip->source : command.target_id);
    if (target && !target->destroyed() && target->is_unit()) {
        const Vector3 at = static_cast<const Unit*>(target)->target_point(command.target_point);
        const Vector3 off = blip ? blip->jam_offset : Vector3{};
        command.target_pos = {at.x + off.x, at.y + off.y, at.z + off.z};
    }
    command.target_id = {};
    command.target_point = -1;
}

UnitCommand SimState::make_command(UnitCommand order, UnitTarget target) {
    if (target == UnitTarget::Place) {
        aim_at_target_point(order);
    } else {
        pick_target_point(order);
    }
    if (order.type != CommandType::Stop) {
        number_command(order);
    }
    return order;
}

namespace {

bool same_id(std::string_view a, std::string_view b) {
    return std::equal(a.begin(), a.end(), b.begin(), b.end(), [](char x, char y) {
        return std::tolower(static_cast<unsigned char>(x)) ==
               std::tolower(static_cast<unsigned char>(y));
    });
}

std::string upgrade_link(lua_State* L, std::string_view bp, const char* link, const char* absent) {
    const int top = lua_gettop(L);
    std::string value;
    if (blueprints::push_blueprint(L, bp)) {
        lua_pushstring(L, "General");
        lua_rawget(L, -2);
        if (lua_istable(L, -1)) {
            lua_pushstring(L, link);
            lua_rawget(L, -2);
            if (lua_type(L, -1) == LUA_TSTRING) {
                value.assign(lua_tostring(L, -1), lua_strlen(L, -1));
            }
        }
    }
    lua_settop(L, top);
    return value.empty() ? std::string(absent) : value;
}

bool has_target(const UnitCommand& command) {
    switch (command.type) {
    case CommandType::Stop:
    case CommandType::Dive:
    case CommandType::BuildFactory:
    case CommandType::Upgrade:
    case CommandType::Enhance:
    case CommandType::SiloBuildNuke:
    case CommandType::SiloBuildTactical:
    case CommandType::Pause:
    case CommandType::KillSelf: return false;
    default:
        return static_cast<bool>(command.target_id) || command.target_pos.x != 0.0f ||
               command.target_pos.y != 0.0f || command.target_pos.z != 0.0f;
    }
}

const Unit* carrier_of(const EntityRegistry& registry, const Unit& unit) {
    const Entity* e = unit.transport_id() ? registry.find(unit.transport_id()) : nullptr;
    return e && !e->destroyed() && e->is_unit() ? static_cast<const Unit*>(e) : nullptr;
}

bool takes_upgrade(lua_State* L, const blueprints::BlueprintStore* store, const Unit& unit,
                   const UnitCommand& command, const UnitCommand* last) {
    const auto* to = store ? store->find(command.blueprint_id) : nullptr;
    if (!to || to->type != blueprints::BlueprintType::Unit) {
        return false;
    }
    const std::string& from = unit.blueprint_id();
    const std::string seed = upgrade_link(L, to->id, "SeedUnit", "");
    if (!seed.empty()) {
        if (!same_id(from, seed)) {
            return false;
        }
    } else {
        const std::string upgrades_to = upgrade_link(L, from, "UpgradesTo", "");
        if (upgrades_to.empty()) {
            return false;
        }
        const std::string base = upgrade_link(L, to->id, "UpgradesFromBase", "none");
        if (!same_id(base, "none")) {
            if (!same_id(from, base) &&
                !same_id(upgrade_link(L, from, "UpgradesFromBase", "none"), base)) {
                return false;
            }
        } else if (!same_id(upgrades_to, to->id) &&
                   !same_id(upgrades_to, upgrade_link(L, to->id, "UpgradesFrom", "none"))) {
            return false;
        }
    }
    return !last || last->type != CommandType::Upgrade || !same_id(last->blueprint_id, to->id);
}

} // namespace

bool SimState::target_allowed(const Unit& unit, const UnitCommand& command) const {
    if (!has_target(command)) {
        return true;
    }
    Vector3 at = command.target_pos;
    if (const Entity* e = command.target_id ? entity_registry_.find(command.target_id) : nullptr;
        e && !e->destroyed()) {
        at = e->position();
    }
    const ArmyBrain* brain = unit.army() >= 0 ? army_at(static_cast<size_t>(unit.army())) : nullptr;
    if (brain && brain->use_whole_map()) {
        if (terrain_ &&
            (at.x < 0.0f || at.z < 0.0f || at.x >= static_cast<f32>(terrain_->map_width()) ||
             at.z >= static_cast<f32>(terrain_->map_height()))) {
            return false;
        }
    } else if (has_playable_rect_) {
        if (at.x < playable_x0_ || at.z < playable_z0_ || at.x > playable_x1_ ||
            at.z > playable_z1_) {
            return false;
        }
    } else if (terrain_ &&
               (at.x < 0.0f || at.z < 0.0f || at.x > static_cast<f32>(terrain_->map_width()) ||
                at.z > static_cast<f32>(terrain_->map_height()))) {
        return false;
    }
    return !outside_no_rush(unit.army(), at);
}

bool SimState::repeats_only_order(const Unit& unit, const UnitCommand& order,
                                  const std::vector<EntityId>& unit_ids,
                                  RepeatOrderBatch* batch) const {
    switch (order.type) {
    case CommandType::Move:
    case CommandType::Attack:
    case CommandType::Patrol:
    case CommandType::Reclaim:
    case CommandType::Repair:
    case CommandType::Capture:
    case CommandType::TransportLoad:
    case CommandType::WaitForFerry:
    case CommandType::TransportReverseLoad:
    case CommandType::Upgrade:
    case CommandType::Sacrifice:
    case CommandType::AggressiveMove:
    case CommandType::Dock: break;
    default: return false;
    }
    const auto& queue = unit.command_queue();
    if (queue.size() != 1 || queue.front().type != order.type) {
        return false;
    }
    const UnitCommand& current = queue.front();
    if (order.target_id) {
        if (order.target_id != current.target_id) {
            return false;
        }
    } else if (has_target(order)) {
        const f32 dx = order.target_pos.x - current.target_pos.x;
        const f32 dy = order.target_pos.y - current.target_pos.y;
        const f32 dz = order.target_pos.z - current.target_pos.z;
        if (std::sqrt(dx * dx + dy * dy + dz * dz) >= 0.001f) {
            return false;
        }
    } else {
        return false;
    }
    const EntityRegistry::CommandHolderSet* set =
        entity_registry_.command_holders(current.command_id);
    const u64 ver = set ? set->version : 0;
    if (batch) {
        if (const auto it = batch->cache.find(current.command_id);
            it != batch->cache.end() && it->second.first == ver) {
            return it->second.second;
        }
    }
    std::vector<EntityId> local_ordered;
    const std::vector<EntityId>* ordered_ptr = nullptr;
    if (batch) {
        if (!batch->ids_ready) {
            batch->ordered_ids = unit_ids;
            std::sort(batch->ordered_ids.begin(), batch->ordered_ids.end());
            batch->ordered_ids.erase(
                std::unique(batch->ordered_ids.begin(), batch->ordered_ids.end()),
                batch->ordered_ids.end());
            batch->ids_ready = true;
        }
        ordered_ptr = &batch->ordered_ids;
    } else {
        local_ordered = unit_ids;
        std::sort(local_ordered.begin(), local_ordered.end());
        local_ordered.erase(std::unique(local_ordered.begin(), local_ordered.end()),
                            local_ordered.end());
        ordered_ptr = &local_ordered;
    }
    const std::vector<EntityId>& ordered = *ordered_ptr;
    bool match = false;
    if (!set) {
        match = ordered.empty();
    } else if (set->entries.size() == ordered.size()) {
        std::vector<EntityId> holders;
        holders.reserve(set->entries.size());
        for (const auto& entry : set->entries) {
            holders.push_back(entry.unit->entity_id());
        }
        std::sort(holders.begin(), holders.end());
        match = (holders == ordered);
    }
    if (batch) {
        batch->cache[current.command_id] = {ver, match};
    }
    return match;
}

bool SimState::issue_takes(Unit& unit, const UnitCommand& order, bool clear_existing,
                           const std::vector<EntityId>& unit_ids, RepeatOrderBatch* batch) {
    if (unit.dead() || (clear_existing && repeats_only_order(unit, order, unit_ids, batch))) {
        return false;
    }
    const auto& queue = unit.command_queue();
    bool rejected = false;
    if (!takes_command(unit, order, clear_existing, queue.empty() ? nullptr : &queue.back(),
                       &rejected)) {
        Entity* transport = rejected ? entity_registry_.find(order.target_id) : nullptr;
        if (transport && transport->is_unit()) {
            static_cast<Unit*>(transport)->call_lua_method(L_, "OnTransportReject");
        }
        return false;
    }
    if (order.type == CommandType::TransportReverseLoad &&
        !reverse_load_taken(unit, order, unit_ids)) {
        return false;
    }
    return clear_existing || queue.size() <= 500;
}

std::vector<EntityId> SimState::reverse_load_units(const std::vector<EntityId>& unit_ids,
                                                   UnitCommand& order) {
    Entity* e = order.target_id ? entity_registry_.find(order.target_id) : nullptr;
    auto* target = e && !e->destroyed() && e->is_unit() ? static_cast<Unit*>(e) : nullptr;
    if (!target || target->is_dying() || !target->is_mobile()) {
        return {};
    }
    static const CategoryName kTransportation{"TRANSPORTATION"};
    static const CategoryName kStaging{"AIRSTAGINGPLATFORM"};
    static const CategoryName kTeleportation{"TELEPORTATION"};
    std::vector<EntityId> ids = unit_ids;
    std::sort(ids.begin(), ids.end());
    Unit* best = nullptr;
    f32 best_score = std::numeric_limits<f32>::infinity();
    for (const EntityId id : ids) {
        Entity* c = entity_registry_.find(id);
        if (!c || c->destroyed() || !c->is_unit()) {
            continue;
        }
        auto* transport = static_cast<Unit*>(c);
        if (transport->is_dying() || transport->is_being_built() ||
            (!transport->has_category(kTransportation) && !transport->has_category(kStaging) &&
             !transport->has_category(kTeleportation)) ||
            !transport->has_transport_ai() || !transport->transport_has_space_for(*target)) {
            continue;
        }
        const f32 dx = transport->position().x - target->position().x;
        const f32 dz = transport->position().z - target->position().z;
        f32 score = std::sqrt(dx * dx + dz * dz);
        if (transport->command_queue().empty()) {
            score *= 0.5f;
        }
        if (score < best_score) {
            best_score = score;
            best = transport;
        }
    }
    if (!best) {
        return {};
    }
    order.assigned_id = best->entity_id();
    return {best->entity_id(), target->entity_id()};
}

bool SimState::reverse_load_taken(Unit& unit, const UnitCommand& order,
                                  const std::vector<EntityId>& unit_ids) {
    Entity* e = order.target_id ? entity_registry_.find(order.target_id) : nullptr;
    Unit* target = e && e->is_unit() ? static_cast<Unit*>(e) : nullptr;
    Unit* candidate = nullptr;
    for (const EntityId id : unit_ids) {
        Entity* c = entity_registry_.find(id);
        if (!c || c->destroyed() || !c->is_unit()) {
            continue;
        }
        auto* transport = static_cast<Unit*>(c);
        if (transport->is_dying() || transport->is_being_built() ||
            !transport->has_transport_ai()) {
            continue;
        }
        candidate = transport;
        if (!target) {
            break;
        }
        if (!transport->transport_can_carry(*target)) {
            continue;
        }
        return transport->layer() != "Seabed";
    }
    if (candidate && candidate != &unit) {
        candidate->call_lua_method(L_, "OnTransportReject");
    }
    return false;
}

bool SimState::takes_command(const Unit& unit, const UnitCommand& command,
                             bool clear_existing) const {
    const auto& queue = unit.command_queue();
    return takes_command(unit, command, clear_existing, queue.empty() ? nullptr : &queue.back());
}

bool SimState::takes_command(const Unit& unit, const UnitCommand& command, bool clear_existing,
                             const UnitCommand* last, bool* rejected) const {
    if (unit.is_being_built() && !unit.takes_orders_unfinished()) {
        return false;
    }
    if (!target_allowed(unit, command)) {
        return false;
    }
    if (clear_existing && command.type != CommandType::Stop && unit.has_unit_state("Enhancing")) {
        return false;
    }
    static const CategoryName kPod{"POD"};
    static const CategoryName kCarrier{"CARRIER"};
    const Unit* carrier = carrier_of(entity_registry_, unit);
    const bool pod = unit.has_category(kPod);
    const bool may_leave = !carrier || pod || carrier->has_category(kCarrier);
    if (command.type == CommandType::Move || command.type == CommandType::Patrol ||
        command.type == CommandType::AggressiveMove) {
        return may_leave && unit.motion_type() != "RULEUMT_None" && has_target(command) &&
               !std::isnan(command.target_pos.x) && !std::isnan(command.target_pos.y) &&
               !std::isnan(command.target_pos.z);
    }
    if (command.type == CommandType::Dive) {
        return unit.motion_type() == "RULEUMT_SurfacingSub";
    }
    if (command.type == CommandType::Teleport) {
        return unit.has_command_cap("RULEUCC_Teleport");
    }
    if (command.type == CommandType::Overcharge) {
        return unit.has_command_cap("RULEUCC_Overcharge");
    }
    if (command.type == CommandType::SpecialAction) {
        return unit.has_command_cap("RULEUCC_SpecialAction");
    }
    if (command.type == CommandType::KillSelf) {
        return takes_kill_self(unit);
    }
    // func_ProcessUnitCommand has no arm for an AssistMove: past the checks
    // every order has, each unit given it takes it, and its dispatch decides
    // what each does with it. The engine also asks for a goal it can fly and
    // drive to: an order from the network with none, or one not finite, is
    // refused (a click always gives a point on the map).
    if (command.type == CommandType::AssistMove) {
        return has_target(command) && std::isfinite(command.target_pos.x) &&
               std::isfinite(command.target_pos.y) && std::isfinite(command.target_pos.z);
    }
    if (command.type == CommandType::Ferry) {
        return !carrier && unit.has_category("TRANSPORTATION") && has_transport_ai(unit);
    }
    if (command.type == CommandType::TransportReverseLoad) {
        return (unit.is_mobile() || unit.has_category("AIRSTAGINGPLATFORM")) && !carrier &&
               !unit.has_category("PODS");
    }
    if (command.type == CommandType::TransportUnload) {
        return unit.layer() != "Seabed" && (carrier || has_transport_ai(unit));
    }
    if (command.type == CommandType::BuildMobile || command.type == CommandType::BuildFactory) {
        return unit.has_category("FACTORY") || unit.has_category("ENGINEER") ||
               unit.has_category("NEEDMOBILEBUILD") || unit.has_category("POD");
    }
    if (command.type == CommandType::Upgrade) {
        return takes_upgrade(L_, blueprint_store_, unit, command, last);
    }
    const char* needs = command.type == CommandType::Reclaim     ? "RECLAIM"
                        : command.type == CommandType::Capture   ? "CAPTURE"
                        : command.type == CommandType::Repair    ? "REPAIR"
                        : command.type == CommandType::Sacrifice ? "REPAIR"
                                                                 : nullptr;
    if (needs && (!unit.has_category(needs) || (carrier && !pod))) {
        return false;
    }
    const Entity* target_entity =
        command.target_id ? entity_registry_.find(command.target_id) : nullptr;
    if (target_entity && target_entity->destroyed()) {
        target_entity = nullptr;
    }
    if (command.type == CommandType::Capture) {
        if (!target_entity) {
            return true;
        }
        const Unit* target =
            target_entity->is_unit() ? static_cast<const Unit*>(target_entity) : nullptr;
        if (!target || !target->capturable() || target->is_dying() || target->is_being_built()) {
            return false;
        }
        const ArmyBrain* owner =
            target->army() >= 0 ? army_at(static_cast<size_t>(target->army())) : nullptr;
        return !owner || !owner->is_ally(unit.army());
    }
    if (command.type == CommandType::Repair || command.type == CommandType::Sacrifice) {
        if (!target_entity || target_entity == &unit ||
            (command.type == CommandType::Sacrifice &&
             !unit.has_command_cap("RULEUCC_Sacrifice"))) {
            return false;
        }
        const ArmyBrain* own =
            unit.army() >= 0 ? army_at(static_cast<size_t>(unit.army())) : nullptr;
        return !own || target_entity->army() < 0 || !own->is_enemy(target_entity->army());
    }
    if (command.type == CommandType::Attack) {
        if (!unit.is_mobile() && std::all_of(unit.weapons().begin(), unit.weapons().end(),
                                             [](const auto& w) { return w->dummy; })) {
            return false;
        }
        const Entity* target =
            command.target_id ? entity_registry_.find(command.target_id) : nullptr;
        const ArmyBrain* brain =
            unit.army() >= 0 ? army_at(static_cast<size_t>(unit.army())) : nullptr;
        return !target || target->army() < 0 || !brain || !brain->is_ally(target->army());
    }
    if (command.type == CommandType::Reclaim) {
        const Entity* target =
            command.target_id ? entity_registry_.find(command.target_id) : nullptr;
        return !target || reclaim_target_valid(*target);
    }
    if (command.type == CommandType::TransportLoad || command.type == CommandType::Dock ||
        command.type == CommandType::WaitForFerry) {
        if (unit.transport_id()) {
            return false;
        }
        const Boarding boards = boarding(entity_registry_, unit, command.target_id);
        if (rejected) {
            *rejected = boards == Boarding::Rejects;
        }
        return boards == Boarding::Takes;
    }
    if (command.type != CommandType::Guard) return true;
    if (!may_leave || !unit.has_command_cap("RULEUCC_Guard")) {
        return false;
    }
    const Entity* e = command.target_id ? entity_registry_.find(command.target_id) : nullptr;
    const Unit* target = e && e->is_unit() ? static_cast<const Unit*>(e) : nullptr;
    if (!target) return unit.is_mobile(); // a place to guard: only a mobile unit goes
    // Never itself, a factory only a factory, and never a unit guarding it:
    // scripts walk guard chains until they end (FAF's roll-off point), and a
    // unit guarding itself, which a campaign's base manager asks for, left
    // one walking forever.
    if (target == &unit) return false;
    if (target->has_category("FERRYBEACON") && ferry_beacon_of(unit) == target->entity_id()) {
        return false;
    }
    if (unit.has_category("FACTORY") && !target->has_category("FACTORY")) return false;
    return target->guarded_unit_id() != unit.entity_id();
}

bool SimState::command_alive(u32 command_id) const {
    const bool listed = (command_id & 0xFF000000u) == 0x80000000u
                            ? sim_commands_.contains(command_id & 0xFFFFFFu)
                            : player_commands_.contains(command_id);
    return listed || command_queued(command_id);
}

bool SimState::command_queued(u32 command_id) const {
    if (command_id == 0) return false;
    if (entity_registry_.command_holders(command_id) != nullptr) {
        return true;
    }
    for (const Unit* unit : entity_registry_.rally_units()) {
        if (unit->destroyed()) {
            continue;
        }
        for (const UnitCommand& c : unit->rally_orders()) {
            if (c.command_id == command_id) {
                return true;
            }
        }
    }
    return false;
}

u32 SimState::next_player_command_id() const {
    const auto pending = command_scheduler_.pending();
    for (u32 n = player_commands_issued_ + 1;; ++n) {
        const u32 id = ((issuing_source_ + 1) << 24) | (n & 0xFFFFFFu);
        if (std::none_of(pending.begin(), pending.end(),
                         [&](const auto& c) { return c.command.command_id == id; })) {
            return id;
        }
    }
}

namespace {

std::optional<u32> edited_command(const SimCallbackEntry& cb) {
    const auto it = cb.args.find("Command");
    const f64* id = it == cb.args.end() ? nullptr : std::get_if<f64>(&it->second);
    if (!id || !(*id >= 1.0 && *id <= 4294967295.0)) {
        return std::nullopt;
    }
    return static_cast<u32>(*id);
}

} // namespace

std::map<EntityId, SimState::QueueWithPending> SimState::queues_with_pending() const {
    std::map<EntityId, QueueWithPending> queues;
    const auto live_unit = [&](EntityId id) -> const Unit* {
        const Entity* e = entity_registry_.find(id);
        if (!e || e->destroyed() || !e->is_unit()) {
            return nullptr;
        }
        return static_cast<const Unit*>(e);
    };
    const auto queue_of = [&](EntityId id, const Unit& unit) -> QueueWithPending& {
        auto [it, fresh] = queues.try_emplace(id);
        if (fresh) {
            it->second.orders.assign(unit.command_queue().begin(), unit.command_queue().end());
            it->second.pending.assign(it->second.orders.size(), false);
        }
        return it->second;
    };
    const auto holds = [&](EntityId id, const Unit& unit, u32 command) {
        const auto it = queues.find(id);
        const auto has = [&](const UnitCommand& c) { return c.command_id == command; };
        if (it != queues.end()) {
            return std::any_of(it->second.orders.begin(), it->second.orders.end(), has);
        }
        return std::any_of(unit.command_queue().begin(), unit.command_queue().end(), has);
    };
    for (const auto& scheduled : command_scheduler_.pending()) {
        if (scheduled.callback) {
            const SimCallbackEntry& cb = *scheduled.callback;
            const bool remove = cb.func_name == kRemoveCommandCallback;
            if (!remove && cb.func_name != kSetCommandTargetCallback) {
                continue;
            }
            const auto command = edited_command(cb);
            if (!command) {
                continue;
            }
            std::vector<CommandToRetarget> orders;
            for (const EntityId id : cb.unit_ids) {
                const Unit* unit = live_unit(id);
                if (!unit || !holds(id, *unit, *command)) {
                    continue;
                }
                QueueWithPending& queue = queue_of(id, *unit);
                for (size_t i = 0; i < queue.orders.size(); ++i) {
                    const UnitCommand& c = queue.orders[i];
                    if (c.command_id != *command || (!remove && (c.from_patrol || c.from_guard))) {
                        continue;
                    }
                    if (remove) {
                        queue.orders.erase(queue.orders.begin() + static_cast<std::ptrdiff_t>(i));
                        queue.pending.erase(queue.pending.begin() + static_cast<std::ptrdiff_t>(i));
                        break;
                    }
                    orders.push_back({unit, &queue.orders[i], i == 0 && !queue.pending[0]});
                }
            }
            if (!remove) {
                retarget_command(cb, orders, std::nullopt, nullptr);
            }
            continue;
        }
        if (scheduled.command.factory) {
            continue;
        }
        const UnitCommand& cmd = scheduled.command;
        for (const EntityId id : scheduled.unit_ids) {
            const Unit* unit = live_unit(id);
            if (!unit) {
                continue;
            }
            QueueWithPending& queue = queue_of(id, *unit);
            if (cmd.type == CommandType::Stop && scheduled.clear_existing) {
                queue.orders.clear();
                queue.pending.clear();
                continue;
            }
            if (cmd.type == CommandType::SiloBuildNuke ||
                cmd.type == CommandType::SiloBuildTactical ||
                !takes_command(*unit, cmd, scheduled.clear_existing,
                               queue.orders.empty() ? nullptr : &queue.orders.back())) {
                continue;
            }
            if (scheduled.clear_existing) {
                queue.orders.clear();
                queue.pending.clear();
            }
            auto at = queue.orders.end();
            if (cmd.insert_before >> 24 != 0xFF) {
                at = std::find_if(
                    queue.orders.begin(), queue.orders.end(),
                    [&](const UnitCommand& c) { return c.command_id == cmd.insert_before; });
                if (at == queue.orders.end()) {
                    continue;
                }
            }
            queue.pending.insert(queue.pending.begin() + (at - queue.orders.begin()), true);
            queue.orders.insert(at, cmd);
        }
    }
    return queues;
}

bool SimState::joins_rally_orders(const Unit& unit, CommandType type) {
    // Moho's UI splits these three by the RALLYPOINT category
    // (SplitSelectionByRallyPointCategory in its move, patrol and
    // call-transport arms); any other order goes to the selection as it is.
    const bool rally_kind = type == CommandType::Move || type == CommandType::Patrol ||
                            type == CommandType::TransportLoad;
    return rally_kind && unit.has_category("RALLYPOINT");
}

void SimState::route_player_command(const std::vector<EntityId>& unit_ids,
                                    const UnitCommand& command, bool clear_existing) {
    std::vector<EntityId> rally, others;
    for (const EntityId id : unit_ids) {
        const Entity* e = entity_registry_.find(id);
        const bool rally_point =
            e && e->is_unit() && joins_rally_orders(*static_cast<const Unit*>(e), command.type);
        (rally_point ? rally : others).push_back(id);
    }
    if (!others.empty()) route_command(others, command, clear_existing);
    if (!rally.empty()) {
        UnitCommand factory = command;
        factory.factory = true;
        factory.formation.clear(); // a rally point, not a place in a formation
        route_command(rally, factory, clear_existing);
    }
}

void SimState::apply_factory_command(const std::vector<EntityId>& unit_ids,
                                     const UnitCommand& command, bool clear_existing) {
    UnitCommand rally = command;
    rally.factory = false;
    rally.formation.clear();
    // Moho tests No Rush on the order's raw position, zero for a unit
    // (IssueFactoryCommandToSelectedUnitsImpl).
    const Vector3 no_rush_at = rally.target_id ? Vector3{} : rally.target_pos;
    for (const EntityId id : unit_ids) {
        Entity* e = entity_registry_.find(id);
        if (!e || e->destroyed() || !e->is_unit()) continue;
        auto& unit = static_cast<Unit&>(*e);
        if (unit.dead() || !unit.keeps_rally_orders() || outside_no_rush(unit.army(), no_rush_at)) {
            continue;
        }
        if (rally.serial == 0) {
            rally = make_command(std::move(rally));
        }
        if (clear_existing) unit.clear_rally_orders();
        unit.add_rally_order(rally);
    }
}

UnitCommand SimState::with_formation(const std::vector<EntityId>& unit_ids,
                                     UnitCommand command) const {
    if (!command.formation.empty() &&
        (unit_ids.size() < 2 || !has_formation_script(L_, command.formation))) {
        command.formation.clear();
    }
    command.formed = takes_formation(command) && command.form_move &&
                     command.type != CommandType::Attack && command.type != CommandType::Guard &&
                     command.type != CommandType::WaitForFerry;
    return command;
}

void SimState::set_recording(bool on) {
    recording_ = on;
    if (!on) return;
    const bool had_setup = recorded_replay_.has_setup;
    GameSetup setup = std::move(recorded_replay_.setup);
    recorded_replay_ = Replay{};
    recorded_replay_.has_setup = had_setup;
    recorded_replay_.setup = std::move(setup);
    recorded_replay_.seed = seed_;
    recorded_replay_.build = build_id();
    recorded_replay_.command_delay = command_delay_;
    recorded_replay_.victory_condition = victory_condition_;
    recorded_replay_.final_beat = beat_count_;
    recorded_replay_.checksum_from = beat_count_ + 1;
}

void SimState::set_game_setup(GameSetup setup) {
    recorded_replay_.setup = std::move(setup);
    recorded_replay_.has_setup = true;
}

void SimState::queue_replay(const Replay& replay) {
    command_delay_ = replay.command_delay;
    pause_holds_ = replay.version >= 17;
    if (!replay.victory_condition.empty())
        set_victory_condition(replay.victory_condition);
    for (const auto& c : replay.commands) command_scheduler_.submit(c);
}

void SimState::adopt_history(const Replay& saved) {
    recorded_replay_ = saved;
    // The pathing the restored game plays with is the snapshot's; a history
    // older than replay format 16 doesn't record it, and a later save of
    // this game must.
    recorded_replay_.setup.moho_pathing = moho_pathing_;
    std::erase_if(recorded_replay_.commands,
                  [&](const ScheduledCommand& c) { return c.exec_beat > saved.final_beat; });
    recording_ = true;
    playback_ = false;
    resume_beat_ = 0;
    loaded_from_save_ = true;
}

void SimState::start_resume(const Replay& saved) {
    queue_replay(saved);
    const bool behind = saved.final_beat > beat_count_;
    playback_ = behind;
    resume_beat_ = behind ? saved.final_beat : 0;
    loaded_from_save_ = true;
}

std::shared_ptr<const ProjectileBlueprintInfo>
SimState::projectile_blueprint_info(const std::string& bp_id) {
    if (auto it = projectile_info_.find(bp_id); it != projectile_info_.end()) return it->second;
    auto info = std::make_shared<ProjectileBlueprintInfo>();
    info->categories.insert("ALLPROJECTILES");
    if (L_ && !bp_id.empty()) {
        const int top = lua_gettop(L_);
        if (blueprints::push_blueprint(L_, bp_id)) {
            const int bp = lua_gettop(L_);
            collect_blueprint_categories(L_, bp, info->categories);
            lua_pushstring(L_, "DesiredShooterCap");
            lua_rawget(L_, bp);
            if (lua_type(L_, -1) == LUA_TNUMBER && lua_tonumber(L_, -1) > 0)
                info->desired_shooter_cap = static_cast<u32>(lua_tonumber(L_, -1));
            lua_pushstring(L_, "Display");
            lua_rawget(L_, bp);
            if (lua_istable(L_, -1)) {
                const int display = lua_gettop(L_);
                lua_pushstring(L_, "CameraFollowsProjectile");
                lua_rawget(L_, display);
                info->camera_follows = lua_toboolean(L_, -1) != 0;
                lua_pushstring(L_, "CameraFollowTimeout");
                lua_rawget(L_, display);
                if (lua_type(L_, -1) == LUA_TNUMBER) {
                    info->camera_follow_timeout = static_cast<f32>(lua_tonumber(L_, -1));
                }
            }
        }
        lua_settop(L_, top);
    }
    projectile_info_.emplace(bp_id, info);
    return info;
}

void SimState::stop_unit(Unit& unit) {
    SimContext ctx = sim_context();
    unit.clear_commands(ctx);
    if (!unit.destroyed()) {
        unit.run_stop(L_);
    }
    unit.request_ui_refresh();
}

void SimState::request_pause(u32 source) {
    if (paused_by_ >= 0 || source == kEngineSource) {
        return;
    }
    i32 left = pause_timeouts(source);
    if (left == 0) {
        spdlog::info("[pause] source {} has no timeouts left", source);
        return;
    }
    if (left > 0) {
        set_pause_timeouts(source, --left);
    }
    paused_by_ = static_cast<i32>(source);
    ++pause_serial_;
    spdlog::info("[pause] source {} paused at tick {} ({} timeouts left)", source, tick_count_,
                 left);
    if (!pause_holds_) {
        paused_by_ = -1;
    }
}

void SimState::resume(u32 source) {
    if (paused_by_ >= 0 && source != kEngineSource) {
        spdlog::info("[pause] source {} resumed at tick {}", source, tick_count_);
        paused_by_ = -1;
    }
}

void SimState::single_step(u32 source) {
    if (paused_by_ >= 0 && source != kEngineSource) {
        single_step_ = true;
    }
}

void SimState::begin_command_sources() {
    command_sources_known_ = true;
    army_sources_.clear();
}

void SimState::set_command_source(i32 army, u32 source, bool valid) {
    if (!get_army(army)) return;
    if (valid) army_sources_[army].insert(source);
    else if (const auto it = army_sources_.find(army); it != army_sources_.end())
        it->second.erase(source);
}

bool SimState::army_has_command_source(i32 army, u32 source) const {
    const auto it = army_sources_.find(army);
    return it != army_sources_.end() && it->second.count(source) != 0;
}

std::vector<u32> SimState::army_command_sources(i32 army) const {
    const auto it = army_sources_.find(army);
    if (it == army_sources_.end()) return {};
    return {it->second.begin(), it->second.end()};
}

void SimState::set_debug_selection(std::vector<EntityId> ids) {
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    debug_selection_ = std::move(ids);
}

std::string SimState::current_command_source_name() const {
    const auto it = command_source_names_.find(current_command_source_);
    return it == command_source_names_.end() ? "???" : it->second;
}

bool SimState::cheats_enabled() {
    if (!cheats_enabled_) {
        spdlog::warn("{} is trying to cheat!", current_command_source_name());
    } else if (report_cheats()) {
        spdlog::warn("{} is cheating!", current_command_source_name());
    }
    return cheats_enabled_;
}

bool SimState::okay_to_mess_with(i32 army) {
    if (!command_sources_known_) return true;
    const ArmyBrain* brain = get_army(army);
    if (!brain) return cheats_enabled();
    if (brain->is_defeated()) return false; // out of the game
    if (current_command_source_ != kEngineSource &&
        army_has_command_source(army, current_command_source_))
        return true;
    return cheats_enabled();
}

void SimState::terminate_command_source(u32 source) {
    // Moho's Sim::OnCommandSourceTerminated resumes the pause its source took.
    if (paused_by_ == static_cast<i32>(source)) {
        paused_by_ = -1;
    }
    const i32 played = army_of_source(source);
    source_armies_.erase(source);
    if (!command_sources_known_) {
        defeat_army(played);
        return;
    }
    spdlog::info("Command source {} terminated tick {}", source, tick_count_);
    for (auto& [army, sources] : army_sources_) {
        if (sources.erase(source) == 0 || !sources.empty()) continue;
        // Abandoned: the brain decides (retail's AbandonedByPlayer calls
        // OnDefeat; FAF's may share the army with its allies instead)
        ArmyBrain* brain = get_army(army);
        if (!brain) continue;
        spdlog::info("Army {} ({}) abandoned: no player commands it", army, brain->name());
        bool called = false;
        if (L_ && brain->lua_table_ref() >= 0) {
            const int top = lua_gettop(L_);
            lua_rawgeti(L_, LUA_REGISTRYINDEX, brain->lua_table_ref());
            lua_pushstring(L_, "AbandonedByPlayer");
            lua_gettable(L_, -2);
            if (lua_isfunction(L_, -1)) {
                called = true;
                lua_pushvalue(L_, top + 1);
                if (lua_pcall(L_, 1, 0, 0) != 0) {
                    const char* err = lua_tostring(L_, -1);
                    spdlog::warn("AbandonedByPlayer (army {}): {}", army, err ? err : "?");
                }
            }
            lua_settop(L_, top);
        }
        if (!called) defeat_army(army);
    }
}

namespace {

/// Whether an order's place and facing are finite numbers.
bool finite_place(const UnitCommand& command) {
    return std::isfinite(command.target_pos.x) && std::isfinite(command.target_pos.y) &&
           std::isfinite(command.target_pos.z) &&
           (!command.has_facing || std::isfinite(command.facing));
}

} // namespace

void SimState::dispatch_due_commands() {
    PROFILE_ZONE("Sim::commands");
    command_scheduler_.dispatch_due(beat_count_, [&](const ScheduledCommand& scheduled) {
        ScheduledCommand sc = scheduled;
        // Its source runs it, as Moho's sim plays a source's part of the
        // command stream (the engine's own commands have none).
        current_command_source_ = sc.source;
        struct SourceDone {
            u32& source;
            ~SourceDone() { source = kEngineSource; }
        } source_done{current_command_source_};
        // A player's end comes from the engine, never from a player's frame
        if (sc.callback && sc.source != kEngineSource &&
            (sc.callback->func_name == kDefeatArmyCallback ||
             sc.callback->func_name == kCommandSourceTerminatedCallback)) {
            spdlog::warn("[commands] source {} sent the engine's {}; ignored", sc.source,
                         sc.callback->func_name);
            return;
        }
        // A player's order to a place, or with a facing, that isn't a finite
        // number is dropped: no click gives one, and one sent by a peer or a
        // UI script would steer units toward it. Every peer drops the same
        // orders, so they stay in step, and a replay's are taken as they
        // were applied.
        if (sc.source != kEngineSource && !playback_ && !sc.callback && !finite_place(sc.command)) {
            spdlog::warn("[commands] source {} sent an order to a place that isn't a number; "
                         "ignored",
                         sc.source);
            return;
        }
        // A player's order, or UI callback, moves only the units its source
        // may command (Moho's IssueCommand and ProcessInfoPair pass over the
        // rest). A recording holds them as applied, so a replay's are
        // taken as they come.
        if (sc.source != kEngineSource && !playback_) {
            const auto commandable_only = [&](std::vector<EntityId>& ids) {
                const size_t named = ids.size();
                ids.erase(std::remove_if(ids.begin(), ids.end(),
                                         [&](EntityId id) {
                                             const Entity* e = entity_registry_.find(id);
                                             return !e || !okay_to_mess_with(e->army());
                                         }),
                          ids.end());
                if (ids.size() != named)
                    spdlog::warn("[commands] source {} named {} units it can't command; "
                                 "ignored",
                                 sc.source, named - ids.size());
            };
            commandable_only(sc.unit_ids);
            if (sc.callback) commandable_only(sc.callback->unit_ids);
            // A reverse load is its target's order too (reverse_load_units): the
            // unit picked up drops its own for it, so its player gives it.
            if (!sc.callback && sc.command.type == CommandType::TransportReverseLoad) {
                const Entity* target = entity_registry_.find(sc.command.target_id);
                if (target && !okay_to_mess_with(target->army())) {
                    spdlog::warn("[commands] source {} sent transports to pick up unit #{}, which "
                                 "it can't command; ignored",
                                 sc.source, sc.command.target_id);
                    return;
                }
            }
        }
        // A recording keeps what the sim applies, where it applies it: local
        // and networked commands alike, in the beat they ran.
        if (recording_) {
            recorded_replay_.commands.push_back(sc);
            recorded_replay_.commands.back().exec_beat = beat_count_;
        }
        if (sc.callback && sc.callback->func_name == kRequestPauseCallback) {
            request_pause(sc.source); // (a callback doesn't know its source)
            return;
        }
        if (sc.callback && sc.callback->func_name == kResumeCallback) {
            resume(sc.source);
            return;
        }
        if (sc.callback && sc.callback->func_name == kSingleStepCallback) {
            single_step(sc.source);
            return;
        }
        if (sc.callback) {
            run_sim_callback(*sc.callback);
            return;
        }
        // Moho's Sim::IssueCommand refuses a DestroySelf without cheats.
        if (sc.command.type == CommandType::DestroySelf && !cheats_enabled()) {
            return;
        }
        UnitCommand base = sc.command;
        if (base.command_id >> 24 != 0) {
            player_commands_issued_ =
                std::max(player_commands_issued_, base.command_id & 0xFFFFFFu);
        }
        aim_at_blip(base);
        if (base.type == CommandType::Guard) {
            const Entity* ward = entity_registry_.find(base.target_id);
            Unit::guard_structure(base, ward && !ward->destroyed() && ward->is_unit()
                                            ? static_cast<const Unit*>(ward)
                                            : nullptr);
        }
        if (base.factory) {
            apply_factory_command(sc.unit_ids, base, sc.clear_existing);
            return;
        }
        const std::vector<EntityId> issue_ids = base.type == CommandType::TransportReverseLoad
                                                    ? reverse_load_units(sc.unit_ids, base)
                                                    : sc.unit_ids;
        base = with_formation(issue_ids, std::move(base));
        std::optional<UnitCommand> made;
        RepeatOrderBatch repeat_batch;
        for (const EntityId uid : issue_ids) {
            auto* e = entity_registry_.find(uid);
            if (!e || e->destroyed() || !e->is_unit()) continue;
            auto* unit = static_cast<Unit*>(e);
            if (unit->dead()) {
                continue;
            }
            if (sc.command.type == CommandType::Stop && sc.clear_existing &&
                !unit->is_being_built()) {
                stop_unit(*unit);
                continue;
            }
            if (apply_silo_build(*unit, sc.command)) continue;
            // A new enhancement replaces one under way, as IssueEnhancement does.
            if (base.type == CommandType::Enhance && unit->is_enhancing()) {
                unit->cancel_enhance(L_);
                if (unit->destroyed()) continue;
            }
            // Each selected unit independently replaces (fresh order) or
            // appends (queued/shift) — matching the Issue* bindings.
            if (!issue_takes(*unit, base, sc.clear_existing, issue_ids, &repeat_batch)) {
                continue;
            }
            if (!made) {
                made = make_command(base);
            }
            if (sc.clear_existing) {
                SimContext ctx = sim_context();
                unit->clear_commands(ctx, base.type);
                if (unit->destroyed()) {
                    continue;
                }
            }
            if (base.insert_before >> 24 == 0xFF) {
                unit->push_command(*made, false);
            } else {
                unit->insert_command(*made);
            }
        }
    });
}

bool SimState::outside_no_rush(i32 army, const Vector3& at) const {
    const ArmyBrain* brain = army >= 0 ? army_at(static_cast<size_t>(army)) : nullptr;
    if (!brain || !no_rush_active()) {
        return false;
    }
    const f32 dx = brain->start_position().x + brain->no_rush_offset().x - at.x;
    const f32 dz = brain->start_position().z + brain->no_rush_offset().z - at.z;
    return std::sqrt(dx * dx + dz * dz) > no_rush_radius_;
}

void SimState::tick() {
    PROFILE_ZONE("Sim::tick");
    if (L_ && lua_profile::enabled()) lua_profile::attach(L_);
    ++beat_count_;
    if (!beat_observer_) {
        print_lines_.clear();
    }
    if (rng_trace_) {
        const bool on = tick_count_ + 1 >= rng_trace_from_ && tick_count_ + 1 <= rng_trace_to_;
        sim_random_.set_draw_hook(on ? &SimState::trace_rng_draw : nullptr, this);
    }

    // Lua collections (M224g), from the first beat on (loading, which runs
    // no beats, collects as it did):
    // - the blueprints, loaded and modded by now, freeze: half the live heap,
    //   which each collection would mark and sweep again;
    // - the last collection's sweep runs a slice a beat;
    // - one full collection now, so loading's garbage is gone on every peer;
    // - the sim collects only on its schedule (M208c). Lua's own threshold
    //   follows the heap's byte count, which isn't game state: it differs
    //   between builds (Instruction is 8 bytes on Linux, 4 on Windows) and
    //   between runs (where an address-hashed key lands decides when its
    //   table grows), and a restored snapshot's differs again. A collection
    //   it started would clear weak tables on different ticks on each peer.
    if (L_) {
        if (beat_count_ == 1) {
            if (blueprints::push_blueprints(L_)) {
                lua_freeze(L_, -1);
                lua_pop(L_, 1);
            }
            lua_freeze_code(L_);
            for (const char* name : {"EffectTemplates", "categories", "__modules"}) {
                lua_pushstring(L_, name);
                lua_rawget(L_, LUA_GLOBALSINDEX);
                if (lua_istable(L_, -1)) {
                    lua_freeze_static_tree(L_, -1);
                }
                lua_pop(L_, 1);
            }
            lua_sharefrozen(L_);
            lua_setlazysweep(L_, 1);
            lua_setmanualgc(L_, 1);
            lua_setgcthreshold(L_, 0);
        }
        {
            PROFILE_ZONE("Sim::lua_sweep");
            lua_sweepstep(L_, LUA_SWEEP_SLICE);
        }
    }

    // Moho's command stream applies a beat's commands as it decodes them, before ++mCurTick.
    dispatch_due_commands();
    const bool ticks = !game_over_ && (paused_by_ < 0 || single_step_);
    if (ticks) {
        single_step_ = false;
        advance_tick();
    }
    end_beat(ticks);
}

void SimState::advance_tick() {
    tick_count_++;
    game_time_ = tick_count_ * SECONDS_PER_TICK;
    // Moho's UpdatePaths: the clusters' background rebuild, before the
    // armies tick (Sim::AdvanceBeat).
    if (path_tables_) {
        PROFILE_ZONE("Sim::path_clusters");
        path_tables_->update_background(path::kBackgroundBudget, &worker_pool());
    }
    // Moho clears the beat's resource accumulators globally before any army or task runs.
    // Paused beats never enter advance_tick, so their last report remains available.
    {
        PROFILE_ZONE("Sim::econ_zero");
        const auto& units = entity_registry_.econ_units();
        for (size_t i = 0; i < units.size(); ++i) {
            if (i + 12 < units.size()) units[i + 12]->prefetch_economy_quiet();
            if (i + 6 < units.size()) units[i + 6]->prefetch_economy();
            Unit& unit = *units[i];
            if (!unit.economy_quiet() && !unit.destroyed() && !unit.is_dying() &&
                unit.has_economy()) {
                auto& economy = unit.economy();
                economy.produced_mass = 0;
                economy.produced_energy = 0;
                economy.reclaimed_mass = 0;
                economy.reclaimed_energy = 0;
                economy.spent_mass = 0;
                economy.spent_energy = 0;
                // Moho's CEconomyEvent::ProcessTick clears the cost the tick after it is done.
                if (std::exchange(economy.event_cost_ends, false)) {
                    economy.maintenance_cost = {};
                }
            }
        }
    }
    // Each army's tick begins by destroying its spent platoons (Moho's CArmyImpl::OnTick).
    {
        PROFILE_ZONE("Sim::platoons");
        clean_up_platoons();
    }
    {
        PROFILE_ZONE("Sim::influence_update");
        update_influence_maps();
    }

    if (pathfinder_) {
        pathfinder_->reset_request_count();
    }

    tick_armies();
    tick_unit_orders();
    {
        PROFILE_ZONE("Sim::threads");
        thread_manager_.resume_all(tick_count_);
    }

    update_entities();
    sweep_ferry_beacons();

    // "No Rush": pin units that strayed beyond their confinement radius.
    {
        PROFILE_ZONE("Sim::refollow");
        refollow_attached();
    }

    update_visibility();
    {
        PROFILE_ZONE("Sim::decal_sight");
        update_decal_sight();
    }
    {
        PROFILE_ZONE("Sim::influence_feed");
        feed_influence_map();
    }

    // --- Victory-condition enforcement (mode + team aware) ---
    update_victory();

    // A headless run has no frames, so the sim tick is its sound clock.
    if (sound_manager_ && sound_manager_->sim_clocked()) {
        PROFILE_ZONE("Sim::audio");
        sound_manager_->update(0.1f);
    }

    {
        PROFILE_ZONE("Sim::econ_events");
        tick_economy_events();
    }

    destroy_orphaned_stored_units();

    {
        PROFILE_ZONE("Sim::kill_cleanup");
        kill_cleanup();
    }
    // Moho's AdvanceCoords, after KillCleanup: the tick's moves are committed at once.
    {
        PROFILE_ZONE("Sim::advance_coords");
        entity_registry_.advance_coords();
        advance_blips();
    }
    // AdvanceBeat's roll of the debug canvas: this tick's drawing is the last tick's
    debug_lines_ = debug_canvas_.take();
}

void SimState::end_beat(bool ticked) {
    {
        PROFILE_ZONE("Sim::deletion_queue");
        run_deletion_queue();
        delete_unheld_commands();
    }

    // VFX: expire timed effects (decals, splats) and garbage collect destroyed ones
    {
        PROFILE_ZONE("Sim::vfx_gc");
        const auto is_entity_gone = [&](EntityId id) {
            const Entity* e = entity_registry_.find(id);
            return !e || e->destroyed();
        };
        if (effect_detached_full_scan_) {
            effect_registry_.destroy_detached(is_entity_gone);
            effect_detached_full_scan_ = false;
        } else {
            effect_registry_.destroy_detached(entity_registry_.destroyed_this_tick(),
                                              is_entity_gone);
        }
        entity_registry_.clear_destroyed_this_tick();
        effect_registry_.expire_timed(game_time_);
        effect_registry_.gc([&](IEffect& fx) {
            if (L_ && fx.lua_table_ref() >= 0)
                luaL_unref(L_, LUA_REGISTRYINDEX, fx.lua_table_ref());
        });
    }

    // A full collection of the sim's Lua state (Lua 5.0's collector is
    // stop-the-world; a threshold of 0 forces one now), on Moho's schedule.
    // Its timing is part of the game: weak tables (trash bags) lose what it
    // frees, so it must fall on the same ticks on every peer.
    if (L_ && tick_count_ % LUA_GC_PERIOD_TICKS == 0) {
        PROFILE_ZONE("Sim::lua_gc");
        lua_setgcthreshold(L_, 0);
    }

    // Entities unregistered this tick may still have been on the C++ stack
    // (destroyed from their own callbacks); only now is freeing them safe,
    // their Lua handles cut first.
    {
        PROFILE_ZONE("Sim::entity_gc");
        std::vector<EntityId> freed_units;
        entity_registry_.collect_garbage([this, &freed_units](Entity& e) {
            if (e.is_unit()) {
                freed_units.push_back(e.entity_id());
            }
            if (e.is_prop()) {
                auto& prop = static_cast<Prop&>(e);
                if (prop.bounded_handle != -1) {
                    bounded_props_.remove(prop.bounded_handle);
                    prop.bounded_handle = -1;
                }
            }
            release_script_handle(e);
        });
        for (auto& army : armies_) {
            // Every army's: Moho's EntityDB::Purge takes it out of every squad's unit set.
            army->remove_units_from_platoons(freed_units);
            army->collect_garbage_platoons([this](Platoon& p) {
                const int ref = p.lua_table_ref();
                if (L_ && ref >= 0) {
                    lua_rawgeti(L_, LUA_REGISTRYINDEX, ref);
                    if (lua_istable(L_, -1)) {
                        lua_pushstring(L_, "_c_object");
                        lua_pushlightuserdata(L_, nullptr);
                        lua_rawset(L_, -3);
                    }
                    lua_pop(L_, 1);
                    luaL_unref(L_, LUA_REGISTRYINDEX, ref);
                }
                p.set_lua_table_ref(LUA_NOREF);
                // Its squads' target priorities (SetPrioritizedTargetList) go with it
                for (int squad = 0; squad < static_cast<int>(Platoon::kSquadClasses); ++squad) {
                    const int priorities = p.priority_targets_ref(squad);
                    if (L_ && priorities >= 0) luaL_unref(L_, LUA_REGISTRYINDEX, priorities);
                    p.set_priority_targets_ref(squad, LUA_NOREF);
                }
            });
        }
    }

    if (beat_observer_) {
        PROFILE_ZONE("Sim::observer");
        beat_observer_(*this);
    }
    if (checksum_trace_ || recording_) {
        PROFILE_ZONE("Sim::checksum");
        const ChecksumParts& parts = beat_checksum();
        if (checksum_trace_) {
            if (!checksum_trace_header_) {
                std::string header = "# tick total";
                for (const char* name : ChecksumParts::kNames) header += fmt::format(" {}", name);
                *checksum_trace_ << header << " threads\n";
                checksum_trace_header_ = true;
            }
            std::string line = fmt::format("{} {:08x}", tick_count_, parts.total());
            for (const u64 part : parts.values()) line += fmt::format(" {:016x}", part);
            *checksum_trace_ << line << fmt::format(" {:016x}\n", parts.threads);
        }
        if (recording_) {
            recorded_replay_.final_beat = beat_count_;
            recorded_replay_.checksums.push_back(parts.total());
        }
    }
    if (entity_trace_ && ticked && tick_count_ >= entity_trace_from_ &&
        tick_count_ <= entity_trace_to_) {
        write_entity_trace();
    }
    // Death flashes and camera shakes are shown from the beat's capture;
    // the sim is done with them (events raised between beats wait for the
    // next one).
    death_events_.clear();
    camera_shake_events_.clear();
    camera_follow_events_.clear();
    sound_requests_.clear();
    intel_flush_events_.clear();
    // A loaded game has caught up: the player's orders count from here.
    if (resume_beat_ != 0 && beat_count_ >= resume_beat_) {
        resume_beat_ = 0;
        playback_ = false;
    }
    game_over_ = game_ended_;
    entity_registry_.coords_end_beat();
}

void SimState::tick_army_economy(size_t index) {
    PROFILE_ZONE("Sim::economy");
    ArmyBrain& army = *armies_[index];
    request_economy_events(index);
    thread_local std::vector<ArmyBrain*> allies;
    allies.clear();
    for (const auto& other : armies_) {
        if (other.get() != &army && army.is_ally(other->index())) {
            allies.push_back(other.get());
        }
    }
    army.update_economy(entity_registry_, SECONDS_PER_TICK, allies);
    // CArmyImpl::OnTick checks the stats triggers only once mCurTick > 10.
    if (tick_count_ > 10) {
        fire_stat_triggers(army);
    }
    army.update_unit_cap_stats(entity_registry_);
}

void SimState::fire_stat_triggers(ArmyBrain& army) {
    for (const auto& name : army.take_fired_triggers()) {
        if (army.lua_table_ref() < 0) {
            continue;
        }
        lua_rawgeti(L_, LUA_REGISTRYINDEX, army.lua_table_ref());
        lua_pushstring(L_, "OnStatsTrigger");
        lua_gettable(L_, -2);
        if (lua_isfunction(L_, -1)) {
            lua_pushvalue(L_, -2);
            lua_pushstring(L_, name.c_str());
            if (lua_pcall(L_, 2, 0, 0) != 0) {
                spdlog::warn("OnStatsTrigger error: {}", lua_tostring(L_, -1));
                lua_pop(L_, 1);
            }
        } else {
            lua_pop(L_, 1);
        }
        lua_pop(L_, 1);
    }
}

void SimState::sweep_ferry_beacons() {
    // A beacon belongs to its route's orders (Moho's CUnitCommand keeps it):
    // once no living unit has a Ferry order holding it, it goes.
    if (ferry_beacons_.empty()) return;
    std::vector<EntityId> held;
    entity_registry_.for_each_unit([&](const Entity& e) {
        if (e.destroyed() || !e.is_unit()) return;
        const auto& unit = static_cast<const Unit&>(e);
        if (unit.is_dying() || unit.command_queue().empty()) return;
        // Only a route's first order, at the head while the route runs, holds one.
        const UnitCommand& head = unit.command_queue().front();
        if (head.type == CommandType::Ferry && head.beacon_id) {
            held.push_back(head.beacon_id);
        }
    });
    std::vector<EntityId> gone;
    for (const EntityId id : ferry_beacons_) {
        if (std::find(held.begin(), held.end(), id) == held.end()) gone.push_back(id);
    }
    if (gone.empty()) return;
    ferry_beacons_.erase(std::remove_if(ferry_beacons_.begin(), ferry_beacons_.end(),
                                        [&](EntityId id) {
                                            return std::find(gone.begin(), gone.end(), id) !=
                                                   gone.end();
                                        }),
                         ferry_beacons_.end());
    for (const EntityId id : gone) {
        Entity* beacon = entity_registry_.find(id);
        if (!beacon || beacon->destroyed() || beacon->lua_table_ref() < 0) continue;
        const int top = lua_gettop(L_);
        lua_rawgeti(L_, LUA_REGISTRYINDEX, beacon->lua_table_ref());
        lua_pushstring(L_, "Destroy");
        lua_gettable(L_, -2);
        if (lua_isfunction(L_, -1)) {
            lua_pushvalue(L_, top + 1);
            if (lua_pcall(L_, 1, 0, 0) != 0) {
                const char* err = lua_tostring(L_, -1);
                const std::string message =
                    std::string("ferry beacon Destroy error: ") + (err ? err : "(unknown)");
                spdlog::warn("{}", message);
                if (test_status::count_lua_failures()) test_status::record_failure(message);
            }
        }
        lua_settop(L_, top);
    }
}

void SimState::request_economy_events(size_t index) {
    // Each event asks its unit's army for a tick's cost; one whose unit is
    // gone is cancelled.
    economy_events_.for_each([&](EconomyEvent& evt) {
        if (!evt.active() || !evt.unit_id()) {
            return;
        }
        const Entity* unit = entity_registry_.find(evt.unit_id());
        if (!unit || unit->destroyed()) {
            evt.cancel();
            return;
        }
        if (unit->army() != static_cast<i32>(index)) {
            return;
        }
        armies_[index]->add_request(evt.request());
    });
}

void SimState::step_economy_events_impl(Unit& unit) {
    const auto first = std::lower_bound(
        stepping_events_.begin(), stepping_events_.end(), unit.entity_id(),
        [](const std::pair<EntityId, EconomyEvent*>& p, EntityId id) { return p.first < id; });
    for (auto it = first; it != stepping_events_.end() && it->first == unit.entity_id(); ++it) {
        EconomyEvent& evt = *it->second;
        if (!evt.active()) {
            continue;
        }
        unit.set_maintenance_cost(evt.request().requested);
        // Like unit task requests, an event without an army works in full.
        if (get_army(unit.army())) {
            const std::optional<EconValue> taken = evt.request().take();
            if (!taken) {
                continue;
            }
            unit.economy().spend(*taken, SECONDS_PER_TICK);
        }
        evt.step();
        if (evt.is_done() && unit.has_economy()) {
            unit.economy().event_cost_ends = true;
        }
        if (evt.callback_ref() < 0 || unit.lua_table_ref() < 0) {
            continue;
        }
        const int top = lua_gettop(L_);
        lua_rawgeti(L_, LUA_REGISTRYINDEX, evt.callback_ref());
        if (lua_isfunction(L_, -1)) {
            lua_rawgeti(L_, LUA_REGISTRYINDEX, unit.lua_table_ref());
            lua_pushnumber(L_, evt.progress());
            if (lua_pcall(L_, 2, 0, 0) != 0) {
                const char* err = lua_tostring(L_, -1);
                const std::string message =
                    std::string("EconomyEvent callback error: ") + (err ? err : "(unknown)");
                spdlog::warn("{}", message);
                if (test_status::count_lua_failures()) {
                    test_status::record_failure(message);
                }
            }
        }
        lua_settop(L_, top);
        if (!unit.in_registry()) {
            return;
        }
    }
}

void SimState::tick_economy_events() {
    // An event with no unit runs on time alone.
    economy_events_.for_each([&](EconomyEvent& evt) {
        if (!evt.unit_id()) {
            evt.step();
        }
    });
    economy_events_.for_each([&](EconomyEvent& evt) {
        if ((evt.is_done() || evt.is_cancelled()) && evt.callback_ref() >= 0) {
            luaL_unref(L_, LUA_REGISTRYINDEX, evt.callback_ref());
            evt.set_callback_ref(LUA_NOREF);
        }
        if (evt.is_done()) {
            thread_manager_.wake(evt, tick_count_);
        } else if (evt.is_cancelled()) {
            thread_manager_.kill_waiters(evt);
        }
        // gc() frees finished events now; detach the script's handle first.
        if ((evt.is_done() || evt.is_cancelled()) && evt.lua_table_ref() >= 0) {
            lua_rawgeti(L_, LUA_REGISTRYINDEX, evt.lua_table_ref());
            if (lua_istable(L_, -1)) {
                lua_pushstring(L_, "_c_object");
                if (evt.is_cancelled()) {
                    lua_pushlightuserdata(L_, nullptr);
                } else {
                    lua_pushnil(L_);
                }
                lua_rawset(L_, -3);
                if (!evt.is_cancelled()) {
                    lua_pushstring(L_, "_c_finished");
                    lua_pushboolean(L_, 1);
                    lua_rawset(L_, -3);
                }
            }
            lua_pop(L_, 1);
            luaL_unref(L_, LUA_REGISTRYINDEX, evt.lua_table_ref());
            evt.set_lua_table_ref(LUA_NOREF);
        }
    });
    economy_events_.gc();
}

SimContext SimState::sim_context() {
    return {entity_registry_, L_, terrain_.get(), pathfinder_.get(), pathfinding_grid_.get(), this};
}

void SimState::tick_armies() {
    PROFILE_ZONE("Sim::armies");
    const size_t n = armies_.size();
    // Each army's units as the phase begins, then those of no army here.
    std::vector<std::vector<Unit*>>& by_army = tick_armies_scratch_;
    by_army.resize(n + 1);
    for (auto& v : by_army) v.clear();
    if (n <= EntityRegistry::kIndexedArmies) {
        for (size_t i = 0; i < n; ++i) {
            by_army[i] = entity_registry_.army_units(static_cast<i32>(i));
        }
        const auto& overflow = entity_registry_.overflow_army_units();
        std::vector<Unit*>& unlisted = by_army[n];
        unlisted.assign(overflow.begin(), overflow.end());
        for (size_t a = n; a < EntityRegistry::kIndexedArmies; ++a) {
            const auto& extra = entity_registry_.army_units(static_cast<i32>(a));
            unlisted.insert(unlisted.end(), extra.begin(), extra.end());
        }
        if (unlisted.size() > 1) {
            std::sort(unlisted.begin(), unlisted.end(), [](const Unit* a, const Unit* b) {
                return a->registry_seq() < b->registry_seq();
            });
        }
    } else {
        entity_registry_.for_each_unit([&](Entity& e) {
            const i32 army = e.army();
            const size_t slot =
                (army >= 0 && static_cast<size_t>(army) < n) ? static_cast<size_t>(army) : n;
            by_army[slot].push_back(static_cast<Unit*>(&e));
        });
    }
    if (path_tables_ && n >= 2 && worker_pool().workers() > 0) {
        thread_local std::vector<path::CrossArmyPathSpeculator::Request> spec_reqs;
        spec_reqs.resize(n);
        for (size_t a = 0; a < n; ++a) {
            spec_reqs[a] = {&armies_[a]->path_queue(), path::kArmyPathBudget};
        }
        path_speculator_.speculate(*path_tables_, occupancy_, spec_reqs, &worker_pool(),
                                   /*allow_blockers=*/true);
    }
    for (size_t index = 0; index < by_army.size(); ++index) {
        const std::span<Unit* const> units(by_army[index]);
        if (index < n) {
            tick_army_economy(index);
        }
        if (moho_pathing_) {
            {
                PROFILE_ZONE("Sim::armies_nav");
                navigate_units_parallel(*this, units, prepare_move_cache_, &worker_pool());
            }
            {
                PROFILE_ZONE("Sim::armies_steer");
                steer_units(*this, units);
            }
        }
        SimContext ctx = sim_context();
        if (index < n && index < EntityRegistry::kIndexedArmies) {
            // (A copy: what a weapon's script does may change the registry's.)
            const auto& armed = entity_registry_.armed_army_units(static_cast<i32>(index));
            thread_local std::vector<Unit*> armed_ptrs;
            armed_ptrs.assign(armed.begin(), armed.end());
            tick_army_weapons(armed_ptrs, ctx);
            gather_near_enemies(armed_ptrs);
        } else {
            tick_army_weapons(units, ctx);
            gather_near_enemies(units);
        }
        if (path_tables_ && index < n) {
            PROFILE_ZONE("Sim::armies_path_queue");
            i32 budget = path::kArmyPathBudget;
            path_speculator_.commit_or_work(index, armies_[index]->path_queue(), *path_tables_,
                                            occupancy_, budget, &worker_pool());
        }
    }
    path_speculator_.reset();
}

void SimState::tick_army_weapons(std::span<Unit* const> units, SimContext& ctx) {
    PROFILE_ZONE("Sim::armies_weapons");
    if (units.empty()) {
        return;
    }
    constexpr size_t kParallelThreshold = 32;
    constexpr size_t kGrain = 32;
    constexpr size_t kRespecThreshold = 64;
    constexpr u32 kMaxRespecs = 4;
    constexpr u32 kWeaponQuietBeforeRespec = 16;

    // Entities are freed only after the armies' phase: a unit that dies in it stays to be asked,
    // and tick_weapons() passes one that is out of the registry by.
    const bool pool_available = !force_serial_weapons_ && entity_registry_.grid_initialized() &&
                                worker_pool().workers() > 0 && units.size() >= kParallelThreshold;
    if (!pool_available) {
        for (Unit* const u : units) u->tick_weapons(ctx);
        return;
    }

    /// What a unit's weapons will look for and find, if any is due, looked up ahead.
    struct LookAhead {
        const Weapon::SpeculativeTarget* plans = nullptr;
        u32 plan_count = 0;
        u32 owner_epoch = 0;
        u32 pose_epoch = 0;
        bool due = false;
    };
    thread_local std::vector<LookAhead> looks;
    // Each chunk's plans together, whichever thread runs it.
    thread_local std::vector<std::vector<Weapon::SpeculativeTarget>> chunk_plans;
    const size_t n = units.size();
    looks.resize(n);
    if (chunk_plans.size() < n / kGrain + 1) chunk_plans.resize(n / kGrain + 1);
    LookAhead* const looks_data = looks.data();
    std::vector<Weapon::SpeculativeTarget>* const plans_data = chunk_plans.data();

    // How many units from `begin` on have a weapon due.
    const auto look_ahead = [&](size_t begin) {
        PROFILE_ZONE("Sim::armies_weapons_par");
        // Pre-warm lazy mutable EntityRegistry indexes on the main thread before concurrent reads.
        thread_local std::vector<Entity*> warm;
        entity_registry_.units_in_radius_for_armies_into(0.0f, 0.0f, 0.0f, 0u, false, warm,
                                                         [](const Entity&) { return false; });
        (void)entity_registry_.captors_of(EntityId{});
        std::atomic<size_t> due_units{0};
        worker_pool().parallel_for(n - begin, kGrain, [&](size_t lo, size_t hi) {
            std::vector<Weapon::SpeculativeTarget>& plans = plans_data[lo / kGrain];
            plans.clear();
            const auto due_weapons = [](const Unit& u) {
                size_t due = 0;
                if (u.destroyed() || !u.in_registry() || u.is_dying() || u.is_being_built() ||
                    u.transport_id() || u.fire_state() == 1) {
                    return due;
                }
                for (const auto& w : u.weapons()) {
                    if (!w->enabled || w->manual_fire) continue;
                    if (w->target_check_clock == 0 || (w->has_target() && w->fire_clock <= 1))
                        ++due;
                }
                return due;
            };
            size_t slots = 0;
            size_t due_here = 0;
            for (size_t k = lo; k < hi; ++k) {
                if (k + 8 < hi) units[begin + k + 8]->prefetch_orders();
                if (k + 6 < hi) units[begin + k + 6]->prefetch_weapon_list();
                if (k + 4 < hi) units[begin + k + 4]->prefetch_weapons();
                const size_t due = due_weapons(*units[begin + k]);
                looks_data[begin + k] = {nullptr, static_cast<u32>(due), 0, 0, due > 0};
                slots += due;
                due_here += due > 0;
            }
            if (due_here == 0) return;
            due_units.fetch_add(due_here, std::memory_order_relaxed);
            plans.resize(slots);
            Weapon::SpeculativeTarget* next = plans.data();
            for (size_t k = begin + lo; k < begin + hi; ++k) {
                LookAhead& look = looks_data[k];
                if (!look.due) continue;
                const Unit& u = *units[k];
                const size_t room = look.plan_count;
                look.plans = next;
                look.owner_epoch = u.owner_weapon_epoch();
                look.pose_epoch = u.owner_pose_epoch();
                look.plan_count = static_cast<u32>(
                    Weapon::speculate_unit_targets(u, entity_registry_, this, next, room));
                next += room;
            }
        });
        return due_units.load(std::memory_order_relaxed);
    };

    u64 snapshot_epoch = target_world_epoch_;
    u64 snapshot_proj_epoch = proj_world_epoch_;
    u64 snapshot_proj_shooter_epoch = entity_registry_.proj_shooter_epoch();
    size_t due_left = look_ahead(0);

    struct PlanResetGuard {
        ~PlanResetGuard() { Weapon::set_speculative_plan(nullptr); }
    } plan_reset_guard;

    PROFILE_ZONE("Sim::armies_weapons_commit");
    u32 respec_count = 0;
    u32 quiet_since_mutation = 0;
    for (size_t idx = 0; idx < n; ++idx) {
        if (idx + 4 < n) units[idx + 4]->prefetch_orders();
        if (idx + 2 < n) {
            units[idx + 2]->prefetch_weapons();
            units[idx + 2]->prefetch_arms();
        }
        const u64 epoch_before = target_world_epoch_;

        // If a prior unit's Lua callback actually mutated targeting world state (unit death,
        // spawn, warp, cloak, alliance, etc. — NOT normal projectile/effect spawns), look ahead
        // again for the units left, once mutations settle for a quiet window.
        if (target_world_epoch_ != snapshot_epoch &&
            quiet_since_mutation >= kWeaponQuietBeforeRespec && respec_count < kMaxRespecs &&
            looks[idx].due && due_left >= kRespecThreshold) {
            snapshot_epoch = target_world_epoch_;
            snapshot_proj_epoch = proj_world_epoch_;
            snapshot_proj_shooter_epoch = entity_registry_.proj_shooter_epoch();
            quiet_since_mutation = 0;
            ++respec_count;
            due_left = look_ahead(idx);
        }

        const LookAhead& look = looks[idx];
        Weapon::SpeculativePlan plan{};
        plan.world_epoch = &target_world_epoch_;
        plan.snapshot_world_epoch = snapshot_epoch;
        plan.proj_epoch = &proj_world_epoch_;
        plan.snapshot_proj_epoch = snapshot_proj_epoch;
        plan.snapshot_proj_shooter_epoch = snapshot_proj_shooter_epoch;
        if (look.due) {
            --due_left;
            if (target_world_epoch_ == snapshot_epoch && look.plan_count > 0) {
                plan.entries = look.plans;
                plan.count = look.plan_count;
                plan.snapshot_owner_epoch = look.owner_epoch;
                plan.snapshot_pose_epoch = look.pose_epoch;
            }
        }
        Weapon::set_speculative_plan(&plan);
        units[idx]->tick_weapons(ctx);
        Weapon::set_speculative_plan(nullptr);
        if (target_world_epoch_ == epoch_before) {
            if (target_world_epoch_ != snapshot_epoch) ++quiet_since_mutation;
        } else {
            quiet_since_mutation = 0;
        }
    }
}

void SimState::gather_near_enemies(std::span<Unit* const> units) {
    PROFILE_ZONE("Sim::armies_near_enemies");
    thread_local std::vector<Unit*> looking;
    looking.clear();
    for (Unit* const u : units) {
        if (u->looks_about()) looking.push_back(u);
    }
    if (looking.empty()) {
        return;
    }
    constexpr size_t kGrain = 16;
    Unit* const* const data = looking.data();
    const auto gather = [&](size_t lo, size_t hi) {
        for (size_t k = lo; k < hi; ++k) data[k]->gather_near_enemies(*this, entity_registry_);
    };
    if (force_serial_weapons_ || !entity_registry_.grid_initialized() ||
        worker_pool().workers() == 0 || looking.size() < 2 * kGrain) {
        gather(0, looking.size());
        return;
    }
    // Pre-warm lazy mutable EntityRegistry indexes on the main thread before concurrent reads.
    thread_local std::vector<Entity*> warm;
    entity_registry_.units_in_radius_for_armies_into(0.0f, 0.0f, 0.0f, 0u, false, warm,
                                                     [](const Entity&) { return false; });
    worker_pool().parallel_for(looking.size(), kGrain, gather);
}

void SimState::navigate_units(const std::vector<EntityId>& ids) {
    navigate_units_parallel(*this, ids, prepare_move_cache_, &worker_pool());
}

void SimState::tick_unit_orders() {
    PROFILE_ZONE("Sim::orders");
    SimContext ctx = sim_context();

    constexpr size_t kParallelThreshold = 32;
    constexpr size_t kGrain = 16;
    constexpr size_t kRespecThreshold = 64;
    constexpr u32 kMaxRespecs = 4;
    constexpr u32 kOrderQuietBeforeRespec = 16;

    const auto run_orders = [&](Unit& unit) {
        entity_registry_.set_orders_running(&unit);
        unit.tick_commands(SECONDS_PER_TICK, ctx);
        entity_registry_.set_orders_running(nullptr);
    };

    const bool pool_available =
        !force_serial_orders_ && entity_registry_.grid_initialized() && worker_pool().workers() > 0;

    if (pool_available) {
        struct EligibleOrderUnit {
            size_t at = 0;
            EntityId id{};
            const Unit* unit = nullptr;
            Unit::SpeculativeOrderScan scan{};
            bool valid = false;
            u64 plan_epoch = 0;
        };
        thread_local std::vector<EligibleOrderUnit> eligible;
        eligible.clear();

        static const CategoryName kPatrolHelper{"PATROLHELPER"};
        for (size_t at = 0; at < entity_registry_.orders().size(); ++at) {
            entity_registry_.prefetch_orders(at);
            const Unit* const listed = entity_registry_.orders_unit(at);
            if (!listed || listed->destroyed()) {
                continue;
            }
            const Unit& u = *listed;
            if (u.is_dying() || u.is_being_built() || u.transport_id()) {
                continue;
            }
            const auto& q = u.command_queue();
            if (q.empty()) {
                continue;
            }
            const UnitCommand& front = q.front();
            if (!front.begun || front.patrol_scan != 0) {
                continue;
            }
            const bool patrol =
                front.type == CommandType::Patrol || front.type == CommandType::AggressiveMove;
            const bool guard = front.type == CommandType::Guard && !front.guard_returning &&
                               !u.is_building() && !u.is_reclaiming() && !u.is_repairing() &&
                               !u.has_silo_assist();
            if (!patrol && !guard) {
                continue;
            }
            const Weapon* w = u.scan_weapon();
            const bool has_weapon = w && !(w->ignore_if_disabled && !w->enabled);
            if (!has_weapon && !(patrol && u.has_category(kPatrolHelper))) {
                continue;
            }
            const i32 own_army = u.army();
            if (own_army < 0 || static_cast<size_t>(own_army) >= army_count()) {
                continue;
            }
            eligible.push_back({at, u.entity_id(), &u, {}, false, 0});
        }

        if (eligible.size() >= kParallelThreshold) {
            // Pre-warm lazy mutable EntityRegistry indexes before parallel reads.
            {
                thread_local std::vector<Entity*> warm;
                entity_registry_.units_in_radius_for_armies_into(
                    0.0f, 0.0f, 0.0f, 0u, false, warm, [](const Entity&) { return false; });
                (void)entity_registry_.captors_of(EntityId{});
            }

            EligibleOrderUnit* const elig_data = eligible.data();
            const auto speculate_slice = [&](size_t begin, size_t end, u64 epoch) {
                PROFILE_ZONE("Sim::orders_scan_par");
                worker_pool().parallel_for(end - begin, kGrain, [&](size_t lo, size_t hi) {
                    for (size_t k = lo; k < hi; ++k) {
                        EligibleOrderUnit& item = elig_data[begin + k];
                        if (!item.unit) {
                            item.valid = false;
                            item.plan_epoch = epoch;
                            continue;
                        }
                        item.valid =
                            item.unit->speculate_order_scan(entity_registry_, *this, item.scan);
                        item.plan_epoch = epoch;
                    }
                });
            };

            u64 snapshot_epoch = target_world_epoch_;
            u64 snapshot_work_epoch = order_work_epoch_;
            u64 snapshot_repair_epoch = repair_epoch_;
            speculate_slice(0, eligible.size(), snapshot_epoch);

            struct OrderPlanResetGuard {
                ~OrderPlanResetGuard() { Unit::set_speculative_order_plan(nullptr); }
            } order_plan_guard;

            size_t elig_cursor = 0;
            u32 respec_count = 0;
            u32 quiet_since_mutation = 0;
            for (size_t at = 0; at < entity_registry_.orders().size(); ++at) {
                entity_registry_.prefetch_orders(at);
                Unit* const unit = entity_registry_.orders_unit(at);
                if (!unit) {
                    continue;
                }
                const u64 epoch_before = target_world_epoch_;
                while (elig_cursor < eligible.size() && eligible[elig_cursor].at < at) {
                    ++elig_cursor;
                }
                if (elig_cursor < eligible.size() && eligible[elig_cursor].at == at) {
                    if (target_world_epoch_ != snapshot_epoch &&
                        quiet_since_mutation >= kOrderQuietBeforeRespec &&
                        respec_count < kMaxRespecs &&
                        eligible.size() - elig_cursor >= kRespecThreshold) {
                        thread_local std::vector<Entity*> warm;
                        entity_registry_.units_in_radius_for_armies_into(
                            0.0f, 0.0f, 0.0f, 0u, false, warm, [](const Entity&) { return false; });
                        (void)entity_registry_.captors_of(EntityId{});
                        for (size_t j = elig_cursor; j < eligible.size(); ++j) {
                            Entity* ce = entity_registry_.find(eligible[j].id);
                            eligible[j].unit = (ce && !ce->destroyed() && ce->is_unit())
                                                   ? static_cast<const Unit*>(ce)
                                                   : nullptr;
                        }
                        snapshot_epoch = target_world_epoch_;
                        snapshot_work_epoch = order_work_epoch_;
                        snapshot_repair_epoch = repair_epoch_;
                        quiet_since_mutation = 0;
                        ++respec_count;
                        speculate_slice(elig_cursor, eligible.size(), snapshot_epoch);
                    }
                    Unit::SpeculativeOrderPlan plan{};
                    if (target_world_epoch_ == snapshot_epoch &&
                        eligible[elig_cursor].plan_epoch == snapshot_epoch &&
                        eligible[elig_cursor].valid) {
                        plan.entry = &eligible[elig_cursor].scan;
                        plan.world_epoch = &target_world_epoch_;
                        plan.snapshot_world_epoch = snapshot_epoch;
                        plan.work_epoch = &order_work_epoch_;
                        plan.snapshot_work_epoch = snapshot_work_epoch;
                        plan.repair_epoch = &repair_epoch_;
                        plan.snapshot_repair_epoch = snapshot_repair_epoch;
                    }
                    ++elig_cursor;
                    Unit::set_speculative_order_plan(plan.entry ? &plan : nullptr);
                    run_orders(*unit);
                    Unit::set_speculative_order_plan(nullptr);
                } else {
                    run_orders(*unit);
                }
                if (target_world_epoch_ != epoch_before) {
                    quiet_since_mutation = 0;
                } else if (target_world_epoch_ != snapshot_epoch) {
                    ++quiet_since_mutation;
                }
            }
            entity_registry_.compact_orders();
            return;
        }
    }

    // CTaskStage::UserFrame runs its list to the end: a unit made during the stage runs in it
    // too, and so does one woken during it, again if it ran before.
    for (size_t at = 0; at < entity_registry_.orders().size(); ++at) {
        entity_registry_.prefetch_orders(at);
        if (Unit* const unit = entity_registry_.orders_unit(at)) {
            run_orders(*unit);
        }
    }
    entity_registry_.compact_orders();
}

void SimState::update_entities() {
    PROFILE_ZONE("Sim::entities");
    SimContext ctx = sim_context();

    stepping_events_.clear();
    economy_events_.for_each([&](EconomyEvent& evt) {
        if (evt.active() && evt.unit_id()) {
            stepping_events_.emplace_back(evt.unit_id(), &evt);
        }
    });
    if (stepping_events_.size() > 1) {
        std::stable_sort(stepping_events_.begin(), stepping_events_.end(),
                         [](const auto& a, const auto& b) { return a.first < b.first; });
    }

    // Units on paths look ahead for others they would meet (M203c).
    if (!moho_pathing_) {
        steer_ground_units(*this);
    }

    followed_.clear();
    std::vector<EntityId>& walk = entity_registry_.walk();
    thread_local std::vector<EntityId> walked_scratch;
    walked_scratch.clear();
    walked_scratch.reserve(walk.size());
    thread_local std::unordered_map<EntityId, size_t> put_back_scratch;
    put_back_scratch.clear();

    enum class StepZone : u8 { None, Unit, Projectile, Beam, Shield, Prop, Other };
    const auto zone_name = [](StepZone z) -> const char* {
        switch (z) {
        case StepZone::Unit: return "Sim::entities_units";
        case StepZone::Projectile: return "Sim::entities_projectiles";
        case StepZone::Beam: return "Sim::entities_beams";
        case StepZone::Shield: return "Sim::entities_shields";
        case StepZone::Prop: return "Sim::entities_props";
        case StepZone::Other: return "Sim::entities_other";
        case StepZone::None: return nullptr;
        }
        return nullptr;
    };
    const bool profiling = Profiler::instance().enabled();
    struct ZoneResetGuard {
        StepZone active = StepZone::None;
        void switch_to(StepZone want, const char* name) {
            if (want == active) return;
            if (active != StepZone::None) Profiler::instance().pop_zone();
            active = Profiler::instance().push_zone(name) ? want : StepZone::None;
        }
        void clear() {
            if (active != StepZone::None) {
                Profiler::instance().pop_zone();
                active = StepZone::None;
            }
        }
        ~ZoneResetGuard() { clear(); }
    } zone_guard;

    // W7-S2 Phase A: Lazy read-only parallel prepass for active stepping units in `walk`
    // (surface collision broadphase/OBB, raised-platform broadphase/OBB, terrain/layer/stance/air
    // lift probes).
    const bool unit_pool_available =
        !force_serial_units_ && entity_registry_.grid_initialized() && worker_pool().workers() > 0;
    struct SpecUnitJob {
        size_t walk_idx = 0;
        const Unit* unit = nullptr;
        u32 air_slot = 0; ///< an aircraft's place among the aircraft
    };
    thread_local std::vector<SpecUnitJob> unit_jobs;
    thread_local std::vector<Unit::StepPrepass> unit_prepasses;
    thread_local std::vector<AirStepPrepass> unit_air_prepasses;
    thread_local std::vector<SurfaceCollisionHits> unit_col_hits;
    thread_local std::vector<u32> unit_slot_by_walk;
    unit_jobs.clear();
    unit_prepasses.clear();
    unit_col_hits.clear();
    constexpr u32 kNoUnitSlot = ~u32{0};
    constexpr size_t kUnitParallelThreshold = 32;
    constexpr size_t kUnitRespecThreshold = 64;
    constexpr size_t kUnitGrain = 16;
    constexpr u32 kUnitMaxRespecs = 3;
    constexpr u32 kUnitQuietBeforeRespec = 16;
    // So many units ahead at a time: half a kilobyte each, and the less that happens between a
    // unit's look ahead and its step, the more often it still holds.
    constexpr size_t kUnitWindow = 2048;
    bool unit_spec_attempted = false;
    bool unit_spec_active = false;
    u64 unit_spec_world_epoch = 0;
    u64 unit_spec_prop_epoch = 0;
    u64 unit_spec_platform_epoch = 0;
    u64 unit_spec_terrain_epoch = 0;
    size_t unit_spec_walk_limit = 0;
    u32 unit_respec_count = 0;
    u32 unit_quiet_since_mutation = 0;

    const auto dispatch_unit_spec = [&](size_t start_idx, size_t min_count) {
        unit_jobs.clear();
        u32 aircraft = 0;
        size_t limit = start_idx;
        // The entities of the next few places. Nothing comes or goes while this looks.
        constexpr size_t kAhead = 16;
        std::array<const Entity*, kAhead> ahead{};
        const auto found = [&](size_t j) -> const Entity* {
            return j < walk.size() ? entity_registry_.find(walk[j]) : nullptr;
        };
        for (size_t j = start_idx; j < walk.size() && unit_jobs.size() < kUnitWindow; ++j) {
            limit = j + 1;
            if (j + 20 < walk.size()) entity_registry_.prefetch_find(walk[j + 20]);
            const Entity* const third = found(j + 12);
            if (third) third->prefetch_head();
            ahead[(j + 12) % kAhead] = third;
            if (const Entity* const second =
                    j < start_idx + 4 ? found(j + 8) : ahead[(j + 8) % kAhead];
                second && second->is_unit()) {
                static_cast<const Unit*>(second)->prefetch_step();
            }
            const Entity* const ce = j < start_idx + 12 ? found(j) : ahead[j % kAhead];
            if (!ce || ce->walk() != Entity::Walk::Stepping || !ce->is_unit()) continue;
            const auto* cu = static_cast<const Unit*>(ce);
            if (cu->destroyed() || cu->is_dying() || cu->parent_entity_id() || cu->transport_id() ||
                cu->is_crashing() || cu->is_stationary_step_fast_path()) {
                continue;
            }
            unit_jobs.push_back({j, cu, cu->is_air_unit() ? aircraft++ : 0u});
        }
        if (unit_jobs.size() < min_count) { // fewer than that in all the rest of the walk
            unit_spec_active = false;
            return;
        }
        // Pre-warm lazy raised-platform index before concurrent worker reads.
        const auto& platforms = entity_registry_.raised_platform_structures();
        const bool has_platforms = !platforms.empty();
        if (has_platforms &&
            (raised_platforms_grid_dirty_ || raised_platform_cached_count_ != platforms.size())) {
            rebuild_raised_platform_grid(platforms);
        }

        unit_prepasses.resize(unit_jobs.size());
        if (unit_air_prepasses.size() < aircraft) unit_air_prepasses.resize(aircraft);
        if (unit_col_hits.size() < unit_jobs.size()) {
            unit_col_hits.resize(unit_jobs.size());
        }
        if (unit_slot_by_walk.size() < limit) {
            unit_slot_by_walk.resize(limit, kNoUnitSlot);
        }
        std::fill(unit_slot_by_walk.begin() + static_cast<ptrdiff_t>(start_idx),
                  unit_slot_by_walk.begin() + static_cast<ptrdiff_t>(limit), kNoUnitSlot);
        for (size_t k = 0; k < unit_jobs.size(); ++k) {
            unit_slot_by_walk[unit_jobs[k].walk_idx] = static_cast<u32>(k);
        }
        unit_spec_world_epoch = unit_step_world_epoch_;
        unit_spec_prop_epoch = prop_world_epoch_;
        unit_spec_platform_epoch = platform_world_epoch_;
        unit_spec_terrain_epoch = terrain_epoch_;
        const u64 snap_occ_epoch = occupancy_epoch_;
        const u64* const occ_epoch_ptr = &occupancy_epoch_;
        unit_spec_walk_limit = limit;
        unit_spec_active = true;
        unit_quiet_since_mutation = 0;

        const SpecUnitJob* const jobs_data = unit_jobs.data();
        Unit::StepPrepass* const pre_data = unit_prepasses.data();
        AirStepPrepass* const air_pre_data = unit_air_prepasses.data();
        SurfaceCollisionHits* const col_hits_data = unit_col_hits.data();
        const map::Terrain* const terr = terrain_.get();
        const u32 cur_tick = tick_count_;
        const bool moho = moho_pathing_;
        const bool has_lua = L_ != nullptr;
        const u64 snap_terr_epoch = unit_spec_terrain_epoch;
        const u64* const terr_epoch_ptr = &terrain_epoch_;

        PROFILE_ZONE("Sim::entities_units_par");
        worker_pool().parallel_for(unit_jobs.size(), kUnitGrain, [&](size_t lo, size_t hi) {
            for (size_t k = lo; k < hi; ++k) {
                const Unit& u = *jobs_data[k].unit;
                Unit::StepPrepass& out = pre_data[k];
                out = {};
                out.unit = &u;
                out.terrain_epoch = terr_epoch_ptr;
                out.snapshot_terrain_epoch = snap_terr_epoch;
                out.occupancy_epoch = occ_epoch_ptr;
                out.snapshot_occupancy_epoch = snap_occ_epoch;

                // 1. Surface collisions read-only broadphase + OBB contact.
                SurfaceCollisionHits& hits = col_hits_data[k];
                const bool meets = compute_surface_collision_hits(entity_registry_, u, cur_tick,
                                                                  moho, has_lua, hits);
                out.has_surface_collision = true;
                out.surface_collision_nonempty = meets && hits.size() > 0;

                // 2. Raised-platform read-only spatial bitset + OBB contact.
                if (u.has_motion() && !u.is_being_built()) {
                    const Vector3& ov = u.motion_velocity();
                    if (ov.x * ov.x + ov.y * ov.y + ov.z * ov.z > 0.000001f ||
                        u.surface_collision()) {
                        out.has_platform_check = true;
                        if (has_platforms && !raised_platform_boxes_.empty() &&
                            !surface_collision_off(u)) {
                            const Vector3& up = u.position();
                            bool may_hit = false;
                            if (!u.has_reliable_world_aabb_y() || !std::isfinite(up.x) ||
                                !std::isfinite(up.z)) {
                                may_hit = true;
                            } else {
                                const f32 u_reach =
                                    u.size_x() * 0.5f + u.size_y() + u.size_z() * 0.5f + 0.01f;
                                constexpr f32 kInvCell = 1.0f / 32.0f;
                                const auto clamp_cell = [](f32 w, u32 lim) -> u32 {
                                    if (w <= 0.0f) return 0u;
                                    const f32 c = std::floor(w * kInvCell);
                                    if (c >= static_cast<f32>(lim - 1u)) return lim - 1u;
                                    return static_cast<u32>(c);
                                };
                                const u32 cx0 = clamp_cell(up.x - u_reach, raised_platform_grid_w_);
                                const u32 cx1 = clamp_cell(up.x + u_reach, raised_platform_grid_w_);
                                const u32 cz0 = clamp_cell(up.z - u_reach, raised_platform_grid_h_);
                                const u32 cz1 = clamp_cell(up.z + u_reach, raised_platform_grid_h_);
                                for (u32 cz = cz0; cz <= cz1 && !may_hit; ++cz) {
                                    const size_t row =
                                        static_cast<size_t>(cz) * raised_platform_grid_w_;
                                    for (u32 cx = cx0; cx <= cx1; ++cx) {
                                        const size_t idx = row + cx;
                                        if ((raised_platform_cells_[idx >> 6u] &
                                             (u64{1} << (idx & 63u))) != 0) {
                                            may_hit = true;
                                            break;
                                        }
                                    }
                                }
                            }
                            if (may_hit) {
                                const OrientedBox box = oriented_box(
                                    u.position(), u.orientation(),
                                    {u.size_x() * 0.5f, u.size_y(), u.size_z() * 0.5f});
                                Vector3 qlo;
                                Vector3 qhi;
                                box_bounds(box, qlo, qhi);
                                const f32 qmin_x = qlo.x;
                                const f32 qmax_x = qhi.x;
                                const f32 qmin_z = qlo.z;
                                const f32 qmax_z = qhi.z;
                                for (const RaisedPlatformBox& pb : raised_platform_boxes_) {
                                    if (pb.unit == &u || pb.max_x < qmin_x || pb.min_x > qmax_x ||
                                        pb.max_z < qmin_z || pb.min_z > qmax_z) {
                                        continue;
                                    }
                                    if (pb.unit->destroyed() || pb.unit->collision_shape().type ==
                                                                    CollisionShapeType::NONE) {
                                        continue;
                                    }
                                    const auto shape = collision_box(*pb.unit);
                                    if (shape && box_contact(*shape, box)) {
                                        if (out.platform_hit_count < out.platform_hits.size()) {
                                            out.platform_hits[out.platform_hit_count++] =
                                                pb.unit->entity_id();
                                        } else {
                                            out.platform_overflow = true;
                                            break;
                                        }
                                    }
                                }
                                // Multi-hit tie-break uses canonical unit_cells_ walk in serial.
                                if (out.platform_hit_count > 1) {
                                    out.platform_overflow = true;
                                }
                            }
                        }
                    }
                }

                // 3. W9-P5: Full read-only air flight kinematics prepass (NavAir, Winged, non-RNG
                // Circle/Run) before terrain probes so redundant look_ahead_for_max_terrain skips.
                if (u.is_air_unit()) {
                    if (compute_air_step_prepass(u, *this, terr, static_cast<f32>(SECONDS_PER_TICK),
                                                 air_pre_data[jobs_data[k].air_slot])) {
                        out.air_step = &air_pre_data[jobs_data[k].air_slot];
                    }
                }

                // 4. Terrain/layer/ground_stance/air track_lift_ground/coast_moho read-only probes.
                u.compute_step_terrain_prepass(terr, moho, out);

                // 5. W9-P6: Read-only Navigator::drive_spline kinematics + ground_stance prepass.
                if (moho && terr && !u.is_air_unit() && !u.is_hover() &&
                    u.navigator().has_motion_node()) {
                    u.navigator().compute_drive_spline_prepass(u, SECONDS_PER_TICK, terr, out);
                }
            }
        });
    };

    // W7-S4: Lazy speculative parallel prepass for ballistic & tracking projectiles in `walk`,
    // with exact LineColliderGrid delta invalidation so local impacts do not invalidate the batch.
    const bool proj_pool_available = !force_serial_projectiles_ &&
                                     entity_registry_.grid_initialized() &&
                                     worker_pool().workers() > 0 && armies_.size() <= 32;
    LineColliderGrid* const line_grid_mut = &entity_registry_.line_colliders_mut();
    const LineColliderGrid* const line_grid = line_grid_mut;
    struct DeltaRecordGuard {
        LineColliderGrid* grid = nullptr;
        ~DeltaRecordGuard() {
            if (grid) grid->end_delta_recording();
        }
    } delta_record_guard{line_grid_mut};
    struct SpecProjJob {
        size_t walk_idx = 0;
        const Projectile* proj = nullptr;
    };
    thread_local std::vector<SpecProjJob> proj_jobs;
    thread_local std::vector<ProjectileSpeculativeStep> proj_steps;
    thread_local std::vector<u32> proj_slot_by_walk;
    proj_jobs.clear();
    proj_steps.clear();
    constexpr u32 kNoProjSlot = ~u32{0};
    constexpr size_t kProjParallelThreshold = 32;
    constexpr size_t kProjRespecThreshold = 64;
    constexpr size_t kProjGrain = 16;
    constexpr u32 kProjMaxRespecs = 3;
    constexpr u32 kProjQuietBeforeRespec = 16;
    bool proj_spec_attempted = false;
    bool proj_spec_active = false;
    u64 proj_spec_epoch = 0;
    u64 proj_spec_alliance_epoch = 0;
    size_t proj_spec_walk_limit = 0;
    u32 proj_respec_count = 0;
    u32 proj_quiet_since_mutation = 0;

    const auto dispatch_proj_spec = [&](size_t start_idx, size_t min_count) {
        proj_jobs.clear();
        const size_t limit = walk.size();
        for (size_t j = start_idx; j < limit; ++j) {
            const Entity* ce = entity_registry_.find(walk[j]);
            if (!ce || ce->walk() != Entity::Walk::Stepping || !ce->is_projectile()) continue;
            const auto* cp = static_cast<const Projectile*>(ce);
            if (!cp->can_speculate_step(tick_count_)) continue;
            // The workers read its target's bones and must not run its waiting tick.
            if (const Entity* target = cp->tracking && cp->target_entity_id
                                           ? entity_registry_.find(cp->target_entity_id)
                                           : nullptr;
                target && target->is_unit()) {
                static_cast<const Unit*>(target)->run_waiting_manipulators();
            }
            proj_jobs.push_back({j, cp});
        }
        if (proj_jobs.size() < min_count) {
            proj_spec_active = false;
            line_grid_mut->end_delta_recording();
            return;
        }
        proj_steps.resize(proj_jobs.size());
        if (proj_slot_by_walk.size() < limit) {
            proj_slot_by_walk.resize(limit, kNoProjSlot);
        }
        std::fill(proj_slot_by_walk.begin() + static_cast<ptrdiff_t>(start_idx),
                  proj_slot_by_walk.begin() + static_cast<ptrdiff_t>(limit), kNoProjSlot);
        for (size_t k = 0; k < proj_jobs.size(); ++k) {
            proj_slot_by_walk[proj_jobs[k].walk_idx] = static_cast<u32>(k);
        }
        proj_spec_epoch = proj_world_epoch_;
        proj_spec_alliance_epoch = alliance_epoch_;
        proj_spec_walk_limit = limit;
        proj_spec_active = true;
        proj_quiet_since_mutation = 0;
        line_grid_mut->begin_delta_recording();

        const SpecProjJob* const jobs_data = proj_jobs.data();
        ProjectileSpeculativeStep* const steps_data = proj_steps.data();
        const u64 snap_epoch = proj_spec_epoch;
        const u32 cur_tick = tick_count_;
        const map::Terrain* const terr = terrain_.get();
        PROFILE_ZONE("Sim::entities_projectiles_par");
        worker_pool().parallel_for(proj_jobs.size(), kProjGrain, [&](size_t lo, size_t hi) {
            for (size_t k = lo; k < hi; ++k) {
                jobs_data[k].proj->speculate_step(SECONDS_PER_TICK, cur_tick, entity_registry_,
                                                  this, terr, line_grid, snap_epoch, steps_data[k]);
            }
        });
    };

    // W7-S2 Phase B: Deferred parallel disjoint pure manipulator batch, flushed at the end of the
    // walk; whatever reads or changes a waiting unit's tick before then runs it first.
    thread_local std::vector<Unit*> deferred_manip_units;
    deferred_manip_units.clear();
    const bool enable_deferred_manips = !force_serial_units_ && worker_pool().workers() > 0;
    const auto flush_deferred_manips = [&]() {
        if (deferred_manip_units.empty()) return;
        const size_t n = deferred_manip_units.size();
        Unit** const units_data = deferred_manip_units.data();
        const f32 dt = static_cast<f32>(SECONDS_PER_TICK);
        if (n >= 32 && enable_deferred_manips) {
            PROFILE_ZONE("Sim::entities_manips_par");
            worker_pool().parallel_for(n, 16, [units_data, dt](size_t lo, size_t hi) {
                for (size_t k = lo; k < hi; ++k) {
                    units_data[k]->run_deferred_pure_manipulators(dt);
                    units_data[k]->note_arms();
                }
            });
        } else {
            for (size_t k = 0; k < n; ++k) {
                units_data[k]->run_deferred_pure_manipulators(dt);
            }
        }
        deferred_manip_units.clear();
    };
    struct DeferredManipGuard {
        std::vector<Unit*>* sink = nullptr;
        ~DeferredManipGuard() {
            Unit::set_deferred_manip_sink(nullptr);
            if (sink) {
                for (Unit* u : *sink) {
                    if (u) u->run_deferred_pure_manipulators(static_cast<f32>(SECONDS_PER_TICK));
                }
                sink->clear();
            }
        }
    } deferred_manip_guard{&deferred_manip_units};
    if (enable_deferred_manips) {
        Unit::set_deferred_manip_sink(&deferred_manip_units);
    }

    size_t last_step = 0;
    // The entities of the next few places in the walk, as they were found (null: not looked up).
    // None is freed while the walk goes on, but one may leave the registry before its turn.
    constexpr size_t kAhead = 16;
    std::array<Entity*, kAhead> ahead{};
    for (size_t i = 0; i < walk.size(); ++i) {
        if (i + 12 < walk.size()) entity_registry_.prefetch_find(walk[i + 12]);
        Entity* const third = i + 8 < walk.size() ? entity_registry_.find(walk[i + 8]) : nullptr;
        ahead[(i + 8) % kAhead] = third;
        if (third) {
            third->prefetch_head();
            third->prefetch_move();
        }
        if (const Entity* const second = ahead[(i + 5) % kAhead]; second && second->is_unit()) {
            static_cast<const Unit*>(second)->prefetch_step();
        }
        if (const Entity* const first = ahead[(i + 2) % kAhead]) {
            first->prefetch_scroller();
            if (first->is_unit()) {
                static_cast<const Unit*>(first)->prefetch_arms();
                static_cast<const Unit*>(first)->prefetch_economy();
                static_cast<const Unit*>(first)->prefetch_first_order();
            }
        }
        const EntityId id = walk[i];
        Entity* e = std::exchange(ahead[i % kAhead], nullptr);
        if (!e || !e->in_registry() || e->entity_id() != id) e = entity_registry_.find(id);
        if (!e || e->walk() != Entity::Walk::Stepping) {
            continue;
        }
        e->tick_scroller();
        Entity* parent = nullptr;
        if (e->parent_entity_id() || e->is_collision_beam() ||
            (e->is_unit() && static_cast<const Unit*>(e)->transport_id())) {
            parent = attach_parent(*e);
        }
        // Moho's Entity::TaskTick returns -4 and CTaskStage::UserFrame runs it again at the end of
        // the frame; a wait no step has ended since the last (a cycle) is let go.
        if (parent && parent->walk() == Entity::Walk::Stepping &&
            parent->stepped_tick() != tick_count_ && parent->stepped_tick() == e->stepped_tick()) {
            auto again = put_back_scratch.find(id);
            if (again == put_back_scratch.end() || again->second < last_step) {
                if (again == put_back_scratch.end()) {
                    put_back_scratch.emplace(id, i);
                } else {
                    again->second = i;
                }
                walk.push_back(id);
                continue;
            }
        }
        last_step = i;
        if (parent) {
            if (parent->is_unit()) {
                auto* pu = static_cast<Unit*>(parent);
                if (pu->manipulators_deferred() &&
                    (e->is_collision_beam() ||
                     (e->parent_bone() >= 0 &&
                      pu->bone_affected_by_manipulators(e->parent_bone())))) {
                    pu->run_deferred_pure_manipulators(static_cast<f32>(SECONDS_PER_TICK));
                }
            }
            followed_.push_back({id, parent->entity_id(), e, parent, parent->pending_position(),
                                 parent->pending_orientation()});
            if (!e->is_collision_beam()) {
                follow_parent(*e, *parent);
            }
        }
        if (profiling) {
            StepZone want = StepZone::Other;
            if (e->is_unit()) want = StepZone::Unit;
            else if (e->is_projectile()) want = StepZone::Projectile;
            else if (e->is_collision_beam()) want = StepZone::Beam;
            else if (e->is_shield()) want = StepZone::Shield;
            else if (e->is_prop()) want = StepZone::Prop;
            zone_guard.switch_to(want, zone_name(want));
        }
        const Unit::StepPrepass* unit_prepass = nullptr;
        const SurfaceCollisionHits* unit_col_hit_ptr = nullptr;
        bool unit_spatial_valid = false;
        bool unit_platform_valid = false;
        bool unit_prop_valid = false;
        const bool unit_stationary_fast =
            e->is_unit() && static_cast<const Unit*>(e)->is_stationary_step_fast_path();
        const u64 unit_epoch_before = unit_step_world_epoch_;
        if (e->is_unit() && unit_pool_available && !unit_stationary_fast) {
            const auto* u = static_cast<const Unit*>(e);
            if (!u->destroyed() && !u->is_dying() && !u->parent_entity_id() && !u->transport_id()) {
                if (!unit_spec_attempted) {
                    unit_spec_attempted = true;
                    dispatch_unit_spec(i, kUnitParallelThreshold);
                } else if (unit_spec_active && i >= unit_spec_walk_limit) {
                    dispatch_unit_spec(i, kUnitParallelThreshold); // the next window
                } else if (unit_spec_active && unit_step_world_epoch_ != unit_spec_world_epoch &&
                           unit_quiet_since_mutation >= kUnitQuietBeforeRespec &&
                           unit_respec_count < kUnitMaxRespecs) {
                    ++unit_respec_count;
                    dispatch_unit_spec(i, kUnitRespecThreshold);
                }
                if (unit_spec_active && i < unit_spec_walk_limit) {
                    const u32 slot = unit_slot_by_walk[i];
                    if (slot != kNoUnitSlot) {
                        const UnitStepPrepass& cand = unit_prepasses[slot];
                        const auto eq_f32 = [](f32 a, f32 b) {
                            return std::bit_cast<u32>(a) == std::bit_cast<u32>(b);
                        };
                        const auto eq_v3 = [&](const Vector3& a, const Vector3& b) {
                            return eq_f32(a.x, b.x) && eq_f32(a.y, b.y) && eq_f32(a.z, b.z);
                        };
                        const auto eq_q = [&](const Quaternion& a, const Quaternion& b) {
                            return eq_f32(a.x, b.x) && eq_f32(a.y, b.y) && eq_f32(a.z, b.z) &&
                                   eq_f32(a.w, b.w);
                        };
                        const u8 cur_flags = static_cast<u8>(
                            (u->surface_collision() ? 1u : 0u) | (u->pushed() ? 2u : 0u) |
                            (u->is_dying() ? 4u : 0u) | (u->is_being_built() ? 8u : 0u) |
                            ((static_cast<u8>(u->layer_enum()) & 0x0Fu) << 4));
                        const bool inputs_unchanged =
                            cand.unit == u && cur_flags == cand.snapshot_spatial_flags &&
                            eq_v3(u->position(), cand.snapshot_pos) &&
                            eq_q(u->orientation(), cand.snapshot_ori) &&
                            eq_v3(u->motion_velocity(), cand.snapshot_motion_vel) &&
                            eq_v3(u->velocity(), cand.snapshot_vel);
                        unit_prepass = &cand;
                        unit_col_hit_ptr = &unit_col_hits[slot];
                        unit_spatial_valid =
                            inputs_unchanged && (unit_step_world_epoch_ == unit_spec_world_epoch);
                        unit_platform_valid =
                            inputs_unchanged && (platform_world_epoch_ == unit_spec_platform_epoch);
                        unit_prop_valid =
                            inputs_unchanged && (prop_world_epoch_ == unit_spec_prop_epoch);
                    }
                }
            }
        }
        const ProjectileSpeculativeStep* proj_spec = nullptr;
        bool proj_spec_delta_verified = false;
        const u64 proj_epoch_before = proj_world_epoch_;
        if (e->is_projectile() && proj_pool_available) {
            const auto* p = static_cast<const Projectile*>(e);
            if (p->can_speculate_step(tick_count_)) {
                if (!proj_spec_attempted) {
                    proj_spec_attempted = true;
                    dispatch_proj_spec(i, kProjParallelThreshold);
                } else if (proj_spec_active && proj_world_epoch_ != proj_spec_epoch) {
                    const bool delta_overflowed = (alliance_epoch_ != proj_spec_alliance_epoch) ||
                                                  line_grid->delta_overflowed();
                    if (delta_overflowed && proj_quiet_since_mutation >= kProjQuietBeforeRespec &&
                        proj_respec_count < kProjMaxRespecs) {
                        ++proj_respec_count;
                        dispatch_proj_spec(i, kProjRespecThreshold);
                    }
                }
                if (proj_spec_active && i < proj_spec_walk_limit) {
                    const u32 slot = proj_slot_by_walk[i];
                    if (slot != kNoProjSlot) {
                        const ProjectileSpeculativeStep& cand = proj_steps[slot];
                        if (proj_world_epoch_ == proj_spec_epoch) {
                            proj_spec = &cand;
                        } else if (alliance_epoch_ == proj_spec_alliance_epoch &&
                                   !line_grid->delta_overflowed() && cand.valid) {
                            const bool check_colliders = !cand.has_water_crossing &&
                                                         !cand.hits_overflowed &&
                                                         ((cand.inputs.flags & 32u) != 0);
                            std::array<EntityId, ProjectileSpeculativeStep::kMaxInlineHits>
                                hit_ids{};
                            for (u8 h = 0; h < cand.hit_count; ++h) {
                                hit_ids[h] = cand.hits[h].id;
                            }
                            if (!line_grid->delta_affects_segment(
                                    cand.sweep_min.x, cand.sweep_max.x, cand.sweep_min.y,
                                    cand.sweep_max.y, cand.sweep_min.z, cand.sweep_max.z,
                                    hit_ids.data(), cand.hit_count, cand.inputs.launcher_id,
                                    cand.inputs.target_entity_id, check_colliders)) {
                                proj_spec = &cand;
                                proj_spec_delta_verified = true;
                            }
                        }
                    }
                }
            }
        }
        e->set_stepped_tick(tick_count_);
        const u64 destroy_epoch_before = entity_registry_.destroy_epoch();
        const Entity::Walk next =
            step_entity(*e, parent != nullptr, ctx, proj_spec, line_grid, proj_spec_delta_verified,
                        unit_prepass, unit_col_hit_ptr, unit_spatial_valid, unit_platform_valid,
                        unit_prop_valid, unit_stationary_fast);
        if (unit_spec_active) {
            if (unit_step_world_epoch_ != unit_epoch_before) {
                unit_quiet_since_mutation = 0;
            } else {
                ++unit_quiet_since_mutation;
            }
        }
        if (proj_spec_active) {
            if (proj_world_epoch_ != proj_epoch_before) {
                proj_quiet_since_mutation = 0;
            } else {
                ++proj_quiet_since_mutation;
            }
        }
        if (entity_registry_.destroy_epoch() != destroy_epoch_before) {
            e = entity_registry_.find(id);
            if (!e) {
                continue;
            }
        }
        if (next == Entity::Walk::Stepping) {
            walked_scratch.push_back(id);
        } else {
            e->set_walk(next);
        }
    }
    Unit::set_deferred_manip_sink(nullptr);
    flush_deferred_manips();
    follow_destroy_epoch_ = entity_registry_.destroy_epoch();
    zone_guard.clear();
    walk.swap(walked_scratch);
    walked_scratch.clear();
    stepping_events_.clear();
    // With Moho pathing, units meet as Moho's motion has them (collide_surface), which leaves
    // submerged units be (ProcessSurfaceCollisionFromLastMove skips LAYER_Sub).
    if (!moho_pathing_) {
        separate_ground_units();
    }
}

void SimState::separate_ground_units() {
    PROFILE_ZONE("Sim::separation");
    struct Body {
        Unit* unit;
        f32 x, z, r;
        bool moving;
        bool fixed; ///< held (SetImmobile): others make all the way
        bool sub;   ///< submerged: it meets only other submerged units
    };
    std::vector<Body> bodies;
    f32 widest = 0;
    entity_registry_.for_each_unit([&](Entity& e) {
        auto& u = static_cast<Unit&>(e);
        u.set_jostled(false);
        if (u.destroyed() || u.is_dying() || u.on_air_layer() || u.max_speed() <= 0 ||
            u.is_being_built() || u.transport_id() || u.parent_entity_id()) {
            return;
        }
        const f32 r = u.separation_radius();
        if (r <= 0) return;
        const Vector3& p = u.position();
        bodies.push_back({&u, p.x, p.z, r, std::abs(u.ground_speed()) > 0.01f, u.immobile(),
                          u.layer() == "Sub"});
        widest = std::max(widest, r);
    });
    if (bodies.size() < 2) return;

    // Buckets of kCell units; each holds its bodies in id order, and cells are
    // walked in a fixed order, so every sum below runs in the same order.
    constexpr f32 kCell = 8.0f;
    const auto cell_of = [](f32 v) { return static_cast<i32>(std::floor(v / kCell)); };
    const auto key = [](i32 cx, i32 cz) {
        return (static_cast<i64>(cx) << 32) ^ static_cast<i64>(static_cast<u32>(cz));
    };
    std::unordered_map<i64, std::vector<u32>> buckets; // lookup only
    for (u32 i = 0; i < bodies.size(); ++i)
        buckets[key(cell_of(bodies[i].x), cell_of(bodies[i].z))].push_back(i);

    // Each overlapping pair is pushed apart by half the overlap a tick, which
    // settles a crowd without jitter.
    constexpr f32 kRelax = 0.5f;
    std::vector<f32> push_x(bodies.size(), 0.0f), push_z(bodies.size(), 0.0f);
    for (u32 i = 0; i < bodies.size(); ++i) {
        const Body& a = bodies[i];
        const i32 reach = static_cast<i32>(std::ceil((a.r + widest) / kCell));
        const i32 cx = cell_of(a.x), cz = cell_of(a.z);
        for (i32 dz = -reach; dz <= reach; ++dz) {
            for (i32 dx = -reach; dx <= reach; ++dx) {
                const auto it = buckets.find(key(cx + dx, cz + dz));
                if (it == buckets.end()) continue;
                for (const u32 j : it->second) {
                    if (j <= i) continue; // each pair once
                    const Body& b = bodies[j];
                    if (a.sub != b.sub || (a.fixed && b.fixed)) continue;
                    const f32 ox = a.x - b.x, oz = a.z - b.z;
                    const f32 reach_ab = a.r + b.r;
                    const f32 d2 = ox * ox + oz * oz;
                    if (d2 >= reach_ab * reach_ab) continue;
                    const f32 d = std::sqrt(d2);
                    // Exactly on top of each other: apart along x, the
                    // lower id to the east.
                    const f32 nx = d > 1e-4f ? ox / d : 1.0f;
                    const f32 nz = d > 1e-4f ? oz / d : 0.0f;
                    const f32 overlap = (reach_ab - d) * kRelax;
                    f32 share_a;
                    if (a.fixed != b.fixed) share_a = a.fixed ? 0.0f : 1.0f;
                    else if (a.moving != b.moving) share_a = a.moving ? 0.0f : 1.0f;
                    else share_a = (b.r * b.r) / (a.r * a.r + b.r * b.r);
                    push_x[i] += nx * overlap * share_a;
                    push_z[i] += nz * overlap * share_a;
                    push_x[j] -= nx * overlap * (1.0f - share_a);
                    push_z[j] -= nz * overlap * (1.0f - share_a);
                }
            }
        }
    }

    for (u32 i = 0; i < bodies.size(); ++i) {
        if (push_x[i] == 0 && push_z[i] == 0) continue;
        Unit& u = *bodies[i].unit;
        Vector3 p = u.pending_position();
        p.x += push_x[i];
        p.z += push_z[i];
        if (pathfinding_grid_) {
            u32 gx = 0, gz = 0;
            pathfinding_grid_->world_to_grid(p.x, p.z, gx, gz);
            if (!pathfinding_grid_->is_passable_for(gx, gz, u.layer(), u.naval_draft(),
                                                    u.is_amphibious() || u.is_hover()))
                continue;
        }
        // With Moho pathing, as its drive does (Moho's CUnitMotion): no push
        // onto ground the unit won't fit, from ground it does.
        if (moho_pathing_ && unit_wont_fit_at(u, p.x, p.z) &&
            !unit_wont_fit_at(u, u.pending_position().x, u.pending_position().z)) {
            continue;
        }
        // On the surface as it drives; a submarine keeps its depth.
        if (terrain_ && !bodies[i].sub) {
            const Unit::GroundStance stance =
                u.ground_stance(terrain_.get(), p.x, p.z, u.pending_orientation());
            p.y = stance.y;
            u.set_orientation(stance.orientation);
        }
        u.set_position(p);
        u.set_jostled(true);
    }
}

InfluenceMap* SimState::influence_map(i32 army) {
    ArmyBrain* brain = get_army(army);
    if (!brain || !terrain_) return nullptr;
    if (!brain->influence_map())
        brain->set_influence_map(std::make_unique<InfluenceMap>(
            terrain_->map_width(), terrain_->map_height(), static_cast<u32>(armies_.size())));
    return brain->influence_map();
}

CellRect SimState::playable_cells(const InfluenceMap& map) const {
    if (has_playable_rect_)
        return map.cells_in(playable_x0_, playable_z0_, playable_x1_, playable_z1_);
    return {0, 0, map.width() - 1, map.height() - 1};
}

namespace {
/// Moho's IsMobile: a motion type other than RULEUMT_None.
bool moves(const Unit& u) {
    return u.is_mobile();
}

/// The influence map's layer for a unit's threat (Moho's LAYER_ mask).
ThreatLayer threat_layer_of(const Unit& u) {
    const UnitLayer layer = u.layer_enum();
    if (layer == UnitLayer::Land) return ThreatLayer::Land;
    if (layer == UnitLayer::Water || layer == UnitLayer::Seabed || layer == UnitLayer::Sub) {
        return ThreatLayer::Naval;
    }
    return ThreatLayer::None;
}

/// A unit that lives: not gone, dying or left as a wreck.
bool alive(const Entity* e) {
    return e && !e->destroyed() && e->is_unit() && !static_cast<const Unit*>(e)->is_dying() &&
           !e->is_wreckage();
}

/// What an influence entry keeps of `u` (its blueprint's threat levels).
ThreatSource threat_source_of(const Unit& u) {
    ThreatSource s;
    s.air = u.air_threat();
    s.surface = u.surface_threat();
    s.sub = u.sub_threat();
    s.economy = u.economy_threat();
    s.mobile = moves(u);
    s.flies = u.motion_type_enum() == MotionType::Air;
    static const CategoryName kMassExtraction{"MASSEXTRACTION"};
    static const CategoryName kExperimental{"EXPERIMENTAL"};
    static const CategoryName kCommand{"COMMAND"};
    s.mass_extractor = u.has_category(kMassExtraction);
    s.experimental = u.has_category(kExperimental);
    s.commander = u.has_category(kCommand);
    return s;
}
} // namespace

template <typename Settled, typename Rest>
void SimState::for_each_unsettled_unit(const Settled& settled, const Rest& rest) {
    constexpr size_t kGrain = 256;
    const size_t places = entity_registry_.unit_places();
    if (force_serial_recon_ || worker_pool().workers() == 0 || places < 2 * kGrain) {
        entity_registry_.for_each_unit([&](Entity& e) {
            auto& unit = static_cast<Unit&>(e);
            if (!settled(unit)) rest(unit);
        });
        return;
    }
    static thread_local std::vector<std::vector<Unit*>> left;
    const size_t chunks = (places + kGrain - 1) / kGrain;
    if (left.size() < chunks) left.resize(chunks);
    auto* const left_data = left.data();
    worker_pool().parallel_for(places, kGrain, [&](size_t lo, size_t hi) {
        std::vector<Unit*>& mine = left_data[lo / kGrain];
        mine.clear();
        for (size_t i = lo; i < hi; ++i) {
            auto* const unit = static_cast<Unit*>(entity_registry_.unit_in_place(i));
            if (unit && !settled(*unit)) mine.push_back(unit);
        }
    });
    for (size_t c = 0; c < chunks; ++c) {
        for (Unit* const unit : left[c]) rest(*unit);
    }
}

void SimState::feed_influence_map() {
    if (!intel_grids_) return;
    const u32 a = recon_army();
    if (a >= intel_grids_->armies()) {
        return;
    }
    InfluenceMap* map = influence_map(static_cast<i32>(a));
    if (!map) return;
    const i32 owner = static_cast<i32>(a);

    // Every unit of another army its intel detects -- an ally's always -- and
    // every structure it has once had in sight (a remembered blip).
    static const CategoryName kVisibleToRecon{"VISIBLETORECON"};
    const u32 bit = u32{1} << a;
    const auto fed = [&](const Unit& u) {
        if (!alive(&u) || u.army() == owner || !u.has_category(kVisibleToRecon)) return false;
        const bool detected = is_ally(owner, u.army()) || (u.recon_any_mask() & bit) != 0;
        return detected || (!moves(u) && (u.los_ever_mask() & bit) != 0);
    };
    for_each_unsettled_unit(
        [&](Unit& u) { return !fed(u) || map->refresh(u.entity_id(), u.position()); },
        [&](Unit& u) { map->report(u.entity_id(), u.army(), u.position(), threat_source_of(u)); });
    // And each jammer's fake it holds, sensed or not, as Moho's recon feeds
    // every blip (UpdateBlip): its jammer's threat at the fake's place.
    // Known fakes are fed too; the update zeroes them (M215f).
    for (const HeldFake& f : held_fakes(owner))
        map->report(fake_blip_id(f.jammer, f.index), f.unit->army(), f.position,
                    threat_source_of(*f.unit));

    // A dead structure's entry goes once the army sees where it stood, or
    // it was an ally's; a mobile unit's fades out instead.
    std::vector<EntityId> gone;
    map->for_each_structure_entry([&](const InfluenceMap::EntryView& v) {
        if (is_fake_blip(v.id) || alive(entity_registry_.find(v.id))) {
            return;
        }
        if (is_ally(owner, v.source_army) || (recon_at(v.position, a) & kReconLOS) != 0)
            gone.push_back(v.id);
    });
    for (const EntityId id : gone) {
        map->remove(id);
    }
}

void SimState::update_influence_maps() {
    for (size_t i = 0; i < armies_.size(); ++i) {
        if (tick_count_ % 30 != i) continue;
        const i32 owner = static_cast<i32>(i);
        InfluenceMap* map = influence_map(owner);
        if (!map) continue;
        // The fakes the army holds now: their jammer's layer, never detailed
        // (one in sight or omni is a known fake), and whether it knows them
        // fake. One it holds no longer only fades, as a gone blip's entry.
        std::map<EntityId, InfluenceMap::UnitState> fakes;
        for (const HeldFake& f : held_fakes(owner))
            fakes[fake_blip_id(f.jammer, f.index)] = {threat_layer_of(*f.unit), false,
                                                      f.known_fake};
        map->update([&](i32 army) { return army == owner || is_ally(owner, army); },
                    [&](EntityId id) -> std::optional<InfluenceMap::UnitState> {
                        if (is_fake_blip(id)) {
                            const auto fake = fakes.find(id);
                            if (fake == fakes.end()) return std::nullopt;
                            return fake->second;
                        }
                        const Entity* e = entity_registry_.find(id);
                        if (!alive(e)) return std::nullopt;
                        const auto& u = static_cast<const Unit&>(*e);
                        InfluenceMap::UnitState s;
                        s.layer = threat_layer_of(u);
                        const u32 bit = i < 32 ? (u32{1} << static_cast<u32>(i)) : 0u;
                        s.detailed = (u.los_ever_mask() & bit) != 0 ||
                                     (i < MAX_VIS_ARMIES && (u.recon_omni_mask() & bit) != 0);
                        return s;
                    });
    }
}

u32 SimState::intel_sharers(u32 viewer) const {
    u32 mask = viewer < 32 ? 1u << viewer : 0;
    const u32 n = intel_grids_ ? intel_grids_->armies() : 0;
    for (u32 x = 0; x < n; ++x)
        if (x != viewer && is_ally(static_cast<i32>(x), static_cast<i32>(viewer))) mask |= 1u << x;
    return mask;
}

f32 SimState::water_surface() const {
    return terrain_ && terrain_->has_water() ? terrain_->water_elevation() : -10000.0f;
}

void SimState::paint_intel(i32 army, IntelSource source, const Vector3& pos, u32 radius, i8 delta) {
    if (!intel_grids_ || army < 0 || radius == 0) return;
    ++intel_world_epoch_;
    const map::IntelLayer layer = intel_source_layer(source);
    const u32 n = intel_grids_->armies();
    const auto paint = [&](u32 a) {
        map::IntelGrid& grid = intel_grids_->grid(a, layer);
        if (delta > 0) grid.add_circle(pos.x, pos.z, radius);
        else grid.sub_circle(pos.x, pos.z, radius);
    };
    if (intel_source_is_field(source)) {
        for (u32 a = 0; a < n; ++a)
            if (a != static_cast<u32>(army)) paint(a);
    } else if (static_cast<u32>(army) < n) {
        paint(static_cast<u32>(army));
    }
}

void SimState::paint_intel_move(i32 army, IntelSource source, const Vector3& from,
                                const Vector3& to, u32 radius) {
    if (!intel_grids_ || army < 0 || radius == 0) return;
    ++intel_world_epoch_;
    const map::IntelLayer layer = intel_source_layer(source);
    const u32 n = intel_grids_->armies();
    const auto move_one = [&](u32 a) {
        intel_grids_->grid(a, layer).move_circle_world(from.x, from.z, to.x, to.z, radius);
    };
    if (intel_source_is_field(source)) {
        for (u32 a = 0; a < n; ++a)
            if (a != static_cast<u32>(army)) move_one(a);
    } else if (static_cast<u32>(army) < n) {
        move_one(static_cast<u32>(army));
    }
}

void SimState::update_intel(Entity& e) {
    PaintedIntel* rec = nullptr;
    u16 present = 0;
    if (e.is_unit()) {
        auto& unit = static_cast<Unit&>(e);
        if (unit.has_painted_intel()) {
            rec = &unit.painted_intel();
            present = unit.intel_present_mask();
        }
    } else if (const EntityIntel* ei = find_entity_intel(e.entity_id())) {
        if (const auto it = painted_intel_.find(e.entity_id()); it != painted_intel_.end()) {
            rec = &it->second;
            for (const auto& [name, source] : ei->sources) {
                if (const int s = intel_source_index(name); s >= 0) {
                    present = static_cast<u16>(present | (1u << s));
                }
            }
        }
    }
    if (!rec) {
        return;
    }
    const Vector3& pos = e.position();
    for (size_t s = 0; s < kIntelSources; ++s) {
        if ((present >> s & 1u) == 0) {
            continue;
        }
        IntelHandle& h = rec->handles[s];
        if (h.enabled && (pos.x != h.pos.x || pos.y != h.pos.y || pos.z != h.pos.z)) {
            paint_intel_move(rec->army, static_cast<IntelSource>(s), h.pos, pos, h.radius);
        }
        h.pos = pos;
        h.last_tick = tick_count_;
    }
}

namespace {
/// A radius as Moho's handles keep it: whole units, never below 0.
u32 intel_radius(f32 r) {
    return r > 0.0f ? static_cast<u32>(r) : 0;
}

/// CIntelPosHandle::UpdatePos's test. Moho's handles hold their entity's position raised by 1
/// (Entity::AdvanceCoords), which rounds the heights before they are compared.
bool intel_repaint_due(const IntelHandle& h, const Vector3& pos, u32 tick, i64 interval) {
    const f32 dx = pos.x - h.pos.x;
    const f32 dy = (pos.y + 1.0f) - (h.pos.y + 1.0f);
    const f32 dz = pos.z - h.pos.z;
    const f32 range = static_cast<f32>(h.radius) * 0.333f;
    return dx * dx + dz * dz + dy * dy >= range * range ||
           static_cast<i64>(tick) - static_cast<i64>(h.last_tick) > interval;
}

/// UpdatePos's timer over the ticks before `tick` that a handle's unit stood through: it runs out
/// every interval + 1 of them, and at a radius of 0 on each.
void run_standing_timer(IntelHandle& h, u32 tick, i64 interval) {
    const i64 stood = static_cast<i64>(tick) - 1 - static_cast<i64>(h.last_tick);
    const i64 period = h.radius == 0 ? 1 : interval + 1;
    if (stood > 0) {
        h.last_tick += static_cast<u32>(stood / period * period);
    }
}

u8 enabled_handles(const PaintedIntel& rec) {
    u8 mask = 0;
    for (size_t s = 0; s < kIntelSources; ++s) {
        if (rec.handles[s].enabled) {
            mask |= static_cast<u8>(1u << s);
        }
    }
    return mask;
}

bool painted_at(const PaintedIntel& rec, u8 handles, const Vector3& pos) {
    while (handles != 0) {
        const Vector3& at = rec.handles[static_cast<size_t>(std::countr_zero(handles))].pos;
        if (at.x != pos.x || at.y != pos.y || at.z != pos.z) {
            return false;
        }
        handles = static_cast<u8>(handles & (handles - 1));
    }
    return true;
}
} // namespace

void SimState::sync_intel() {
    if (!terrain_) return;
    const auto armies =
        static_cast<u32>(std::min(army_count(), static_cast<size_t>(MAX_VIS_ARMIES)));
    if (!intel_grids_ || intel_grids_->armies() != armies ||
        intel_grids_->fog_of_war() != (fog_mode_ != FogMode::None))
        build_intel_grids();
    const u32 pass = ++intel_pass_;
    // The last tick's: its coordinate pass placed what this one paints.
    const u32 tick = tick_count_ - 1;
    // FAF's patched exe makes it 5 (FA-Binary-Patches hooks/IntelUpdate.cpp).
    const i64 interval = faf_exe_ ? 5 : 30;

    // Visible areas (scrying): seen for their ticks, rubbed out the pass
    // after.
    std::erase_if(temp_visions_, [&](const TempVision& tv) {
        if (tv.remaining_ticks > 0) return false;
        if (tv.painted)
            paint_intel(static_cast<i32>(tv.army), IntelSource::Vision, {tv.x, 0, tv.z},
                        intel_radius(tv.radius), -1);
        return true;
    });
    for (TempVision& tv : temp_visions_) {
        if (!tv.painted)
            paint_intel(static_cast<i32>(tv.army), IntelSource::Vision, {tv.x, 0, tv.z},
                        intel_radius(tv.radius), 1);
        tv.painted = true;
        --tv.remaining_ticks;
    }

    // An entity's handles, as Moho's CIntel keeps them up to date: `wanted`
    // is each source's switch and radius, `reached` whether Moho's coordinate
    // pass comes to the entity even while it stands.
    using Wanted = std::array<std::pair<bool, u32>, kIntelSources>;
    const auto as_wanted = [](const PaintedIntel& rec, const Wanted& wanted) {
        for (size_t s = 0; s < kIntelSources; ++s) {
            if (rec.handles[s].enabled != wanted[s].first ||
                rec.handles[s].radius != wanted[s].second) {
                return false;
            }
        }
        return true;
    };
    const auto track_record = [&](PaintedIntel& rec, bool fresh, i32 army, const Vector3& pos,
                                  const Wanted& wanted, bool reached) {
        if (!fresh && rec.army != army) { // its intel given to another army
            for (size_t s = 0; s < kIntelSources; ++s)
                if (const IntelHandle& h = rec.handles[s]; h.enabled)
                    paint_intel(rec.army, static_cast<IntelSource>(s), h.pos, h.radius, -1);
            rec = PaintedIntel{};
            fresh = true;
        }
        if (fresh) {
            rec.army = army;
            rec.last_pos = pos;
            for (IntelHandle& h : rec.handles) h.pos = pos;
        }
        rec.pass = pass;
        const bool moved = !fresh && (pos.x != rec.last_pos.x || pos.y != rec.last_pos.y ||
                                      pos.z != rec.last_pos.z);
        for (size_t s = 0; s < kIntelSources; ++s) {
            const auto source = static_cast<IntelSource>(s);
            IntelHandle& h = rec.handles[s];
            const auto [on, radius] = wanted[s];
            if (!h.enabled) {
                // Off, it follows its entity unpainted (UpdatePos); on, it
                // is painted where it is (EnableIntel's AddViz).
                h.pos = pos;
                h.radius = radius;
                if (on) {
                    h.enabled = true;
                    // Run out while off, its timer starts again with the coming tick.
                    if (static_cast<i64>(tick_count_) - static_cast<i64>(h.last_tick) > interval) {
                        h.last_tick = tick - static_cast<u32>(interval);
                    }
                    paint_intel(army, source, h.pos, h.radius, 1);
                }
                continue;
            }
            if (!on) { // DisableIntel's SubViz
                if ((moved || reached) && intel_repaint_due(h, pos, tick, interval)) {
                    h.last_tick = tick;
                }
                paint_intel(army, source, h.pos, h.radius, -1);
                h.enabled = false;
                h.pos = pos;
                h.radius = radius;
                continue;
            }
            if (radius != h.radius) { // ChangeRadius
                paint_intel(army, source, h.pos, h.radius, -1);
                h.radius = radius;
                paint_intel(army, source, h.pos, h.radius, 1);
            }
            if ((moved || reached) && intel_repaint_due(h, pos, tick, interval)) {
                h.last_tick = tick;
                if (pos.x != h.pos.x || pos.y != h.pos.y || pos.z != h.pos.z) {
                    paint_intel_move(army, source, h.pos, pos, h.radius);
                    h.pos = pos;
                }
            }
        }
        rec.moved = moved;
        rec.last_pos = pos;
    };

    // W7-S6b: Batch moving-unit IntelGrid::move_circle_world updates partitioned strictly by
    // destination (target_army, target_layer) so cross-army Stealth/Cloak fields and per-army
    // Vision/Radar/Sonar/Omni grids execute in parallel with zero write-write races.
    struct PendingIntelMove {
        f32 from_x = 0.0f;
        f32 from_z = 0.0f;
        f32 to_x = 0.0f;
        f32 to_z = 0.0f;
        u32 radius = 0;
    };
    const size_t total_buckets = static_cast<size_t>(armies) * map::kIntelLayers;
    thread_local std::vector<std::vector<PendingIntelMove>> move_buckets;
    if (move_buckets.size() < total_buckets) move_buckets.resize(total_buckets);
    for (size_t b = 0; b < total_buckets; ++b) move_buckets[b].clear();
    size_t pending_move_count = 0;
    const auto queue_intel_move = [&](i32 src_army, IntelSource source, const Vector3& from,
                                      const Vector3& to, u32 radius) {
        if (!intel_grids_ || src_army < 0 || radius == 0) return;
        ++intel_world_epoch_;
        const size_t layer_idx = static_cast<size_t>(intel_source_layer(source));
        if (intel_source_is_field(source)) {
            for (u32 dst = 0; dst < armies; ++dst) {
                if (dst == static_cast<u32>(src_army)) continue;
                move_buckets[static_cast<size_t>(dst) * map::kIntelLayers + layer_idx].push_back(
                    {from.x, from.z, to.x, to.z, radius});
                ++pending_move_count;
            }
        } else if (static_cast<u32>(src_army) < armies) {
            move_buckets[static_cast<size_t>(src_army) * map::kIntelLayers + layer_idx].push_back(
                {from.x, from.z, to.x, to.z, radius});
            ++pending_move_count;
        }
    };

    // Each live unit keeps its PaintedIntel inline (zero map lookups); stationary units whose
    // painting intel did not change take an O(1) skip, their timers caught up once they are next
    // looked at, and moving units with unchanged switches iterate only their active source bitmask
    // (typically 1 bit: Vision).
    const auto sync_enabled_mask = [](Unit& u) {
        u.set_painted_enabled_mask(enabled_handles(u.painted_intel()));
    };
    const auto stood_still = [pass](Unit& unit) {
        if (!unit.has_painted_intel() || unit.intel_dirty()) return false;
        PaintedIntel& rec = unit.painted_intel();
        if (rec.army != unit.army() ||
            !painted_at(rec, unit.painted_enabled_mask(), unit.position())) {
            return false;
        }
        rec.pass = pass;
        return true;
    };
    for_each_unsettled_unit(stood_still, [&](Unit& unit) {
        const Vector3& pos = unit.position();
        const i32 army = unit.army();
        if (unit.has_painted_intel() && !unit.intel_dirty()) {
            PaintedIntel& rec = unit.painted_intel();
            if (rec.army == army) {
                const bool moved =
                    pos.x != rec.last_pos.x || pos.y != rec.last_pos.y || pos.z != rec.last_pos.z;
                rec.pass = pass;
                u8 active_bits = unit.painted_enabled_mask();
                while (active_bits != 0) {
                    const auto s = static_cast<size_t>(std::countr_zero(active_bits));
                    active_bits = static_cast<u8>(active_bits & (active_bits - 1));
                    IntelHandle& h = rec.handles[s];
                    run_standing_timer(h, tick, interval);
                    if (intel_repaint_due(h, pos, tick, interval)) {
                        h.last_tick = tick;
                        if (pos.x != h.pos.x || pos.y != h.pos.y || pos.z != h.pos.z) {
                            queue_intel_move(army, static_cast<IntelSource>(s), h.pos, pos,
                                             h.radius);
                            h.pos = pos;
                        }
                    }
                }
                rec.moved = moved;
                rec.last_pos = pos;
                return;
            }
        }
        bool fresh = !unit.has_painted_intel();
        if (fresh) {
            if (!painted_intel_.empty()) {
                if (const auto it = painted_intel_.find(unit.entity_id());
                    it != painted_intel_.end()) {
                    unit.painted_intel() = it->second;
                    painted_intel_.erase(it);
                    fresh = false;
                }
            }
            if (fresh) {
                unit.painted_intel() = PaintedIntel{};
            }
            unit.set_has_painted_intel(true);
        }
        Wanted wanted{};
        const u16 present = unit.intel_present_mask();
        const u16 enabled = unit.intel_enabled_mask();
        const auto& radii = unit.intel_radii();
        u16 bits = static_cast<u16>(present & ((u16{1} << kIntelSources) - 1u));
        while (bits != 0) {
            const auto s = static_cast<size_t>(std::countr_zero(bits));
            const u16 bit = static_cast<u16>(1u << s);
            wanted[s] = {(enabled & bit) != 0, intel_radius(radii[s])};
            bits = static_cast<u16>(bits & (bits - 1));
        }
        PaintedIntel& rec = unit.painted_intel();
        // Marked dirty with nothing changed (after a load), it is skipped as any that stood still.
        if (!fresh && rec.army == army && painted_at(rec, enabled_handles(rec), pos) &&
            as_wanted(rec, wanted)) {
            rec.pass = pass;
        } else {
            for (IntelHandle& h : rec.handles) {
                if (h.enabled) {
                    run_standing_timer(h, tick, interval);
                }
            }
            track_record(rec, fresh, army, pos, wanted, true);
        }
        sync_enabled_mask(unit);
        unit.clear_intel_dirty();
    });

    if (pending_move_count > 0) {
        thread_local std::vector<size_t> active_buckets;
        active_buckets.clear();
        for (size_t b = 0; b < total_buckets; ++b) {
            if (!move_buckets[b].empty()) active_buckets.push_back(b);
        }
        const size_t* const active_data = active_buckets.data();
        const auto* const buckets_data = move_buckets.data();
        map::IntelGrids* const grids = intel_grids_.get();
        const auto apply_bucket = [buckets_data, grids](size_t b) {
            const u32 dst_army = static_cast<u32>(b / map::kIntelLayers);
            const auto dst_layer = static_cast<map::IntelLayer>(b % map::kIntelLayers);
            map::IntelGrid& grid = grids->grid(dst_army, dst_layer);
            for (const PendingIntelMove& mv : buckets_data[b]) {
                grid.move_circle_world(mv.from_x, mv.from_z, mv.to_x, mv.to_z, mv.radius);
            }
        };
        if (!force_serial_recon_ && worker_pool().workers() > 0 && pending_move_count >= 32 &&
            active_buckets.size() > 1) {
            PROFILE_ZONE("Sim::sync_intel_par");
            worker_pool().parallel_for(active_buckets.size(), 1,
                                       [active_data, &apply_bucket](size_t lo, size_t hi) {
                                           for (size_t k = lo; k < hi; ++k) {
                                               apply_bucket(active_data[k]);
                                           }
                                       });
        } else {
            for (size_t b : active_buckets) {
                apply_bucket(b);
            }
        }
    }
    // Script entities' intel (VizMarkers), forgotten once the entity is gone.
    size_t visited_painted = 0;
    if (!entity_intel_.empty()) {
        const auto wanted_of = [](const auto& intel) {
            Wanted wanted{};
            for (const auto& [name, state] : intel)
                if (const int s = intel_source_index(name); s >= 0)
                    wanted[static_cast<size_t>(s)] = {state.enabled, intel_radius(state.radius)};
            return wanted;
        };
        for (auto it = entity_intel_.begin(); it != entity_intel_.end();) {
            Entity* e = entity_registry_.find(it->first);
            if (!e) {
                it = entity_intel_.erase(it);
                continue;
            }
            EntityIntel& ei = it->second;
            if (!e->is_unit()) {
                // Standing on its own it leaves Moho's coordinate list (Entity::Sync), where a
                // unit always stays and an attached entity returns every tick (Entity::TaskTick).
                const bool attached = static_cast<bool>(e->parent_entity_id());
                if (!ei.dirty && ei.painted_hint != nullptr) {
                    PaintedIntel& rec = *ei.painted_hint;
                    const Vector3& pos = e->position();
                    if (!attached && rec.army == ei.army && !rec.moved && pos.x == rec.last_pos.x &&
                        pos.y == rec.last_pos.y && pos.z == rec.last_pos.z) {
                        rec.pass = pass;
                        ++visited_painted;
                        ++it;
                        continue;
                    }
                    track_record(rec, false, ei.army, pos, ei.cached_wanted, attached);
                    ++visited_painted;
                    ++it;
                    continue;
                }
                if (ei.dirty) {
                    ei.cached_wanted = wanted_of(ei.sources);
                    ei.dirty = false;
                }
                bool fresh = false;
                PaintedIntel* rec_ptr = ei.painted_hint;
                if (!rec_ptr) {
                    auto [pit, inserted] = painted_intel_.try_emplace(it->first);
                    rec_ptr = &pit->second;
                    ei.painted_hint = rec_ptr;
                    fresh = inserted;
                }
                const bool switched =
                    rec_ptr->army != ei.army || !as_wanted(*rec_ptr, ei.cached_wanted);
                track_record(*rec_ptr, fresh, ei.army, e->position(), ei.cached_wanted, attached);
                // The switch put it back on the list for the coming tick's pass.
                for (IntelHandle& h : rec_ptr->handles) {
                    if (switched && !attached && h.enabled &&
                        static_cast<i64>(tick_count_) - static_cast<i64>(h.last_tick) > interval) {
                        h.last_tick = tick_count_;
                    }
                }
                ++visited_painted;
            } else {
                if (ei.dirty) {
                    ei.cached_wanted = wanted_of(ei.sources);
                    ei.dirty = false;
                }
                auto& u = static_cast<Unit&>(*e);
                const bool fresh = !u.has_painted_intel();
                if (fresh) {
                    u.painted_intel() = PaintedIntel{};
                    u.set_has_painted_intel(true);
                }
                track_record(u.painted_intel(), fresh, ei.army, e->position(), ei.cached_wanted,
                             true);
                sync_enabled_mask(u);
            }
            ++it;
        }
    }
    // What is gone (departed units moved here on unregister + gone VizMarkers) takes its intel
    // with it. Skip the full map walk in O(1) when every entry was visited above.
    if (visited_painted != painted_intel_.size()) {
        for (auto it = painted_intel_.begin(); it != painted_intel_.end();) {
            if (it->second.pass == pass) {
                ++it;
                continue;
            }
            for (size_t s = 0; s < kIntelSources; ++s)
                if (const IntelHandle& h = it->second.handles[s]; h.enabled)
                    paint_intel(it->second.army, static_cast<IntelSource>(s), h.pos, h.radius, -1);
            it = painted_intel_.erase(it);
        }
    }
}

u8 SimState::recon_senses(const Vector3& pos, u32 sharers, bool below, bool sonar) const {
    const bool fog = intel_grids_->fog_of_war();
    u8 f = fog ? 0 : kReconLOS; // no fog: line of sight everywhere
    const map::IntelLayer sight = below ? map::IntelLayer::Water : map::IntelLayer::Vision;
    for (u32 a = 0; a < intel_grids_->armies(); ++a) {
        if ((sharers >> a & 1u) == 0) continue;
        if (fog && intel_grids_->grid(a, sight).visible(pos.x, pos.z)) f |= kReconLOS;
        if (sonar && intel_grids_->grid(a, map::IntelLayer::Sonar).visible(pos.x, pos.z))
            f |= kReconSonar;
        if (!below && intel_grids_->grid(a, map::IntelLayer::Radar).visible(pos.x, pos.z))
            f |= kReconRadar;
        if (intel_grids_->grid(a, map::IntelLayer::Omni).visible(pos.x, pos.z)) f |= kReconOmni;
    }
    return f;
}

u8 SimState::recon_counters(const Vector3& pos, u32 viewer, u8 senses, const Unit* unit) const {
    u8 f = senses;
    if (f == 0 || (f & kReconOmni) != 0) return f; // omni beats every counter
    const auto here = [&](map::IntelLayer layer) {
        return intel_grids_->grid(viewer, layer).visible(pos.x, pos.z);
    };
    if (here(map::IntelLayer::RadarCounter)) f &= static_cast<u8>(~kReconRadar);
    if (here(map::IntelLayer::SonarCounter)) f &= static_cast<u8>(~kReconSonar);
    if ((unit && unit->is_cloaked()) || here(map::IntelLayer::VisionCounter))
        f &= static_cast<u8>(~kReconLOS);
    // A unit's own stealth only out of sight
    if (unit && (f & kReconLOS) == 0) {
        if (unit->has_radar_stealth()) f &= static_cast<u8>(~kReconRadar);
        if (unit->has_sonar_stealth()) f &= static_cast<u8>(~kReconSonar);
    }
    return f;
}

u8 SimState::recon_detect(const Entity& e, const Vector3& pos, u32 viewer, u32 sharers) const {
    if (!intel_grids_ || viewer >= intel_grids_->armies()) return 0;
    const Vector3 kept = clamp_to_playable(pos, static_cast<i32>(viewer));
    if (kept.x != pos.x || kept.z != pos.z) return 0; // off the playable area
    if (e.army() == static_cast<i32>(viewer) || is_ally(static_cast<i32>(viewer), e.army()))
        return kReconAll;
    if (!e.is_unit()) {
        const bool below = water_surface() > pos.y;
        return recon_counters(pos, viewer, recon_senses(pos, sharers, below, below), nullptr);
    }
    const auto& unit = static_cast<const Unit&>(e);
    const UnitLayer layer = unit.layer_enum();
    const bool below = layer == UnitLayer::Seabed || layer == UnitLayer::Sub;
    const bool sonar = below || layer == UnitLayer::Water;
    return recon_counters(pos, viewer, recon_senses(pos, sharers, below, sonar), &unit);
}

bool SimState::weapons_know(const Unit& u, u32 army) const {
    if (!intel_grids_ || !intel_grids_->fog_of_war() || army >= MAX_VIS_ARMIES) return true;
    // Weapons use the army's published blips, refreshed by its ReconTick.
    const u32 bit = u32{1} << army;
    if ((u.recon_any_mask() & bit) != 0) return true;
    // A building once seen stays known (its blip outlives the sighting).
    return !u.is_mobile() && (u.los_ever_mask() & bit) != 0;
}

bool SimState::los_ever(const Unit& u, u32 army) const {
    if (!intel_grids_ || !intel_grids_->fog_of_war() || army >= MAX_VIS_ARMIES) {
        return true;
    }
    return ((u.los_ever_mask() >> army) & 1u) != 0;
}

bool SimState::has_omni_intel(const Unit& u, u32 army) const {
    return army < MAX_VIS_ARMIES && ((u.recon_omni_mask() >> army) & 1u) != 0;
}

u8 SimState::recon_of(const Entity& e, const Vector3& pos, u32 viewer) const {
    return recon_detect(e, pos, viewer, intel_sharers(viewer));
}

u8 SimState::recon_at(const Vector3& pos, u32 viewer) const {
    if (!intel_grids_ || viewer >= intel_grids_->armies()) return 0;
    const bool below = water_surface() > pos.y;
    return recon_counters(pos, viewer, recon_senses(pos, intel_sharers(viewer), below, below),
                          nullptr);
}

u8 SimState::recon_in(f32 x0, f32 z0, f32 x1, f32 z1, f32 y, u32 viewer) const {
    if (!intel_grids_ || viewer >= intel_grids_->armies()) return 0;
    const bool below = water_surface() > y;
    const bool fog = intel_grids_->fog_of_war();
    const u32 sharers = intel_sharers(viewer);
    const auto any = [&](u32 a, map::IntelLayer layer) {
        return intel_grids_->grid(a, layer).any_in(x0, z0, x1, z1);
    };
    u8 f = fog ? 0 : kReconLOS;
    for (u32 a = 0; a < intel_grids_->armies(); ++a) {
        if ((sharers >> a & 1u) == 0) continue;
        if (fog && any(a, below ? map::IntelLayer::Water : map::IntelLayer::Vision)) f |= kReconLOS;
        if (any(a, below ? map::IntelLayer::Sonar : map::IntelLayer::Radar))
            f |= below ? kReconSonar : kReconRadar;
        if (any(a, map::IntelLayer::Omni)) f |= kReconOmni;
    }
    if (f == 0 || (f & kReconOmni) != 0) return f;
    if (any(viewer, map::IntelLayer::RadarCounter)) f &= static_cast<u8>(~kReconRadar);
    if (any(viewer, map::IntelLayer::SonarCounter)) f &= static_cast<u8>(~kReconSonar);
    if (any(viewer, map::IntelLayer::VisionCounter)) f &= static_cast<u8>(~kReconLOS);
    return f;
}

bool SimState::los_in(f32 x0, f32 z0, f32 x1, f32 z1, f32 y, u32 viewer) const {
    if (!intel_grids_ || viewer >= intel_grids_->armies()) return false;
    const bool below = water_surface() > y;
    const bool fog = intel_grids_->fog_of_war();
    const u32 sharers = intel_sharers(viewer);
    bool has_los = !fog;
    if (fog) {
        const auto layer = below ? map::IntelLayer::Water : map::IntelLayer::Vision;
        for (u32 a = 0; a < intel_grids_->armies(); ++a) {
            if ((sharers >> a & 1u) == 0) continue;
            if (intel_grids_->grid(a, layer).any_in(x0, z0, x1, z1)) {
                has_los = true;
                break;
            }
        }
    }
    if (!has_los) return false;
    const auto& vc = intel_grids_->grid(viewer, map::IntelLayer::VisionCounter);
    if (!vc.has_sources() || !vc.any_in(x0, z0, x1, z1)) return true;
    for (u32 a = 0; a < intel_grids_->armies(); ++a) {
        if ((sharers >> a & 1u) == 0) continue;
        if (intel_grids_->grid(a, map::IntelLayer::Omni).any_in(x0, z0, x1, z1)) return true;
    }
    return false;
}

void SimState::update_visibility() {
    PROFILE_ZONE("Sim::visibility");
    {
        PROFILE_ZONE("Sim::visibility_sync");
        sync_intel();
    }
    if (!intel_grids_) {
        return;
    }
    {
        PROFILE_ZONE("Sim::visibility_blips");
        refresh_blips();
    }
    const u32 army = recon_army();
    if (army < intel_grids_->armies()) {
        recon_tick(army);
    }
}

bool SimState::holds_blip(const Entity& e, u32 army) const {
    if (e.is_unit()) {
        if (army >= MAX_VIS_ARMIES) return false;
        const auto& u = static_cast<const Unit&>(e);
        const u32 bit = u32{1} << army;
        return (u.recon_any_mask() & bit) != 0 ||
               (!u.is_mobile() && (u.los_ever_mask() & bit) != 0);
    }
    return recon_flags(e.entity_id(), army).any();
}

// ReconBlip::Refresh (FR sim/ReconBlip.cpp:1025).
void SimState::refresh_blips() {
    for (auto& [id, blip] : blips_) {
        const Entity* source = entity_registry_.find(blip.source);
        if (!source || source->destroyed()) {
            continue;
        }
        const Vector3& off = blip.jam_offset;
        const Vector3& pending = source->pending_position();
        const Vector3& now = source->position();
        blip.pending_position = {pending.x + off.x, pending.y + off.y, pending.z + off.z};
        blip.pending_orientation = source->pending_orientation();
        blip.position = {now.x + off.x, now.y + off.y, now.z + off.z};
        blip.orientation = source->orientation();
        if (source->is_unit()) {
            blip.layer = static_cast<u8>(static_cast<const Unit*>(source)->layer_enum());
        }
    }
}

void SimState::advance_blips() {
    for (auto& [id, blip] : blips_) {
        blip.last_position = blip.position;
        blip.position = blip.pending_position;
        blip.orientation = blip.pending_orientation;
    }
}

void SimState::forget_gone(u32 army) {
    const auto gone = [&](EntityId id) {
        const Entity* e = entity_registry_.find(id);
        return !e || e->destroyed();
    };
    const u32 army_bit = army < MAX_VIS_ARMIES ? (u32{1} << army) : 0u;
    if ((gone_full_scan_mask_ & army_bit) != 0) {
        gone_full_scan_mask_ &= ~army_bit;
        entity_registry_.clear_gone_recon_entities(army);
        for (auto it = prev_entity_vis_.begin(); it != prev_entity_vis_.end();) {
            if (!gone(it->first)) {
                ++it;
                continue;
            }
            if (Entity* e = entity_registry_.find(it->first); e && e->is_unit()) {
                static_cast<Unit*>(e)->set_recon_vis_bits(army, 0);
            }
            it->second[army] = {};
            const bool held = std::any_of(it->second.begin(), it->second.end(),
                                          [](const EntityVisSnapshot& f) { return f.any(); });
            it = held ? std::next(it) : prev_entity_vis_.erase(it);
        }
        for (auto it = los_ever_.begin(); it != los_ever_.end();) {
            if (gone(it->first) && army < 32) {
                if (Entity* e = entity_registry_.find(it->first); e && e->is_unit()) {
                    static_cast<Unit*>(e)->set_los_ever_army(army, false);
                }
                it->second &= ~(1u << army);
            }
            it = it->second == 0 ? los_ever_.erase(it) : std::next(it);
        }
        return;
    }

    for (const EntityId id : entity_registry_.take_gone_recon_entities(army)) {
        if (!gone(id)) {
            continue;
        }
        Entity* live_dead = entity_registry_.find(id);
        if (const auto it = prev_entity_vis_.find(id); it != prev_entity_vis_.end()) {
            if (live_dead && live_dead->is_unit()) {
                static_cast<Unit*>(live_dead)->set_recon_vis_bits(army, 0);
            }
            it->second[army] = {};
            const bool held = std::any_of(it->second.begin(), it->second.end(),
                                          [](const EntityVisSnapshot& f) { return f.any(); });
            if (!held) {
                prev_entity_vis_.erase(it);
            }
        }
        if (army < 32) {
            if (const auto it = los_ever_.find(id); it != los_ever_.end()) {
                if (live_dead && live_dead->is_unit()) {
                    static_cast<Unit*>(live_dead)->set_los_ever_army(army, false);
                }
                it->second &= ~(1u << army);
                if (it->second == 0) {
                    los_ever_.erase(it);
                }
            }
        }
    }
}

bool SimState::blip_place_seen(const ReconBlip& blip, u32 army) const {
    if (blip.army >= 0 && is_ally(blip.army, static_cast<i32>(army))) {
        return true;
    }
    if (!intel_grids_ || army >= intel_grids_->armies()) {
        return false;
    }
    const Vector3& pos = blip.pending_position;
    const Vector3 kept = clamp_to_playable(pos, static_cast<i32>(army));
    if (kept.x != pos.x || kept.z != pos.z) {
        return false;
    }
    if (blip.army == static_cast<i32>(army) || is_ally(static_cast<i32>(army), blip.army)) {
        return true;
    }
    const auto layer = static_cast<UnitLayer>(blip.layer);
    const bool below = layer == UnitLayer::Seabed || layer == UnitLayer::Sub;
    const bool sonar = below || layer == UnitLayer::Water;
    const u8 senses = recon_senses(pos, intel_sharers(army), below, sonar);
    return (recon_counters(pos, army, senses, nullptr) & kReconLOS) != 0;
}

void SimState::check_intel_events(const ReconBlip& blip, u32 army, u8 was, u8 now) {
    static constexpr std::pair<u8, const char*> kLanes[] = {{kReconLOS, "LOSNow"},
                                                            {kReconRadar, "Radar"},
                                                            {kReconSonar, "Sonar"},
                                                            {kReconOmni, "Omni"}};
    const u8 changed = was ^ now;
    for (const auto& [lane, name] : kLanes) {
        if ((changed & lane) != 0) {
            fire_on_intel_change(blip, army, name, (now & lane) != 0);
        }
    }
}

void SimState::clear_blip(ReconBlip& blip, u32 army) {
    const u8 was = blip.flags[army];
    blip.in_use &= ~(u32{1} << army);
    blip.flags[army] = 0;
    check_intel_events(blip, army, was, 0);
}

void SimState::destroy_if_unused(ReconBlip& blip) {
    if (blip.destroyed) {
        return;
    }
    Entity* found = entity_registry_.find(blip.source);
    Unit* source = found && found->is_unit() ? static_cast<Unit*>(found) : nullptr;
    if ((source && !source->dead() && !blip.fake) || blip.in_use != 0) {
        return;
    }
    if (source) {
        std::erase(source->recon_blips(), blip.id);
    }
    blip.destroyed = true;
    entity_registry_.queue_blip_deletion(blip.id);
}

void SimState::delete_blip(ReconBlip& blip, u32 army) {
    clear_blip(blip, army);
    destroy_if_unused(blip);
}

void SimState::delete_blips(const Unit& u, u32 army) {
    for (const EntityId id : held_blips(u, army)) {
        if (ReconBlip* blip = blip_at(id)) {
            delete_blip(*blip, army);
        }
    }
}

bool SimState::fake_off_map(const Unit& jammer, const Vector3& pos, u32 army) const {
    f32 x0 = 0, z0 = 0;
    f32 x1 = terrain_ ? static_cast<f32>(terrain_->map_width()) : 1e9f;
    f32 z1 = terrain_ ? static_cast<f32>(terrain_->map_height()) : 1e9f;
    const ArmyBrain* brain = army_at(army);
    if (has_playable_rect_ && !(brain && brain->use_whole_map())) {
        x0 = std::max(x0, playable_x0_);
        z0 = std::max(z0, playable_z0_);
        x1 = std::min(x1, playable_x1_);
        z1 = std::min(z1, playable_z1_);
    }
    const blueprints::Footprint& fp = jammer.footprint();
    const auto inset = static_cast<f32>(std::max(fp.size_x, fp.size_z));
    return !(pos.x >= x0 + inset && pos.x <= x1 - inset && pos.z >= z0 + inset &&
             pos.z <= z1 - inset);
}

// CAiReconDBImpl::UpdateBlip (FR ai/CAiReconDBImpl.cpp:1721).
void SimState::update_blip(ReconBlip& blip, const Unit* source, u32 army, u8 flags) {
    if (army >= ReconBlip::kArmies) {
        return;
    }
    const u8 was = blip.flags[army];
    u8 now = static_cast<u8>(flags & kReconAll);
    if (blip.fake) {
        now = source ? recon_detect(*source, blip.position, army, intel_sharers(army)) : u8{0};
    }
    now |= static_cast<u8>(was & (kReconLOSEver | kReconKnownFake));
    if ((now & kReconLOS) != 0 && source) {
        now |= kReconLOSEver;
        if (blip.fake) {
            now |= kReconKnownFake;
        }
    }
    if (blip.fake &&
        ((now & kReconOmni) != 0 || !source || is_ally(static_cast<i32>(army), source->army()) ||
         fake_off_map(*source, blip.position, army))) {
        now |= kReconKnownFake;
    }
    blip.flags[army] = now;
    check_intel_events(blip, army, was, now);
}

// CAiReconDBImpl::UpdateBlips (FR ai/CAiReconDBImpl.cpp:1848).
void SimState::update_blips(Unit& u, u32 army, u8 flags, std::vector<NewBlip>& pending) {
    const u32 required = active_jammer_blips(u);
    u32 refreshed = 0;
    for (const EntityId id : held_blips(u, army)) {
        ReconBlip* blip = blip_at(id);
        if (!blip) {
            continue;
        }
        if (blip->fake && refreshed >= required) {
            delete_blip(*blip, army);
            continue;
        }
        update_blip(*blip, &u, army, flags);
        if (blip->fake) {
            ++refreshed;
        }
    }
    for (; refreshed < required; ++refreshed) {
        pending.push_back({u.entity_id(), true, flags, false, true});
    }
}

// CAiReconDBImpl::FindOrCreateBlip (FR ai/CAiReconDBImpl.cpp:1209).
ReconBlip& SimState::find_or_create_blip(Unit& u, u32 army, bool fake) {
    for (const EntityId id : u.recon_blips()) {
        ReconBlip* blip = blip_at(id);
        if (blip && !blip->used_by(army) && blip->fake == fake) {
            blip->in_use |= u32{1} << army;
            return *blip;
        }
    }
    ReconBlip made;
    made.id = entity_registry_.reserve_blip_id(u.army());
    made.source = u.entity_id();
    made.army = u.army();
    made.seq = next_blip_seq_++;
    made.fake = fake;
    made.delete_when_stale = u.is_mobile();
    made.layer = static_cast<u8>(u.layer_enum());
    made.blueprint_id = u.blueprint_id();
    if (fake) {
        made.jam_offset = jam_offset(u);
    }
    const Vector3& off = made.jam_offset;
    const Vector3& pending = u.pending_position();
    made.pending_position = {pending.x + off.x, pending.y + off.y, pending.z + off.z};
    made.position = {u.position().x + off.x, u.position().y + off.y, u.position().z + off.z};
    made.last_position = made.position;
    made.pending_orientation = u.pending_orientation();
    made.orientation = u.orientation();
    made.in_use = u32{1} << army;
    u.recon_blips().push_back(made.id);
    const EntityId id = made.id;
    return blips_.emplace(id, std::move(made)).first->second;
}

void SimState::confirm_orphans(u32 army) {
    std::vector<EntityId>& orphans = orphans_[army];
    for (size_t i = 0; i < orphans.size();) {
        ReconBlip* blip = blip_at(orphans[i]);
        if (blip && !blip_place_seen(*blip, army)) {
            ++i;
            continue;
        }
        orphans.erase(orphans.begin() + static_cast<std::ptrdiff_t>(i));
        if (blip) {
            clear_blip(*blip, army);
            destroy_if_unused(*blip);
        }
    }
}

// ReconTick's pass over the blips whose unit is destroyed (FR ai/CAiReconDBImpl.cpp:800-840).
void SimState::drop_gone_sources(u32 army) {
    std::vector<ReconBlip*> gone;
    for (auto& [id, blip] : blips_) {
        if (blip.destroyed || !blip.used_by(army) || (blip.flags[army] & kReconMaybeDead) != 0) {
            continue;
        }
        const Entity* source = entity_registry_.find(blip.source);
        if (!source || source->destroyed()) {
            gone.push_back(&blip);
        }
    }
    std::sort(gone.begin(), gone.end(), [](const ReconBlip* a, const ReconBlip* b) {
        if (a->source.moho() != b->source.moho()) {
            return a->source.moho() < b->source.moho();
        }
        return a->fake != b->fake ? b->fake : a->seq < b->seq;
    });
    for (ReconBlip* blip : gone) {
        if (blip->delete_when_stale || blip_place_seen(*blip, army)) {
            clear_blip(*blip, army);
            destroy_if_unused(*blip);
        } else {
            blip->flags[army] |= kReconMaybeDead;
            orphans_[army].push_back(blip->id);
        }
    }
}

// CAiReconDBImpl::GenerateNewBlips (FR ai/CAiReconDBImpl.cpp:1178).
void SimState::generate_new_blips(u32 army, const std::vector<NewBlip>& pending) {
    const u32 bit = u32{1} << army;
    for (const NewBlip& p : pending) {
        Entity* e = entity_registry_.find(p.unit);
        if (!e || e->destroyed() || !e->is_unit()) {
            continue;
        }
        auto& u = static_cast<Unit&>(*e);
        if (p.fresh) {
            prev_entity_vis_[p.unit][army] = {
                (p.flags & kReconLOS) != 0, (p.flags & kReconRadar) != 0,
                (p.flags & kReconSonar) != 0, (p.flags & kReconOmni) != 0};
            e->set_has_recon_entry(true);
            u.set_recon_vis_bits(army, p.flags);
            if ((p.flags & kReconLOS) != 0 && (u.los_ever_mask() & bit) == 0) {
                u.set_los_ever_army(army, true);
                los_ever_[p.unit] |= bit;
            }
        }
        if (!p.blip) {
            continue;
        }
        if (!p.fake) {
            if (const ReconBlip* held = blip_of(u, army)) {
                update_blip(*blip_at(held->id), &u, army, p.flags);
                continue;
            }
        }
        update_blip(find_or_create_blip(u, army, p.fake), &u, army, p.flags);
        fire_on_detected_by(p.unit, army);
    }
}

// CAiReconDBImpl::ReconTick (FR ai/CAiReconDBImpl.cpp:770-1000).
void SimState::recon_tick(u32 army) {
    PROFILE_ZONE("Sim::visibility_recon");
    forget_gone(army);
    confirm_orphans(army);
    drop_gone_sources(army);
    const u32 sharers = intel_sharers(army);
    const u32 bit = 1u << army;
    fill_units_by_army(recon_units_scratch_);
    static const CategoryName kVisibleToRecon{"VISIBLETORECON"};
    thread_local std::vector<NewBlip> pending;
    pending.clear();

    struct ReconSample {
        Entity* entity = nullptr;
        u8 flags = 0;
    };
    constexpr size_t kReconParallelThreshold = 256;
    constexpr size_t kReconGrain = 64;
    constexpr size_t kReconRespecThreshold = 1024;
    constexpr size_t kReconQuietBeforeRespec = 16;
    constexpr u32 kMaxReconRespecs = 2;

    const size_t count = recon_units_scratch_.size();
    const bool pool_available =
        !force_serial_recon_ && worker_pool().workers() > 0 && count >= kReconParallelThreshold;
    thread_local std::vector<ReconSample> samples;
    ReconSample* samples_data = nullptr;
    if (pool_available) {
        samples.resize(count);
        samples_data = samples.data();
    }

    const u64 initial_destroy_epoch = entity_registry_.destroy_epoch();
    const auto sample_range = [&](size_t begin_idx, size_t end_idx) {
        PROFILE_ZONE("Sim::visibility_recon_par");
        const size_t n = end_idx - begin_idx;
        const bool pointers_valid = entity_registry_.destroy_epoch() == initial_destroy_epoch;
        worker_pool().parallel_for(n, kReconGrain, [&](size_t lo, size_t hi) {
            for (size_t k = lo; k < hi; ++k) {
                const size_t idx = begin_idx + k;
                Entity* e = pointers_valid ? static_cast<Entity*>(recon_units_scratch_[idx].second)
                                           : entity_registry_.find(recon_units_scratch_[idx].first);
                if (!e || e->destroyed()) {
                    samples_data[idx] = {nullptr, 0};
                    continue;
                }
                samples_data[idx] = {e, recon_detect(*e, e->position(), army, sharers)};
            }
        });
    };

    u64 snapshot_epoch = intel_world_epoch_;
    size_t sample_end = 0;
    if (pool_available) {
        sample_range(0, count);
        sample_end = count;
    }

    PROFILE_ZONE("Sim::visibility_recon_commit");
    u32 respec_count = 0;
    size_t quiet_since_mutation = 0;
    for (size_t idx = 0; idx < count; ++idx) {
        const EntityId id = recon_units_scratch_[idx].first;
        Entity* e = nullptr;
        u8 f = 0;
        if (pool_available && intel_world_epoch_ == snapshot_epoch && idx < sample_end) {
            e = samples[idx].entity;
            if (!e) {
                continue;
            }
            f = samples[idx].flags;
        } else {
            if (pool_available && intel_world_epoch_ != snapshot_epoch &&
                respec_count < kMaxReconRespecs &&
                quiet_since_mutation >= kReconQuietBeforeRespec &&
                count - idx >= kReconRespecThreshold) {
                snapshot_epoch = intel_world_epoch_;
                ++respec_count;
                quiet_since_mutation = 0;
                sample_range(idx, count);
                sample_end = count;
                e = samples[idx].entity;
                if (!e) {
                    continue;
                }
                f = samples[idx].flags;
            } else {
                e = (entity_registry_.destroy_epoch() == initial_destroy_epoch)
                        ? static_cast<Entity*>(recon_units_scratch_[idx].second)
                        : entity_registry_.find(id);
                if (!e || e->destroyed()) {
                    continue;
                }
                f = recon_detect(*e, e->position(), army, sharers);
            }
        }
        const u64 epoch_before = intel_world_epoch_;
        const u8 now_bits = static_cast<u8>(f & 0x0Fu);
        const bool own = e->army() == static_cast<i32>(army);
        const bool had = !own && holds_blip(*e, army);
        const bool fresh = !own && !had && now_bits != 0;
        Unit* const blip_unit =
            !own && e->is_unit() && static_cast<Unit*>(e)->has_category(kVisibleToRecon)
                ? static_cast<Unit*>(e)
                : nullptr;
        if (fresh) {
            pending.push_back({id, false, now_bits, true, blip_unit != nullptr});
        } else if ((own || had) && e->is_unit()) {
            auto& u = static_cast<Unit&>(*e);
            if (now_bits != u.recon_vis_bits(army)) {
                prev_entity_vis_[id][army] = {
                    (now_bits & kReconLOS) != 0, (now_bits & kReconRadar) != 0,
                    (now_bits & kReconSonar) != 0, (now_bits & kReconOmni) != 0};
                e->set_has_recon_entry(true);
                u.set_recon_vis_bits(army, now_bits);
            }
            if ((now_bits & kReconLOS) != 0 && (u.los_ever_mask() & bit) == 0) {
                u.set_los_ever_army(army, true);
                los_ever_[id] |= bit;
            }
        } else if (own || had) {
            prev_entity_vis_[id][army] = {
                (now_bits & kReconLOS) != 0, (now_bits & kReconRadar) != 0,
                (now_bits & kReconSonar) != 0, (now_bits & kReconOmni) != 0};
            e->set_has_recon_entry(true);
            if ((now_bits & kReconLOS) != 0) {
                los_ever_[id] |= bit;
            }
        }
        if (blip_unit && !fresh) {
            if (const ReconBlip* real = blip_of(*blip_unit, army)) {
                if (now_bits != 0 ||
                    ((real->flags[army] & kReconLOSEver) != 0 && !blip_unit->is_mobile())) {
                    update_blips(*blip_unit, army, now_bits, pending);
                } else {
                    delete_blips(*blip_unit, army);
                }
            } else if (now_bits != 0) {
                pending.push_back({id, false, now_bits, false, true});
            }
        }
        if (intel_world_epoch_ == epoch_before) {
            if (intel_world_epoch_ != snapshot_epoch) {
                ++quiet_since_mutation;
            }
        } else {
            quiet_since_mutation = 0;
        }
    }
    generate_new_blips(army, pending);
}

// ReconBlip's ComputeJamOffset (FR sim/ReconBlip.cpp:148).
Vector3 SimState::jam_offset(const Unit& u) {
    const auto lo = static_cast<u32>(std::max(0.0f, u.jam_radius_min()));
    const auto hi = static_cast<u32>(std::max(0.0f, u.jam_radius_max()));
    const u32 step = static_cast<u32>((static_cast<u64>(hi - lo) * sim_random_.next_u32()) >> 32);
    const auto radius = static_cast<f32>(static_cast<i32>(lo + step));
    const f32 z = sim_random_.gaussian();
    const f32 x = sim_random_.gaussian();
    const f32 reach =
        static_cast<f32>(static_cast<double>(sim_random_.next_u32()) * 0x1p-32) * radius;
    const f32 length = std::sqrt(x * x + z * z);
    if (!(length > 0.0f)) {
        return {};
    }
    const f32 inverse = 1.0f / length;
    return {x * inverse * reach, 0.0f, inverse * z * reach};
}

u32 SimState::active_jammer_blips(const Unit& u) const {
    if (u.jammer_blips() == 0 || u.is_dying() || u.is_being_built() ||
        !u.is_intel_enabled(UnitIntelType::Jammer)) {
        return 0;
    }
    return u.jammer_blips();
}

void SimState::fill_units_by_army(std::vector<std::pair<EntityId, Unit*>>& out) const {
    if (units_by_army_dirty_) {
        units_by_army_cache_.clear();
        const auto& overflow = entity_registry_.overflow_army_units();
        if (!overflow.empty()) {
            std::vector<std::tuple<i32, EntityId, Unit*>> neg;
            for (Unit* u : overflow) {
                if (!u->destroyed() && u->army() < 0) {
                    neg.emplace_back(u->army(), u->entity_id(), u);
                }
            }
            std::sort(neg.begin(), neg.end(), [](const auto& a, const auto& b) {
                if (std::get<0>(a) != std::get<0>(b)) return std::get<0>(a) < std::get<0>(b);
                return std::get<1>(a) < std::get<1>(b);
            });
            for (const auto& [owner, id, u] : neg) {
                units_by_army_cache_.emplace_back(id, u);
            }
        }
        for (u32 a = 0; a < static_cast<u32>(EntityRegistry::kIndexedArmies); ++a) {
            const auto& units = entity_registry_.army_units(a);
            if (units.empty()) continue;
            const size_t start = units_by_army_cache_.size();
            for (Unit* u : units) {
                if (!u->destroyed()) {
                    units_by_army_cache_.emplace_back(u->entity_id(), u);
                }
            }
            std::sort(units_by_army_cache_.begin() + static_cast<std::ptrdiff_t>(start),
                      units_by_army_cache_.end(),
                      [](const auto& a, const auto& b) { return a.first < b.first; });
        }
        if (!overflow.empty()) {
            std::vector<std::tuple<i32, EntityId, Unit*>> hi;
            for (Unit* u : overflow) {
                if (!u->destroyed() &&
                    u->army() >= static_cast<i32>(EntityRegistry::kIndexedArmies)) {
                    hi.emplace_back(u->army(), u->entity_id(), u);
                }
            }
            std::sort(hi.begin(), hi.end(), [](const auto& a, const auto& b) {
                if (std::get<0>(a) != std::get<0>(b)) return std::get<0>(a) < std::get<0>(b);
                return std::get<1>(a) < std::get<1>(b);
            });
            for (const auto& [owner, id, u] : hi) {
                units_by_army_cache_.emplace_back(id, u);
            }
        }
        units_by_army_dirty_ = false;
    }
    out = units_by_army_cache_;
}


std::vector<SimState::HeldFake> SimState::held_fakes(i32 viewer) const {
    std::vector<HeldFake> held;
    if (!intel_grids_) {
        return held;
    }
    for (const auto& [id, blip] : blips_) {
        if (!blip.fake || blip.destroyed) {
            continue;
        }
        const Entity* e = entity_registry_.find(blip.source);
        if (!e || e->destroyed() || !e->is_unit()) {
            continue;
        }
        for (u32 a = 0; a < ReconBlip::kArmies; ++a) {
            if (!blip.used_by(a) || (viewer >= 0 && a != static_cast<u32>(viewer))) {
                continue;
            }
            HeldFake f;
            f.jammer = blip.source;
            f.blip = id;
            f.unit = static_cast<const Unit*>(e);
            f.viewer = a;
            f.position = blip.position;
            f.sensed = (blip.flags[a] & kReconAll) != 0;
            f.known_fake = (blip.flags[a] & kReconKnownFake) != 0;
            held.push_back(f);
        }
    }
    std::sort(held.begin(), held.end(), [&](const HeldFake& a, const HeldFake& b) {
        if (a.jammer != b.jammer) {
            return a.jammer < b.jammer;
        }
        if (a.viewer != b.viewer) {
            return a.viewer < b.viewer;
        }
        return find_blip(a.blip)->seq < find_blip(b.blip)->seq;
    });
    for (size_t i = 0; i < held.size(); ++i) {
        const bool same =
            i > 0 && held[i - 1].jammer == held[i].jammer && held[i - 1].viewer == held[i].viewer;
        held[i].index = same ? held[i - 1].index + 1 : 0;
    }
    return held;
}

bool SimState::unit_cap_allows(i32 army, f32 cap_cost, bool tell) {
    ArmyBrain* brain = get_army(army);
    if (!brain || brain->ignores_unit_cap() || brain->unit_cap() < 0) return true;
    if (brain->get_unit_cost_total(entity_registry_) + cap_cost <=
        static_cast<f32>(brain->unit_cap()))
        return true;
    if (tell) brain_hears(army, "OnUnitCapLimitReached");
    return false;
}

void SimState::brain_hears(i32 army, const char* method) {
    ArmyBrain* brain = get_army(army);
    if (!brain || !L_ || brain->lua_table_ref() < 0) return;
    lua_rawgeti(L_, LUA_REGISTRYINDEX, brain->lua_table_ref());
    lua_pushstring(L_, method);
    lua_gettable(L_, -2);
    if (lua_isfunction(L_, -1)) {
        lua_pushvalue(L_, -2);
        if (lua_pcall(L_, 1, 0, 0) != 0) {
            spdlog::warn("{} error: {}", method, lua_tostring(L_, -1));
            lua_pop(L_, 1);
        }
    } else {
        lua_pop(L_, 1);
    }
    lua_pop(L_, 1);
}

void SimState::fire_on_intel_change(const ReconBlip& blip, u32 army_idx, const char* recon_type,
                                    bool val) {
    auto* brain = get_army(static_cast<i32>(army_idx));
    if (!L_ || !brain || brain->lua_table_ref() < 0) return;

    lua_rawgeti(L_, LUA_REGISTRYINDEX, brain->lua_table_ref());
    int brain_tbl = lua_gettop(L_);

    lua_pushstring(L_, "OnIntelChange");
    lua_gettable(L_, brain_tbl);
    if (!lua_isfunction(L_, -1)) {
        lua_pop(L_, 2); // pop non-function + brain_tbl
        return;
    }

    lua_pushvalue(L_, brain_tbl); // self (brain)

    push_blip(L_, blip.id);

    lua_pushstring(L_, recon_type);
    lua_pushboolean(L_, val ? 1 : 0);

    if (lua_pcall(L_, 4, 0, 0) != 0) {
        spdlog::warn("OnIntelChange error: {}", lua_tostring(L_, -1));
        lua_pop(L_, 1);
    }

    lua_pop(L_, 1); // pop brain_tbl
}

// CAiReconDBImpl::ReconFlushBlipsInRect (FR ai/CAiReconDBImpl.cpp:2584), army by army.
void SimState::flush_intel_in_rect(i32 x0, i32 z0, i32 x1, i32 z1) {
    ++intel_world_epoch_;
    const auto inside = [&](const Vector3& p) {
        return p.x >= static_cast<f32>(x0) && p.x <= static_cast<f32>(x1) &&
               p.z >= static_cast<f32>(z0) && p.z <= static_cast<f32>(z1);
    };
    IntelFlushEvent event{x0, z0, x1, z1, {}};
    std::map<EntityId, u32> forgotten;
    const u32 n = static_cast<u32>(std::min(army_count(), static_cast<size_t>(MAX_VIS_ARMIES)));
    for (u32 a = 0; a < n; ++a) {
        std::vector<EntityId>& orphans = orphans_[a];
        for (size_t i = 0; i < orphans.size();) {
            ReconBlip* blip = blip_at(orphans[i]);
            if (blip && !inside(blip->position)) {
                ++i;
                continue;
            }
            orphans.erase(orphans.begin() + static_cast<std::ptrdiff_t>(i));
            if (blip) {
                delete_blip(*blip, a);
            }
        }
        std::vector<ReconBlip*> held;
        for (auto& [id, blip] : blips_) {
            if (blip.destroyed || !blip.used_by(a) || (blip.flags[a] & kReconMaybeDead) != 0 ||
                !inside(blip.position)) {
                continue;
            }
            if (entity_registry_.find(blip.source)) {
                held.push_back(&blip);
            }
        }
        std::sort(held.begin(), held.end(), [](const ReconBlip* l, const ReconBlip* r) {
            if (l->source.moho() != r->source.moho()) {
                return l->source.moho() < r->source.moho();
            }
            return l->fake != r->fake ? r->fake : l->seq < r->seq;
        });
        for (ReconBlip* blip : held) {
            const EntityId source = blip->source;
            if (!blip->fake) {
                forgotten[source] |= 1u << a;
                if (const auto vis = prev_entity_vis_.find(source); vis != prev_entity_vis_.end()) {
                    vis->second[a] = EntityVisSnapshot{};
                }
                if (const auto ever = los_ever_.find(source); ever != los_ever_.end()) {
                    ever->second &= ~(1u << a);
                    if (ever->second == 0) {
                        los_ever_.erase(ever);
                    }
                }
                if (Entity* e = entity_registry_.find(source); e && e->is_unit()) {
                    auto& u = static_cast<Unit&>(*e);
                    u.set_recon_vis_bits(a, 0);
                    u.set_los_ever_army(a, false);
                }
            }
            delete_blip(*blip, a);
        }
    }
    event.forgotten.assign(forgotten.begin(), forgotten.end());
    intel_flush_events_.push_back(std::move(event));
}

void SimState::fire_on_detected_by(EntityId entity_id, u32 army_idx) {
    auto* entity = entity_registry_.find(entity_id);
    if (!L_ || !entity || entity->destroyed() || entity->lua_table_ref() < 0) return;
    lua_rawgeti(L_, LUA_REGISTRYINDEX, entity->lua_table_ref());
    const int unit_tbl = lua_gettop(L_);
    lua_pushstring(L_, "OnDetectedBy");
    lua_gettable(L_, unit_tbl);
    if (lua_isfunction(L_, -1)) {
        lua_pushvalue(L_, unit_tbl);
        lua_pushnumber(L_, static_cast<lua_Number>(army_idx + 1));
        if (lua_pcall(L_, 2, 0, 0) != 0) {
            spdlog::warn("OnDetectedBy error: {}", lua_tostring(L_, -1));
            lua_pop(L_, 1);
        }
    } else {
        lua_pop(L_, 1);
    }
    lua_pop(L_, 1); // unit_tbl
}

namespace {

constexpr const char* kBlipClassKey = "__osc_blip_class";

/// Push the class blips are made of: /lua/sim/Blip.lua's Blip, as Moho's
/// ReconBlip imports it, else a class of moho.blip_methods alone. Resolved
/// once, then kept in the registry.
void push_blip_class(lua_State* L) {
    lua_pushstring(L, kBlipClassKey);
    lua_rawget(L, LUA_REGISTRYINDEX);
    if (lua_istable(L, -1)) return;
    lua_pop(L, 1);
    const int top = lua_gettop(L);
    bool found = false;
    lua_pushstring(L, "import");
    lua_rawget(L, LUA_GLOBALSINDEX);
    if (lua_isfunction(L, -1)) {
        lua_pushstring(L, "/lua/sim/Blip.lua");
        if (lua_pcall(L, 1, 1, 0) != 0) {
            spdlog::warn("/lua/sim/Blip.lua: {}", lua_tostring(L, -1));
        } else if (lua_istable(L, -1)) {
            lua_pushstring(L, "Blip");
            lua_rawget(L, -2);
            found = lua_istable(L, -1);
        }
    }
    if (found) {
        lua_replace(L, top + 1); // the class, over the module
        lua_settop(L, top + 1);
    } else {
        lua_settop(L, top);
        lua_newtable(L); // {__index = moho.blip_methods}
        lua_pushstring(L, "__index");
        lua_pushstring(L, "moho");
        lua_rawget(L, LUA_GLOBALSINDEX);
        if (lua_istable(L, -1)) {
            lua_pushstring(L, "blip_methods");
            lua_rawget(L, -2);
            lua_remove(L, -2);
        } else {
            lua_pop(L, 1);
            lua_pushnil(L);
        }
        lua_rawset(L, -3);
    }
    lua_pushstring(L, kBlipClassKey);
    lua_pushvalue(L, -2);
    lua_rawset(L, LUA_REGISTRYINDEX);
}

} // namespace

void SimState::push_blip(lua_State* L, EntityId id) {
    ReconBlip* blip = blip_at(id);
    if (!blip) {
        lua_pushnil(L);
        return;
    }
    if (blip->lua_ref >= 0) {
        lua_rawgeti(L, LUA_REGISTRYINDEX, blip->lua_ref);
        return;
    }
    push_blip_class(L);
    push_new_script_object(L, "Blip");
    const int object = lua_gettop(L);
    lua_pushstring(L, "_c_blip");
    push_entity_key(L, blip->id);
    lua_rawset(L, object);
    lua_pushstring(L, "_c_entity_id");
    push_entity_key(L, blip->source);
    lua_rawset(L, object);
    lua_pushvalue(L, object);
    blip->lua_ref = luaL_ref(L, LUA_REGISTRYINDEX);
}

void SimState::purge_blips(const std::vector<EntityId>& ids) {
    for (const EntityId id : ids) {
        const auto it = blips_.find(id);
        if (it == blips_.end()) {
            continue;
        }
        if (L_ && it->second.lua_ref >= 0) {
            luaL_unref(L_, LUA_REGISTRYINDEX, it->second.lua_ref);
        }
        entity_registry_.release_blip_id(id);
        blips_.erase(it);
    }
}

namespace {
constexpr u32 kVictoryGraceTicks = 50; // ~5s: let armies spawn before eliminating
} // namespace

i32 SimState::find_share_recipient(i32 defeated_army) const {
    switch (share_mode_) {
    // FullShare and PartialShare hand (some) units to a surviving ally. FA gives
    // to the highest-rated ally; we approximate with the first living ally.
    case ShareMode::FullShare:
    case ShareMode::PartialShare: {
        for (size_t i = 0; i < armies_.size(); ++i) {
            if (static_cast<i32>(i) == defeated_army) continue;
            const auto& b = armies_[i];
            if (b->is_civilian() || b->is_defeated()) continue;
            if (is_ally(defeated_army, static_cast<i32>(i)))
                return static_cast<i32>(i);
        }
        return -1;
    }
    case ShareMode::Defectors: {
        // Units defect to a surviving enemy (FA: highest-rated enemy).
        for (size_t i = 0; i < armies_.size(); ++i) {
            if (static_cast<i32>(i) == defeated_army) continue;
            const auto& b = armies_[i];
            if (b->is_civilian() || b->is_defeated()) continue;
            if (is_enemy(defeated_army, static_cast<i32>(i)))
                return static_cast<i32>(i);
        }
        return -1;
    }
    case ShareMode::CivilianDeserter: {
        for (size_t i = 0; i < armies_.size(); ++i) {
            if (armies_[i]->is_civilian()) return static_cast<i32>(i);
        }
        return -1;
    }
    default:
        // ShareUntilDeath destroys the units; TransferToKiller would need
        // per-unit killer attribution (not modeled) so it also destroys.
        return -1;
    }
}

void SimState::defeat_army(i32 army) {
    if (army < 0 || static_cast<size_t>(army) >= armies_.size()) return;
    // Once the match is decided a quiet peer is a player leaving the score
    // screen, not a drop: the result stands.
    if (game_ended_) return;
    auto& b = armies_[static_cast<size_t>(army)];
    if (!b || b->is_defeated()) return; // idempotent
    b->set_state(BrainState::Defeat);
    dispose_defeated_army(army);
    spdlog::info("Army {} ({}) defeated (player drop)", army, b->name());
}

bool SimState::takes_kill_self(const Unit& unit) const {
    return !unit.is_being_built() && script_says(L_, unit, "CheckCanBeKilled");
}

void SimState::kill_unit(Unit& unit, const char* damage_type, const Entity* instigator) {
    if (unit.destroyed() || unit.is_dying()) return;
    if (L_ && unit.lua_table_ref() >= 0) {
        const int top = lua_gettop(L_);
        lua_rawgeti(L_, LUA_REGISTRYINDEX, unit.lua_table_ref());
        lua_pushstring(L_, "Kill");
        lua_gettable(L_, -2);
        if (lua_isfunction(L_, -1)) {
            lua_pushvalue(L_, top + 1);
            int args = 1;
            if (damage_type) {
                if (instigator && instigator->lua_table_ref() >= 0) {
                    lua_rawgeti(L_, LUA_REGISTRYINDEX, instigator->lua_table_ref());
                } else {
                    lua_pushnil(L_);
                }
                lua_pushstring(L_, damage_type);
                lua_pushnumber(L_, 0); // no excess damage
                args = 4;
            }
            if (lua_pcall(L_, args, 0, 0) != 0) {
                const char* err = lua_tostring(L_, -1);
                spdlog::warn("Kill error: {}", err ? err : "(unknown)");
            }
            lua_settop(L_, top);
            return;
        }
        lua_settop(L_, top);
    }
    unit.begin_dying();
    entity_registry_.destroy(unit);
}

bool SimState::give_unit(Unit& unit, i32 army) {
    // Through the script global, as a script gives one (ChangeUnitArmy: a
    // new unit of the army takes its place, M206v). A sim without the
    // bindings (unit tests) moves the unit itself.
    if (L_ && unit.lua_table_ref() >= 0) {
        const int top = lua_gettop(L_);
        lua_pushstring(L_, "ChangeUnitArmy");
        lua_rawget(L_, LUA_GLOBALSINDEX);
        if (lua_isfunction(L_, -1)) {
            lua_rawgeti(L_, LUA_REGISTRYINDEX, unit.lua_table_ref());
            lua_pushnumber(L_, army + 1);
            bool given = false;
            if (lua_pcall(L_, 2, 1, 0) != 0) {
                const char* err = lua_tostring(L_, -1);
                spdlog::warn("ChangeUnitArmy error: {}", err ? err : "(unknown)");
            } else {
                given = !lua_isnil(L_, -1);
            }
            lua_settop(L_, top);
            return given;
        }
        lua_settop(L_, top);
    }
    unit.set_army(army);
    return true;
}

void SimState::dispose_defeated_army(i32 army) {
    const i32 recipient = find_share_recipient(army);
    // PartialShare transfers only structures + engineers; the rest are destroyed.
    const bool partial = share_mode_ == ShareMode::PartialShare;
    bool transferred_any = false;
    std::vector<EntityId> to_give, to_kill;
    entity_registry_.for_each_unit([&](Entity& e) {
        if (e.army() != army || e.destroyed() || !e.is_unit()) return;
        auto* u = static_cast<Unit*>(&e);
        bool transfer = recipient >= 0;
        if (transfer && partial) {
            transfer = u->has_category("STRUCTURE") || u->has_category("ENGINEER");
        }
        if (transfer) to_give.push_back(u->entity_id());
        else if (!u->is_dying()) to_kill.push_back(u->entity_id());
    });
    // Given and killed after the walk: a transfer makes units, a death runs
    // scripts, which may kill others.
    for (const EntityId id : to_give) {
        Entity* e = entity_registry_.find(id);
        if (e && !e->destroyed() && e->is_unit() && e->army() == army) {
            if (give_unit(static_cast<Unit&>(*e), recipient)) {
                transferred_any = true;
            } else {
                to_kill.push_back(id);
            }
        }
    }
    for (const EntityId id : to_kill) {
        Entity* e = entity_registry_.find(id);
        if (e && !e->destroyed() && e->is_unit()) kill_unit(static_cast<Unit&>(*e));
    }
    if (transferred_any) {
        armies_[recipient]->note_has_units();
        spdlog::info("Army {} units transferred to army {} on defeat", army,
                     recipient);
    }
}

i32 SimState::count_alliance_components(
    const std::vector<i32>& army_indices) const {
    const size_t m = army_indices.size();
    if (m == 0) return 0;
    std::vector<char> seen(m, 0);
    i32 components = 0;
    std::vector<size_t> stack;
    for (size_t s = 0; s < m; ++s) {
        if (seen[s]) continue;
        ++components;
        seen[s] = 1;
        stack.push_back(s);
        while (!stack.empty()) {
            size_t cur = stack.back();
            stack.pop_back();
            for (size_t t = 0; t < m; ++t) {
                if (seen[t]) continue;
                // Alliances are set symmetrically; BFS over the ally graph
                // yields the transitive team even if only pairwise links exist.
                if (armies_[army_indices[cur]]->is_ally(army_indices[t])) {
                    seen[t] = 1;
                    stack.push_back(t);
                }
            }
        }
    }
    return components;
}

i32 SimState::surviving_team_count() const {
    std::vector<i32> alive;
    for (size_t i = 0; i < armies_.size(); ++i) {
        const auto& b = armies_[i];
        if (b->is_civilian() || b->is_defeated()) continue;
        alive.push_back(static_cast<i32>(i));
    }
    return count_alliance_components(alive);
}

void SimState::update_victory() {
    // The scripts' own victory check owns the outcome when it runs.
    if (script_victory_ || game_ended_ || victory_mode_ == VictoryMode::Sandbox) return;

    const size_t n = armies_.size();

    // Single registry pass: tally living units per army for each mode's
    // elimination criterion. Categories mirror FA's lua/victory.lua:
    //   demoralization = COMMAND
    //   domination     = STRUCTURE + ENGINEER - WALL
    //   eradication    = ALLUNITS - WALL
    struct Tally {
        i32 all = 0;              // every living unit (for the ever-had-units guard)
        i32 non_wall = 0;         // ALLUNITS - WALL (eradication)
        i32 struct_or_eng = 0;    // (STRUCTURE|ENGINEER) - WALL (domination)
        bool has_command = false; // a living, non-dying ACU (demoralization)
    };
    static const CategoryName kWall{"WALL"};
    static const CategoryName kStructure{"STRUCTURE"};
    static const CategoryName kEngineer{"ENGINEER"};
    static const CategoryName kCommand{"COMMAND"};
    thread_local std::vector<Tally> tally;
    tally.assign(n, Tally{});
    entity_registry_.for_each_unit([&](Entity& e) {
        if (!e.is_unit() || e.destroyed()) return;
        i32 a = e.army();
        if (a < 0 || a >= static_cast<i32>(n)) return;
        auto* u = static_cast<Unit*>(&e);
        Tally& t = tally[static_cast<size_t>(a)];
        ++t.all;
        if (!u->has_category(kWall)) {
            ++t.non_wall;
            if (u->has_category(kStructure) || u->has_category(kEngineer)) ++t.struct_or_eng;
        }
        // A dying unit is mid death-animation: treat the ACU as already lost so
        // Assassination resolves the instant the commander starts to die.
        if (u->has_category(kCommand) && !u->is_dying()) t.has_command = true;
    });

    for (size_t i = 0; i < n; ++i)
        if (tally[i].all > 0) armies_[i]->note_has_units();

    // Grace period: don't eliminate anyone until starting units have spawned.
    if (tick_count_ <= kVictoryGraceTicks) return;

    // A match needs at least two non-civilian participants to auto-resolve.
    i32 participants = 0;
    for (size_t i = 0; i < n; ++i)
        if (!armies_[i]->is_civilian()) ++participants;
    if (participants < 2) return;

    // Elimination pass (mode-specific). Only armies that have already fielded
    // units are eligible, so an army still loading isn't declared defeated.
    std::vector<i32> newly_defeated;
    for (size_t i = 0; i < n; ++i) {
        auto& b = armies_[i];
        if (b->is_civilian() || b->is_defeated() || !b->has_ever_had_units())
            continue;
        const Tally& t = tally[i];
        bool eliminated = false;
        switch (victory_mode_) {
        case VictoryMode::Demoralization: eliminated = !t.has_command; break;
        case VictoryMode::Domination:     eliminated = t.struct_or_eng == 0; break;
        case VictoryMode::Eradication:    eliminated = t.non_wall == 0; break;
        case VictoryMode::Sandbox:        eliminated = false; break;
        }
        if (eliminated) {
            b->set_state(BrainState::Defeat);
            newly_defeated.push_back(static_cast<i32>(i));
            spdlog::info("Army {} ({}) eliminated under '{}' victory condition",
                         i, b->name(), victory_condition_);
        }
    }

    // Dispose of each just-defeated army's remaining units per the share rule
    // (destroy, or transfer to an ally / civilian).
    for (i32 idx : newly_defeated) dispose_defeated_army(idx);

    // Determine surviving teams (alliance components of the still-alive armies).
    std::vector<i32> alive;
    for (size_t i = 0; i < n; ++i) {
        auto& b = armies_[i];
        if (b->is_civilian() || b->is_defeated()) continue;
        alive.push_back(static_cast<i32>(i));
    }
    const i32 teams = count_alliance_components(alive);

    if (teams >= 2) return; // game continues

    // Game over: one team (or none) remains.
    game_ended_ = true;
    if (teams == 1) {
        for (i32 idx : alive) {
            if (armies_[idx]->state() == BrainState::InProgress)
                armies_[idx]->set_state(BrainState::Victory);
        }
        spdlog::info("Game over: one team remains — victory declared");
    } else {
        // Every remaining combatant was eliminated on the same tick → draw.
        for (i32 idx : newly_defeated)
            armies_[idx]->set_state(BrainState::Draw);
        spdlog::info("Game over: mutual elimination — draw declared");
    }
}

void SimState::trace_rng_draw(void* ctx, u64 value) {
    auto& sim = *static_cast<SimState*>(ctx);
    std::string where = "engine";
    if (auto* L = static_cast<lua_State*>(sim.sim_random_.caller())) {
        where.clear();
        lua_Debug ar;
        for (int level = 1; level <= 4 && lua_getstack(L, level, &ar); ++level) {
            if (!lua_getinfo(L, "Sl", &ar)) break;
            if (!where.empty()) where += " < ";
            where += fmt::format("{}:{}", ar.short_src, ar.currentline);
        }
    }
    *sim.rng_trace_ << fmt::format("{} {} {:016x} {}\n", sim.tick_count_, sim.rng_trace_draws_++,
                                   value, where);
}

void SimState::write_entity_trace() const {
    const auto bits = [](f32 v) { return std::bit_cast<u32>(v); };
    std::string out = fmt::format("T {} rng {:016x}\n", tick_count_, sim_random_.digest());
    entity_registry_.for_each([&](const Entity& e) {
        const auto& p = e.position();
        const auto& q = e.orientation();
        const char kind = e.is_unit()         ? 'u'
                          : e.is_prop()       ? 'p'
                          : e.is_projectile() ? 'j'
                          : e.is_shield()     ? 's'
                                              : 'e';
        out += fmt::format("{} {} {} a{} d{} p {:08x} {:08x} {:08x} q {:08x} {:08x} {:08x} {:08x} "
                           "h {:08x}",
                           e.entity_id(), kind, e.blueprint_id(), e.army(), e.destroyed() ? 1 : 0,
                           bits(p.x), bits(p.y), bits(p.z), bits(q.x), bits(q.y), bits(q.z),
                           bits(q.w), bits(e.health()));
        if (e.is_unit()) {
            const auto& u = static_cast<const Unit&>(e);
            out += fmt::format(" L{} s{:x} f{} c{} k{} b{:08x}", u.layer(), u.script_bits(),
                               u.fire_state(), u.command_queue().size(), u.is_dying() ? 1 : 0,
                               bits(u.fraction_complete()));
        }
        out += '\n';
    });
    *entity_trace_ << out;
}

const SimState::ChecksumParts& SimState::beat_checksum() const {
    if (!beat_checksum_valid_ || beat_checksum_beat_ != beat_count_) {
        beat_checksum_ = checksum_parts();
        beat_checksum_beat_ = beat_count_;
        beat_checksum_valid_ = true;
    }
    return beat_checksum_;
}

u32 SimState::compute_sync_checksum() const {
    return checksum_parts().total();
}

i32 SimState::focus_army() const {
    if (!L_) {
        return 0;
    }
    lua_pushstring(L_, "__osc_focus_army");
    lua_rawget(L_, LUA_REGISTRYINDEX);
    const i32 army = lua_isnumber(L_, -1) ? static_cast<i32>(lua_tonumber(L_, -1)) : 0;
    lua_pop(L_, 1);
    return army;
}

i32 SimState::player_result() const {
    const i32 focus = focus_army();
    const ArmyBrain* player = focus >= 0 ? army_at(static_cast<size_t>(focus)) : nullptr;
    if (!player) return game_ended_ ? 3 : 0;

    // A decisive brain state set by update_victory (or by an external caller)
    // wins outright.
    if (player->state() == BrainState::Victory) return 1;
    if (player->state() == BrainState::Draw) return 3;

    const bool player_defeated = player->is_defeated();

    // Are all of the player's non-civilian, non-allied enemies defeated? This
    // inference also covers callers that set brain states directly without
    // ticking through update_victory (e.g. the --draw-test / --full-smoke-test
    // harnesses).
    bool all_enemies_dead = true;
    bool has_enemy = false;
    for (size_t i = 0; i < army_count(); ++i) {
        const auto* b = army_at(i);
        if (!b || b->is_civilian() || static_cast<i32>(i) == focus) {
            continue;
        }
        if (player->is_ally(static_cast<i32>(i))) {
            continue;
        }
        has_enemy = true;
        if (!b->is_defeated()) {
            all_enemies_dead = false;
            break;
        }
    }

    // Player and all enemies defeated → draw; player alone defeated → loss.
    if (player_defeated && all_enemies_dead && has_enemy) return 3;
    if (player_defeated) return 2;
    // All enemies defeated, player still standing → victory.
    if (all_enemies_dead && has_enemy) return 1;

    // Undecided: report a draw only once the game has otherwise ended (e.g. the
    // player is an observer / civilian), else still in progress.
    return game_ended_ ? 3 : 0;
}

} // namespace osc::sim
