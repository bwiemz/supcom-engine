// SimCallbacks: a UI script's request for the sim to do something. Moho runs
// them as commands, in a beat; here too (SimState::dispatch_due_commands),
// so in multiplayer every peer runs each one in the same beat.

#include "blueprints/blueprint_store.hpp"
#include "blueprints/flag_enums.hpp"
#include "map/terrain.hpp"
#include "sim/air_combat.hpp"
#include "sim/army_brain.hpp"
#include "sim/blueprint_categories.hpp"
#include "sim/build_placement.hpp"
#include "sim/lua_bytes.hpp"
#include "sim/sim_console.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "sim/work_range.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace osc::sim {

namespace {

/// Human input off while a callback runs: it already runs on every peer, so
/// the orders it issues apply directly rather than being broadcast again.
struct NotHumanInput {
    SimState& sim;
    bool was;
    explicit NotHumanInput(SimState& s) : sim(s), was(s.human_input_active()) {
        sim.set_human_input_active(false);
    }
    ~NotHumanInput() { sim.set_human_input_active(was); }
    NotHumanInput(const NotHumanInput&) = delete;
    NotHumanInput& operator=(const NotHumanInput&) = delete;
};

template <typename T> const T* arg(const SimCallbackEntry& cb, const char* key) {
    auto it = cb.args.find(key);
    return it == cb.args.end() ? nullptr : std::get_if<T>(&it->second);
}

/// A number argument within [lo, hi], else nullptr. The check is a range
/// that NaN fails: callbacks arrive over the network, and a NaN cast to an
/// integer is undefined (and may differ between peers).
const f64* number_in(const SimCallbackEntry& cb, const char* key, f64 lo, f64 hi) {
    const auto* v = arg<f64>(cb, key);
    return v && *v >= lo && *v <= hi ? v : nullptr;
}

/// The live units a callback names, in its order.
template <typename Fn> void for_each_unit(SimState& sim, const SimCallbackEntry& cb, Fn fn) {
    for (const EntityId eid : cb.unit_ids) {
        auto* e = sim.entity_registry().find(eid);
        if (!e || !e->is_unit() || e->destroyed()) continue;
        fn(*static_cast<Unit*>(e));
    }
}

// A setting applies to each unit, and a unit whose setting changes gets the
// script hook Moho calls for it.

void set_auto_mode(lua_State* L, Unit& u, bool v) {
    if (u.auto_mode() == v) return;
    u.set_auto_mode(v);
    u.call_lua_method(L, v ? "OnAutoModeOn" : "OnAutoModeOff");
}

/// The UI's unit settings (kUnitSettingCallback).
void unit_setting(SimState& sim, lua_State* L, const SimCallbackEntry& cb) {
    const auto* setting = arg<std::string>(cb, "Setting");
    const auto* flag = arg<bool>(cb, "Value");
    const auto* number = arg<f64>(cb, "Value");
    const auto* bit = arg<f64>(cb, "Bit");
    const std::string name = setting ? *setting : std::string();

    if (name == "Paused" && flag) {
        for_each_unit(sim, cb, [&](Unit& u) { u.pause(L, *flag); });
    } else if (name == "AutoMode" && flag) {
        for_each_unit(sim, cb, [&](Unit& u) { set_auto_mode(L, u, *flag); });
    } else if (name == "AutoSurfaceMode" && flag) {
        for_each_unit(sim, cb, [&](Unit& u) { u.set_auto_surface_mode(*flag); });
    } else if (name == "FireState" && number && (*number == 0 || *number == 1 || *number == 2)) {
        const auto state = static_cast<i32>(*number);
        for_each_unit(sim, cb, [&](Unit& u) { u.set_fire_state(state); });
    } else if (name == "ScriptBit" && flag && bit && *bit >= 0 && *bit <= 8 &&
               *bit == static_cast<f64>(static_cast<i32>(*bit))) {
        const auto b = static_cast<i32>(*bit);
        for_each_unit(sim, cb, [&](Unit& u) { u.set_script_bit(b, *flag, L); });
    } else {
        spdlog::warn("unit setting: unsupported '{}'", name);
    }
}

// EFireState (Mix is -1)
constexpr blueprints::EnumEntry kFireStates[] = {
    {"FIRESTATE_Mix", 0xFFFFFFFFu},
    {"FIRESTATE_ReturnFire", 0},
    {"FIRESTATE_HoldFire", 1},
    {"FIRESTATE_HoldGround", 2},
};

bool equals_no_case(std::string_view a, std::string_view b) {
    const auto lower = [](char c) {
        return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
    };
    return std::equal(a.begin(), a.end(), b.begin(), b.end(),
                      [&](char x, char y) { return lower(x) == lower(y); });
}

std::optional<bool> bool_literal(std::string_view text) {
    if (equals_no_case(text, "true")) {
        return true;
    }
    if (equals_no_case(text, "false")) {
        return false;
    }
    return std::nullopt;
}

/// atoi, clamped as the original's C runtime does on every platform
i32 to_int(const std::string& text) {
    return static_cast<i32>(std::clamp<long long>(std::strtoll(text.c_str(), nullptr, 10),
                                                  std::numeric_limits<i32>::min(),
                                                  std::numeric_limits<i32>::max()));
}

/// Moho's Sim::ProcessInfoPair: a key and a value, as text, for each live unit.
void process_info(SimState& sim, lua_State* L, const SimCallbackEntry& cb) {
    const auto* action = arg<std::string>(cb, "Action");
    const auto* text = arg<std::string>(cb, "Value");
    const std::string key = action ? *action : std::string();
    const auto is = [&](std::string_view name) { return equals_no_case(key, name); };
    const auto each = [&](auto fn) {
        for_each_unit(sim, cb, [&](Unit& u) {
            if (!u.dead()) {
                fn(u);
            }
        });
    };
    const auto each_flag = [&](auto fn) {
        if (const std::optional<bool> on = bool_literal(*text)) {
            each([&](Unit& u) { fn(u, *on); });
        }
    };
    if (is("PlayNoStagingPlatformsVO")) {
        each([&](Unit& u) { sim.brain_hears(u.army(), "OnPlayNoStagingPlatformsVO"); });
    } else if (is("PlayBusyStagingPlatformsVO")) {
        each([&](Unit& u) { sim.brain_hears(u.army(), "OnPlayBusyStagingPlatformsVO"); });
    } else if (!text) {
        spdlog::warn("ProcessInfo: '{}' without a value", key);
    } else if (is("SetFireState")) {
        // Text the enum can't read leaves the original's local at 0, which it then sets.
        const u32 state =
            blueprints::parse_flag_enum({kFireStates, "FIRESTATE_"}, *text).value_or(0);
        if (state <= 2) {
            each([&](Unit& u) { u.set_fire_state(static_cast<i32>(state)); });
        }
    } else if (is("SetAutoMode")) {
        each_flag([&](Unit& u, bool on) { set_auto_mode(L, u, on); });
    } else if (is("SetAutoSurfaceMode")) {
        each_flag([](Unit& u, bool on) { u.set_auto_surface_mode(on); });
    } else if (is("SetRepeatQueue")) {
        each_flag([](Unit& u, bool on) { u.set_repeat_queue(on); });
    } else if (is("SetPaused")) {
        each_flag([&](Unit& u, bool on) { u.pause(L, on); });
    } else if (is("SiloBuildTactical") || is("SiloBuildNuke")) {
        if (equals_no_case(*text, "add")) {
            const bool nuke = is("SiloBuildNuke");
            each([&](Unit& u) { u.order_silo_build(nuke); });
        }
    } else if (is("CustomName")) {
        each([&](Unit& u) { u.set_custom_name(*text); });
    } else if (is("ToggleScriptBit")) {
        each([&](Unit& u) { u.toggle_script_bit(to_int(*text), L); });
    } else {
        spdlog::warn("ProcessInfo: unsupported action '{}'", key);
    }
}

/// Push /lua/SimCallbacks.lua's module table, or return false.
bool push_callbacks_module(lua_State* L) {
    lua_pushstring(L, "import");
    lua_rawget(L, LUA_GLOBALSINDEX);
    if (!lua_isfunction(L, -1)) {
        lua_pop(L, 1);
        return false;
    }
    lua_pushstring(L, "/lua/SimCallbacks.lua");
    if (lua_pcall(L, 1, 1, 0) == 0 && lua_istable(L, -1)) return true;
    if (lua_isstring(L, -1)) spdlog::warn("SimCallback import error: {}", lua_tostring(L, -1));
    lua_pop(L, 1);
    return false;
}

/// DecreaseBuildCountInQueue: fewer of one of a factory's queued blueprints.
void decrease_build_count(SimState& sim, lua_State* L, const SimCallbackEntry& cb) {
    const auto* index = number_in(cb, "Index", 1, 1e6);
    const auto* count = number_in(cb, "Count", 1, 1e6);
    if (!index || !count) return;
    for_each_unit(sim, cb, [&](Unit& u) {
        u.decrease_build_count(static_cast<int>(*index), static_cast<int>(*count),
                               sim.entity_registry(), L);
    });
}

/// IncreaseBuildCountInQueue: more of one of a factory's queued blueprints.
/// FA's queue display asks for 1 or 5 at a time; a request comes from the
/// network, so a count past kMaxBuildCountIncrease (which would only grow
/// the queue by that many orders) is refused.
constexpr f64 kMaxBuildCountIncrease = 1000;
void increase_build_count(SimState& sim, const SimCallbackEntry& cb) {
    const auto* index = number_in(cb, "Index", 1, 1e6);
    const auto* count = number_in(cb, "Count", 1, kMaxBuildCountIncrease);
    if (!index || !count) return;
    for_each_unit(sim, cb, [&](Unit& u) {
        u.increase_build_count(static_cast<int>(*index), static_cast<int>(*count));
    });
}

/// A dropped player's army is defeated.
void defeat_dropped_army(SimState& sim, const SimCallbackEntry& cb) {
    const auto* army = number_in(cb, "Army", 0, static_cast<f64>(sim.army_count()) - 1);
    if (!army) return;
    sim.defeat_army(static_cast<i32>(*army));
}

/// A dropped player's command source ends.
void terminate_source(SimState& sim, const SimCallbackEntry& cb) {
    const auto* source = number_in(cb, "Source", 0, static_cast<f64>(kEngineSource) - 1);
    if (!source) return;
    sim.terminate_command_source(static_cast<u32>(*source));
}

bool retargetable(CommandType type) {
    switch (type) {
    case CommandType::Move:
    case CommandType::Attack:
    case CommandType::Guard:
    case CommandType::Patrol:
    case CommandType::AggressiveMove:
    case CommandType::BuildMobile:
    case CommandType::Reclaim:
    case CommandType::Repair:
    case CommandType::Capture:
    case CommandType::TransportLoad:
    case CommandType::TransportUnload:
    case CommandType::Nuke:
    case CommandType::Tactical:
    case CommandType::Overcharge:
    case CommandType::Sacrifice:
    case CommandType::Teleport:
    case CommandType::Ferry:
    case CommandType::WaitForFerry:
    case CommandType::AssistMove:
    case CommandType::Dock: return true;
    default: return false;
    }
}

// The tasks that wake their thread on their command's event (OnEvent(ECommandEvent)); a move's,
// a guard's and a patrol's only take the new goal.
bool wakes_on_retarget(CommandType type) {
    switch (type) {
    case CommandType::BuildMobile:
    case CommandType::Reclaim:
    case CommandType::Repair:
    case CommandType::Capture:
    case CommandType::Sacrifice: return true;
    default: return false;
    }
}

void forget_target(const Unit& u, UnitCommand& c) {
    // CUnitWaitForFerryTask, CUnitLoadUnits and CUnitCallTransport don't hear their command
    if (c.type == CommandType::WaitForFerry || u.runs_call(c) ||
        (c.type == CommandType::TransportLoad && c.assigned_id)) {
        return;
    }
    c.approached = c.type == CommandType::Move && c.approached; // its move task lives on
    c.site_cleared = false;
    c.prepared = false; // Moho's build task rewinds to TASKSTATE_Preparing
    c.reached = false;
    c.faced = false;
    c.clearing_prop_id = EntityId();
    c.clearing_approached = false;
    c.engaged = false;
    c.in_band = false;
}

// Moho's FindCommandById and OkayToMessWith(command): the order with the id, wherever it is held,
// if its units take the source's orders; of two the engine holds under one id, the newer.
std::vector<std::pair<Unit*, UnitCommand*>> orders_with_id(SimState& sim, u32 id) {
    std::vector<std::pair<Unit*, UnitCommand*>> orders;
    u32 newest = 0;
    sim.entity_registry().for_each_unit([&](Entity& e) {
        auto& u = static_cast<Unit&>(e);
        if (u.destroyed()) {
            return;
        }
        for (UnitCommand* c : u.commands_with_id(id)) {
            newest = std::max(newest, c->serial);
            orders.emplace_back(&u, c);
        }
    });
    std::erase_if(orders, [&](const auto& o) { return o.second->serial != newest; });
    if (!orders.empty() && !sim.okay_to_mess_with(orders.front().first->army())) {
        orders.clear();
    }
    return orders;
}

void set_command_target(SimState& sim, lua_State* L, const SimCallbackEntry& cb) {
    const auto* command = number_in(cb, "Command", 1, 4294967295.0);
    if (!command) {
        return;
    }
    std::vector<SimState::CommandToRetarget> orders;
    std::vector<std::pair<Unit*, UnitCommand*>> heads;
    std::vector<std::pair<Unit*, UnitCommand*>> walks;
    struct Help {
        Unit* unit;
        UnitCommand* task;
        const UnitCommand* order;
    };
    std::vector<Help> helps;
    const auto id = static_cast<u32>(*command);
    for (const auto& [u, c] : orders_with_id(sim, id)) {
        if (c->from_patrol || c->from_guard) {
            continue;
        }
        const bool front = !u->command_queue().empty() && &u->command_queue().front() == c;
        orders.push_back({u, c, front});
        if (front) {
            heads.emplace_back(u, c);
        }
        if (u->walks_for(*c, sim.entity_registry())) {
            walks.emplace_back(u, c);
        }
        // The OnEvent of CUnitReclaimTask, CUnitRepairTask, CUnitCaptureTask and
        // CUnitAttackTargetTask: the work a guard or a patrol hands out listens to its order
        const bool patrols =
            c->type == CommandType::Patrol || c->type == CommandType::AggressiveMove;
        if (c->type == CommandType::Guard || patrols) {
            for (UnitCommand* task : u->commands_with_id(id)) {
                const bool listens =
                    task->type == CommandType::Reclaim || task->type == CommandType::Repair ||
                    task->type == CommandType::Capture || task->type == CommandType::Attack;
                if ((patrols ? task->from_patrol : task->from_guard) && listens &&
                    &u->command_queue().front() == task) {
                    helps.push_back({u, task, c});
                }
            }
        }
    }
    std::optional<std::pair<f32, f32>> footprint;
    if (!orders.empty() && orders.front().command->type == CommandType::BuildMobile) {
        footprint = blueprint_footprint_cells(L, orders.front().command->blueprint_id);
    }
    if (!sim.retarget_command(cb, orders, footprint, &sim.random())) {
        return;
    }
    for (const Help& h : helps) {
        if (h.task->type == CommandType::Attack && h.task->engaged) {
            end_attack_run(*h.unit);
        }
        h.task->target_id = h.order->target_id;
        h.task->blip = h.order->blip;
        h.task->target_pos = h.order->target_pos;
        h.task->target_point = h.order->target_point;
        // Moho's CheckTargetGuardExempt measures from the unit guarded now
        if (h.task->from_guard && h.task->type == CommandType::Attack) {
            h.task->leash_anchor_id = h.order->target_id;
        }
        forget_target(*h.unit, *h.task);
    }
    for (const auto& [u, c] : heads) {
        if (!u->destroyed()) {
            if (c->begun && wakes_on_retarget(c->type)) {
                u->wake_orders();
            }
            u->end_moved_work(*c, L, sim.entity_registry());
        }
    }
    for (const Help& h : helps) {
        if (h.unit->destroyed() || h.unit->command_queue().empty() ||
            &h.unit->command_queue().front() != h.task) {
            continue;
        }
        if (h.task->begun) {
            h.unit->wake_orders();
        }
        h.unit->end_moved_work(*h.task, L, sim.entity_registry());
    }
    SimContext ctx = sim.sim_context();
    ctx.L = L;
    for (const auto& [u, c] : walks) {
        if (!u->destroyed() && !u->command_queue().empty() && &u->command_queue().front() == c &&
            c->command_id == id) {
            u->walk_to_moved(*c, ctx);
        }
    }
}

void remove_command(SimState& sim, lua_State* L, const SimCallbackEntry& cb) {
    const auto* command = number_in(cb, "Command", 1, 4294967295.0);
    if (!command) {
        return;
    }
    SimContext ctx = sim.sim_context();
    ctx.L = L;
    for_each_unit(sim, cb, [&](Unit& u) { u.remove_command(static_cast<u32>(*command), ctx); });
}

void set_command_type(SimState& sim, const SimCallbackEntry& cb) {
    const auto* command = number_in(cb, "Command", 1, 4294967295.0);
    const auto* type = number_in(cb, "Type", 0, 255);
    if (!command || !type || static_cast<CommandType>(*type) != CommandType::Patrol) {
        return;
    }
    for (const auto& [u, c] : orders_with_id(sim, static_cast<u32>(*command))) {
        if (c->type == CommandType::Move) {
            c->type = CommandType::Patrol;
            forget_target(*u, *c);
        }
    }
}

/// Moho's Sim::CreateUnit for CMDST_CreateUnit (faf-re Sim.cpp 0x00748AA0):
/// a cheat, so nothing unless cheats are on; nothing for an army out of the
/// game or a blueprint that is no unit's. Otherwise a complete unit, its
/// scripts told as CreateUnitHPR's are, at X, Z on the ground, facing
/// Heading. A structure stands on its footprint's cells, as
/// CreateUnitAtMouse places one (its anchor the cell its corner is in).
void create_unit(SimState& sim, lua_State* L, const SimCallbackEntry& cb) {
    if (!sim.cheats_enabled()) return;
    const auto* bp = arg<std::string>(cb, "Blueprint");
    const auto* army = number_in(cb, "Army", 0, static_cast<f64>(sim.army_count()) - 1);
    const auto* x = number_in(cb, "X", -1e6, 1e6);
    const auto* z = number_in(cb, "Z", -1e6, 1e6);
    const auto* heading = number_in(cb, "Heading", -1e6, 1e6);
    if (!bp || !army || !x || !z || !heading) return;
    const ArmyBrain* brain = sim.get_army(static_cast<i32>(*army));
    if (!brain || brain->is_defeated()) return;
    const auto* entry = sim.blueprint_store() ? sim.blueprint_store()->find(*bp) : nullptr;
    if (!entry || entry->type != blueprints::BlueprintType::Unit) {
        spdlog::info("CreateUnit: unresolved blueprint '{}' requested by source {}.", *bp,
                     sim.current_command_source());
        return;
    }
    auto at_x = static_cast<f32>(*x);
    auto at_z = static_cast<f32>(*z);
    if (!blueprint_is_mobile(L, entry->id)) {
        const auto [size_x, size_z] = blueprint_footprint_cells(L, entry->id);
        at_x = std::trunc(at_x - size_x * 0.5f) + size_x * 0.5f;
        at_z = std::trunc(at_z - size_z * 0.5f) + size_z * 0.5f;
    }
    const f32 at_y = sim.terrain() ? sim.terrain()->get_surface_height(at_x, at_z) : 0.0f;
    lua_pushstring(L, "CreateUnitHPR");
    lua_rawget(L, LUA_GLOBALSINDEX);
    if (!lua_isfunction(L, -1)) return;
    lua_pushstring(L, entry->id.c_str());
    lua_pushnumber(L, *army + 1);
    lua_pushnumber(L, at_x);
    lua_pushnumber(L, at_y);
    lua_pushnumber(L, at_z);
    lua_pushnumber(L, 0);
    lua_pushnumber(L, *heading); // about the Y axis
    lua_pushnumber(L, 0);
    if (lua_pcall(L, 8, 0, 0) != 0) {
        const char* err = lua_tostring(L, -1);
        spdlog::warn("CreateUnit '{}': {}", *bp, err ? err : "(unknown)");
    }
}

/// Moho's Sim::DecreaseCommandCount (faf-re Sim.cpp 0x007496E0): order
/// `Command`, if its army is one the command's source may command, made
/// `Count` fewer (CUnitCommand::DecreaseCount). A factory build of more
/// loses that many; any other order, or one left at none, leaves every
/// queue that holds it.
void decrease_command_count(SimState& sim, lua_State* L, const SimCallbackEntry& cb) {
    const auto* command = number_in(cb, "Command", 1, 4294967295.0);
    const auto* count = number_in(cb, "Count", 1, 1e6);
    if (!command || !count) return;
    const auto id = static_cast<u32>(*command);
    const auto fewer = static_cast<i32>(*count);
    std::vector<EntityId> holders;
    sim.entity_registry().for_each_unit([&](Entity& e) {
        auto& u = static_cast<Unit&>(e);
        if (!u.destroyed() && !u.commands_with_id(id).empty()) holders.push_back(u.entity_id());
    });
    if (holders.empty()) return;
    const Entity* first = sim.entity_registry().find(holders.front());
    if (!first || !sim.okay_to_mess_with(first->army())) return;
    SimContext ctx = sim.sim_context();
    ctx.L = L;
    for (const EntityId holder : holders) {
        auto* e = sim.entity_registry().find(holder);
        if (!e || !e->is_unit() || e->destroyed()) continue;
        auto& u = *static_cast<Unit*>(e);
        bool gone = false;
        bool upgrade = false;
        for (UnitCommand* c : u.commands_with_id(id)) {
            if (c->type == CommandType::BuildFactory && c->count > fewer) {
                c->count -= fewer;
            } else {
                gone = true;
                upgrade = upgrade || (c->type == CommandType::Upgrade && !c->from_guard);
            }
        }
        if (gone) u.remove_command(id, ctx);
        if (upgrade && !u.destroyed()) {
            u.prune_upgrade_chain(L);
        }
    }
}

void push_arg(lua_State* L, const SimCallbackArg& arg) {
    std::visit(
        [&](const auto& v) {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, std::string>) lua_pushstring(L, v.c_str());
            else if constexpr (std::is_same_v<T, f64>) lua_pushnumber(L, v);
            else lua_pushboolean(L, v ? 1 : 0);
        },
        arg);
}

