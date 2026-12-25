// Army brains: moho.aibrain_methods (threat, enemies and counting,
// platoons, build placement).
// Split out of moho_bindings.cpp by class (M191 step 2); what the files
// share is declared in lua/moho_bindings_internal.hpp.

#include "lua/moho_bindings.hpp"
#include "lua/moho_bindings_internal.hpp"
#include "lua/arg_count.hpp"
#include "lua/lua_stubs.hpp"
#include "core/dmath.hpp"
#include "core/moho_sort.hpp"
#include "sim/blueprint_categories.hpp"
#include "lua/category_utils.hpp"
#include "lua/enum_args.hpp"
#include "video/video_decoder.hpp"
#include "map/scmap_parser.hpp"
#include "lua/factory_queue.hpp"
#include "lua/order_helpers.hpp"
#include "lua/lua_state.hpp"
#include "lua/sim_bindings.hpp"
#include "sim/army_brain.hpp"
#include "sim/resource_deposit.hpp"
#include "sim/lua_keys.hpp"
#include "sim/build_placement.hpp"
#include "sim/build_site_units.hpp"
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
#include "blueprints/flag_enums.hpp"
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
#include <array>
#include <cctype>
#include <limits>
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

static sim::ArmyBrain* check_brain(lua_State* L, int idx = 1) {
    CObjectFields f;
    if (!osc_get_cobject(L, idx, f)) return nullptr;

    // Check sim generation — stale handles from a previous SimState return nullptr
    if (f.has_sim_gen && f.sim_gen != sim::SimState::sim_generation()) {
        return nullptr; // Stale handle from old SimState
    }
    return static_cast<sim::ArmyBrain*>(f.c_object);
}

static sim::Unit* held_unit(lua_State* L, const sim::SimState& sim, int idx) {
    void* object = osc_rawget_cobject(L, idx);
    if (!object || !sim.entity_registry().holds(object)) {
        return nullptr;
    }
    auto* entity = static_cast<sim::Entity*>(object);
    return entity->is_unit() ? static_cast<sim::Unit*>(entity) : nullptr;
}

static sim::Unit* unit_entry(lua_State* L, const sim::SimState& sim, int idx, int i) {
    lua_rawgeti(L, idx, i);
    sim::Unit* unit = held_unit(L, sim, lua_gettop(L));
    lua_pop(L, 1);
    return unit;
}

/// As LuaPlus's GetString reads it: text only.
static std::string string_entry(lua_State* L, int idx, int i) {
    lua_rawgeti(L, idx, i);
    if (lua_type(L, -1) != LUA_TSTRING) {
        luaL_error(L, "attempt to get as string a %s value", lua_typename(L, lua_type(L, -1)));
    }
    std::string text = lua_tostring(L, -1);
    lua_pop(L, 1);
    return text;
}

/// As LuaPlus's GetNumber and GetInteger read it: a number only; `as` names it in their error.
static f64 number_entry(lua_State* L, int idx, int i, const char* as) {
    lua_rawgeti(L, idx, i);
    if (lua_type(L, -1) != LUA_TNUMBER) {
        luaL_error(L, "attempt to get as %s a %s value", as, lua_typename(L, lua_type(L, -1)));
    }
    const f64 number = lua_tonumber(L, -1);
    lua_pop(L, 1);
    return number;
}

static bool same_name(std::string_view a, std::string_view b) {
    return std::equal(a.begin(), a.end(), b.begin(), b.end(), [](char x, char y) {
        return std::tolower(static_cast<unsigned char>(x)) ==
               std::tolower(static_cast<unsigned char>(y));
    });
}

static const blueprints::BlueprintEntry* unit_blueprint(const sim::SimState& sim,
                                                        std::string_view name) {
    const auto* store = sim.blueprint_store();
    const auto* blueprint = store ? store->find(name) : nullptr;
    return blueprint && blueprint->type == blueprints::BlueprintType::Unit ? blueprint : nullptr;
}

static bool can_build(lua_State* L, sim::SimState& sim, const sim::Unit& builder,
                      const blueprints::BlueprintEntry& blueprint) {
    sim::UnitCommand cmd;
    cmd.blueprint_id = blueprint.id;
    return sim::unit_can_build(L, builder, cmd, sim.sim_context());
}

/// Whether Moho's Unit has an IAiBuilder (its constructor).
static bool has_builder(lua_State* L, const sim::Unit& unit) {
    static const sim::CategoryName kRebuilder{"REBUILDER"};
    return sim::blueprint_builds(L, unit.blueprint_id()) || unit.has_category(kRebuilder);
}

/// Moho's Unit::IsBusy.
static bool is_busy(lua_State* L, const sim::Unit& unit) {
    if (unit.has_motion() && unit.navigator().busy()) {
        return true;
    }
    const auto& queue = unit.command_queue();
    if (queue.empty() || !has_builder(L, unit)) {
        return false;
    }
    switch (queue.front().type) {
    case sim::CommandType::BuildFactory:
    case sim::CommandType::BuildMobile:
    case sim::CommandType::Script:
    case sim::CommandType::Enhance:
    case sim::CommandType::Upgrade: return true;
    default: return false;
    }
}

static std::vector<sim::Unit*> static_factories(const sim::SimState& sim,
                                                const sim::ArmyBrain& brain) {
    static const sim::CategoryName kFactory{"FACTORY"};
    static const sim::CategoryName kMobile{"MOBILE"};
    std::vector<sim::Unit*> factories;
    sim.entity_registry().for_each_army_unit(brain.index(), [&](sim::Unit& unit) {
        if (unit.lua_table_ref() >= 0 && unit.has_category(kFactory) &&
            !unit.has_category(kMobile)) {
            factories.push_back(&unit);
        }
    });
    return factories;
}

static bool is_available(lua_State* L, const sim::Unit& factory) {
    return !factory.destroyed() && !factory.is_dying() && !factory.is_being_built() &&
           !is_busy(L, factory);
}

/// Moho's FindAvailableFactory.
static sim::Unit* find_available_factory(lua_State* L, sim::SimState& sim,
                                         const sim::ArmyBrain& brain,
                                         const std::vector<sim::Unit*>& candidates,
                                         const std::string& name) {
    const auto* blueprint = unit_blueprint(sim, name);
    if (!blueprint) {
        spdlog::warn("Passed in a bad unit blueprint name ({}) to FindAvailableFactory!", name);
        return nullptr;
    }
    for (sim::Unit* factory : candidates.empty() ? static_factories(sim, brain) : candidates) {
        if (is_available(L, *factory) && can_build(L, sim, *factory, *blueprint)) {
            return factory;
        }
    }
    return nullptr;
}

/// Moho's CAiBrain::BuildUnit.
static void order_factory_builds(lua_State* L, sim::SimState& sim, const sim::Unit& builder,
                                 std::string_view name, int count) {
    const auto* blueprint = unit_blueprint(sim, name);
    if (!blueprint || builder.destroyed() || builder.is_dying() || !has_builder(L, builder)) {
        return;
    }
    sim::UnitCommand cmd;
    cmd.type = sim::CommandType::BuildFactory;
    cmd.blueprint_id = blueprint->id;
    for (int i = 0; i < count; ++i) {
        sim.route_command({builder.entity_id()}, cmd, false);
    }
}

// ====================================================================
// aibrain_methods — real implementations
// ====================================================================

static int brain_GetArmyIndex(lua_State* L) {
    auto* brain = check_brain(L);
    lua_pushnumber(L, brain ? brain->index() + 1 : 0); // 1-based for Lua
    return 1;
}

/// brain:NumCurrentlyBuilding(built_category, builder_category)
/// (Moho's cfunc_CAiBrainNumCurrentlyBuildingL)
static int brain_NumCurrentlyBuilding(lua_State* L) {
    const int args = lua_gettop(L);
    if (args != 3) {
        return arg_count_error(
            L, "brain:NumCurrentlyBuilding( entityCategoryOfBuildee, entityCategoryOfBuilder )", 3,
            args);
    }
    auto* brain = check_brain(L);
    auto* sim = get_sim(L);
    if (!brain || !sim || !is_category_arg(L, 2) || !is_category_arg(L, 3)) {
        lua_pushnumber(L, 0);
        return 1;
    }
    int count = 0;
    const CategoryMatcher builder_category(L, 3);
    const CategoryMatcher target_category(L, 2);
    sim->entity_registry().for_each_army_unit(brain->index(), [&](const sim::Unit& builder) {
        if (builder.destroyed() || builder.is_dying()) {
            return;
        }
        const bool builds = (builder.is_building() && !builder.build_repairs()) ||
                            builder.has_unit_state(sim::UnitState::Building);
        if (!builds && !builder.upgrades()) {
            return;
        }
        const auto* focus = sim->entity_registry().find(builder.focus_id());
        if (!focus || focus->destroyed() || !focus->is_unit()) {
            return;
        }
        if (builder_category.matches(builder.category_bits()) &&
            target_category.matches(static_cast<const sim::Unit*>(focus)->category_bits())) {
            ++count;
        }
    });
    lua_pushnumber(L, count);
    return 1;
}

/// brain:GetAvailableFactories([position, radius]) (Moho's CAiBrain::GetAvailableFactories)
static int brain_GetAvailableFactories(lua_State* L) {
    const int args = lua_gettop(L);
    if (args < 1 || args > 3) {
        return arg_range_error(L, "brain:GetAvailableFactories()", 1, 3, args);
    }
    std::array<f32, 3> from{0, 0, 0};
    f32 radius = 0;
    if (args == 3) {
        if (!lua_istable(L, 2)) {
            return luaL_error(L, "attempt to index a %s value", lua_typename(L, lua_type(L, 2)));
        }
        for (int i = 0; i < 3; ++i) {
            from[static_cast<size_t>(i)] = static_cast<f32>(number_entry(L, 2, i + 1, "number"));
        }
        if (lua_type(L, 3) != LUA_TNUMBER) {
            return arg_type_error(L, 3, "number");
        }
        radius = static_cast<f32>(lua_tonumber(L, 3));
    }
    auto* brain = check_brain(L);
    auto* sim = get_sim(L);
    lua_newtable(L);
    if (!brain || !sim) {
        return 1;
    }
    int count = 0;
    for (const sim::Unit* factory : static_factories(*sim, *brain)) {
        if (!has_builder(L, *factory) || !is_available(L, *factory)) {
            continue;
        }
        if (radius > 0) {
            const f32 dx = from[0] - factory->position().x;
            const f32 dz = from[2] - factory->position().z;
            if (std::sqrt(dx * dx + dz * dz) > radius) {
                continue;
            }
        }
        lua_rawgeti(L, LUA_REGISTRYINDEX, factory->lua_table_ref());
        lua_rawseti(L, -2, ++count);
    }
    return 1;
}

/// brain:GetNoRushTicks() — ticks of the NoRush period still to run, 0 once
/// it is over or when the option is off (retail build conditions gate
/// transport and attack builders on it).
static int brain_GetNoRushTicks(lua_State* L) {
    auto* sim = get_sim(L);
    double remaining = 0;
    if (sim && sim->no_rush_active()) {
        remaining = (sim->no_rush_seconds() - sim->game_time()) /
                    sim::SimState::SECONDS_PER_TICK;
    }
    lua_pushnumber(L, remaining > 0 ? std::ceil(remaining) : 0);
    return 1;
}

// brain:IsOpponentAIRunning(): Moho's, not /noai and AI_RunOpponentAI (see
// SimState::run_opponent_ai). Retail's brain and platoon scripts skip their AI when it is false.
static int brain_IsOpponentAIRunning(lua_State* L) {
    const auto* sim = get_sim(L);
    lua_pushboolean(L, !sim || sim->opponent_ai_running() ? 1 : 0);
    return 1;
}

static int brain_GetFactionIndex(lua_State* L) {
    auto* brain = check_brain(L);
    lua_pushnumber(L, brain ? brain->faction() : 1);
    return 1;
}

// brain:GetArmyStartPos() -> x, z  (two numbers, not a vector: scripts do
// `local x, z = brain:GetArmyStartPos()`)
static int brain_GetArmyStartPos(lua_State* L) {
    auto* brain = check_brain(L);
    const sim::Vector3 pos = brain ? brain->start_position() : sim::Vector3{};
    lua_pushnumber(L, pos.x);
    lua_pushnumber(L, pos.z);
    return 2;
}

// The economy's rates as Moho reports them: a tick's worth (its CEconomy
// keeps each tick's income, request and use). Retail's AI multiplies them by
// 10 against per-second drains (EconomyBuildConditions), and its economy bar
// by GetSimTicksPerSecond.
static f64 per_tick(f64 per_second) {
    return per_second * sim::SimState::SECONDS_PER_TICK;
}

static int brain_GetEconomyIncome(lua_State* L) {
    auto* brain = check_brain(L);
    const char* res = luaL_checkstring(L, 2);
    lua_pushnumber(L, brain ? per_tick(brain->get_economy_income(res)) : 0.0);
    return 1;
}

static int brain_GetEconomyRequested(lua_State* L) {
    auto* brain = check_brain(L);
    const char* res = luaL_checkstring(L, 2);
    lua_pushnumber(L, brain ? per_tick(brain->get_economy_requested(res)) : 0.0);
    return 1;
}

// GetEconomyUsage = actual consumption (capped by available resources).
static int brain_GetEconomyUsage(lua_State* L) {
    auto* brain = check_brain(L);
    const char* res = luaL_checkstring(L, 2);
    lua_pushnumber(L, brain ? per_tick(brain->get_economy_usage(res)) : 0.0);
    return 1;
}

// GetEconomyTrend = income less use (Moho's mIncome - mLastUseActual).
static int brain_GetEconomyTrend(lua_State* L) {
    auto* brain = check_brain(L);
    const char* res = luaL_checkstring(L, 2);
    lua_pushnumber(L, brain ? per_tick(brain->get_economy_trend(res)) : 0.0);
    return 1;
}

static int brain_GetEconomyStored(lua_State* L) {
    auto* brain = check_brain(L);
    const char* res = luaL_checkstring(L, 2);
    lua_pushnumber(L, brain ? brain->get_economy_stored(res) : 0.0);
    return 1;
}

static int brain_GetEconomyStoredRatio(lua_State* L) {
    auto* brain = check_brain(L);
    const char* res = luaL_checkstring(L, 2);
    lua_pushnumber(L, brain ? brain->get_economy_stored_ratio(res) : 1.0);
    return 1;
}

static int brain_GiveResource(lua_State* L) {
    auto* brain = check_brain(L);
    if (!brain) return 0;
    const char* res = luaL_checkstring(L, 2);
    // Moho's cfunc_CAiBrainGiveResourceL banks it: income at the next economy, then storage.
    const f64 per_second = luaL_checknumber(L, 3) / sim::SimState::SECONDS_PER_TICK;
    if (std::strcmp(res, "ENERGY") == 0 || std::strcmp(res, "Energy") == 0) {
        brain->bank(0.0, per_second);
    } else if (std::strcmp(res, "MASS") == 0 || std::strcmp(res, "Mass") == 0) {
        brain->bank(per_second, 0.0);
    }
    return 0;
}

