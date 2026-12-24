#pragma once

#include "core/types.hpp"
#include "sim/entity_id.hpp"
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace osc::sim {

/// Func name of a UserUnit:ProcessInfo(action, value) request (Args Action,
/// Value; unit_ids = the unit). Handled by the engine, not SimCallbacks.lua.
inline constexpr const char* kProcessInfoCallback = "__osc_ProcessInfo";

/// Func name of the UI's unit-setting requests: SetPaused, SetFireState,
/// ToggleFireState, ToggleScriptBit, SetAutoMode and SetAutoSurfaceMode
/// (Args Setting, Value, and Bit for a script bit; the UI resolves a toggle
/// to the value it sets). Handled by the engine.
inline constexpr const char* kUnitSettingCallback = "__osc_UnitSetting";

/// Func name of DecreaseBuildCountInQueue(index, count) (Args Index, Count;
/// unit_ids = the factory). Handled by the engine. Recordings from before it
/// sent kDecreaseCommandCountCallback still carry it.
inline constexpr const char* kDecreaseBuildCountCallback = "__osc_DecreaseBuildCount";

/// Func name of IncreaseBuildCountInQueue(index, count) (Args Index, Count;
/// unit_ids = the factory). Handled by the engine. Recordings from before
/// it sent inserts (replay version 20) still carry it.
inline constexpr const char* kIncreaseBuildCountCallback = "__osc_IncreaseBuildCount";

/// Func name of a dropped player's defeat (Args Army, 0-based), which the
/// game loop decided between beats and the sim applied in the next one.
/// Recordings from before command sources still carry it.
inline constexpr const char* kDefeatArmyCallback = "__osc_DefeatArmy";

/// Func name of a dropped player's command source ending (Args Source):
/// Moho's CMDST_CommandSourceTerminated, which the game loop decides between
/// beats and the sim applies in the next one (SimState::
/// terminate_command_source).
inline constexpr const char* kCommandSourceTerminatedCallback = "__osc_CommandSourceTerminated";

/// Func name of a pause request (M218f): its command's source asks (Moho's
/// CMDST_RequestPause).
inline constexpr const char* kRequestPauseCallback = "__osc_RequestPause";

/// Moho's CMDST_Resume and CMDST_SingleStep, as kRequestPauseCallback.
inline constexpr const char* kResumeCallback = "__osc_Resume";
inline constexpr const char* kSingleStepCallback = "__osc_SingleStep";

/// Func name of a loaded game's post-load: Moho's SimSync.SyncPlayableRect,
/// then the global OnPostLoad(), which re-send to the new UI what only the
/// sim remembers (campaign mode, objectives, transmissions...). A load
/// schedules it, so it is in the game's history and replays with it.
inline constexpr const char* kPostLoadCallback = "__osc_PostLoad";

/// Func name of Moho's CMDST_SetCommandTarget: order `Command` of the units
/// gets entity `Target`, or the point X, Y, Z (unit_ids = its units).
inline constexpr const char* kSetCommandTargetCallback = "__osc_SetCommandTarget";

/// Func name of Moho's CMDST_RemoveCommandFromQueue: order `Command` off
/// each named unit's queue (unit_ids).
inline constexpr const char* kRemoveCommandCallback = "__osc_RemoveCommand";

/// Func name of Moho's CMDST_SetCommandType, as the UI sends it: move order
/// `Command` of the named units (unit_ids) made a patrol (`Type`).
inline constexpr const char* kSetCommandTypeCallback = "__osc_SetCommandType";

/// Func name of Moho's CMDST_CreateUnit, as CreateUnitAtMouse sends it: a
/// cheat making a complete unit of `Blueprint` for `Army` (0-based) at X, Z,
/// facing `Heading` (radians).
inline constexpr const char* kCreateUnitCallback = "__osc_CreateUnit";
/// Func name of Moho's CMDST_WarpEntity, as TeleportSelectedUnits sends it:
/// a cheat warping unit `Entity` to X, Y, Z (as Unit::Warp places it).
inline constexpr const char* kWarpEntityCallback = "__osc_WarpEntity";

/// Func name of Moho's CMDST_DecreaseCommandCount, as DeleteCommand and
/// DecreaseBuildCountInQueue send it:
/// order `Command` made `Count` fewer; an order at none leaves every queue.
inline constexpr const char* kDecreaseCommandCountCallback = "__osc_DecreaseCommandCount";

/// Func name of a network game's save (OE-128; Args Name): every player
/// saves the game, each their own copy, after the tick it runs on. Only a
/// network game sends it (a single-player save is written at once).
inline constexpr const char* kSaveGameCallback = "__osc_SaveGame";

/// Func name of Moho's CMDST_ExecuteLuaInSim, as ExecLuaInSim sends it: with
/// cheats on, the sim's global function `Func` called with the one value
/// lua_args holds.
inline constexpr const char* kExecLuaInSimCallback = "__osc_ExecLuaInSim";
/// Func name of Moho's CMDST_ExecuteDebugCommand, as DoSimCommand sends it:
/// the sim console's `Command` line, run with the cursor at X, Y, Z, the
/// `FocusArmy` (0-based, -1 for none) and the selection (unit_ids).
inline constexpr const char* kDebugCommandCallback = "__osc_DebugCommand";

/// The engine's own callbacks start with this; a script may not issue one.
inline constexpr const char* kEngineCallbackPrefix = "__osc_";

/// A SimCallback argument: FA's callbacks carry strings, numbers and bools.
using SimCallbackArg = std::variant<std::string, f64, bool>;

struct SimCallbackEntry {
    std::string func_name;
    // Args of the engine's own callbacks, and of a script's in replays
    // before v13. Ordered, so every peer builds the args table the same way.
    std::map<std::string, SimCallbackArg> args;
    // A script's Args given as one value, in replays v8 to v12.
    std::optional<SimCallbackArg> value;
    // Optional: selected unit entity IDs (when addUnitSelection=true)
    std::vector<EntityId> unit_ids;
    // A script's Args as lua_to_bytes wrote them (Moho's SCR_ToByteStream).
    std::optional<std::string> lua_args;
};

class SimCallbackQueue {
public:
    /// Takes a pushed callback at once if it can (false: it waits for drain()).
    using Send = std::function<bool(SimCallbackEntry&)>;

    /// Moho's UI hands each SimCallback to its sim driver as it is made, in
    /// turn with the orders issued around it.
    void set_send(Send send) { send_ = std::move(send); }

    void push(SimCallbackEntry entry) {
        if (send_ && send_(entry)) {
            return;
        }
        queue_.push_back(std::move(entry));
    }

    std::vector<SimCallbackEntry> drain() {
        std::vector<SimCallbackEntry> result;
        result.swap(queue_);
        return result;
    }

    bool empty() const { return queue_.empty(); }
    const std::vector<SimCallbackEntry>& waiting() const { return queue_; }

private:
    Send send_;
    std::vector<SimCallbackEntry> queue_;
};

} // namespace osc::sim