/// FA's /lua/SimCallbacks.lua DoCallback(func name, args, units).
void do_callback(SimState& sim, lua_State* L, const SimCallbackEntry& cb) {
    if (!push_callbacks_module(L)) return;
    lua_pushstring(L, "DoCallback");
    lua_rawget(L, -2);
    if (!lua_isfunction(L, -1)) return;

    lua_pushstring(L, cb.func_name.c_str());
    if (cb.lua_args) {
        if (!push_lua_bytes(L, *cb.lua_args)) {
            lua_pushnil(L);
        }
    } else if (cb.value) {
        push_arg(L, *cb.value);
    } else {
        lua_newtable(L);
        for (const auto& [key, val] : cb.args) {
            lua_pushstring(L, key.c_str());
            push_arg(L, val);
            lua_rawset(L, -3);
        }
    }
    if (!cb.unit_ids.empty()) {
        lua_newtable(L);
        const int units = lua_gettop(L);
        int idx = 1;
        for_each_unit(sim, cb, [&](const Unit& u) {
            if (u.lua_table_ref() < 0) return;
            lua_rawgeti(L, LUA_REGISTRYINDEX, u.lua_table_ref());
            lua_rawseti(L, units, idx++);
        });
    } else {
        lua_pushnil(L);
    }
    if (lua_pcall(L, 3, 0, 0) != 0) {
        const char* err = lua_tostring(L, -1);
        spdlog::warn("SimCallback '{}' error: {}", cb.func_name, err ? err : "(unknown)");
    }
}

} // namespace