// brain:TakeResource(type, amount) -> taken: up to `amount` from the army's
// store, which never goes below 0 (Moho's CAiBrain::TakeResource; the Eye of
// Rhianne pays its scrying this way). A NaN amount is taken as is, as
// Moho's `request > stored ? stored : request` does.
static int brain_TakeResource(lua_State* L) {
    auto* brain = check_brain(L);
    if (!brain || lua_type(L, 2) != LUA_TSTRING || lua_type(L, 3) != LUA_TNUMBER) {
        lua_pushnumber(L, 0);
        return 1;
    }
    const char* res = lua_tostring(L, 2);
    const f64 request = lua_tonumber(L, 3);
    auto& econ = brain->economy();
    auto* store = std::strcmp(res, "ENERGY") == 0 || std::strcmp(res, "Energy") == 0 ? &econ.energy
                  : std::strcmp(res, "MASS") == 0 || std::strcmp(res, "Mass") == 0   ? &econ.mass
                                                                                     : nullptr;
    if (!store) {
        lua_pushnumber(L, 0);
        return 1;
    }
    const f32 taken = request > store->stored ? store->stored : static_cast<f32>(request);
    const f32 left = store->stored - taken;
    store->stored = left > 0.0f ? left : 0.0f;
    lua_pushnumber(L, taken);
    return 1;
}

static int brain_IsDefeated(lua_State* L) {
    auto* brain = check_brain(L);
    lua_pushboolean(L, brain ? brain->is_defeated() : 0);
    return 1;
}

static int brain_GetCurrentUnits(lua_State* L) {
    auto* brain = check_brain(L);
    auto* sim = get_sim(L);
    if (!brain || !sim) { lua_pushnumber(L, 0); return 1; }

    // Optional category filter (arg 2 — EntityCategory userdata or legacy table)
    if (is_category_arg(L, 2)) {
        const osc::lua::CategoryMatcher category(L, 2);
        i32 count = 0;
        sim->entity_registry().for_each_army_unit(brain->index(), [&](const sim::Unit& u) {
            if (!u.destroyed() && category.matches(u.category_bits())) count++;
        });
        lua_pushnumber(L, count);
    } else {
        // No category filter — return total unit count
        lua_pushnumber(L, brain->get_unit_cost_total(sim->entity_registry()));
    }
    return 1;
}

static int brain_GetBrainStatus(lua_State* L) {
    auto* brain = check_brain(L);
    if (!brain) { lua_pushstring(L, ""); return 1; }
    switch (brain->state()) {
        case sim::BrainState::InProgress: lua_pushstring(L, "InProgress"); break;
        case sim::BrainState::Victory:    lua_pushstring(L, "Victory");    break;
        case sim::BrainState::Defeat:     lua_pushstring(L, "Defeat");     break;
        case sim::BrainState::Draw:       lua_pushstring(L, "Draw");       break;
        case sim::BrainState::Recalled:   lua_pushstring(L, "Recalled");   break;
    }
    return 1;
}

static int brain_GetAllianceToArmy(lua_State* L) {
    auto* brain = check_brain(L);
    i32 other = static_cast<i32>(luaL_checknumber(L, 2)) - 1; // 1→0-based
    if (!brain) { lua_pushstring(L, "Enemy"); return 1; }
    auto alliance = brain->get_alliance(other);
    switch (alliance) {
        case sim::Alliance::Ally:    lua_pushstring(L, "Ally");    break;
        case sim::Alliance::Enemy:   lua_pushstring(L, "Enemy");   break;
        case sim::Alliance::Neutral: lua_pushstring(L, "Neutral"); break;
    }
    return 1;
}

static int brain_GetListOfUnits(lua_State* L) {
    auto* brain = check_brain(L);
    auto* sim = get_sim(L);
    if (!brain || !sim) {
        lua_newtable(L);
        return 1;
    }

    // Find the category argument by scanning for the first table arg after self.
    // FA's AIBrain Lua wrapper may insert extra args (e.g., compound category).
    // Some callers pass (self, number, ...) where the number is an army index.
    int cat_idx = 0;
    int top = lua_gettop(L);
    for (int i = 2; i <= top; i++) {
        if (is_category_arg(L, i)) {
            cat_idx = i;
            break;
        }
    }
    bool has_category = (cat_idx > 0);
    // (category, needToBeIdle[, requireBuilt = true]), faf-re cfunc_CAiBrainGetListOfUnitsL.
    const bool need_idle = has_category && lua_toboolean(L, cat_idx + 1) != 0;
    const bool need_built =
        has_category && (top < cat_idx + 2 || lua_toboolean(L, cat_idx + 2) != 0);

    const std::optional<osc::lua::CategoryMatcher> category =
        has_category ? std::optional<osc::lua::CategoryMatcher>(std::in_place, L, cat_idx)
                     : std::nullopt;

    lua_newtable(L);
    const int result = lua_gettop(L);
    int idx = 1;
    sim->entity_registry().for_each_army_unit(brain->index(), [&](const sim::Unit& unit) {
        if (unit.destroyed() || unit.lua_table_ref() < 0) return;
        if (need_built && unit.is_being_built()) return;
        if (need_idle && !unit.command_queue().empty()) return;
        if (category && !category->matches(unit.category_bits())) return;

        lua_rawgeti(L, LUA_REGISTRYINDEX, unit.lua_table_ref());
        lua_rawseti(L, result, idx++);
    });
    return 1;
}

namespace {

enum class Alliance { Neutral, Ally, Enemy };
Alliance alliance_with(const sim::SimState& sim, i32 army, i32 other) {
    if (other == army || sim.is_ally(army, other)) {
        return Alliance::Ally;
    }
    return sim.is_enemy(army, other) ? Alliance::Enemy : Alliance::Neutral;
}

bool known_to(const sim::SimState& sim, i32 army, const sim::Unit& u) {
    return u.army() == army || (army >= 0 && sim.blip_of(u, static_cast<u32>(army)));
}

/// faf-re func_GetUnitsAroundPoint's filter.
bool around_point(const sim::SimState& sim, i32 army, const sim::Unit& u,
                  std::optional<Alliance> alliance) {
    if (u.destroyed() || u.is_dying()) {
        return false;
    }
    if (alliance && alliance_with(sim, army, u.army()) != *alliance) {
        return false;
    }
    return known_to(sim, army, u);
}

/// Bitmask of army slots [0, 32) matching `alliance` relative to `brain_army`
/// (all bits set when `alliance` is nullopt). Used to prune the 16u per-army
/// targeting grid before touching individual units.
u32 alliance_army_mask(const sim::SimState& sim, i32 brain_army, std::optional<Alliance> alliance) {
    if (!alliance) return ~u32{0};
    u32 mask = 0;
    const size_t n = std::min<size_t>(sim.army_count(), sim::EntityRegistry::kTargetArmySlots);
    for (size_t a = 0; a < n; ++a) {
        if (alliance_with(sim, brain_army, static_cast<i32>(a)) == *alliance) {
            mask |= u32{1} << static_cast<u32>(a);
        }
    }
    if (*alliance == Alliance::Neutral && n < sim::EntityRegistry::kTargetArmySlots) {
        for (size_t a = n; a < sim::EntityRegistry::kTargetArmySlots; ++a) {
            if (static_cast<i32>(a) != brain_army) {
                mask |= u32{1} << static_cast<u32>(a);
            }
        }
    } else if (*alliance == Alliance::Ally && brain_army >= static_cast<i32>(n) &&
               static_cast<size_t>(brain_army) < sim::EntityRegistry::kTargetArmySlots) {
        mask |= u32{1} << static_cast<u32>(brain_army);
    }
    return mask;
}

// Moho's CAiBrain::CanBuildStructureAt with an alliance asked.
bool can_build_ignoring(const sim::SimState& sim, const sim::StructurePlacement& placement,
                        i32 army, const std::string& bp, f32 x, f32 z,
                        std::optional<Alliance> ignore) {
    if (!ignore) {
        return placement.can_build(bp, x, z);
    }
    if (!placement.location_free(bp, x, z)) {
        const sim::StructureSite skirt = sim::StructureSite::of(placement.rules(bp), x, z);
        const f32 extent = std::max(skirt.x1 - skirt.x0, skirt.z1 - skirt.z0);
        const Alliance mirrored = *ignore == Alliance::Enemy ? Alliance::Ally : Alliance::Enemy;
        if (extent > 0.0f) {
            static const sim::CategoryName kStructure{"STRUCTURE"};
            const f32 r2 = extent * extent;
            u32 mask = alliance_army_mask(sim, army, mirrored);
            if (*ignore != Alliance::Enemy) {
                mask |= alliance_army_mask(sim, army, Alliance::Neutral);
            }
            bool blocked = false;
            sim.entity_registry().for_each_unit_in_radius_for_armies(
                x, z, extent, mask, true, [&](const sim::Unit& u) {
                    const f32 dx = u.position().x - x;
                    const f32 dz = u.position().z - z;
                    if (!(dx * dx + dz * dz < r2) || !u.has_category(kStructure)) {
                        return true;
                    }
                    if (around_point(sim, army, u, mirrored) ||
                        (*ignore != Alliance::Enemy &&
                         around_point(sim, army, u, Alliance::Neutral))) {
                        blocked = true;
                        return false;
                    }
                    return true;
                });
            if (blocked) {
                return false;
            }
        }
        if (sim::structure_overlaps(sim.entity_registry(), skirt, [&](const sim::Unit& u) {
                return alliance_with(sim, army, u.army()) != *ignore;
            })) {
            return false;
        }
    }
    return placement.clear_of_reserved(bp, x, z);
}

// FindPlaceToBuild's own test of a template site: its skirt across a deposit's cells.
bool skirt_on_deposit(const sim::SimState& sim, const sim::PlacementRules& rules, f32 x, f32 z) {
    const sim::StructureSite skirt = sim::StructureSite::of(rules, x, z);
    for (const auto& d : sim.resource_deposits()) {
        const sim::DepositRect r = sim::deposit_rect(d);
        if (skirt.x1 > static_cast<f32>(r.x0) && static_cast<f32>(r.x1) > skirt.x0 &&
            skirt.z1 > static_cast<f32>(r.z0) && static_cast<f32>(r.z1) > skirt.z0) {
            return true;
        }
    }
    return false;
}

std::optional<Alliance> alliance_arg(lua_State* L, int i) {
    if (lua_type(L, i) != LUA_TSTRING) {
        return std::nullopt;
    }
    const int a = parse_enum(lua_tostring(L, i), "ALLIANCE_", kAllianceNames);
    if (a < 0) {
        luaL_error(L, "Invalid enum value %s", lua_tostring(L, i));
    }
    return static_cast<Alliance>(a);
}

} // namespace

static int brain_GetUnitsAroundPoint(lua_State* L) {
    // brain:GetUnitsAroundPoint(category, position, radius, teamIndex)
    // FA wrapper may insert armyIndex at arg 2, shifting everything by 1.
    auto* brain = check_brain(L);
    auto* sim = get_sim(L);
    if (!brain || !sim) {
        lua_newtable(L);
        return 1;
    }

    // Find category arg: first category arg after self (may be arg 2 or 3).
    int cat_arg = 0;
    for (int i = 2; i <= lua_gettop(L); i++) {
        if (is_category_userdata(L, i)) {
            cat_arg = i;
            break;
        }
    }
    if (cat_arg == 0) {
        for (int i = 2; i <= lua_gettop(L); i++) {
            if (lua_istable(L, i)) {
                cat_arg = i;
                break;
            }
        }
    }
    bool has_category = (cat_arg > 0);
    const std::optional<osc::lua::CategoryMatcher> category =
        has_category ? std::optional<osc::lua::CategoryMatcher>(std::in_place, L, cat_arg)
                     : std::nullopt;
    // Position table is next table after category
    int pos_arg = 0;
    if (cat_arg > 0) {
        for (int i = cat_arg + 1; i <= lua_gettop(L); i++) {
            if (lua_istable(L, i)) { pos_arg = i; break; }
        }
    } else {
        // No category — look for first table after any leading numbers
        for (int i = 2; i <= lua_gettop(L); i++) {
            if (lua_istable(L, i)) { pos_arg = i; break; }
        }
    }

    f32 px = 0, pz = 0;
    // Validate pos_arg is a real position (has numeric key 1), not a category tree
    if (pos_arg > 0) {
        lua_rawgeti(L, pos_arg, 1);
        bool is_position = lua_isnumber(L, -1);
        lua_pop(L, 1);
        if (!is_position) pos_arg = 0;
    }
    if (pos_arg > 0) {
        lua_rawgeti(L, pos_arg, 1);
        px = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);
        lua_rawgeti(L, pos_arg, 3);
        pz = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);
    }

    // Radius is first number after position
    int radius_arg = (pos_arg > 0) ? pos_arg + 1 : 4;
    const f32 radius = static_cast<f32>(lua_tonumber(L, radius_arg));
    const auto alliance = alliance_arg(L, radius_arg + 1);

    if (!(radius > 0.0f)) {
        lua_newtable(L);
        return 1;
    }

    // Moho's func_GetUnitsAroundPoint: live units whose centres lie strictly
    // within `radius` of (px, pz), filtered before sorting in ascending id order.
    thread_local std::vector<sim::Entity*> scratch;
    const f32 r2 = radius * radius;
    const i32 army = brain->index();
    const u32 army_mask = alliance_army_mask(*sim, army, alliance);
    sim->entity_registry().units_in_radius_for_armies_into(
        px, pz, radius, army_mask, true, scratch, [&](const sim::Entity& e) {
            const f32 dx = e.position().x - px;
            const f32 dz = e.position().z - pz;
            if (!(dx * dx + dz * dz < r2)) return false;
            const auto& unit = static_cast<const sim::Unit&>(e);
            if (unit.lua_table_ref() < 0) return false;
            if (category && !category->matches(unit.category_bits())) return false;
            return around_point(*sim, army, unit, alliance);
        });

    osc_createtable(L, static_cast<int>(scratch.size()), 0);
    const int result = lua_gettop(L);
    int idx = 1;
    for (const sim::Entity* unit : scratch) {
        lua_rawgeti(L, LUA_REGISTRYINDEX, unit->lua_table_ref());
        lua_rawseti(L, result, idx++);
    }
    return 1;
}

static int brain_GetArmyStat(lua_State* L) {
    // GetArmyStat(self, statName, defaultValue) -> { Value = n }
    auto* brain = check_brain(L);
    if (!brain) {
        lua_newtable(L);
        lua_pushstring(L, "Value"); lua_pushnumber(L, 0); lua_rawset(L, -3);
        return 1;
    }
    const char* stat_name = luaL_checkstring(L, 2);
    f64 val = brain->make_stat(stat_name);
    lua_newtable(L);
    lua_pushstring(L, "Value"); lua_pushnumber(L, val); lua_rawset(L, -3);
    return 1;
}

