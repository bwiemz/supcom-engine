// The game UI's frames: the world UI's beats, command modes, selection,
// and the lobby's launch (M192 step 2, moved from app.cpp).

#include "app/app_internal.hpp"
#include "lua/factory_queue.hpp"
#include "sim/unit.hpp"
#include "sim/collision.hpp"
#include "core/game_state.hpp"
#include "lua/game_mods.hpp"
#include "lua/gpgnet_session.hpp"
#include "sim/lua_bytes.hpp"
#include "lua/lua_state.hpp"
#include "lua/script_loader.hpp"
#include "blueprints/blueprint_store.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/user_bindings.hpp"
#include "lua/beat_system.hpp"
#include "ui/wld_ui_provider.hpp"
#include "renderer/renderer.hpp"
#include "ui/world_view.hpp"
#include "lua/sim_sync.hpp"
#include "sim/script_class.hpp"

namespace osc::app {

/// Hand the UI's queued SimCallbacks to the sim. Moho runs them as
/// commands, in a beat: in multiplayer they are broadcast and every peer
/// runs them in the same beat; in single-player they run in the next beat.
void submit_sim_callbacks(osc::sim::SimCallbackQueue& queue, osc::sim::SimState& sim) {
    for (auto& cb : queue.drain()) sim.submit_callback(std::move(cb));
}

/// Whether the cursor is over FA's UI rather than the world: the deepest
/// hit-testable control under it is neither a WorldView (FA's world input
/// surface) nor the root frame.
bool mouse_over_ui(lua_State* uiL, osc::f64 x, osc::f64 y) {
    lua_pushstring(uiL, "osc_ui_registry");
    lua_rawget(uiL, LUA_REGISTRYINDEX);
    auto* registry = static_cast<osc::ui::UIControlRegistry*>(lua_touserdata(uiL, -1));
    lua_pop(uiL, 1);
    if (!registry) return false;
    lua_pushstring(uiL, "__osc_renderer");
    lua_rawget(uiL, LUA_REGISTRYINDEX);
    auto* renderer = static_cast<osc::renderer::Renderer*>(lua_touserdata(uiL, -1));
    lua_pop(uiL, 1);
    if (renderer) return renderer->ui_dispatch().ui_has_mouse(uiL, *registry, x, y);
    osc::ui::UIDispatch dispatch;
    return dispatch.ui_has_mouse(uiL, *registry, x, y);
}

/// Shows or hides the UI's cursor (SetCursor's), as its Show and Hide do.
void show_ui_cursor(lua_State* uiL, bool shown) {
    lua_pushstring(uiL, "__osc_active_cursor");
    lua_rawget(uiL, LUA_REGISTRYINDEX);
    if (lua_istable(uiL, -1)) {
        lua_pushstring(uiL, "_c_object");
        lua_rawget(uiL, -2);
        if (auto* cursor = static_cast<osc::ui::UIControl*>(lua_touserdata(uiL, -1))) {
            cursor->set_cursor_visible(shown);
        }
        lua_pop(uiL, 1);
    }
    lua_pop(uiL, 1);
}

// ── FA's command mode (/lua/ui/game/commandmode.lua) ──
static constexpr const char* kCommandModeModule = "/lua/ui/game/commandmode.lua";

std::array<osc::f32, 2> ui_blueprint_footprint(lua_State* uiL, const std::string& bp_id) {
    auto* store = osc::lua::LuaState::get_blueprint_store(uiL);
    auto* entry = store ? store->find(bp_id) : nullptr;
    if (!entry) return {1.0f, 1.0f};
    store->push_lua_table(*entry, uiL);
    const auto [fx, fz] = osc::sim::blueprint_footprint(uiL, lua_gettop(uiL));
    lua_pop(uiL, 1);
    return {fx > 0 ? fx : 1.0f, fz > 0 ? fz : 1.0f};
}

osc::renderer::PickBlueprint ui_blueprint_pick(lua_State* uiL, const std::string& bp_id) {
    osc::renderer::PickBlueprint pick;
    auto* store = osc::lua::LuaState::get_blueprint_store(uiL);
    auto* entry = store ? store->find(bp_id) : nullptr;
    if (!entry) {
        return pick;
    }
    store->push_lua_table(*entry, uiL);
    const auto read = [&](const char* key, osc::f32& out) {
        lua_pushstring(uiL, key);
        lua_rawget(uiL, -2);
        if (lua_isnumber(uiL, -1)) {
            out = static_cast<osc::f32>(lua_tonumber(uiL, -1));
        }
        lua_pop(uiL, 1);
    };
    read("UseOOBTestZoom", pick.oob_test_zoom);
    read("SelectionYOffset", pick.y_offset);
    read("SelectionMeshUseTopAmount", pick.use_top_amount);
    read("SelectionMeshScaleX", pick.mesh_scale_x);
    read("SelectionMeshScaleY", pick.mesh_scale_y);
    read("SelectionMeshScaleZ", pick.mesh_scale_z);
    lua_pop(uiL, 1);
    return pick;
}

/// The structure a build mode places, from the UI state's blueprint store:
/// its footprint, and whether a drag lays a line of it (DRAGBUILD), its skirt
/// apart.
static void build_mode_blueprint(lua_State* uiL, osc::renderer::CommandMode& m) {
    auto* store = osc::lua::LuaState::get_blueprint_store(uiL);
    auto* entry = store ? store->find(m.name) : nullptr;
    if (!entry) return;
    store->push_lua_table(*entry, uiL);
    const int bp = lua_gettop(uiL);
    const auto [fx, fz] = osc::sim::blueprint_footprint(uiL, bp);
    if (fx > 0) {
        m.footprint_x = fx;
    }
    if (fz > 0) {
        m.footprint_z = fz;
    }
    lua_pushstring(uiL, "Categories");
    lua_rawget(uiL, bp);
    if (lua_istable(uiL, -1)) {
        for (int i = 1, n = luaL_getn(uiL, -1); i <= n && !m.drag_build; ++i) {
            lua_rawgeti(uiL, -1, i);
            m.drag_build = lua_type(uiL, -1) == LUA_TSTRING &&
                           std::string_view(lua_tostring(uiL, -1)) == "DRAGBUILD";
            lua_pop(uiL, 1);
        }
    }
    lua_pop(uiL, 1);
    m.drag_spacing = std::max(m.footprint_x, m.footprint_z);
    lua_pushstring(uiL, "Physics");
    lua_rawget(uiL, bp);
    if (lua_istable(uiL, -1)) {
        lua_pushstring(uiL, "BuildRestriction");
        lua_rawget(uiL, -2);
        if (lua_type(uiL, -1) == LUA_TSTRING) {
            const std::string_view restriction = lua_tostring(uiL, -1);
            if (restriction == "RULEUBR_OnMassDeposit") {
                m.deposit = osc::sim::PlacementRules::Deposit::Mass;
            } else if (restriction == "RULEUBR_OnHydrocarbonDeposit") {
                m.deposit = osc::sim::PlacementRules::Deposit::Hydrocarbon;
            }
        }
        lua_pop(uiL, 1);
        for (const char* key : {"SkirtSizeX", "SkirtSizeZ"}) {
            lua_pushstring(uiL, key);
            lua_rawget(uiL, -2);
            if (lua_isnumber(uiL, -1)) {
                m.drag_spacing =
                    std::max(m.drag_spacing, static_cast<osc::f32>(lua_tonumber(uiL, -1)));
            }
            lua_pop(uiL, 1);
        }
    }
    lua_pop(uiL, 2);
}

std::optional<osc::renderer::VerifiedScript>
verify_script_command(lua_State* uiL, const std::vector<osc::sim::EntityId>& units,
                      osc::sim::EntityId target_id, const osc::sim::Vector3& at, bool clear) {
    const int top = lua_gettop(uiL);
    osc::renderer::IssuedCommand order;
    order.type = "Script";
    order.position = at;
    order.target_id = target_id;
    order.clear = clear;
    order.units = units;
    osc::lua::push_user_command(uiL, order);
    const int data = lua_gettop(uiL);

    // Its answer; on an error the order's own table, which lets nothing go
    int answer = data;
    osc::core::push_imported_function(uiL, "/lua/user/UserScriptCommand.lua",
                                      "VerifyScriptCommand");
    lua_pushvalue(uiL, data);
    if (lua_pcall(uiL, 1, 1, 0) != 0) {
        // The exe's own text, its module path and all
        const char* err = lua_tostring(uiL, -1);
        spdlog::warn("Error running '/lua/UserScriptCommand.lua:VerifyScriptCommand': {}",
                     err ? err : "<unknown>");
    } else {
        answer = lua_gettop(uiL);
    }

    std::optional<osc::renderer::VerifiedScript> verdict;
    if (lua_istable(uiL, answer)) {
        lua_pushstring(uiL, "UserValidated");
        lua_gettable(uiL, answer);
        const bool validated = lua_toboolean(uiL, -1) != 0;
        lua_pop(uiL, 1);
        if (validated) {
            osc::renderer::VerifiedScript v;
            lua_pushstring(uiL, "AuthorizedUnits");
            lua_gettable(uiL, answer);
            if (lua_istable(uiL, -1)) {
                lua_pushnil(uiL);
                while (lua_next(uiL, -2) != 0) {
                    if (lua_istable(uiL, -1)) {
                        lua_pushstring(uiL, "_c_entity_id");
                        lua_rawget(uiL, -2);
                        if (const osc::sim::EntityId id = osc::sim::to_entity_key(uiL, -1)) {
                            v.units.push_back(id);
                        }
                        lua_pop(uiL, 1);
                    }
                    lua_pop(uiL, 1);
                }
            }
            lua_pop(uiL, 1);
            // The task gets the rest (the sim never sees AuthorizedUnits)
            lua_pushstring(uiL, "AuthorizedUnits");
            lua_pushnil(uiL);
            lua_settable(uiL, answer);
            if (auto bytes = osc::sim::lua_to_bytes(uiL, answer)) v.args = std::move(*bytes);
            verdict = std::move(v);
        }
    }
    lua_settop(uiL, top);
    return verdict;
}

bool detect_adjacency_bonus(lua_State* uiL, osc::sim::EntityId unit, const std::string& blueprint) {
    const int top = lua_gettop(uiL);
    osc::core::push_imported_function(uiL, osc::core::kGameMainModule, "OnDetectAdjacencyBonus");
    osc::lua::push_units_for_ui(uiL, {unit});
    lua_rawgeti(uiL, -1, 1);
    lua_remove(uiL, -2); // the list
    if (!osc::blueprints::push_blueprint(uiL, blueprint)) lua_pushnil(uiL);
    bool bonus = false;
    if (lua_pcall(uiL, 2, 1, 0) != 0) {
        const char* err = lua_tostring(uiL, -1);
        spdlog::warn("Error running '/lua/ui/game/gamemain.lua:OnDetectAdjacencyBonus': {}",
                     err ? err : "<unknown>");
    } else {
        bonus = lua_toboolean(uiL, -1) != 0;
    }
    lua_settop(uiL, top);
    return bonus;
}

/// FA's current command mode: GetCommandMode() -> {mode, data}, once the
/// game UI has loaded the module. Build mode carries the footprint (for
/// the ghost and the snap).
osc::renderer::CommandMode read_command_mode(lua_State* uiL) {
    osc::renderer::CommandMode m;
    osc::core::push_loaded_module_function(uiL, kCommandModeModule, "GetCommandMode");
    if (!lua_isfunction(uiL, -1)) {
        lua_pop(uiL, 1);
        return m;
    }
    if (lua_pcall(uiL, 0, 1, 0) != 0) {
        spdlog::warn("GetCommandMode error: {}", lua_tostring(uiL, -1));
        lua_pop(uiL, 1);
        return m;
    }
    if (lua_istable(uiL, -1)) {
        lua_rawgeti(uiL, -1, 1);
        if (lua_type(uiL, -1) == LUA_TSTRING) m.mode = lua_tostring(uiL, -1);
        lua_pop(uiL, 1);
        lua_rawgeti(uiL, -1, 2);
        if (lua_istable(uiL, -1)) {
            lua_pushstring(uiL, "name");
            lua_rawget(uiL, -2);
            if (lua_type(uiL, -1) == LUA_TSTRING) m.name = lua_tostring(uiL, -1);
            lua_pop(uiL, 1);
        }
        lua_pop(uiL, 1);
    }
    lua_pop(uiL, 1);
    if (m.mode == "build" && !m.name.empty()) {
        build_mode_blueprint(uiL, m);
    }
    if (m.mode == "order" && m.name == "RULEUCC_Script") {
        m.verify_script = [uiL](const std::vector<osc::sim::EntityId>& units,
                                osc::sim::EntityId target_id, const osc::sim::Vector3& at,
                                bool clear) {
            return verify_script_command(uiL, units, target_id, at, clear);
        };
    }
    return m;
}

/// Leave FA's command mode, cancelled (a right-click).
void cancel_command_mode(lua_State* uiL) {
    lua_pushboolean(uiL, 1);
    osc::core::call_ui_callback(uiL, kCommandModeModule, "EndCommandMode", 1);
}

/// /lua/ui/game/commandgraph.lua's `name` with the nargs arguments on top of
/// the stack (consumed), as UICommandDragger calls OnCommandDragBegin/End
void call_command_graph(lua_State* uiL, const char* name, int nargs) {
    const int base = lua_gettop(uiL) - nargs;
    lua_pushstring(uiL, "import");
    lua_rawget(uiL, LUA_GLOBALSINDEX);
    if (lua_isfunction(uiL, -1)) {
        lua_pushstring(uiL, "/lua/ui/game/commandgraph.lua");
        if (lua_pcall(uiL, 1, 1, 0) == 0 && lua_istable(uiL, -1)) {
            lua_pushstring(uiL, name);
            lua_gettable(uiL, -2);
            if (lua_isfunction(uiL, -1)) {
                for (int i = 1; i <= nargs; ++i) {
                    lua_pushvalue(uiL, base + i);
                }
                if (lua_pcall(uiL, nargs, 0, 0) != 0) {
                    spdlog::warn("{} error: {}", name, lua_tostring(uiL, -1));
                }
            }
        }
    }
    lua_settop(uiL, base);
}

/// Show the build ghost while FA is in build mode. The ghost is cleared
/// only if this set it (other code may place ghosts too).
void sync_build_ghost(osc::sim::SimState& sim, const osc::renderer::CommandMode& m,
                      bool& ghost_from_mode) {
    if (m.mode == "build" && !m.name.empty()) {
        sim.set_build_ghost(m.name, m.footprint_x, m.footprint_z);
        ghost_from_mode = true;
    } else if (ghost_from_mode) {
        sim.clear_build_ghost();
        ghost_from_mode = false;
    }
}

static std::vector<std::pair<osc::sim::EntityId, osc::u32>>
selection_upgrades(const osc::sim::SimState& sim,
                   const std::unordered_set<osc::sim::EntityId>& sel) {
    std::vector<std::pair<osc::sim::EntityId, osc::u32>> out;
    for (const osc::sim::EntityId id : sel) {
        const auto* e = sim.entity_registry().find(id);
        if (!e || e->destroyed() || !e->is_unit()) {
            continue;
        }
        for (const auto& c : static_cast<const osc::sim::Unit*>(e)->command_queue()) {
            if (c.type == osc::sim::CommandType::Upgrade) {
                out.emplace_back(id, c.command_id);
            }
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

/// A selection action reaches the UI as Moho reports it,
/// gamemain.OnSelectionChanged(old, new, added, removed), and then the
/// engine's own AddOnSelectionChangedCallback callbacks. Moho reports every
/// action (`action`), even one that leaves the selection unchanged -- retail
/// refreshes the orders and construction panels on those -- as well as any
/// change. `prev` becomes `cur`. A change goes to the sim too, as
/// CWldSession::SetSelection hands it the driver (SetSyncFilterMaskB): the
/// next beat's Sync gives it DebugGetSelection.
void dispatch_selection_change(lua_State* uL, std::unordered_set<osc::sim::EntityId>& prev,
                               const std::unordered_set<osc::sim::EntityId>& cur, bool action) {
    if (cur == prev && !action) return;
    std::vector<osc::sim::EntityId> old_ids(prev.begin(), prev.end());
    std::vector<osc::sim::EntityId> new_ids(cur.begin(), cur.end());
    std::sort(old_ids.begin(), old_ids.end());
    std::sort(new_ids.begin(), new_ids.end());
    std::vector<osc::sim::EntityId> added, removed;
    std::set_difference(new_ids.begin(), new_ids.end(), old_ids.begin(),
                        old_ids.end(), std::back_inserter(added));
    std::set_difference(old_ids.begin(), old_ids.end(), new_ids.begin(),
                        new_ids.end(), std::back_inserter(removed));
    if (cur != prev) osc::lua::request_debug_selection(uL, new_ids);
    prev = cur;

    osc::lua::push_units_for_ui(uL, old_ids);
    osc::lua::push_units_for_ui(uL, new_ids);
    osc::lua::push_units_for_ui(uL, added);
    osc::lua::push_units_for_ui(uL, removed);
    osc::core::call_ui_callback(uL, osc::core::kGameMainModule,
                                "OnSelectionChanged", 4);

    lua_pushstring(uL, "__osc_sel_changed_cbs");
    lua_rawget(uL, LUA_REGISTRYINDEX);
    if (lua_istable(uL, -1)) {
        const int cbs_idx = lua_gettop(uL);
        osc::lua::push_units_for_ui(uL, new_ids);
        const int arr_idx = lua_gettop(uL);
        const int n = luaL_getn(uL, cbs_idx); // Lua 5.0: no lua_objlen
        for (int ci = 1; ci <= n; ci++) {
            lua_rawgeti(uL, cbs_idx, ci);
            if (!lua_isfunction(uL, -1)) {
                lua_pop(uL, 1);
                continue;
            }
            lua_pushvalue(uL, arr_idx);
            if (lua_pcall(uL, 1, 0, 0) != 0) {
                const char* err = lua_tostring(uL, -1);
                spdlog::warn("OnSelectionChanged[{}] error: {}", ci,
                             err ? err : "(unknown)");
                lua_pop(uL, 1);
            }
        }
        lua_pop(uL, 1); // selection array
    }
    lua_pop(uL, 1); // callbacks table (or nil)
}

void dispatch_selection_change(lua_State* uL, std::unordered_set<osc::sim::EntityId>& prev,
                               std::vector<std::pair<osc::sim::EntityId, osc::u32>>& prev_upgrades,
                               const osc::sim::SimState& sim,
                               const std::unordered_set<osc::sim::EntityId>& cur, bool action) {
    auto upgrades = selection_upgrades(sim, cur);
    const bool refresh = upgrades != prev_upgrades;
    prev_upgrades = std::move(upgrades);
    dispatch_selection_change(uL, prev, cur, action || refresh);
}

void refresh_selection(lua_State* uL, osc::renderer::InputHandler& input,
                       const osc::sim::SimState& sim, std::unordered_set<osc::sim::EntityId>& prev,
                       std::vector<std::pair<osc::sim::EntityId, osc::u32>>& prev_upgrades) {
    const size_t before = input.selected().size();
    input.prune_selection(sim.entity_registry());
    if (input.selected().size() < before) {
        dispatch_selection_change(uL, prev, prev_upgrades, sim, input.selected(),
                                  input.take_selection_event());
    }
}

/// Moho's world-UI start (see ui::WldUIProvider): the user side of the
/// sync channel (/lua/UserSync.lua and its hooks: OnSync, a fresh Sync and
/// UnitData) is loaded for the new session -- by its SessionInit.lua, when
/// the state ran that -- then uimain.StartGameUI makes the Lua provider,
/// whose loading dialog shows while the world loads.
void begin_world_ui(lua_State* uiL, osc::ui::WldUIProvider& wld) {
    if (!osc::lua::session_init_ran(uiL)) {
        if (auto r = osc::lua::run_vfs_script(uiL, "/lua/UserSync.lua"); !r)
            spdlog::warn("UserSync.lua: {}", r.error().message);
    }
    osc::core::call_start_game_ui(uiL);
    wld.start_loading_dialog(uiL);
}

/// One Moho sim beat on the user side: the sync channel (sim -> UI data and
/// focus changes, OnSync), the selection's refresh
/// (CWldSession::CheckForNecessaryUIRefresh), then the factory queue and the
/// game UI's beat functions (CUIManager::DoBeat); last, the beat's army stats
/// document, if it has one, goes to GPGNet (GPGNET_SubmitArmyStats).
void world_beat(osc::lua::LuaState* sim_lua, osc::sim::SimState* sim, lua_State* uiL,
                osc::lua::SyncQueue& sync, const std::function<void()>& refresh_selection) {
    std::string army_stats;
    if (sim_lua) {
        army_stats = sync.deliver(sim_lua->raw(), uiL);
    }
    osc::lua::link_selection_sets(uiL);
    if (refresh_selection) {
        refresh_selection();
    }
    lua_pushstring(uiL, "__osc_factory_queue");
    lua_rawget(uiL, LUA_REGISTRYINDEX);
    auto* queue = static_cast<osc::lua::FactoryQueueDisplay*>(lua_touserdata(uiL, -1));
    lua_pop(uiL, 1);
    if (queue && sim) {
        queue->report_change(uiL, *sim);
    }
    if (sim) osc::lua::notify_focus_army_damage(uiL, *sim);
    osc::core::call_game_beat(uiL);
    if (!army_stats.empty()) {
        osc::lua::gpgnet_submit_army_stats(army_stats);
    }
}

/// Game over, as Moho reports it: once the sim has ended the session
/// (EndGame from the scenario's victory script, or the engine's own
/// adjudication without one), the UI hears uimain.NoteGameOver. Retail's
/// game-result UI (Sync.GameResult -> DoGameResult) announces the outcome and
/// offers the score screen; the view is not switched. The sim ticks no more,
/// and the UI and its beats go on.
void note_game_over_if_ended(osc::sim::SimState* sim, osc::GameStateManager& mgr, lua_State* uiL) {
    if (!sim || !sim->game_over() || mgr.game_over()) return;
    mgr.set_game_over(true);
    const osc::i32 result = sim->player_result();
    spdlog::info("Game over: {}", result == 1   ? "VICTORY"
                                  : result == 2 ? "DEFEAT"
                                  : result == 3 ? "DRAW"
                                                : "ended");
    osc::core::call_note_game_over(uiL);
}

void watch_replay(const osc::sim::ReplayPlayback& playback, osc::sim::SimState& sim,
                  lua_State* uiL) {
    playback.start(sim);
    osc::lua::set_focus_army(sim.lua_state(), uiL, -1);
}

/// The world is loaded, as Moho's WLD_DoInitializing hands over: the UI
/// starts again on cleared root frames (UI_StartGameUI), the sim's first
/// sync reaches the UI (its OnSync: a campaign's Sync.CampaignMode, set as
/// its armies are made), the loading dialog stops, then FA's game interface
/// is built (gamemain.CreateUI), which reads what that sync brought: a
/// campaign's interface stays up for its intro's NIS to hide, a skirmish's
/// hides until the loading screen's fade slides it in.
void finish_world_ui(lua_State* uiL, osc::ui::WldUIProvider& wld, bool is_replay,
                     osc::lua::LuaState* sim_lua, osc::sim::SimState* sim,
                     osc::lua::SyncQueue& sync, const osc::sim::SelectionSetLabels* saved_sets) {
    constexpr std::string_view kClearRoot = "GetFrame(0):Destroy()";
    if (luaL_loadbuffer(uiL, kClearRoot.data(), kClearRoot.size(), "clear root frame") != 0 ||
        lua_pcall(uiL, 0, 0, 0) != 0) {
        spdlog::warn("Clearing the root frame: {}", lua_tostring(uiL, -1));
        lua_pop(uiL, 1);
    }
    osc::core::call_start_game_ui(uiL);
    world_beat(sim_lua, sim, uiL, sync);
    if (saved_sets) {
        osc::lua::restore_selection_sets(uiL, *saved_sets);
    }
    wld.stop_loading_dialog(uiL);
    wld.create_game_interface(uiL, is_replay);
}

/// Pump N UI frames: resume coroutines, fire OnBeat, fire beat functions.
void pump_ui_frames(osc::lua::LuaState& ui_lua_state, osc::sim::ThreadManager& ui_thread_manager,
                    osc::lua::BeatFunctionRegistry& beat_registry, int count,
                    osc::u32& ui_frame_counter) {
    lua_State* uL = ui_lua_state.raw();
    for (int i = 0; i < count; i++) {
        ui_frame_counter++;
        osc::lua::advance_ui_clock(uL, 1.0 / 60.0);
        ui_thread_manager.resume_all(ui_frame_counter);
        osc::core::call_on_beat(uL, 1.0 / 30.0);
        beat_registry.fire_all(uL);
    }
}

void pump_ui_frames_with_controls(osc::lua::LuaState& ui_lua_state,
                                  osc::sim::ThreadManager& ui_thread_manager,
                                  osc::lua::BeatFunctionRegistry& beat_registry,
                                  osc::ui::UIControlRegistry& ui_registry, int count,
                                  osc::u32& ui_frame_counter) {
    lua_State* uL = ui_lua_state.raw();
    osc::ui::UIDispatch dispatch;
    for (int i = 0; i < count; i++) {
        ui_frame_counter++;
        osc::lua::advance_ui_clock(uL, 1.0 / 60.0);
        ui_thread_manager.resume_all(ui_frame_counter);
        dispatch.update_controls(uL, ui_registry, 1.0 / 60.0);
        dispatch.dispatch_events(uL, ui_registry);
        osc::core::call_on_beat(uL, 1.0 / 30.0);
        beat_registry.fire_all(uL);
    }
}

} // namespace osc::app