namespace {

/// Moho's post-load (Sim.cpp, after a load): SimSync.SyncPlayableRect of
/// the playable area, then the global OnPostLoad(); a script error in
/// either is logged, as Moho's Warnf.
void post_load(SimState& sim, lua_State* L) {
    sim.end_pause();
    sim.note_post_load();
    const auto call = [&](const char* what, int args) {
        if (lua_pcall(L, args, 0, 0) != 0) {
            spdlog::warn("{} failed: {}", what, lua_tostring(L, -1));
            lua_pop(L, 1);
        }
    };
    if (sim.has_playable_rect()) {
        lua_pushstring(L, "import");
        lua_gettable(L, LUA_GLOBALSINDEX);
        if (lua_isfunction(L, -1)) {
            lua_pushstring(L, "/lua/SimSync.lua");
            if (lua_pcall(L, 1, 1, 0) == 0 && lua_istable(L, -1)) {
                lua_pushstring(L, "SyncPlayableRect");
                lua_gettable(L, -2);
                if (lua_isfunction(L, -1)) {
                    // A Rect, as Moho's SCR_ToLua<gpg::Rect2<int>> makes it:
                    // x0, y0, x1, y1.
                    lua_newtable(L);
                    const f32 corners[4] = {sim.playable_x0(), sim.playable_z0(), sim.playable_x1(),
                                            sim.playable_z1()};
                    const char* keys[4] = {"x0", "y0", "x1", "y1"};
                    for (int i = 0; i < 4; ++i) {
                        lua_pushstring(L, keys[i]);
                        lua_pushnumber(L, corners[i]);
                        lua_rawset(L, -3);
                    }
                    call("SyncPlayableRect in /lua/SimSync.lua", 1);
                } else {
                    lua_pop(L, 1);
                }
            }
            lua_pop(L, 1); // the module, or import's error
        } else {
            lua_pop(L, 1);
        }
    }
    lua_pushstring(L, "OnPostLoad");
    lua_gettable(L, LUA_GLOBALSINDEX);
    if (lua_isfunction(L, -1)) call("OnPostLoad()", 0);
    else lua_pop(L, 1);
}

} // namespace