static int brain_SetArmyStat(lua_State* L) {
    auto* brain = check_brain(L);
    if (!brain) return 0;
    const char* stat_name = luaL_checkstring(L, 2);
    f64 value = luaL_checknumber(L, 3);
    brain->set_stat(stat_name, value);
    return 0;
}

// Moho's CAiBrain::GetBlueprintStat: SumCategory, 0 for a stat without per-blueprint counts
static int brain_GetBlueprintStat(lua_State* L) {
    auto* brain = check_brain(L);
    if (!brain) { lua_pushnumber(L, 0); return 1; }
    const char* stat_name = luaL_checkstring(L, 2);
    const auto* per_bp = brain->blueprint_stats(stat_name);
    auto* sim = get_sim(L);
    const auto* store = sim ? sim->blueprint_store() : nullptr;
    f64 total = 0.0;
    if (per_bp && is_category_arg(L, 3)) {
        if (const auto* index = sim::get_blueprint_category_index(L, store)) {
            const CategoryMatcher category(L, 3);
            for (const auto& [bp_id, value] : *per_bp) {
                if (const auto* entry = index->find(bp_id);
                    entry && category.matches(entry->bits, true)) {
                    total += value;
                }
            }
        }
    }
    lua_pushnumber(L, total);
    return 1;
}

// The unit blueprints in the category at `idx`, as Moho's EntityCategorySet holds them
static std::set<std::string> unit_blueprints_in(lua_State* L, int idx) {
    std::set<std::string> ids;
    auto* sim = get_sim(L);
    const auto* store = sim ? sim->blueprint_store() : nullptr;
    const auto* index = sim::get_blueprint_category_index(L, store);
    if (!index) {
        return ids;
    }
    const CategoryMatcher category(L, idx);
    const auto& entries = index->entries();
    for (size_t i = 0; i < index->unit_count(); ++i) {
        if (category.matches(entries[i].bits, true)) {
            ids.insert(entries[i].id);
        }
    }
    return ids;
}

static int brain_GetEconomyOverTime(lua_State* L) {
    // Returns a table with income/spending averages over time
    // For now, return current values
    auto* brain = check_brain(L);
    lua_newtable(L);
    if (brain) {
        const auto& econ = brain->economy();
        lua_pushstring(L, "MassIncome");
        lua_pushnumber(L, per_tick(econ.mass.income));
        lua_rawset(L, -3);
        lua_pushstring(L, "MassConsumed");
        lua_pushnumber(L, per_tick(econ.mass.requested));
        lua_rawset(L, -3);
        lua_pushstring(L, "EnergyIncome");
        lua_pushnumber(L, per_tick(econ.energy.income));
        lua_rawset(L, -3);
        lua_pushstring(L, "EnergyConsumed");
        lua_pushnumber(L, per_tick(econ.energy.requested));
        lua_rawset(L, -3);
    }
    return 1;
}

static int brain_SetArmyColor(lua_State* L) {
    auto* brain = check_brain(L);
    if (brain) {
        u8 r = static_cast<u8>(luaL_checknumber(L, 2));
        u8 g = static_cast<u8>(luaL_checknumber(L, 3));
        u8 b = static_cast<u8>(luaL_checknumber(L, 4));
        brain->set_color(r, g, b);
    }
    return 0;
}

// brain:ForkThread(fn, ...) — fork a sim coroutine thread
// Stack: [1]=self(brain), [2]=fn, [3..n]=extra args
// Reorder to: [1]=fn, [2]=self, [3..n]=extra args  then call fork_thread
static int brain_ForkThread(lua_State* L) {
    auto* sim = get_sim(L);
    if (!sim) { lua_pushnil(L); return 1; }
    if (lua_gettop(L) < 2 || !lua_isfunction(L, 2)) {
        lua_pushnil(L);
        return 1;
    }
    lua_pushvalue(L, 2); // copy fn to top
    lua_remove(L, 2);    // remove fn from pos 2
    lua_insert(L, 1);    // move fn from top to pos 1
    // Stack is now: [1]=fn, [2]=self(brain), [3..n]=extra args
    return sim->thread_manager().fork_thread(L);
}

// brain:GetPersonality(): the brain's personality (CAiBrain's mPersonality),
// as Moho's: lua/bindings/sim/aipersonality.cpp
static int brain_GetPersonality(lua_State* L) {
    auto* brain = check_brain(L);
    if (!brain) {
        lua_pushnil(L);
        return 1;
    }
    push_brain_personality(L, *brain);
    return 1;
}

// brain:ExecutePlan(planPath) — import the plan file, call its ExecutePlan(brain)
static int brain_ExecutePlan(lua_State* L) {
    // Stack: [1]=self(brain), [2]=planPath
    const char* plan = lua_isstring(L, 2) ? lua_tostring(L, 2) : nullptr;
    if (!plan || plan[0] == '\0') return 0;

    lua_getglobal(L, "import");
    if (!lua_isfunction(L, -1)) { lua_pop(L, 1); return 0; }
    lua_pushstring(L, plan);
    if (lua_pcall(L, 1, 1, 0) != 0) {
        spdlog::warn("ExecutePlan: import('{}') failed: {}", plan,
                     lua_tostring(L, -1) ? lua_tostring(L, -1) : "?");
        lua_pop(L, 1);
        return 0;
    }
    // Stack: [1]=brain, [2]=planPath, [-1]=module
    if (!lua_istable(L, -1)) { lua_pop(L, 1); return 0; }
    lua_pushstring(L, "ExecutePlan");
    lua_gettable(L, -2);
    if (!lua_isfunction(L, -1)) { lua_pop(L, 2); return 0; }
    lua_pushvalue(L, 1); // push brain as arg
    if (lua_pcall(L, 1, 0, 0) != 0) {
        spdlog::warn("ExecutePlan: call failed: {}",
                     lua_tostring(L, -1) ? lua_tostring(L, -1) : "?");
        lua_pop(L, 1);
    }
    lua_pop(L, 1); // pop module
    return 0;
}

// brain:EvaluatePlan(planPath) → score (number)
static int brain_EvaluatePlan(lua_State* L) {
    const char* plan = lua_isstring(L, 2) ? lua_tostring(L, 2) : nullptr;
    if (!plan || plan[0] == '\0') { lua_pushnumber(L, 0); return 1; }

    lua_getglobal(L, "import");
    if (!lua_isfunction(L, -1)) { lua_pop(L, 1); lua_pushnumber(L, 0); return 1; }
    lua_pushstring(L, plan);
    if (lua_pcall(L, 1, 1, 0) != 0) {
        lua_pop(L, 1);
        lua_pushnumber(L, 0);
        return 1;
    }
    if (!lua_istable(L, -1)) { lua_pop(L, 1); lua_pushnumber(L, 0); return 1; }
    lua_pushstring(L, "EvaluatePlan");
    lua_gettable(L, -2);
    if (!lua_isfunction(L, -1)) { lua_pop(L, 2); lua_pushnumber(L, 0); return 1; }
    lua_pushvalue(L, 1); // push brain as arg
    if (lua_pcall(L, 1, 1, 0) != 0) {
        lua_pop(L, 1);
        lua_pushnumber(L, 0);
    }
    // result is on stack (score number)
    lua_remove(L, -2); // remove module
    return 1;
}

// brain:GetStartVector3f() → {x, y, z} table
static int brain_GetStartVector3f(lua_State* L) {
    auto* brain = check_brain(L);
    osc::sim::Vector3 default_pos{0, 0, 0};
    const auto& pos = brain ? brain->start_position() : default_pos;
    lua_newtable(L);
    int tbl = lua_gettop(L);
    lua_pushnumber(L, 1);
    lua_pushnumber(L, static_cast<f64>(pos.x));
    lua_rawset(L, tbl);
    lua_pushnumber(L, 2);
    lua_pushnumber(L, static_cast<f64>(pos.y));
    lua_rawset(L, tbl);
    lua_pushnumber(L, 3);
    lua_pushnumber(L, static_cast<f64>(pos.z));
    lua_rawset(L, tbl);
    return 1;
}

// brain:GetMapWaterRatio(): the share of the map under water (M207a), which
// retail's AI weighs when it chooses naval builders.
static int brain_GetMapWaterRatio(lua_State* L) {
    auto* sim = get_sim(L);
    const auto* terrain = sim ? sim->terrain() : nullptr;
    lua_pushnumber(L, terrain ? terrain->water_ratio() : 0.0f);
    return 1;
}

// brain:SetConstantEvaluate(bool)
static int brain_SetConstantEvaluate(lua_State* L) {
    // Store on the brain's Lua table for Lua code to read
    if (lua_istable(L, 1)) {
        lua_pushstring(L, "ConstantEval");
        lua_pushboolean(L, lua_toboolean(L, 2));
        lua_rawset(L, 1);
    }
    return 0;
}

// brain:SetRepeatExecution(bool)
static int brain_SetRepeatExecution(lua_State* L) {
    if (lua_istable(L, 1)) {
        lua_pushstring(L, "RepeatExecution");
        lua_pushboolean(L, lua_toboolean(L, 2));
        lua_rawset(L, 1);
    }
    return 0;
}

// ====================================================================
// Brain threat methods
// ====================================================================

// ====================================================================
// Threat: the army's influence map (M207b, Moho's CInfluenceMap). The
// queries count what the army's intel has reported, in the map's cells;
// see sim/influence_map.hpp.
// ====================================================================

namespace {

/// A position argument's x and z (a {x, y, z} table).
sim::Vector3 threat_pos_arg(lua_State* L, int idx) {
    sim::Vector3 pos{0, 0, 0};
    if (!lua_istable(L, idx)) return pos;
    lua_rawgeti(L, idx, 1);
    pos.x = static_cast<f32>(lua_tonumber(L, -1));
    lua_pop(L, 1);
    lua_rawgeti(L, idx, 3);
    pos.z = static_cast<f32>(lua_tonumber(L, -1));
    lua_pop(L, 1);
    return pos;
}

/// The threat type named at `idx`: Overall when absent (or nil); an unknown
/// name is an error, as Moho's enum lookup makes it.
sim::ThreatType threat_type_arg(lua_State* L, int idx) {
    if (lua_gettop(L) < idx || lua_isnil(L, idx)) return sim::ThreatType::Overall;
    if (lua_type(L, idx) != LUA_TSTRING) luaL_typerror(L, idx, "string");
    sim::ThreatType type = sim::ThreatType::Overall;
    if (!sim::threat_type_from_name(lua_tostring(L, idx), type))
        luaL_error(L, "Invalid enum value '%s' for EThreatType", lua_tostring(L, idx));
    return type;
}

/// The 1-based army at `idx` as 0-based, or -1 (every army) when absent.
i32 threat_army_arg(lua_State* L, int idx, sim::SimState& sim) {
    if (lua_gettop(L) < idx || lua_isnil(L, idx)) return -1;
    const i32 army = static_cast<i32>(luaL_checknumber(L, idx));
    if (army < 1 || static_cast<size_t>(army) > sim.army_count())
        luaL_error(L, "Invalid army index %d", army);
    return army - 1;
}

} // namespace

// brain:GetThreatAtPosition(pos, rings, onMap[, type[, army]]): the threat in
// the square of cells `rings` about pos's cell, clipped to the playable area
// when onMap (Moho's fourth argument restricts to the map; it is no
// visibility check).
static int brain_GetThreatAtPosition(lua_State* L) {
    auto* brain = check_brain(L);
    auto* sim = get_sim(L);
    sim::InfluenceMap* map = brain && sim ? sim->influence_map(brain->index()) : nullptr;
    const sim::Vector3 pos = threat_pos_arg(L, 2);
    const i32 rings = static_cast<i32>(lua_tonumber(L, 3));
    const bool on_map = lua_toboolean(L, 4) != 0;
    const sim::ThreatType type = threat_type_arg(L, 5);
    if (!map) {
        lua_pushnumber(L, 0);
        return 1;
    }
    const i32 army = threat_army_arg(L, 6, *sim);
    const sim::CellRect playable = sim->playable_cells(*map);
    const i32 cell = map->cell_of(pos);
    lua_pushnumber(L, map->threat_rect(cell % map->width(), cell / map->width(), rings,
                                       on_map ? &playable : nullptr, type, army));
    return 1;
}

// brain:GetThreatsAroundPosition(pos, rings, onMap[, type[, army]]): a row
// {x, z, threat} for each cell of that square with threat, at the cell's
// centre, highest first.
static int brain_GetThreatsAroundPosition(lua_State* L) {
    auto* brain = check_brain(L);
    auto* sim = get_sim(L);
    sim::InfluenceMap* map = brain && sim ? sim->influence_map(brain->index()) : nullptr;
    const sim::Vector3 pos = threat_pos_arg(L, 2);
    const i32 rings = static_cast<i32>(lua_tonumber(L, 3));
    const bool on_map = lua_toboolean(L, 4) != 0;
    const sim::ThreatType type = threat_type_arg(L, 5);
    const i32 army = map ? threat_army_arg(L, 6, *sim) : -1; // before pushing the result
    lua_newtable(L);
    if (!map) return 1;
    const sim::CellRect playable = sim->playable_cells(*map);
    const int result = lua_gettop(L);
    int row = 1;
    for (const auto& c :
         map->threats_around(pos, rings, on_map ? &playable : nullptr, type, army)) {
        lua_newtable(L);
        lua_pushnumber(L, c.x);
        lua_rawseti(L, -2, 1);
        lua_pushnumber(L, c.z);
        lua_rawseti(L, -2, 2);
        lua_pushnumber(L, c.threat);
        lua_rawseti(L, -2, 3);
        lua_rawseti(L, result, row++);
    }
    return 1;
}

// brain:GetHighestThreatPosition(rings, onMap[, type[, army]]): the centre of
// the cell of most threat (summed over its square when rings > 0) and that
// threat; ties go to the cell nearer the army's start.
static int brain_GetHighestThreatPosition(lua_State* L) {
    auto* brain = check_brain(L);
    auto* sim = get_sim(L);
    sim::InfluenceMap* map = brain && sim ? sim->influence_map(brain->index()) : nullptr;
    const i32 rings = static_cast<i32>(lua_tonumber(L, 2));
    const bool on_map = lua_toboolean(L, 3) != 0;
    const sim::ThreatType type = threat_type_arg(L, 4);
    if (!map) {
        push_vector3(L, {0, 0, 0});
        lua_pushnumber(L, 0);
        return 2;
    }
    const i32 army = threat_army_arg(L, 5, *sim);
    const sim::CellRect playable = sim->playable_cells(*map);
    const auto best = map->highest_threat(rings, on_map ? &playable : nullptr, type, army,
                                          brain->start_position());
    push_vector3(L, {best.x, 0.0f, best.z});
    lua_pushnumber(L, best.threat);
    return 2;
}