bool SimState::retarget_command(const SimCallbackEntry& cb,
                                const std::vector<CommandToRetarget>& orders,
                                std::optional<std::pair<f32, f32>> footprint,
                                SimRandom* picks) const {
    if (orders.empty() || !retargetable(orders.front().command->type)) {
        return false;
    }
    const UnitCommand& order = *orders.front().command;
    if (order.target_id) {
        const auto* target = number_in(cb, "Target", 1, 9007199254740991.0);
        const Entity* old = entity_registry_.find(order.target_id);
        const EntityId named = target ? EntityId(static_cast<u64>(*target)) : EntityId{};
        const ReconBlip* blip = find_blip(named);
        const Entity* to = target ? entity_registry_.find(blip_target(named)) : nullptr;
        if (!old || old->destroyed() || !to || to->destroyed() || to->army() != old->army() ||
            to->is_unit() != old->is_unit()) {
            return false;
        }
        const i32 point =
            picks && to->is_unit() ? static_cast<const Unit*>(to)->pick_target_point(*picks) : -1;
        for (const auto& o : orders) {
            o.command->end_walk = o.front && o.unit->walks_to_work(*o.command);
            o.command->target_id = to->entity_id();
            o.command->blip = blip ? blip->id : EntityId{};
            o.command->target_pos = blip ? blip->position : to->position();
            o.command->target_point = point;
            if (o.command->type == CommandType::Guard) {
                Unit::guard_structure(*o.command,
                                      to->is_unit() ? static_cast<const Unit*>(to) : nullptr);
                entity_registry_.note_guard_order(*o.unit, to->entity_id());
            }
            forget_target(*o.unit, *o.command);
        }
        return true;
    }
    const auto* x = number_in(cb, "X", -1e6, 1e6);
    const auto* z = number_in(cb, "Z", -1e6, 1e6);
    if (!x || !z) {
        return false;
    }
    Vector3 point{static_cast<f32>(*x), 0.0f, static_cast<f32>(*z)};
    if (order.type == CommandType::BuildMobile && footprint) {
        snap_structure_center(point.x, point.z, footprint->first, footprint->second);
    }
    for (const auto& o : orders) {
        UnitCommand* c = o.command;
        Vector3 to = clamp_to_playable(point, o.unit->army());
        to.y = terrain() ? terrain()->get_surface_height(to.x, to.z) : 0.0f;
        c->end_walk = o.front && o.unit->walks_to_work(*c);
        c->target_pos = to;
        forget_target(*o.unit, *c);
    }
    return true;
}