// brain:GetThreatBetweenPositions(a, b, onMap[, type[, army]]): the threat of
// each cell on the line from a's cell to b's, summed.
static int brain_GetThreatBetweenPositions(lua_State* L) {
    auto* brain = check_brain(L);
    auto* sim = get_sim(L);
    sim::InfluenceMap* map = brain && sim ? sim->influence_map(brain->index()) : nullptr;
    const sim::Vector3 a = threat_pos_arg(L, 2);
    const sim::Vector3 b = threat_pos_arg(L, 3);
    const bool on_map = lua_toboolean(L, 4) != 0;
    const sim::ThreatType type = threat_type_arg(L, 5);
    if (!map) {
        lua_pushnumber(L, 0);
        return 1;
    }
    const i32 army = threat_army_arg(L, 6, *sim);
    const sim::CellRect playable = sim->playable_cells(*map);
    lua_pushnumber(L, map->threat_between(a, b, on_map ? &playable : nullptr, type, army));
    return 1;
}

// brain:AssignThreatAtPosition(pos, amount[, rate[, type]]): a script's
// threat in pos's cell of the army's influence map (M207b), fading by `rate`
// of itself each update (clamped to [0, 1]; 0.01 when absent).
static int brain_AssignThreatAtPosition(lua_State* L) {
    auto* brain = check_brain(L);
    auto* sim = get_sim(L);
    sim::InfluenceMap* map = brain && sim ? sim->influence_map(brain->index()) : nullptr;
    if (!map) return 0;
    const sim::Vector3 pos = threat_pos_arg(L, 2);
    const f32 amount = static_cast<f32>(luaL_checknumber(L, 3));
    // Absent, the rate is -1, which the map takes as 0.01. Given, it is
    // clamped to [0, 1] first, as Moho's binding does, so a negative one is 0:
    // threat that never fades.
    f32 rate = -1.0f;
    if (lua_gettop(L) >= 4 && !lua_isnil(L, 4))
        rate = std::clamp(static_cast<f32>(luaL_checknumber(L, 4)), 0.0f, 1.0f);
    sim::ThreatType type = sim::ThreatType::Overall;
    if (lua_gettop(L) >= 5 && !lua_isnil(L, 5)) {
        const char* name = luaL_checkstring(L, 5);
        if (!sim::threat_type_from_name(name, type))
            luaL_error(L, "Invalid enum value '%s' for EThreatType", name);
    }
    map->assign_threat(pos, type, amount, rate);
    return 0;
}

// ====================================================================
// Brain enemy & counting methods
// ====================================================================

// brain:GetCurrentEnemy() → enemy brain Lua table or nil
static int brain_GetCurrentEnemy(lua_State* L) {
    auto* brain = check_brain(L);
    auto* sim = get_sim(L);
    if (!brain || !sim || brain->current_enemy_index() < 0) {
        lua_pushnil(L);
        return 1;
    }

    auto* enemy = sim->get_army(brain->current_enemy_index());
    if (!enemy || enemy->lua_table_ref() < 0) {
        lua_pushnil(L);
        return 1;
    }

    lua_rawgeti(L, LUA_REGISTRYINDEX, enemy->lua_table_ref());
    return 1;
}

// brain:SetCurrentEnemy(other_brain_or_nil)
static int brain_SetCurrentEnemy(lua_State* L) {
    auto* brain = check_brain(L);
    if (!brain) return 0;

    if (lua_isnil(L, 2) || !lua_istable(L, 2)) {
        brain->set_current_enemy_index(-1);
        return 0;
    }

    auto* enemy = check_brain(L, 2);
    if (enemy) {
        brain->set_current_enemy_index(enemy->index());
    } else {
        brain->set_current_enemy_index(-1);
    }
    return 0;
}

// brain:GetNumUnitsAroundPoint(cat, pos, radius, team) → number
// Same arg parsing as brain_GetUnitsAroundPoint but returns count.
static int brain_GetNumUnitsAroundPoint(lua_State* L) {
    auto* brain = check_brain(L);
    auto* sim = get_sim(L);
    if (!brain || !sim) {
        lua_pushnumber(L, 0);
        return 1;
    }

    // Find category arg: first category arg after self
    int cat_arg = 0;
    for (int i = 2; i <= lua_gettop(L); i++) {
        if (is_category_userdata(L, i)) {
            cat_arg = i;
            break;
        }
    }
    if (cat_arg == 0) {
        for (int i = 2; i <= lua_gettop(L); i++) {
            if (lua_istable(L, i)) {
                cat_arg = i;
                break;
            }
        }
    }
    bool has_category = (cat_arg > 0);
    const std::optional<osc::lua::CategoryMatcher> category =
        has_category ? std::optional<osc::lua::CategoryMatcher>(std::in_place, L, cat_arg)
                     : std::nullopt;

    // Position table: next table after category
    int pos_arg = 0;
    if (cat_arg > 0) {
        for (int i = cat_arg + 1; i <= lua_gettop(L); i++) {
            if (lua_istable(L, i)) { pos_arg = i; break; }
        }
    } else {
        for (int i = 2; i <= lua_gettop(L); i++) {
            if (lua_istable(L, i)) { pos_arg = i; break; }
        }
    }

    f32 px = 0, pz = 0;
    if (pos_arg > 0) {
        lua_rawgeti(L, pos_arg, 1);
        bool is_position = lua_isnumber(L, -1);
        lua_pop(L, 1);
        if (!is_position) pos_arg = 0;
    }
    if (pos_arg > 0) {
        lua_rawgeti(L, pos_arg, 1);
        px = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);
        lua_rawgeti(L, pos_arg, 3);
        pz = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);
    }

    int radius_arg = (pos_arg > 0) ? pos_arg + 1 : 4;
    const f32 radius = static_cast<f32>(lua_tonumber(L, radius_arg));
    const auto alliance = alliance_arg(L, radius_arg + 1);

    int count = 0;
    // faf-re func_EntitiesAroundPoint: as GetUnitsAroundPoint, centres
    // strictly within the radius; zero allocation and zero sort.
    if (radius > 0.0f) {
        const f32 r2 = radius * radius;
        const i32 army = brain->index();
        const u32 army_mask = alliance_army_mask(*sim, army, alliance);
        sim->entity_registry().for_each_unit_in_radius_for_armies(
            px, pz, radius, army_mask, true, [&](const sim::Unit& unit) {
                const f32 dx = unit.position().x - px;
                const f32 dz = unit.position().z - pz;
                if (dx * dx + dz * dz < r2 && unit.lua_table_ref() >= 0 &&
                    (!category || category->matches(unit.category_bits())) &&
                    around_point(*sim, army, unit, alliance)) {
                    ++count;
                }
                return true;
            });
    }

    lua_pushnumber(L, count);
    return 1;
}

// brain:GetPlatoonsList() → table of platoon Lua tables
static int brain_GetPlatoonsList(lua_State* L) {
    auto* brain = check_brain(L);
    if (!brain) {
        lua_newtable(L);
        return 1;
    }

    const auto& live = brain->live_platoons();
    osc_createtable(L, static_cast<int>(live.size()), 0);
    const int result = lua_gettop(L);
    int idx = 1;
    for (auto* p : live) {
        if (!p || p->destroyed() || p->lua_table_ref() < 0) continue;
        lua_rawgeti(L, LUA_REGISTRYINDEX, p->lua_table_ref());
        lua_rawseti(L, result, idx++);
    }
    return 1;
}

static sim::StructurePlacement placement_for(lua_State* L, const sim::SimState& sim, i32 army,
                                             bool scheduled = false, u32 moving = 0) {
    return sim::StructurePlacement(
        sim, army,
        [L, &sim](const std::string& bp_id) { return sim::structure_rules(L, sim, bp_id); },
        scheduled, moving);
}

// Builder types whose FindPlaceToBuild answer is a deposit, not a template
// point (AIBuildStructures.IsResource).
static bool is_resource_builder_type(const std::string& type) {
    return type == "Resource" || type == "T1Resource" || type == "T2Resource" ||
           type == "T3Resource" || type == "T1HydroCarbon";
}

// brain:FindPlaceToBuild(type, structureName, buildingTypes, relative, builder,
//     optIgnoreAlliance, optOverridePosX, optOverridePosZ, optIgnoreThreatOver)
//   -> {x, z, 0}, the template's own entry, or nil
// Moho's semantics (FAF engine notes, engine/Sim/CAiBrain.lua): the start
// location is the override if both coordinates are given, else the army
// start; the target is the override, else the builder's position.
// - Resource types: the middle of the cells of the buildable deposit nearest
//   the start location (mass, or hydrocarbon for a hydrocarbon structure).
// - Others: among the template points listed for `type` in buildingTypes
//   ({{types...}, {x, z, 0}, ...} groups) where the structure fits -- offset
//   by the start location when `relative` -- the one nearest the target, its
//   skirt off every deposit's cells.
// The answer is relative to the start location when `relative`: callers add
// their own reference point. With optIgnoreThreatOver above 0, a site whose
// cell of the army's influence map holds that much AntiSurface threat or more
// is passed over (M207b). Each site is asked of CanBuildStructureAt with
// optIgnoreAlliance.
static int brain_FindPlaceToBuild(lua_State* L) {
    const int args = lua_gettop(L);
    if (args < 6 || args > 10) {
        return arg_range_error(L,
                               "brain:FindPlaceToBuild(type, structureName, buildingTypes, "
                               "relative, builder, optIgnoreAlliance, optOverridePosX, "
                               "optOverridePosZ, optIgnoreThreatOver)",
                               6, 10, args);
    }
    if (lua_type(L, 2) != LUA_TSTRING) {
        return luaL_error(L, "Invalid Type name passed in");
    }
    if (lua_type(L, 3) != LUA_TSTRING) {
        return luaL_error(L, "Invalid Structure name passed in");
    }
    if (!lua_istable(L, 4)) {
        return luaL_error(L, "Invalid buildingTypes passed in. Not a lua table!");
    }
    auto* brain = check_brain(L);
    auto* sim = get_sim(L);
    if (!brain || !sim) {
        lua_pushnil(L);
        return 1;
    }
    const std::string type = lua_tostring(L, 2);
    const std::string structure = lua_tostring(L, 3);
    const bool relative = arg_boolean(L, 5);

    f32 start_x = brain->start_position().x;
    f32 start_z = brain->start_position().z;
    f32 target_x = start_x, target_z = start_z, target_y2 = 0;
    if (!lua_isnil(L, 6)) {
        const sim::Entity* builder = check_entity(L, 6);
        if (!builder) {
            return luaL_error(L, "Expected a game object. (Did you call with '.' instead of ':'?)");
        }
        if (!builder->destroyed()) {
            target_x = builder->position().x;
            target_z = builder->position().z;
            target_y2 = builder->position().y * builder->position().y;
        }
    }
    const std::optional<Alliance> ignore = alliance_arg(L, 7);
    if (args >= 9 && !lua_isnil(L, 8) && !lua_isnil(L, 9)) {
        for (int i = 8; i <= 9; ++i) {
            if (lua_type(L, i) != LUA_TNUMBER) {
                return arg_type_error(L, i, "number");
            }
        }
        start_x = static_cast<f32>(lua_tonumber(L, 8));
        start_z = static_cast<f32>(lua_tonumber(L, 9));
        target_x = start_x;
        target_z = start_z;
        target_y2 = 0;
    }
    i32 threat_over = 0;
    if (args >= 10 && !lua_isnil(L, 10)) {
        if (lua_type(L, 10) != LUA_TNUMBER) {
            return arg_type_error(L, 10, "integer");
        }
        threat_over = static_cast<i32>(lua_tonumber(L, 10));
    }

    sim::drop_stale_build_reservations(*sim, *brain);
    const auto placement = placement_for(L, *sim, brain->index());
    const sim::InfluenceMap* threat_map =
        threat_over > 0 ? sim->influence_map(brain->index()) : nullptr;
    const sim::CellRect playable = threat_map ? sim->playable_cells(*threat_map) : sim::CellRect{};
    auto threatened = [&](f32 world_x, f32 world_z) {
        if (!threat_map) return false;
        const i32 cell = threat_map->cell_of({world_x, 0.0f, world_z});
        return threat_map->threat_rect(cell % threat_map->width(), cell / threat_map->width(), 0,
                                       &playable, sim::ThreatType::AntiSurface,
                                       -1) >= static_cast<f32>(threat_over);
    };
    const auto free = [&](f32 world_x, f32 world_z) {
        return can_build_ignoring(*sim, placement, brain->index(), structure, world_x, world_z,
                                  ignore);
    };

    if (is_resource_builder_type(type)) {
        const auto want = placement.rules(structure).deposit ==
                                  sim::PlacementRules::Deposit::Hydrocarbon
                              ? sim::ResourceDeposit::Hydrocarbon
                              : sim::ResourceDeposit::Mass;
        struct Candidate {
            f32 x, z, distance_sq;
        };
        std::vector<Candidate> candidates;
        for (const auto& d : sim->resource_deposits()) {
            if (d.type != want) {
                continue;
            }
            const sim::DepositRect r = sim::deposit_rect(d);
            const f32 cx = static_cast<f32>(r.x0 + r.x1) * 0.5f;
            const f32 cz = static_cast<f32>(r.z0 + r.z1) * 0.5f;
            const f32 dx = start_x - cx;
            const f32 dz = start_z - cz;
            candidates.push_back({cx, cz, dx * dx + dz * dz});
        }
        moho_sort::sort(
            candidates.data(), candidates.data() + candidates.size(),
            [](const Candidate& a, const Candidate& b) { return a.distance_sq < b.distance_sq; });
        for (const auto& c : candidates) {
            if (threatened(c.x, c.z) || !free(c.x, c.z)) {
                continue;
            }
            lua_newtable(L);
            lua_pushnumber(L, relative ? c.x - start_x : c.x);
            lua_rawseti(L, -2, 1);
            lua_pushnumber(L, relative ? c.z - start_z : c.z);
            lua_rawseti(L, -2, 2);
            lua_pushnumber(L, 0);
            lua_rawseti(L, -2, 3);
            return 1;
        }
        lua_pushnil(L);
        return 1;
    }

    const auto not_indexable = [L](int idx) {
        return luaL_error(L, "attempt to index a %s value", lua_typename(L, lua_type(L, idx)));
    };
    const auto number_at = [L](int idx) {
        if (lua_type(L, idx) != LUA_TNUMBER) {
            luaL_error(L, "attempt to get as number a %s value", lua_typename(L, lua_type(L, idx)));
        }
        return static_cast<f32>(lua_tonumber(L, idx));
    };
    int best_group = 0;
    int best_entry = 0;
    f32 best_d2 = std::numeric_limits<f32>::infinity();
    const int groups = luaL_getn(L, 4);
    for (int g = 1; g <= groups; ++g) {
        lua_rawgeti(L, 4, g);
        const int group = lua_gettop(L);
        if (!lua_istable(L, group)) {
            return not_indexable(group);
        }
        lua_rawgeti(L, group, 1);
        if (!lua_istable(L, -1)) {
            return luaL_error(L, "Error parsing building types. Missing type match lua table!");
        }
        bool listed = false;
        const int names = luaL_getn(L, -1);
        for (int t = 1; t <= names && !listed; ++t) {
            lua_rawgeti(L, -1, t);
            if (lua_type(L, -1) != LUA_TSTRING) {
                return luaL_error(L, "attempt to get as string a %s value",
                                  lua_typename(L, lua_type(L, -1)));
            }
            listed = same_name(lua_tostring(L, -1), type);
            lua_pop(L, 1);
        }
        lua_pop(L, 1);
        const int entries = listed ? luaL_getn(L, group) : 0;
        for (int i = 2; i <= entries; ++i) {
            lua_rawgeti(L, group, i);
            if (!lua_istable(L, -1)) {
                return not_indexable(-1);
            }
            lua_rawgeti(L, -1, 1);
            const f32 px = number_at(-1);
            lua_rawgeti(L, -2, 2);
            const f32 pz = number_at(-1);
            lua_pop(L, 3);
            const f32 wx = relative ? px + start_x : px;
            const f32 wz = relative ? pz + start_z : pz;
            const f32 d2 =
                (wx - target_x) * (wx - target_x) + (wz - target_z) * (wz - target_z) + target_y2;
            if (!(best_d2 > d2)) {
                continue;
            }
            if (!free(wx, wz) || skirt_on_deposit(*sim, placement.rules(structure), wx, wz) ||
                threatened(wx, wz)) {
                continue;
            }
            best_group = g;
            best_entry = i;
            best_d2 = d2;
        }
        lua_settop(L, group - 1);
    }
    if (best_group == 0) {
        lua_pushnil(L);
        return 1;
    }
    lua_rawgeti(L, 4, best_group);
    lua_rawgeti(L, -1, best_entry);
    // Normalize 2-element {x, z} mod template entries to {x, z, 0} so callers
    // indexing [3] (e.g. FAF aiutilities.lua:3526) never hit nil arithmetic.
    lua_rawgeti(L, -1, 3);
    const bool has_third = !lua_isnil(L, -1);
    lua_pop(L, 1);
    if (!has_third) {
        lua_rawgeti(L, -1, 1);
        const lua_Number rx = lua_tonumber(L, -1);
        lua_rawgeti(L, -2, 2);
        const lua_Number rz = lua_tonumber(L, -1);
        lua_pop(L, 2);
        lua_newtable(L);
        lua_pushnumber(L, rx);
        lua_rawseti(L, -2, 1);
        lua_pushnumber(L, rz);
        lua_rawseti(L, -2, 2);
        lua_pushnumber(L, 0);
        lua_rawseti(L, -2, 3);
    }
    return 1;
}

// brain:BuildStructure(unit, whatToBuild, {x, z, angle}[, relative]) -> its last argument
// (faf-re cfunc_CAiBrainBuildStructureL, func_OrderBuildStructure)
static int brain_BuildStructure(lua_State* L) {
    const int args = lua_gettop(L);
    if (!lua_istable(L, 2)) {
        spdlog::debug("brain_BuildStructure: arg2 not table");
        return 0;
    }
    auto* e = static_cast<sim::Entity*>(osc_rawget_cobject(L, 2));
    if (!e || !e->is_unit() || e->destroyed()) {
        spdlog::debug("brain_BuildStructure: no valid unit");
        return 0;
    }
    auto* unit = static_cast<sim::Unit*>(e);

    const char* bp_id = luaL_checkstring(L, 3);

    sim::Vector3 pos;
    f32 angle = 0.0f;
    if (lua_istable(L, 4)) {
        lua_rawgeti(L, 4, 1);
        pos.x = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);
        lua_rawgeti(L, 4, 2);
        pos.z = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);
        lua_rawgeti(L, 4, 3);
        angle = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);
    }

    auto* brain = check_brain(L);
    auto* sim = get_sim(L);
    if (lua_toboolean(L, 5) && brain) {
        pos.x += brain->start_position().x;
        pos.z += brain->start_position().z;
    }

    std::optional<std::pair<f32, f32>> site{{pos.x, pos.z}};
    if (sim) {
        const sim::ArmyBrain* own = sim->army_at(static_cast<size_t>(std::max(unit->army(), 0)));
        site = sim::try_build_structure_at(*sim, placement_for(L, *sim, unit->army()), bp_id, pos.x,
                                           pos.z, own && own->use_whole_map());
    }
    u32 ordered = 0;
    if (site && sim::blueprint_can_build(L, unit->blueprint_id(), bp_id)) {
        sim::UnitCommand cmd;
        cmd.type = sim::CommandType::BuildMobile;
        cmd.target_pos = {site->first, 0.0f, site->second};
        cmd.blueprint_id = bp_id;
        cmd.has_facing = true;
        cmd.facing = angle;
        if (sim) {
            sim->number_command(cmd);
            ordered = cmd.command_id;
        }
        unit->push_command(cmd, false);
    }
    if (brain) {
        brain->build_reservations()[{static_cast<i32>(pos.x), static_cast<i32>(pos.z)}] = {
            unit->entity_id(), ordered};
    }
    lua_settop(L, args);
    return 1;
}

// brain:BuildUnit(builder, blueprintId, count) -> its last argument
// (Moho's cfunc_CAiBrainBuildUnitL)
static int brain_BuildUnit(lua_State* L) {
    const int args = lua_gettop(L);
    if (args != 4) {
        return arg_count_error(L, "brain:BuildUnit()", 4, args);
    }
    if (lua_type(L, 3) != LUA_TSTRING) {
        return 1;
    }
    if (lua_type(L, 4) != LUA_TNUMBER) {
        return luaL_error(L, "attempt to get as int a %s value", lua_typename(L, lua_type(L, 4)));
    }
    auto* sim = get_sim(L);
    if (const sim::Unit* builder = sim ? held_unit(L, *sim, 2) : nullptr) {
        order_factory_builds(L, *sim, *builder, lua_tostring(L, 3),
                             static_cast<int>(lua_tonumber(L, 4)));
    }
    return 1;
}

// brain:CanBuildPlatoon(template[, factories]) (Moho's cfunc_CAiBrainCanBuildPlatoonL)
static int brain_CanBuildPlatoon(lua_State* L) {
    const int args = lua_gettop(L);
    if (args < 2 || args > 3) {
        return arg_range_error(L, "brain:CanBuildPlatoon()", 2, 3, args);
    }
    auto* brain = check_brain(L);
    auto* sim = get_sim(L);
    if (!brain || !sim || !lua_istable(L, 2)) {
        lua_pushnil(L);
        return 1;
    }
    std::vector<sim::Unit*> candidates;
    if (args == 3) {
        if (!lua_istable(L, 3)) {
            return luaL_error(L, "Suggested factory list is not a table!");
        }
        const int count = luaL_getn(L, 3);
        for (int i = 1; i <= count; ++i) {
            if (sim::Unit* unit = unit_entry(L, *sim, 3, i)) {
                candidates.push_back(unit);
            }
        }
        if (candidates.empty()) {
            lua_pushnil(L);
            return 1;
        }
    }
    lua_newtable(L);
    const int chosen = lua_gettop(L);
    int chosen_count = 0;
    const int rows = luaL_getn(L, 2);
    for (int i = 1; i <= rows; ++i) {
        lua_rawgeti(L, 2, i);
        if (lua_istable(L, -1)) {
            const std::string name = string_entry(L, lua_gettop(L), 1);
            const sim::Unit* factory = find_available_factory(L, *sim, *brain, candidates, name);
            if (!factory) {
                lua_pushnil(L);
                return 1;
            }
            lua_rawgeti(L, LUA_REGISTRYINDEX, factory->lua_table_ref());
            lua_rawseti(L, chosen, ++chosen_count);
        }
        lua_pop(L, 1);
    }
    return 1;
}

// brain:BuildPlatoon(template, factories, count)
// template = {name, plan, {bp_id, min, max, squad, formation}, ...}
// factories = {factory1, ...}
// count = multiplier for how many of each unit to build
// Returns: nil (fire-and-forget)
static int brain_BuildPlatoon(lua_State* L) {
    auto* brain = check_brain(L);
    if (!brain || !lua_istable(L, 2) || !lua_istable(L, 3)) return 0;

    int tmpl = 2;
    int facs = 3;
    int count = lua_isnumber(L, 4) ? static_cast<int>(lua_tonumber(L, 4)) : 1;
    if (count < 1) count = 1;

    // Collect factory Unit* pointers
    std::vector<sim::Unit*> factories;
    for (int f = 1;; f++) {
        lua_rawgeti(L, facs, f);
        if (lua_isnil(L, -1)) { lua_pop(L, 1); break; }
        auto* e = static_cast<sim::Entity*>(osc_rawget_cobject(L, -1));
        lua_pop(L, 1); // factory table
        if (e && e->is_unit() && !e->destroyed())
            factories.push_back(static_cast<sim::Unit*>(e));
    }

    if (factories.empty()) return 0;

    // Iterate template sub-tables starting at index 3
    for (int i = 3; ; i++) {
        lua_rawgeti(L, tmpl, i);
        if (lua_isnil(L, -1)) { lua_pop(L, 1); break; }
        if (!lua_istable(L, -1)) { lua_pop(L, 1); continue; }
        int sub = lua_gettop(L);

        // sub[1] = blueprint ID
        lua_rawgeti(L, sub, 1);
        if (!lua_isstring(L, -1)) { lua_pop(L, 2); continue; }
        std::string bp_id = lua_tostring(L, -1);
        lua_pop(L, 1);

        // sub[2] = min count
        lua_rawgeti(L, sub, 2);
        int num = lua_isnumber(L, -1)
                      ? static_cast<int>(lua_tonumber(L, -1)) * count
                      : count;
        lua_pop(L, 1);

        lua_pop(L, 1); // sub

        // Distribute build commands across factories (round-robin)
        auto* factory = factories[(i - 3) % factories.size()];
        for (int n = 0; n < num; n++) {
            sim::UnitCommand cmd;
            cmd.type = sim::CommandType::BuildFactory;
            cmd.blueprint_id = bp_id;
            if (auto* sim = get_sim(L)) {
                sim->number_command(cmd);
            }
            factory->push_command(cmd, false);
        }
    }

    return 0;
}

// brain:DecideWhatToBuild(builder, type, buildingTypes) (Moho's cfunc_CAiBrainDecideWhatToBuildL)
static int brain_DecideWhatToBuild(lua_State* L) {
    const int args = lua_gettop(L);
    if (args != 4) {
        return arg_count_error(L, "brain:DecideWhatToBuild(builder, type, buildingTypes)", 4, args);
    }
    const char* type = lua_tostring(L, 3);
    if (!type) {
        return arg_type_error(L, 3, "string");
    }
    auto* sim = get_sim(L);
    const sim::Unit* builder = sim ? held_unit(L, *sim, 2) : nullptr;
    if (!builder || builder->destroyed() || !lua_istable(L, 4)) {
        lua_pushnil(L);
        return 1;
    }
    const int groups = luaL_getn(L, 4);
    for (int g = 1; g <= groups; ++g) {
        lua_rawgeti(L, 4, g);
        const int group = lua_gettop(L);
        if (!lua_istable(L, group)) {
            return luaL_error(L, "attempt to index a %s value",
                              lua_typename(L, lua_type(L, group)));
        }
        const int entries = same_name(string_entry(L, group, 1), type) ? luaL_getn(L, group) : 0;
        for (int i = 2; i <= entries; ++i) {
            const auto* blueprint = unit_blueprint(*sim, string_entry(L, group, i));
            if (blueprint && can_build(L, *sim, *builder, *blueprint)) {
                lua_rawgeti(L, group, i);
                return 1;
            }
        }
        lua_pop(L, 1);
    }
    lua_pushnil(L);
    return 1;
}

// brain:FindUpgradeBP(unitBpId, upgradeTemplate)
// upgradeTemplate = array of {fromBP, toBP} pairs.  Returns toBP when
// fromBP matches unitBpId, or nil if no match.
static int brain_FindUpgradeBP(lua_State* L) {
    const char* unit_bp = luaL_checkstring(L, 2);
    if (!lua_istable(L, 3)) { lua_pushnil(L); return 1; }

    int len = luaL_getn(L, 3);
    for (int i = 1; i <= len; i++) {
        lua_rawgeti(L, 3, i); // pair table
        if (lua_istable(L, -1)) {
            lua_rawgeti(L, -1, 1); // fromBP
            const char* from = lua_tostring(L, -1);
            if (from && std::strcmp(from, unit_bp) == 0) {
                lua_pop(L, 1); // pop fromBP
                lua_rawgeti(L, -1, 2); // toBP
                lua_remove(L, -2); // remove pair table
                return 1;
            }
            lua_pop(L, 1); // pop fromBP
        }
        lua_pop(L, 1); // pop pair table
    }
    lua_pushnil(L);
    return 1;
}

// brain:GetUnitBlueprint(bpId) — the blueprint table, or nil
static int brain_GetUnitBlueprint(lua_State* L) {
    if (!blueprints::push_blueprint(L, luaL_checkstring(L, 2))) lua_pushnil(L);
    return 1;
}

// ====================================================================
// Brain platoon methods
// ====================================================================