namespace {

/// Moho's Sim::ExecuteLuaInSim (0x00749A70): with cheats on, the sim's global
/// `Func` called with the value lua_args holds; an error, or a name that
/// isn't a function, logged. Moho calls any global; here a base library
/// loader is refused, since every peer runs the command and another
/// player's could otherwise run a file from this one's disk. Its callers
/// name the sim's own functions (SetArmyStatsSyncArmy, a path debugger's).
void exec_lua_in_sim(SimState& sim, lua_State* L, const SimCallbackEntry& cb) {
    if (!sim.cheats_enabled()) return;
    const auto* name = arg<std::string>(cb, "Func");
    if (!name) return;
    lua_pushlstring(L, name->data(), name->size());
    lua_rawget(L, LUA_GLOBALSINDEX);
    if (!lua_isfunction(L, -1)) {
        spdlog::warn("Error running global lua function '{}':\nnot a function", *name);
        return;
    }
    if (is_base_loader(L, *name, -1)) {
        spdlog::warn("ExecLuaInSim: '{}' is one of Lua's loaders; not run", *name);
        return;
    }
    if (!cb.lua_args || !push_lua_bytes(L, *cb.lua_args)) lua_pushnil(L);
    if (lua_pcall(L, 1, 0, 0) != 0) {
        const char* err = lua_tostring(L, -1);
        spdlog::warn("Error running global lua function '{}':\n{}", *name, err ? err : "");
    }
}

/// Moho's Sim::ExecuteDebugCommand (0x00749DA0): the sim console's line.
void debug_command(SimState& sim, lua_State* L, const SimCallbackEntry& cb) {
    const auto* command = arg<std::string>(cb, "Command");
    if (!command) return;
    const auto number = [&](const char* name) {
        const auto* v = arg<f64>(cb, name);
        return v ? *v : 0.0;
    };
    const Vector3 at{static_cast<f32>(number("X")), static_cast<f32>(number("Y")),
                     static_cast<f32>(number("Z"))};
    const f64 focus = number("FocusArmy");
    // (a NaN or a number past an int is no army)
    const i32 army = focus > -1e9 && focus < 1e9 ? static_cast<i32>(focus) : -1;
    execute_debug_command(sim, L, *command, at, army, cb.unit_ids);
}

/// Moho's Sim::WarpEntity (0x00748CD0, ICommandSink's
/// WarpEntity): a cheat, so nothing unless cheats are on; the unit warped as
/// Unit::Warp places it, its height and layer those of the place.
void warp_entity(SimState& sim, lua_State* L, const SimCallbackEntry& cb) {
    if (!sim.cheats_enabled()) return;
    const auto* id = number_in(cb, "Entity", 1, 9007199254740991.0);
    const auto* x = number_in(cb, "X", -1e6, 1e6);
    const auto* y = number_in(cb, "Y", -1e6, 1e6);
    const auto* z = number_in(cb, "Z", -1e6, 1e6);
    if (!id || !x || !y || !z) return;
    Entity* e = sim.entity_registry().find(EntityId(static_cast<u64>(*id)));
    if (!e || e->destroyed() || !e->is_unit()) return;
    static_cast<Unit*>(e)->warp(
        sim.terrain(), {static_cast<f32>(*x), static_cast<f32>(*y), static_cast<f32>(*z)}, L);
}

} // namespace