static int brain_MakePlatoon(lua_State* L) {
    auto* brain = check_brain(L);
    auto* sim = get_sim(L);
    if (!brain || !sim) { lua_pushnil(L); return 1; }

    const char* name = lua_isstring(L, 2) ? lua_tostring(L, 2) : "";
    const char* plan = lua_isstring(L, 3) ? lua_tostring(L, 3) : "";

    auto* platoon = brain->create_platoon(name);
    platoon->set_plan_name(plan);

    // Create Lua table: { _c_object = lightuserdata(Platoon*) }
    osc_createtable(L, 0, 2);
    int plat_tbl = lua_gettop(L);

    sim::push_key(L, sim::LuaKey::CObject);
    lua_pushlightuserdata(L, platoon);
    lua_rawset(L, plat_tbl);

    // Set PlanName on the Lua table
    lua_pushstring(L, "PlanName");
    lua_pushstring(L, plan);
    lua_rawset(L, plat_tbl);

    // Set metatable: try __platoon_class, fallback to __osc_platoon_mt
    lua_pushstring(L, "__platoon_class");
    lua_rawget(L, LUA_REGISTRYINDEX);
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        // Build cached metatable from moho.platoon_methods
        lua_pushstring(L, "__osc_platoon_mt");
        lua_rawget(L, LUA_REGISTRYINDEX);
        if (!lua_istable(L, -1)) {
            lua_pop(L, 1);
            // Create it: { __index = methods_table }
            lua_newtable(L); // metatable
            lua_pushstring(L, "__index");
            // Get moho.platoon_methods
            lua_pushstring(L, "moho");
            lua_rawget(L, LUA_GLOBALSINDEX);
            if (lua_istable(L, -1)) {
                lua_pushstring(L, "platoon_methods");
                lua_rawget(L, -2);
                lua_remove(L, -2); // remove moho table
            } else {
                lua_pop(L, 1);     // pop the non-table
                lua_pushnil(L);    // explicit nil — no methods
            }
            lua_settable(L, -3); // metatable.__index = platoon_methods
            // Cache it
            lua_pushstring(L, "__osc_platoon_mt");
            lua_pushvalue(L, -2);
            lua_rawset(L, LUA_REGISTRYINDEX);
        }
    }
    lua_setmetatable(L, plat_tbl);

    // Store lua_table_ref
    lua_pushvalue(L, plat_tbl);
    platoon->set_lua_table_ref(luaL_ref(L, LUA_REGISTRYINDEX));

    // Call OnCreate(self, plan) if method exists
    lua_pushstring(L, "OnCreate");
    lua_gettable(L, plat_tbl);
    if (lua_isfunction(L, -1)) {
        lua_pushvalue(L, plat_tbl); // self
        lua_pushstring(L, plan);
        if (lua_pcall(L, 2, 0, 0) != 0) {
            spdlog::warn("Platoon OnCreate error: {}", lua_tostring(L, -1));
            lua_pop(L, 1);
        }
    } else {
        lua_pop(L, 1);
    }

    spdlog::debug("MakePlatoon: id={} army={} name='{}' plan='{}'", platoon->platoon_id(),
                  brain->index(), name, plan);

    // Return the Lua table
    lua_pushvalue(L, plat_tbl);
    return 1;
}

static int brain_AssignUnitsToPlatoon(lua_State* L) {
    auto* platoon = check_platoon(L, 2);
    if (!platoon) return 0;

    const char* squad = lua_isstring(L, 4) ? lua_tostring(L, 4) : "Unassigned";
    const std::string formation = lua_type(L, 5) == LUA_TSTRING ? lua_tostring(L, 5) : "";

    // Iterate units table (arg 3)
    if (!lua_istable(L, 3)) return 0;
    int units_tbl = 3;
    int n = luaL_getn(L, units_tbl);
    auto* owner = check_brain(L);

    for (int i = 1; i <= n; i++) {
        lua_rawgeti(L, units_tbl, i);
        int unit_tbl = lua_gettop(L);

        auto* e = static_cast<sim::Entity*>(osc_rawget_cobject(L, unit_tbl));

        if (e && e->is_unit() && !e->destroyed()) {
            // A unit is in exactly one platoon (the pool when in no other):
            // assigning moves it.
            if (owner) {
                owner->remove_unit_from_other_platoons(e->entity_id(), platoon);
            }
            platoon->add_unit(e->entity_id());
            platoon->set_unit_squad(e->entity_id(), squad);
            platoon->set_unit_formation(e->entity_id(), formation);

            // Set unit_lua_table.PlatoonHandle = platoon_lua_table
            lua_pushstring(L, "PlatoonHandle");
            lua_pushvalue(L, 2); // platoon Lua table
            lua_rawset(L, unit_tbl);
        }
        lua_pop(L, 1); // pop unit_tbl
    }

    // Call platoon:OnUnitsAddedToPlatoon() if it exists
    if (platoon->lua_table_ref() >= 0) {
        lua_rawgeti(L, LUA_REGISTRYINDEX, platoon->lua_table_ref());
        int ptbl = lua_gettop(L);
        lua_pushstring(L, "OnUnitsAddedToPlatoon");
        lua_gettable(L, ptbl);
        if (lua_isfunction(L, -1)) {
            lua_pushvalue(L, ptbl);
            if (lua_pcall(L, 1, 0, 0) != 0) {
                spdlog::warn("OnUnitsAddedToPlatoon error: {}",
                             lua_tostring(L, -1));
                lua_pop(L, 1);
            }
        } else {
            lua_pop(L, 1);
        }
        lua_pop(L, 1); // ptbl
    }

    return 0;
}

static int brain_PlatoonExists(lua_State* L) {
    // FA semantics: true if platoon is valid and not destroyed.
    // check_platoon returns nullptr for destroyed or nil platoons.
    // Empty platoons (no units yet) are still considered existing.
    auto* platoon = check_platoon(L, 2);
    lua_pushboolean(L, platoon ? 1 : 0);
    return 1;
}

// brain:DisbandPlatoon(platoon): destroy the platoon but not its units,
// which go back to the army pool. The pool itself ("ArmyPool") is the
// engine's and holds every unit not in another platoon: disbanding it is a
// no-op. (Retail PlatoonDisband reaches it when an idle engineer's
// PlatoonHandle is the pool; FAF later added a script guard for the same.)
static int brain_DisbandPlatoon(lua_State* L) {
    auto* platoon = check_platoon(L, 2);
    if (!platoon || platoon->is_army_pool()) return 0;

    auto* sim = get_sim(L);

    // Units return to the pool.
    if (auto* owner = check_brain(L); owner && sim) {
        if (auto* pool = owner->find_platoon_by_name("ArmyPool"); pool && pool != platoon) {
            for (sim::EntityId id : platoon->unit_ids()) {
                auto* e = sim->entity_registry().find(id);
                if (e && !e->destroyed() && !pool->has_unit(id)) pool->add_unit(id);
            }
        }
    }

    // Clear PlatoonHandle on all units
    if (sim) {
        for (sim::EntityId id : platoon->unit_ids()) {
            auto* e = sim->entity_registry().find(id);
            if (e && !e->destroyed() && e->lua_table_ref() >= 0) {
                lua_rawgeti(L, LUA_REGISTRYINDEX, e->lua_table_ref());
                lua_pushstring(L, "PlatoonHandle");
                lua_pushnil(L);
                lua_rawset(L, -3);
                lua_pop(L, 1);
            }
        }
    }

    // Call platoon:OnDestroy() if exists
    if (platoon->lua_table_ref() >= 0) {
        lua_rawgeti(L, LUA_REGISTRYINDEX, platoon->lua_table_ref());
        int ptbl = lua_gettop(L);
        lua_pushstring(L, "OnDestroy");
        lua_gettable(L, ptbl);
        if (lua_isfunction(L, -1)) {
            lua_pushvalue(L, ptbl);
            if (lua_pcall(L, 1, 0, 0) != 0) {
                spdlog::warn("Platoon OnDestroy error: {}", lua_tostring(L, -1));
                lua_pop(L, 1);
            }
        } else {
            lua_pop(L, 1);
        }
        lua_pop(L, 1);
    }

    // Null out _c_object on the platoon Lua table
    if (lua_istable(L, 2)) {
        sim::push_key(L, sim::LuaKey::CObject);
        lua_pushnil(L);
        lua_rawset(L, 2);
    }

    // Unref and destroy
    if (platoon->lua_table_ref() >= 0) {
        luaL_unref(L, LUA_REGISTRYINDEX, platoon->lua_table_ref());
        platoon->set_lua_table_ref(-2);
    }

    auto* brain = check_brain(L);
    if (brain) brain->destroy_platoon(platoon);

    return 0;
}

static int brain_GetPlatoonUniquelyNamed(lua_State* L) {
    auto* brain = check_brain(L);
    if (!brain) { lua_pushnil(L); return 1; }

    const char* name = luaL_checkstring(L, 2);
    auto* platoon = brain->find_platoon_by_name(name);

    if (platoon && platoon->lua_table_ref() >= 0) {
        lua_rawgeti(L, LUA_REGISTRYINDEX, platoon->lua_table_ref());
    } else {
        lua_pushnil(L);
    }
    return 1;
}

// brain:CanBuildStructureAt(bp_id, position) -> bool
// position is a vector {x, y, z} (scripts pass {loc[1], 0, loc[2]}).
static int brain_CanBuildStructureAt(lua_State* L) {
    auto* brain = check_brain(L);
    auto* sim = get_sim(L);
    if (!brain || !sim || lua_type(L, 2) != LUA_TSTRING || !lua_istable(L, 3)) {
        lua_pushboolean(L, 0);
        return 1;
    }
    lua_rawgeti(L, 3, 1);
    lua_rawgeti(L, 3, 3);
    const f32 x = static_cast<f32>(lua_tonumber(L, -2));
    const f32 z = static_cast<f32>(lua_tonumber(L, -1));
    lua_pop(L, 2);
    sim::drop_stale_build_reservations(*sim, *brain);
    const auto placement = placement_for(L, *sim, brain->index());
    lua_pushboolean(L, placement.can_build(lua_tostring(L, 2), x, z) ? 1 : 0);
    return 1;
}

/// A blueprint id as Moho names blueprints: lowercase (retail's
/// aibrain.lua writes 'UEB1103'; the blueprint tables are keyed lowercase).
static std::string blueprint_name(const char* id) {
    std::string out = id;
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

// Make a unit for the brain's army as a script's CreateUnitHPR does (its
// full creation path), facing north; its table on the stack, or nil.
static void create_brain_unit(lua_State* L, const sim::ArmyBrain& brain, const std::string& bp,
                              f32 x, f32 y, f32 z) {
    lua_pushstring(L, "CreateUnitHPR");
    lua_rawget(L, LUA_GLOBALSINDEX);
    if (!lua_isfunction(L, -1)) {
        lua_pop(L, 1);
        lua_pushnil(L);
        return;
    }
    lua_pushstring(L, bp.c_str());
    lua_pushnumber(L, brain.index() + 1);
    lua_pushnumber(L, x);
    lua_pushnumber(L, y);
    lua_pushnumber(L, z);
    lua_pushnumber(L, 0);
    lua_pushnumber(L, 0);
    lua_pushnumber(L, 0);
    if (lua_pcall(L, 8, 1, 0) != 0) {
        spdlog::warn("creating {} for army {}: {}", bp, brain.index(), lua_tostring(L, -1));
        lua_pop(L, 1);
        lua_pushnil(L);
    }
}

bool can_build_structure(lua_State* L, const sim::SimState& sim, int army, const std::string& bp_id,
                         f32 x, f32 z, u32 moving) {
    return placement_for(L, sim, army, true, moving).can_build(bp_id, x, z);
}

// brain:CreateResourceBuildingNearest(bp, x, z) -> unit or nil: the
// resource building on the free deposit of its kind nearest (x, z) -- a
// hydrocarbon plant's on hydrocarbon, anything else's on mass (Moho's
// CAiBrain::CreateResourceBuildingNearest; the lobby's prebuilt units).
static int brain_CreateResourceBuildingNearest(lua_State* L) {
    auto* brain = check_brain(L);
    auto* sim = get_sim(L);
    if (!brain || !sim || lua_type(L, 2) != LUA_TSTRING || lua_type(L, 3) != LUA_TNUMBER ||
        lua_type(L, 4) != LUA_TNUMBER) {
        lua_pushnil(L);
        return 1;
    }
    const std::string bp = blueprint_name(lua_tostring(L, 2));
    const f32 x = static_cast<f32>(lua_tonumber(L, 3));
    const f32 z = static_cast<f32>(lua_tonumber(L, 4));
    sim::drop_stale_build_reservations(*sim, *brain);
    const auto placement = placement_for(L, *sim, brain->index());
    const auto wanted = placement.rules(bp).deposit == sim::PlacementRules::Deposit::Hydrocarbon
                            ? sim::ResourceDeposit::Hydrocarbon
                            : sim::ResourceDeposit::Mass;
    struct Candidate {
        f32 x, z, distance_sq;
    };
    std::vector<Candidate> candidates;
    for (const auto& d : sim->resource_deposits()) {
        if (d.type != wanted) {
            continue;
        }
        const sim::DepositRect r = sim::deposit_rect(d);
        const f32 cx = static_cast<f32>(r.x0 + r.x1) * 0.5f;
        const f32 cz = static_cast<f32>(r.z0 + r.z1) * 0.5f;
        const f32 dx = x - cx;
        const f32 dz = z - cz;
        candidates.push_back({cx, cz, dx * dx + dz * dz});
    }
    moho_sort::sort(
        candidates.data(), candidates.data() + candidates.size(),
        [](const Candidate& a, const Candidate& b) { return a.distance_sq < b.distance_sq; });
    for (const auto& c : candidates) {
        if (!placement.can_build(bp, c.x, c.z)) continue;
        create_brain_unit(L, *brain, bp, c.x,
                          sim::structure_elevation(*sim, placement.rules(bp), c.x, c.z), c.z);
        if (!lua_isnil(L, -1)) return 1;
        lua_pop(L, 1);
    }
    lua_pushnil(L);
    return 1;
}

// brain:CreateUnitNearSpot(bp, x, z) -> unit or nil: Moho's CAiBrain::CreateUnitNearSpot.
static int brain_CreateUnitNearSpot(lua_State* L) {
    auto* brain = check_brain(L);
    auto* sim = get_sim(L);
    if (!brain || !sim || lua_type(L, 2) != LUA_TSTRING || lua_type(L, 3) != LUA_TNUMBER ||
        lua_type(L, 4) != LUA_TNUMBER) {
        lua_pushnil(L);
        return 1;
    }
    const std::string bp = blueprint_name(lua_tostring(L, 2));
    const f32 x = static_cast<f32>(lua_tonumber(L, 3));
    const f32 z = static_cast<f32>(lua_tonumber(L, 4));
    const auto placement = placement_for(L, *sim, brain->index());
    const auto& rules = placement.rules(bp);
    const u8 caps = sim::occupancy_caps(rules);
    const sim::Vector3& start = brain->start_position();
    const auto sx = static_cast<i32>(std::lrint(start.x));
    const auto sz = static_cast<i32>(std::lrint(start.z));
    const sim::OccupancyRect start_cells{sx - 5, sz - 5, sx + 5, sz + 5};
    sim->occupy_cells(caps, start_cells, true);

    // TryBuildStructureAt's coerced skirt: the skirt one cell bigger all round, clear of units.
    const auto skirt_clear = [&](f32 cx, f32 cz) {
        const auto [x0, z0, x1, z1] = sim::StructureSite::of(rules, cx, cz);
        const sim::OccupancyRect around{
            static_cast<i32>(std::floor(x0 - 1.0f)), static_cast<i32>(std::floor(z0 - 1.0f)),
            static_cast<i32>(std::ceil(x1 + 1.0f)), static_cast<i32>(std::ceil(z1 + 1.0f))};
        return sim::location_is_free(*sim, nullptr, around, false);
    };
    const auto free_at = [&](f32 cx, f32 cz, f32& out_x, f32& out_z) {
        sim::snap_structure_center(cx, cz, rules.size_x, rules.size_z);
        if (!placement.location_free(bp, cx, cz) || !skirt_clear(cx, cz)) {
            return false;
        }
        out_x = cx;
        out_z = cz;
        return true;
    };
    f32 at_x = 0, at_z = 0;
    const bool inside = sim::within_map(*sim, x, z, 1.0f, true);
    bool found = inside && free_at(x, z, at_x, at_z);
    for (i32 ring = 1, attempts = 0; inside && !found && attempts < 900; ++ring) {
        const i32 lower = -ring, upper = ring;
        for (i32 i = lower; i <= upper && !found; ++i) {
            const i32 dj = (i == lower || i == upper) ? 1 : 2 * upper;
            for (i32 j = lower; j <= upper && !found; j += dj) {
                ++attempts;
                found = free_at(x + static_cast<f32>(i), z + static_cast<f32>(j), at_x, at_z);
            }
        }
    }
    if (found) {
        create_brain_unit(L, *brain, bp, at_x, sim::structure_elevation(*sim, rules, at_x, at_z),
                          at_z);
    } else {
        lua_pushnil(L);
    }
    sim->occupy_cells(caps, start_cells, false);
    return 1;
}

// brain:IsAnyEngineerBuilding(category) -> bool
// Check if any engineer/commander in this army is building a unit matching category
static int brain_IsAnyEngineerBuilding(lua_State* L) {
    auto* brain = check_brain(L);
    auto* sim = get_sim(L);
    if (!brain || !sim) { lua_pushboolean(L, 0); return 1; }

    int cat_idx = is_category_arg(L, 2) ? 2 : 0;
    const std::optional<osc::lua::CategoryMatcher> category =
        cat_idx > 0 ? std::optional<osc::lua::CategoryMatcher>(std::in_place, L, cat_idx)
                    : std::nullopt;
    i32 army = brain->index();

    bool found = false;
    static const sim::CategoryName kEngineer{"ENGINEER"};
    static const sim::CategoryName kCommand{"COMMAND"};
    sim->entity_registry().for_each_army_unit(army, [&](const sim::Unit& unit) {
        if (found || unit.destroyed()) return;
        if (!unit.has_category(kEngineer) && !unit.has_category(kCommand)) return;
        if (!unit.is_building()) return;

        // Check if the unit being built matches the category
        if (cat_idx > 0) {
            auto* target = sim->entity_registry().find(unit.build_target_id());
            if (!target || target->destroyed() || !target->is_unit()) return;
            auto* target_unit = static_cast<sim::Unit*>(target);
            if (!category->matches(target_unit->category_bits())) return;
        }
        found = true;
    });

    lua_pushboolean(L, found ? 1 : 0);
    return 1;
}

// --- Brain event callbacks + utility (M51) ---

static int brain_OnVictory(lua_State* L) {
    auto* brain = check_brain(L);
    if (brain) brain->set_state(sim::BrainState::Victory);
    return 0;
}

static int brain_OnDefeat(lua_State* L) {
    auto* brain = check_brain(L);
    if (brain) brain->set_state(sim::BrainState::Defeat);
    return 0;
}

static int brain_OnDraw(lua_State* L) {
    auto* brain = check_brain(L);
    if (brain) brain->set_state(sim::BrainState::Draw);
    return 0;
}

static int brain_OnUnitStopBeingBuilt(lua_State* L) {
    // Lua→C++ event; no-op bookkeeping placeholder
    (void)L;
    return 0;
}

static int brain_SetCurrentPlan(lua_State* L) {
    auto* brain = check_brain(L);
    if (brain && lua_type(L, 2) == LUA_TSTRING)
        brain->set_current_plan(lua_tostring(L, 2));
    return 0;
}

// brain:GiveStorage(type, amount): the extra storage pair, replaced
// (ArmyBrain::set_extra_storage).
static int brain_GiveStorage(lua_State* L) {
    auto* brain = check_brain(L);
    if (!brain) return 0;
    if (lua_type(L, 2) != LUA_TSTRING) return 0;
    std::string type = lua_tostring(L, 2);
    f64 amount = lua_tonumber(L, 3);
    if (type == "MASS" || type == "Mass") brain->set_extra_storage(amount, 0.0);
    else if (type == "ENERGY" || type == "Energy") brain->set_extra_storage(0.0, amount);
    return 0;
}

static int brain_SetResourceSharing(lua_State* L) {
    auto* brain = check_brain(L);
    if (brain) brain->set_resource_sharing(lua_toboolean(L, 2) != 0);
    return 0;
}

static int brain_GetArmySkinName(lua_State* L) {
    auto* brain = check_brain(L);
    if (brain && !brain->skin_name().empty())
        lua_pushstring(L, brain->skin_name().c_str());
    else
        lua_pushstring(L, "");
    return 1;
}

// brain:SetArmyStatsTrigger(stat, name, compare, value[, category])
static int brain_SetArmyStatsTrigger(lua_State* L) {
    auto* brain = check_brain(L);
    if (!brain) {
        return 0;
    }
    const char* stat = luaL_checkstring(L, 2);
    sim::StatTrigger t;
    t.stat = stat;
    t.name = luaL_checkstring(L, 3);
    t.compare = luaL_checkstring(L, 4);
    t.value = luaL_checknumber(L, 5);
    if (is_category_arg(L, 6)) {
        t.blueprints = unit_blueprints_in(L, 6);
    }
    if (!brain->add_stat_trigger(std::move(t))) {
        spdlog::warn("ArmyStatItem {} does not exist.", stat);
    }
    return 0;
}

// brain:RemoveArmyStatsTrigger(stat, name)
static int brain_RemoveArmyStatsTrigger(lua_State* L) {
    auto* brain = check_brain(L);
    if (brain) {
        brain->remove_stat_trigger(luaL_checkstring(L, 2), luaL_checkstring(L, 3));
    }
    return 0;
}

// Fallbacks for brains whose Lua class doesn't define them (FA's AIBrain does)
static int brain_PBMAddBuildLocation(lua_State*) { return 0; }
static int brain_PBMRemoveBuildLocation(lua_State*) { return 0; }
// brain:SetUpAttackVectorsToArmy([category]): the attack vectors on the
// current enemy, as Moho's CAiBrain::ProcessAttackVectors (faf-re): the map
// in 32-unit cells, those holding one of the enemy's units in the category
// (MOBILE - STRUCTURE without one) marked; from the middle of each unmarked
// cell, at height 0, an arrow to the middle of each marked one of the 3x3
// about it -- the frontier of the enemy's presence -- cell by cell, row by
// row. None without an enemy.
static int brain_SetUpAttackVectorsToArmy(lua_State* L) {
    const int n = lua_gettop(L);
    if (n < 1 || n > 2) return arg_range_error(L, "CAiBrain:SetUpAttackVectorsToArmy()", 1, 2, n);
    auto* brain = check_brain(L);
    auto* sim = get_sim(L);
    if (!brain || !sim) return 0;
    std::vector<sim::ArmyBrain::AttackVector> vectors;
    const i32 enemy = brain->current_enemy_index();
    const auto* terrain = sim->terrain();
    if (enemy < 0 || !terrain) {
        brain->set_attack_vectors({});
        return 0;
    }
    const bool given = n > 1 && !lua_isnil(L, 2);
    const osc::lua::CategoryMatcher wanted(L, 2);
    constexpr i32 kCell = 32;
    const i32 cols = static_cast<i32>(terrain->map_width()) / kCell;
    const i32 rows = static_cast<i32>(terrain->map_height()) / kCell;
    if (cols <= 0 || rows <= 0) {
        brain->set_attack_vectors({});
        return 0;
    }
    static const sim::CategoryName kMobile{"MOBILE"};
    static const sim::CategoryName kStructure{"STRUCTURE"};
    const auto cell = [cols](i32 row, i32 col) {
        return static_cast<size_t>(row) * static_cast<size_t>(cols) + static_cast<size_t>(col);
    };
    std::vector<u8> marked(cell(rows, 0), 0);
    const f32 half = kCell * 0.5f;
    // A cell's bounds take its edges: a unit on one marks both cells.
    const auto holding = [](f32 v, i32 n) -> std::pair<i32, i32> {
        if (!(v >= 0.0f && v <= static_cast<f32>(kCell * n))) {
            return {0, -1};
        }
        const f32 in_cells = v / static_cast<f32>(kCell);
        return {std::max(static_cast<i32>(std::ceil(in_cells)) - 1, 0),
                std::min(static_cast<i32>(std::floor(in_cells)), n - 1)};
    };
    sim->entity_registry().for_each_army_unit(enemy, [&](const sim::Unit& u) {
        if (u.destroyed()) {
            return;
        }
        if (given ? !wanted.matches(u.category_bits())
                  : !u.has_category(kMobile) || u.has_category(kStructure)) {
            return;
        }
        const auto [left, right] = holding(u.position().x, cols);
        const auto [top, bottom] = holding(u.position().z, rows);
        for (i32 row = top; row <= bottom; ++row) {
            for (i32 col = left; col <= right; ++col) {
                marked[cell(row, col)] = 1;
            }
        }
    });
    const auto is_marked = [&](i32 row, i32 col) { return marked[cell(row, col)] != 0; };
    for (i32 row = 0; row < rows; ++row)
        for (i32 col = 0; col < cols; ++col) {
            if (is_marked(row, col)) continue;
            const sim::Vector3 from{half + static_cast<f32>(kCell * col), 0.0f,
                                    half + static_cast<f32>(kCell * row)};
            for (i32 r = std::max(row - 1, 0); r <= std::min(row + 1, rows - 1); ++r)
                for (i32 c = std::max(col - 1, 0); c <= std::min(col + 1, cols - 1); ++c) {
                    if (!is_marked(r, c)) continue;
                    vectors.push_back({from,
                                       {half + static_cast<f32>(kCell * c) - from.x, 0.0f,
                                        half + static_cast<f32>(kCell * r) - from.z}});
                }
        }
    brain->set_attack_vectors(std::move(vectors));
    return 0;
}

/// An attack vector as Moho hands one to Lua (SCR_ToLua<SPointVector>).
static void push_attack_vector(lua_State* L, const sim::ArmyBrain::AttackVector& v) {
    lua_newtable(L);
    const std::pair<const char*, f32> fields[] = {{"px", v.position.x},  {"py", v.position.y},
                                                  {"pz", v.position.z},  {"vx", v.direction.x},
                                                  {"vy", v.direction.y}, {"vz", v.direction.z}};
    for (const auto& [key, value] : fields) {
        lua_pushstring(L, key);
        lua_pushnumber(L, value);
        lua_rawset(L, -3);
    }
}

// brain:GetAttackVectors() -> {{px, py, pz, vx, vy, vz}, ...}, as
// SetUpAttackVectorsToArmy left them; nil when there are none, as Moho's.
static int brain_GetAttackVectors(lua_State* L) {
    auto* brain = check_brain(L);
    if (!brain || brain->attack_vectors().empty()) {
        lua_pushnil(L);
        return 1;
    }
    lua_newtable(L);
    int i = 1;
    for (const auto& v : brain->attack_vectors()) {
        push_attack_vector(L, v);
        lua_rawseti(L, -2, i++);
    }
    return 1;
}

namespace {

enum class Compare { Closest, Furthest, HighestValue, LeastDefended };

f32 dist_sq(const sim::Vector3& a, const sim::Vector3& b) {
    const f32 dx = a.x - b.x;
    const f32 dy = a.y - b.y;
    const f32 dz = a.z - b.z;
    return dx * dx + dy * dy + dz * dz;
}

std::vector<const sim::Unit*> units_around(const sim::SimState& sim, i32 army,
                                           const osc::lua::CategoryMatcher& category,
                                           const sim::Vector3& at, f32 reach, Alliance alliance) {
    std::vector<const sim::Unit*> out;
    if (!(reach > 0.0f)) return out;
    thread_local std::vector<sim::Entity*> scratch;
    const f32 r2 = reach * reach;
    const u32 army_mask = alliance_army_mask(sim, army, alliance);
    sim.entity_registry().units_in_radius_for_armies_into(
        at.x, at.z, reach, army_mask, true, scratch, [&](const sim::Entity& e) {
            const f32 dx = e.position().x - at.x;
            const f32 dz = e.position().z - at.z;
            if (!(dx * dx + dz * dz < r2)) return false;
            const auto& u = static_cast<const sim::Unit&>(e);
            return around_point(sim, army, u, alliance) && category.matches(u.category_bits());
        });
    out.reserve(scratch.size());
    for (const sim::Entity* e : scratch) {
        out.push_back(static_cast<const sim::Unit*>(e));
    }
    return out;
}

} // namespace

// brain:PickBestAttackVector(platoon, squad, alliance, compareType, category
// [, scoreScript, scoreFunc]) -> {px, py, pz, vx, vy, vz} or nil: of the
// attack vectors (SetUpAttackVectorsToArmy's), the one best for the squad,
// as Moho's CAiBrain::PickBestAttackVector (faf-re). A vector is its point
// stepped once along it, and counts where every unit of the squad could
// stand (and the scorer, `import(scoreScript)[scoreFunc](squadX, squadZ,
// x, z)`, if given, agrees). Closest and Furthest rank them from the squad
// with no category; given one they take the first (Moho looks for a unit
// of the army outside the category it gathered by, and so finds none).
// HighestValue and LeastDefended score units within 32 of each candidate,
// choosing the greatest cost or smallest nonzero count, respectively
// (faf-re CAiBrain.cpp, 4070e8c6, lines 1954-2005). Both fall back on
// Closest when no candidate has units.
// Nil with no current enemy, no such squad, or no vector.
static int brain_PickBestAttackVector(lua_State* L) {
    const int n = lua_gettop(L);
    if (n < 6 || n > 8)
        return arg_range_error(L,
                               "CAiBrain:PickBestAttackVector(platoon, squad, alliance, "
                               "compareType, category[, scoreScript, scoreFunc])",
                               6, 8, n);
    auto* brain = check_brain(L);
    auto* platoon = check_platoon(L, 2);
    auto* sim = get_sim(L);
    const auto name_at = [L](int i) -> std::string_view {
        if (lua_type(L, i) != LUA_TSTRING && lua_type(L, i) != LUA_TNUMBER) {
            luaL_typerror(L, i, "string");
            return {};
        }
        return lua_tostring(L, i);
    };
    const std::string squad{name_at(3)};
    const int squad_class = sim::Platoon::squad_class(squad);
    const int alliance = parse_enum(name_at(4), "ALLIANCE_", kAllianceNames);
    const int compare = parse_enum(
        name_at(5), "COMPARE_",
        std::array<std::string_view, 4>{"Closest", "Furthest", "HighestValue", "LeastDefended"});
    if (squad_class < 0 || alliance < 0 || compare < 0)
        return luaL_error(L, "Invalid enum value %s",
                          squad_class < 0 ? squad.c_str()
                          : alliance < 0  ? lua_tostring(L, 4)
                                          : lua_tostring(L, 5));
    if (n == 7)
        spdlog::warn("CAiBrain::PickBestAttackVector: Expected 6 or 8 arguments, got 7 instead.");
    const bool has_category = is_category_arg(L, 6);
    const osc::lua::CategoryMatcher category(L, 6);
    int scorer = 0;
    if (n == 8) {
        const std::string script{name_at(7)};
        const std::string func{name_at(8)};
        lua_pushstring(L, "import");
        lua_rawget(L, LUA_GLOBALSINDEX);
        lua_pushstring(L, script.c_str());
        if (lua_pcall(L, 1, 1, 0) != 0)
            return luaL_error(L,
                              "Error loading user-supplied callback in "
                              "CAiBrain::PickBestAttackVector: %s",
                              lua_tostring(L, -1));
        lua_pushstring(L, func.c_str());
        lua_gettable(L, -2);
        lua_remove(L, -2);
        scorer = lua_gettop(L);
    }
    if (!brain || !platoon || !sim || brain->current_enemy_index() < 0) {
        lua_pushnil(L);
        return 1;
    }

    // The squad: its live units, and where they stand on average.
    std::vector<const sim::Unit*> members;
    sim::Vector3 centre{0, 0, 0};
    for (sim::EntityId id : platoon->unit_ids()) {
        const auto* e = sim->entity_registry().find(id);
        if (!e || e->destroyed() || !e->is_unit()) continue;
        if (sim::Platoon::squad_class(platoon->get_unit_squad(id)) != squad_class) continue;
        members.push_back(static_cast<const sim::Unit*>(e));
        centre.x += e->position().x;
        centre.y += e->position().y;
        centre.z += e->position().z;
    }
    if (members.empty()) {
        lua_pushnil(L);
        return 1;
    }
    const f32 count = static_cast<f32>(members.size());
    centre = {centre.x / count, centre.y / count, centre.z / count};

    const auto fits = [&](const sim::Vector3& at) {
        const auto* grid = sim->pathfinding_grid();
        if (!grid) return true;
        u32 gx = 0;
        u32 gz = 0;
        grid->world_to_grid(at.x, at.z, gx, gz);
        return std::all_of(members.begin(), members.end(), [&](const sim::Unit* u) {
            return u->is_dying() || grid->is_passable_for(gx, gz, u->layer(), u->naval_draft(),
                                                          u->is_amphibious() || u->is_hover());
        });
    };
    const auto approves = [&](const sim::Vector3& at) {
        if (scorer == 0) return true;
        lua_pushvalue(L, scorer);
        lua_pushnumber(L, centre.x);
        lua_pushnumber(L, centre.z);
        lua_pushnumber(L, at.x);
        lua_pushnumber(L, at.z);
        if (lua_pcall(L, 4, 1, 0) != 0)
            luaL_error(L,
                       "Error running user-supplied callback in "
                       "CAiBrain::PickBestAttackVector: %s",
                       lua_tostring(L, -1));
        const bool yes = lua_toboolean(L, -1) != 0;
        lua_pop(L, 1);
        return yes;
    };
    const auto value_about = [&](const sim::Vector3& at) {
        const auto units = units_around(*sim, brain->index(), category, at, 32.0f,
                                        static_cast<Alliance>(alliance));
        f32 sum = 0;
        for (const sim::Unit* u : units) {
            // What each unit cost (its blueprint's); build_cost_mass() is
            // what a builder is building, so every area was worth nothing
            const auto cost = sim::blueprint_build_economy(L, u->blueprint_id());
            sum += static_cast<f32>(cost.mass + cost.energy);
        }
        return std::pair<f32, f32>{sum, static_cast<f32>(units.size())};
    };

    // A copy: the script's scorer may set up new vectors.
    const std::vector<sim::ArmyBrain::AttackVector> vectors = brain->attack_vectors();
    const auto pick = [&](Compare how) -> std::pair<const sim::ArmyBrain::AttackVector*, f32> {
        const sim::ArmyBrain::AttackVector* best = nullptr;
        f32 best_score = -1.0f;
        for (const auto& v : vectors) {
            const sim::Vector3 at{v.position.x + v.direction.x, v.position.y + v.direction.y,
                                  v.position.z + v.direction.z};
            if (!fits(at) || !approves(at)) continue;
            bool keep = false;
            f32 score = 0;
            switch (how) {
            case Compare::Closest:
            case Compare::Furthest:
                score = has_category ? std::numeric_limits<f32>::infinity() : dist_sq(centre, at);
                keep = best_score < 0.0f ||
                       (how == Compare::Closest ? score < best_score : score > best_score);
                break;
            case Compare::HighestValue:
                score = value_about(at).first;
                keep = score > best_score || best_score < 0.0f ||
                       (best && score == best_score &&
                        dist_sq(best->position, centre) > dist_sq(at, centre));
                break;
            case Compare::LeastDefended:
                score = value_about(at).second;
                keep = ((best_score > score || best_score == 0.0f) && score > 0.0f) ||
                       best_score < 0.0f;
                break;
            }
            if (keep) {
                best = &v;
                best_score = score;
            }
        }
        return {best, best_score};
    };
    auto [best, score] = pick(static_cast<Compare>(compare));
    if ((compare == static_cast<int>(Compare::HighestValue) ||
         compare == static_cast<int>(Compare::LeastDefended)) &&
        score == 0.0f)
        best = pick(Compare::Closest).first;
    // Moho hands back nothing for a vector at the origin.
    if (!best || (best->position.x == 0 && best->position.y == 0 && best->position.z == 0)) {
        lua_pushnil(L);
        return 1;
    }
    push_attack_vector(L, *best);
    return 1;
}
// brain:SetGreaterOf(statName, value): the army stat raised to `value` if
// that is greater -- Moho's CAiBrain::SetGreaterOf (faf-re
// cfunc_CAiBrainSetGreaterOfL; Steam exe 0x58DDF0). A number goes through the
// stat's int lane, truncated toward zero as _ftol2 does (cvttsd2si: a NaN or
// one past an int is INT32_MIN), and is stored as that integer. GPG's float
// lane tests the same "is a number" again, so it is dead: anything else does
// nothing, and makes no stat. (Moho compares with the stat's bits read as an
// int, so a float stat -- an Economy_ one -- holding more than 0 is past any
// small integer; the engine keeps no stat types and compares the numbers.)
static int brain_SetGreaterOf(lua_State* L) {
    const int n = lua_gettop(L);
    if (n != 3) {
        return arg_count_error(L, "SetGreaterOf(statname,val)", 3, n);
    }
    auto* brain = check_brain(L);
    if (!brain) return 0;
    const char* stat_name = lua_tostring(L, 2);
    if (!stat_name) {
        return arg_type_error(L, 2, "string");
    }
    if (lua_type(L, 3) != LUA_TNUMBER) {
        return 0;
    }
    const lua_Number value = lua_tonumber(L, 3);
    const i32 truncated = value >= -2147483648.0 && value < 2147483648.0
                              ? static_cast<i32>(value)
                              : std::numeric_limits<i32>::min();
    brain->set_stat_greater_of(stat_name, truncated);
    return 0;
}

// brain:CheckBlockingTerrain(startPos, endPos, arcType): whether the terrain
// stands between two points for a shot along a straight line ('none') or a
// 'low' or high arc -- Moho's CAiBrain::CheckBlockingTerrain (faf-re). A
// position that isn't a table reads as the origin, as Moho's does: retail's
// CheckNavalPathing passes an end it never set.
static int brain_CheckBlockingTerrain(lua_State* L) {
    if (lua_gettop(L) != 4) {
        arg_count_error(L, "CAiBrain:CheckBlockingTerrain( startPos, endPos, arcType )", 4,
                        lua_gettop(L));
    }
    const auto point = [L](int idx) {
        std::array<f32, 3> p{0, 0, 0};
        if (!lua_istable(L, idx)) return p;
        for (int i = 0; i < 3; ++i) {
            lua_rawgeti(L, idx, i + 1);
            p[static_cast<size_t>(i)] = static_cast<f32>(lua_tonumber(L, -1));
            lua_pop(L, 1);
        }
        return p;
    };
    const auto a = point(2);
    const auto b = point(3);
    if (!lua_isstring(L, 4)) luaL_typerror(L, 4, "string");
    const std::string_view arc_name = lua_tostring(L, 4);
    const auto named = [&](std::string_view name) {
        return std::equal(arc_name.begin(), arc_name.end(), name.begin(), name.end(),
                          [](char x, char y) {
                              return std::tolower(static_cast<unsigned char>(x)) ==
                                     std::tolower(static_cast<unsigned char>(y));
                          });
    };
    const map::ShotArc arc = named("none")  ? map::ShotArc::Straight
                             : named("low") ? map::ShotArc::Low
                                            : map::ShotArc::High;
    auto* sim = get_sim(L);
    const auto* terrain = sim ? sim->terrain() : nullptr;
    lua_pushboolean(L, terrain && map::terrain_blocks_shot(terrain->heightmap(), a[0], a[1], a[2],
                                                           b[0], b[1], b[2], arc));
    return 1;
}

// clang-format off
const MethodEntry aibrain_methods[] = {
    // Real implementations
    {"GetArmyIndex",                brain_GetArmyIndex},
    {"GetFactionIndex",             brain_GetFactionIndex},
    {"IsOpponentAIRunning",         brain_IsOpponentAIRunning},
    {"GetNoRushTicks",              brain_GetNoRushTicks},
    {"NumCurrentlyBuilding",        brain_NumCurrentlyBuilding},
    {"GetAvailableFactories",       brain_GetAvailableFactories},
    {"GetListOfUnits",              brain_GetListOfUnits},
    {"GetUnitsAroundPoint",         brain_GetUnitsAroundPoint},
    {"GetArmyStartPos",             brain_GetArmyStartPos},
    {"GetEconomyIncome",            brain_GetEconomyIncome},
    {"GetEconomyRequested",         brain_GetEconomyRequested},
    {"GetEconomyTrend",             brain_GetEconomyTrend},
    {"GetEconomyStored",            brain_GetEconomyStored},
    {"GetEconomyStoredRatio",       brain_GetEconomyStoredRatio},
    {"GiveResource",                brain_GiveResource},
    {"TakeResource",                brain_TakeResource},
    {"IsDefeated",                  brain_IsDefeated},
    {"GetCurrentUnits",             brain_GetCurrentUnits},
    {"GetBrainStatus",              brain_GetBrainStatus},
    {"GetAllianceToArmy",           brain_GetAllianceToArmy},
    {"GetEconomyOverTime",          brain_GetEconomyOverTime},
    {"GetArmyStat",                 brain_GetArmyStat},
    {"SetArmyStat",                 brain_SetArmyStat},
    {"GetBlueprintStat",            brain_GetBlueprintStat},
    {"GetUnitBlueprint",            brain_GetUnitBlueprint},
    {"SetArmyStatsTrigger",         brain_SetArmyStatsTrigger},
    // AddUnitStat — defined in StatManagerBrainComponent (Lua)
    // AddEnergyDependingEntity — defined in EnergyManagerBrainComponent (Lua)
    {"GetEconomyUsage",             brain_GetEconomyUsage},
    // TrackJammer — defined in JammerManagerBrainComponent (Lua)
    {"RemoveArmyStatsTrigger",      brain_RemoveArmyStatsTrigger},
    {"GiveStorage",                 brain_GiveStorage},
    {"OnUnitStopBeingBuilt",        brain_OnUnitStopBeingBuilt},
    {"OnVictory",                   brain_OnVictory},
    {"OnDefeat",                    brain_OnDefeat},
    {"OnDraw",                      brain_OnDraw},
    {"SetArmyColor",                brain_SetArmyColor},
    {"ForkThread",                  brain_ForkThread},
    {"GetPersonality",              brain_GetPersonality},
    {"AssignThreatAtPosition",      brain_AssignThreatAtPosition},
    {"ExecutePlan",                 brain_ExecutePlan},
    {"EvaluatePlan",                brain_EvaluatePlan},
    {"GetStartVector3f",            brain_GetStartVector3f},
    {"GetMapWaterRatio",            brain_GetMapWaterRatio},
    {"SetConstantEvaluate",         brain_SetConstantEvaluate},
    {"SetRepeatExecution",          brain_SetRepeatExecution},
    // Stubs (AI/platoon features not yet implemented)
    {"AssignUnitsToPlatoon",        brain_AssignUnitsToPlatoon},
    {"PlatoonExists",               brain_PlatoonExists},
    {"DisbandPlatoon",              brain_DisbandPlatoon},
    {"SetResourceSharing",          brain_SetResourceSharing},
    {"GetThreatAtPosition",         brain_GetThreatAtPosition},
    {"GetThreatsAroundPosition",    brain_GetThreatsAroundPosition},
    {"GetThreatBetweenPositions",   brain_GetThreatBetweenPositions},
    {"IsAnyEngineerBuilding",       brain_IsAnyEngineerBuilding},
    {"SetCurrentPlan",              brain_SetCurrentPlan},
    {"PBMRemoveBuildLocation",      brain_PBMRemoveBuildLocation},
    {"PBMAddBuildLocation",         brain_PBMAddBuildLocation},
    {"SetUpAttackVectorsToArmy",    brain_SetUpAttackVectorsToArmy},
    {"GetAttackVectors",            brain_GetAttackVectors},
    {"PickBestAttackVector",        brain_PickBestAttackVector},
    {"FindPlaceToBuild",            brain_FindPlaceToBuild},
    {"CanBuildStructureAt",         brain_CanBuildStructureAt},
    {"CreateResourceBuildingNearest", brain_CreateResourceBuildingNearest},
    {"CreateUnitNearSpot",          brain_CreateUnitNearSpot},
    {"BuildUnit",                   brain_BuildUnit},
    {"BuildStructure",              brain_BuildStructure},
    {"DecideWhatToBuild",           brain_DecideWhatToBuild},
    {"FindUpgradeBP",               brain_FindUpgradeBP},
    {"MakePlatoon",                 brain_MakePlatoon},
    {"GetPlatoonUniquelyNamed",     brain_GetPlatoonUniquelyNamed},
    {"GetHighestThreatPosition",    brain_GetHighestThreatPosition},
    {"SetGreaterOf",                brain_SetGreaterOf},
    {"GetArmySkinName",             brain_GetArmySkinName},
    {"GetCurrentEnemy",             brain_GetCurrentEnemy},
    {"SetCurrentEnemy",             brain_SetCurrentEnemy},
    {"GetNumUnitsAroundPoint",      brain_GetNumUnitsAroundPoint},
    {"GetPlatoonsList",             brain_GetPlatoonsList},
    {"CheckBlockingTerrain",    brain_CheckBlockingTerrain},
    {"CanBuildPlatoon",         brain_CanBuildPlatoon},
    {"BuildPlatoon",            brain_BuildPlatoon},
    {nullptr, nullptr},
};
// clang-format on

} // namespace osc::lua