void SimState::run_sim_callback(const SimCallbackEntry& cb) {
    lua_State* L = L_;
    const int top = lua_gettop(L);
    const NotHumanInput not_human(*this);
    if (cb.func_name == kProcessInfoCallback) process_info(*this, L, cb);
    else if (cb.func_name == kUnitSettingCallback) unit_setting(*this, L, cb);
    else if (cb.func_name == kDecreaseBuildCountCallback) decrease_build_count(*this, L, cb);
    else if (cb.func_name == kIncreaseBuildCountCallback) increase_build_count(*this, cb);
    else if (cb.func_name == kDefeatArmyCallback) defeat_dropped_army(*this, cb);
    else if (cb.func_name == kCommandSourceTerminatedCallback) terminate_source(*this, cb);
    else if (cb.func_name == kPostLoadCallback) post_load(*this, L);
    else if (cb.func_name == kSaveGameCallback) {
        const auto name = cb.args.find("Name");
        if (name != cb.args.end() && std::holds_alternative<std::string>(name->second)) {
            const auto& s = std::get<std::string>(name->second);
            if (!s.empty() && s.size() <= 64) {
                request_save(s, current_command_source());
            }
        }
    } else if (cb.func_name == kSetCommandTargetCallback) set_command_target(*this, L, cb);
    else if (cb.func_name == kRemoveCommandCallback) remove_command(*this, L, cb);
    else if (cb.func_name == kSetCommandTypeCallback) set_command_type(*this, cb);
    else if (cb.func_name == kCreateUnitCallback) create_unit(*this, L, cb);
    else if (cb.func_name == kWarpEntityCallback) warp_entity(*this, L, cb);
    else if (cb.func_name == kExecLuaInSimCallback) exec_lua_in_sim(*this, L, cb);
    else if (cb.func_name == kDebugCommandCallback) debug_command(*this, L, cb);
    else if (cb.func_name == kDecreaseCommandCountCallback) decrease_command_count(*this, L, cb);
    else do_callback(*this, L, cb);
    lua_settop(L, top);
}

} // namespace osc::sim
