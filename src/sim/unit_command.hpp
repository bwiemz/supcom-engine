#pragma once

#include "core/types.hpp"
#include "sim/entity.hpp" // Vector3

#include <string>
#include <vector>

namespace osc::sim {

enum class CommandType : u8 {
    Stop = 1,
    Move = 2,
    Attack = 10,
    Guard = 15,
    Patrol = 16,
    BuildMobile = 20,     // engineer builds structure/unit at position
    BuildFactory = 21,    // factory produces unit at own position
    Reclaim = 25,         // engineer reclaims prop/wreckage/unit
    Repair = 30,          // engineer repairs damaged unit
    Upgrade = 35,         // structure upgrades to next tier
    Capture = 40,         // engineer captures enemy unit
    Dive = 45,            // submarine submerge/surface toggle
    Enhance = 50,         // ACU/SACU self-enhancement (same unit)
    TransportLoad = 60,   // ground unit → load into transport (target_id = transport)
    TransportUnload = 61, // transport → unload its cargo (or unload_ids) at position
    Nuke = 70,            // launch a nuke at a position (M206)
    Tactical = 71,        // launch a tactical missile at a unit or position
    Overcharge = 72,      // overcharge attack (ACU ability)
    Sacrifice = 73,       // sacrifice unit to speed up construction
    Teleport = 74,        // teleport to target position
    Ferry = 75,           // ferry route waypoint (transport loop)
    // Silo builds (IssueSiloBuildNuke/Tactical): applied to the unit's silo,
    // not queued, so ordering a missile does not cancel what it is doing.
    SiloBuildNuke = 76,
    SiloBuildTactical = 77,
    // A land unit waiting at a ferry beacon to be carried (IssueTransportLoad
    // at a beacon; Moho's CUnitWaitForFerryTask). target_id = the beacon.
    WaitForFerry = 78,
    // An aircraft docks at an air staging platform to refuel and repair
    // (the orders panel's Dock; Moho's UNITCOMMAND_Dock, M206r). target_id =
    // the platform. A TransportLoad onto a platform docks the same way.
    Dock = 79,
    // A Lua task order (Moho's UNITCOMMAND_Script, M206w): the class its
    // script_args' TaskName names runs it (retail's EnhanceTask,
    // TargetLocation).
    Script = 80,
    // An attack-move (Moho's UNITCOMMAND_AggressiveMove): one leg of a
    // patrol, engaging and, for engineers, reclaiming and repairing on the
    // way; the order ends where it arrives.
    AggressiveMove = 81,
    // A cheat (Moho's UNITCOMMAND_DestroySelf, the console's
    // DestroySelectedUnits): the unit destroyed as the order comes up. The
    // sim refuses it without cheats.
    DestroySelf = 82,
    // Moho's UNITCOMMAND_SpecialAction (a command mode's RULEUCC_SpecialAction,
    // at a unit or the ground): as the order comes up, the unit's script hears
    // OnSpecialAction(location), and the order ends. Only a unit with
    // RULEUCC_SpecialAction takes one.
    SpecialAction = 83,
    // Moho's UNITCOMMAND_Pause (IssuePause, the console's IssueCommand
    // Pause): as the order comes up the unit's pause is toggled, and the
    // order is done.
    Pause = 84,
    // Moho's UNITCOMMAND_AssistMove: the Transport order given to air
    // transports with land units (the command mode's RULEUCC_Transport arm).
    // Its transports carry the land units that get there sooner carried
    // (CUnitAssistMoveTask); the land units drive there, or board the
    // transport that comes for them.
    AssistMove = 85,
    // Moho's UNITCOMMAND_TransportReverseLoadUnits: a transport's Transport
    // order on a unit that calls transports. target_id = that unit.
    TransportReverseLoad = 86,
    // Moho's UNITCOMMAND_KillSelf (IssueKillSelf, the console's KillSelectedUnits).
    KillSelf = 87,
    AssistCommander = 88,
};

/// Moho's CommandIsInstant: an order that takes no move of its own.
inline bool instant_order(CommandType type) {
    switch (type) {
    case CommandType::Stop:
    case CommandType::Dive:
    case CommandType::BuildMobile:
    case CommandType::Nuke:
    case CommandType::Tactical:
    case CommandType::Teleport:
    case CommandType::Reclaim:
    case CommandType::Capture:
    case CommandType::Upgrade:
    case CommandType::DestroySelf:
    case CommandType::KillSelf: return true;
    default: return false;
    }
}

/// Moho's UNITCOMMAND number of an order (faf-re SSTICommandIssueData.h's
/// EUnitCommandType): the commandType GetCommandQueue and
/// GetHighlightCommand report, which FAF's scripts compare
/// (UnitQueueDataToCommand). `formed`: laid out in a formation (a FormMove,
/// FormAttack, FormPatrol or FormAggressiveMove).
inline int moho_command_number(CommandType type, bool formed) {
    switch (type) {
    case CommandType::Stop: return 1;
    case CommandType::Move: return formed ? 4 : 2;
    case CommandType::Dive: return 3;
    case CommandType::SiloBuildTactical: return 5;
    case CommandType::SiloBuildNuke: return 6;
    case CommandType::BuildFactory: return 7;
    case CommandType::BuildMobile: return 8;
    case CommandType::Attack: return formed ? 11 : 10;
    case CommandType::Nuke: return 12;
    case CommandType::Tactical: return 13;
    case CommandType::Teleport: return 14;
    case CommandType::Guard: return 15;
    case CommandType::Patrol: return formed ? 18 : 16;
    case CommandType::Ferry: return 17;
    case CommandType::Reclaim: return 19;
    case CommandType::Repair: return 20;
    case CommandType::Capture: return 21;
    // A wait at a ferry beacon is Moho's TransportLoadUnits at the beacon
    case CommandType::TransportLoad:
    case CommandType::WaitForFerry: return 22;
    case CommandType::TransportReverseLoad: return 23;
    case CommandType::TransportUnload: return 24;
    case CommandType::Upgrade: return 27;
    // retail issues an enhancement as a Script order (EnhanceTask)
    case CommandType::Script:
    case CommandType::Enhance: return 28;
    case CommandType::Sacrifice: return 32;
    case CommandType::Pause: return 33;
    case CommandType::Overcharge: return 34;
    case CommandType::AggressiveMove: return formed ? 36 : 35;
    case CommandType::Dock: return 39;
    case CommandType::KillSelf: return 30;
    case CommandType::DestroySelf: return 31;
    case CommandType::AssistMove: return 37;
    case CommandType::SpecialAction: return 38;
    case CommandType::AssistCommander: return 29;
    }
    return 0;
}

/// Where an AssistMove order is (Moho's IAiCommandDispatchImpl arm for it,
/// then CUnitAssistMoveTask's states for a transport's).
enum class AssistPhase : u8 {
    Start,         ///< not yet dispatched: who carries it out, and how
    Preparing,     ///< a transport's: it looks for units to carry 2 ticks on
    Waiting,       ///< a transport's: looking (CUnitAssistMoveTask::Wait)
    Loading,       ///< a transport's: picking units up (its CUnitLoadUnits)
    Unloading,     ///< a transport's: setting them down at the goal (CUnitUnloadUnits)
    Finishing,     ///< a transport's: none left to carry; it goes to the goal
    Walking,       ///< a land unit's: it drives to the goal, or boards its transport
    LoadPreparing, ///< a transport's: its load made, which takes its units next tick
};

/// CUnitPodAssist's task states.
enum class PodPhase : u8 { Preparing, Waiting, Starting, Processing, Complete };

/// Where a refuel order is (Moho's CUnitRefuel task states, M206r).
enum class DockPhase : u8 {
    Reserve,  ///< asking the platform for a slot, heading for it meanwhile
    Approach, ///< flying to the slot's bone, down to it, turning to its facing
    Docked,   ///< attached: refuelling and repairing until full
    Lift,     ///< released: climbing back to its flying height
};

/// Moho's CUnitFireAtTask states (ETaskState).
enum class FireAtPhase : u8 { Preparing, Waiting, Starting, Processing, Complete };

/// Moho's CUnitFireAtTask, the task of a Nuke or Tactical order: the weapon it chose (an index,
/// -1 none) and its own copy of the order's target, as the task was made.
struct FireAtTask {
    FireAtPhase phase = FireAtPhase::Preparing;
    i32 weapon = -1;
    Vector3 target_pos;
    EntityId target_id{};
    EntityId blip{};
    i32 target_point = -1;
};

struct UnitCommand {
    // What every tick reads of a unit's first order comes first, together
    // (StableQueue::prefetch_front).
    CommandType type = CommandType::Stop;
    /// Unit::begin_order has run for it: the order has started (a patrol's
    /// leg, until it goes round). Runtime state.
    bool begun = false;
    bool end_walk = false;
    /// An order a patrol broke off for, ahead of it (Moho's patrol task
    /// handing its unit to a refuel, attack, reclaim or repair task). A
    /// refuel gives up, rather than waits, when there is no room, and ends
    /// without waiting for others. Runtime state.
    bool from_patrol = false;
    /// An Attack a guard broke off for, ahead of it (Moho's guard task
    /// pushing its attack task, SetEnemy). Runtime state.
    bool from_guard = false;
    /// A guard back from a fight, going home before it looks about again
    /// (Moho's guard task in its Starting state). Runtime state.
    bool guard_returning = false;
    u32 command_id = 0; // unique ID for IsCommandsActive tracking
    /// A patrol's or guard's ticks to wait before it next looks about
    /// (Moho's patrol and guard tasks run every 6 ticks), or a patrol's
    /// break-off's before it starts. Runtime state.
    i32 patrol_scan = 0;
    /// A patrol leg's task runs, and whether it has set out (Moho's
    /// CUnitPatrolTask mTickCounter and mMoving). Runtime state.
    i32 patrol_runs = 0;
    bool patrol_moving = false;
    Vector3 target_pos;
    EntityId target_id{}; // entity ID for Attack/Guard
    /// The recon blip the order names, as Moho's CAiTarget keeps it; target_id is then its unit.
    EntityId blip{};
    /// What a build order builds. A player's Guard of a structure names that structure's
    /// (Unit::guard_structure). Empty for any other order.
    std::string blueprint_id;
    /// Moho's mIndex: the id of the queued order this one goes in before;
    /// with its top byte 0xFF, to the back.
    u32 insert_before = 0xFFFFFFFFu;
    /// Moho's CUnitCommand::mInstanceSerial: when the order was made, among all (0: not yet).
    u32 serial = 0;
    /// A group order's formation (a /lua/formations.lua function, e.g.
    /// AttackFormation; see SimState::join_formation). Empty: every unit to
    /// the target.
    std::string formation;
    /// The formation's facing, as IssueFormMove's degrees give it (south 0,
    /// east 90: the engine's heading). Unset: the script's slots as they are
    /// (a platoon's order). For BuildMobile, the structure's angle as
    /// BuildStructure's place gives it.
    bool has_facing = false;
    f32 facing = 0;
    /// The formation's whole orientation, as Moho's order carries it (mOri).
    Quaternion orientation;
    /// The formation moves as one, at its slowest unit's pace (Moho's
    /// FormMove); false: Moho's Move given a formation, each unit to its
    /// slot at its own pace.
    bool form_move = true;
    /// Held to this speed (a formation keeps its slowest unit's pace); 0:
    /// the unit's own. Set as the unit starts a formation order.
    f32 speed_cap = 0;
    /// A formation order that moves as one (`form_move`): its units, which
    /// share its command_id, move in one formation layer.
    bool formed = false;
    /// Moho's FormAttack (IssueFormAttack): its task's mIgnoreFormationUpdates
    bool form_attack = false;
    /// The attack task's mFormation: the unit has a place in its order's formation
    bool has_slot = false;
    /// The FormAttack task's mIgnoreFormationUpdates cleared
    bool formation_dropped = false;
    /// An Attack's target point on its unit (Moho's CAiTarget targetPoint);
    /// -1: the unit's centre.
    i32 target_point = -1;
    /// A TransportUnload's cargo to drop, chosen when the order is issued
    /// (IssueTransportUnloadSpecific's category, as Moho's
    /// UNITCOMMAND_TransportUnloadSpecificUnits carries its unit set). The
    /// rest stays aboard. Empty: all of it.
    std::vector<EntityId> unload_ids;
    /// A Script order's Lua table (TaskName and its task's data), as
    /// lua_to_bytes wrote it.
    std::string script_args;
    /// The order a coordinated attack goes with (Moho's SSTICommandIssueData second id); 0: none.
    u32 coordinate_with = 0;
    /// Which script task runs this order (runtime state; 0 until one
    /// starts): the unit's task serial.
    u32 task_serial = 0;
    /// A factory build's units still to make, and the most it has been
    /// raised to (Moho's CUnitCommand mCount and mMaxCount; BuildFactory
    /// only). An issued order is one unit; only an IncreaseBuildCountInQueue
    /// recorded before inserts raises one, and a repeating factory's order
    /// goes round the queue whole, its count back at the most.
    i32 count = 1;
    i32 max_count = 1;
    /// The order a factory build under way was started for, once an order put
    /// in ahead took its place (Moho's CFactoryBuildTask holds its own); 0:
    /// this one. Runtime state.
    u32 work_order = 0;
    /// A factory command (Moho's IssueFactoryCommand, M206k): it goes to the
    /// units' rally orders, not their queues, and a fresh one clears those.
    /// A player's move, patrol or transport call to a selected factory.
    bool factory = false;
    /// Moho's factory-issued command: a rally order a unit took from its
    /// factory, or IssueMoveOffFactory's move.
    bool from_factory = false;
    /// An OverCharge's weapon has fired for it (runtime state: not sent
    /// with the order).
    bool launched = false;
    /// The order has handed its unit to the script (a teleport's
    /// OnTeleportUnit, an OverCharge's OnEnableWeapon); runtime state.
    bool started = false;
    /// Out of reach, the unit was sent just clear of its target, and works
    /// from where it arrives or gives up (build, repair, reclaim, capture;
    /// see sim/work_range.hpp); an attack on a unit, its unit on the ground
    /// was sent at its target weapon's square about the target; runtime state.
    bool approached = false;
    /// The attack has handed its target to the attacker (Moho's desired target): within a weapon's
    /// reach, or an aircraft's EngageDistance. Runtime state.
    bool engaged = false;
    /// Moho's CUnitAttackTargetTask carries it out: an attack, or an OverCharge given its task.
    bool attack_task() const {
        return type == CommandType::Attack || (type == CommandType::Overcharge && started);
    }
    /// The ticks until an attack in reach next runs Moho's TASKSTATE_Complete, which stops its
    /// unit and faces its target AttackAngle off; zero: it sleeps. Runtime state.
    i32 facing_clock = 0;
    /// An attack on a unit too close to it backing off (Moho's attack task in its Starting state):
    /// 0, none; else the ticks until the task looks again, at 1. Runtime state.
    i32 backoff_wait = 0;
    /// An attack on a unit: its target's aim point when the attack last set its unit's goal on the
    /// ground (Moho's mTargetPosition). Runtime state.
    Vector3 goal_aim;
    /// A build's site skirt, looked up once from its blueprint (runtime
    /// state; 0 until then).
    f32 site_skirt_x = 0;
    f32 site_skirt_z = 0;
    /// A build's site has no prop left to reclaim first; the wreck it
    /// rebuilds, and the start that gives (Moho's mPendingBuildEntity and
    /// CBuildTaskHelper delta); the prop being reclaimed off it (Moho's
    /// reclaim task under the build task, not an order). Runtime state.
    bool site_cleared = false;
    /// A mobile build's task has prepared: checked its site and sent its
    /// builder there. It aims from the next tick, as Moho's
    /// CUnitMobileBuildTask leaves TASKSTATE_Preparing returning 1. A guard's
    /// helper is walking to a structure factory's build place: set when the
    /// walk is sent, cleared when it ends, so a later move is not taken for
    /// it. An attack's task has passed Preparing and Waiting. Runtime state.
    bool prepared = false;
    /// A mobile build's or a repair's task has found its target in range
    /// (Moho's TASKSTATE_Waiting), and a mobile build's has turned to it
    /// (TASKSTATE_Starting): it looks at neither again. Runtime state.
    bool reached = false;
    /// A mobile build's task has passed TASKSTATE_Waiting: Moho's UNITSTATE_Building, which
    /// only the task's end clears. Runtime state.
    bool building = false;
    bool faced = false;
    EntityId rebuild_wreck_id{};
    f32 rebuild_bonus = 0;
    EntityId clearing_prop_id{};
    bool clearing_approached = false;
    /// A Nuke's or Tactical's task, its waits in task_wait. Runtime state.
    FireAtTask fire_at;
    /// A ferry route's first order: the beacon it loads at (runtime state; 0
    /// until the route starts).
    EntityId beacon_id{};
    /// A WaitForFerry order: the ferry that took the unit, which it boards;
    /// a land unit's AssistMove: the transport that took it to carry it
    /// (Moho's AssignedTransportRef; runtime state, 0 until one does).
    EntityId assigned_id{};
    /// A factory build whose unit is done: ticks until it next looks at
    /// whether the factory is still busy rolling the unit off (runtime
    /// state; 0 while it builds). See Unit::order_build_in_place.
    i32 rolloff_wait = 0;
    /// A build or repair its army's unit cap or its unit's pause stopped:
    /// ticks until it tries again, as Moho's tasks wait 10 there; an
    /// AssistMove's transport's ticks until it next looks for units to carry
    /// (runtime state; 0 otherwise).
    i32 task_wait = 0;
    /// Where an AssistMove is (runtime state).
    AssistPhase assist_phase = AssistPhase::Start;
    /// A mobile build: the times it has found units on its site (Moho's
    /// CUnitMobileBuildTask::mPlacementRetryCount; runtime state).
    i32 site_tries = 0;
    /// A sacrifice whose OnStartSacrifice has run: ticks until it gives
    /// itself (Moho's task returns 10, which retail runs 9 ticks on).
    /// Runtime state.
    i32 sacrifice_wait = 0;
    /// A carrier's unload that launches its stored units (M206q; runtime
    /// state): those still to go, and ticks until the next leaves (-1: the
    /// launch has not started).
    std::vector<EntityId> launch_queue;
    i32 launch_wait = -1;
    /// A refuel order (M206r; runtime state): its phase, and ticks until it
    /// next looks (Moho's task waits: 9 ticks between asks for a slot and
    /// between checks of a docked unit's tank).
    DockPhase dock_phase = DockPhase::Reserve;
    i32 dock_wait = 0;
    /// Always -1: the tasks a guard hands out are orders of their own, their wait `patrol_scan`.
    /// Kept for the save's and the checksum's layout.
    i32 handout_wait = -1;
    /// An engineer guarding a factory has walked up to it (Moho's guard
    /// task's Preparing). Runtime state.
    bool guard_prepared = false;
    /// Moho's CUnitGuardTask constructor's flag.
    bool guard_ward_unfinished = false;
    /// Moho's CUnitGuardTask::mTrackGuardedUnit, of the ward as the guard last found it.
    bool guard_bound = false;
    /// Moho's CUnitRepairTask isSilo.
    bool silo_assist = false;
    /// Runtime state.
    PodPhase pod_phase = PodPhase::Waiting;
    /// What a patrol leg has gone to reclaim, not to be picked again on it
    /// (Moho's patrol task's entity set). Runtime state.
    std::vector<EntityId> patrol_claimed;
    /// Where the unit stood as its patrol leg began (Moho's patrol task
    /// builds its search box then). Runtime state.
    Vector3 patrol_from;
    /// A guard's or patrol's break-off Attack has come within weapon range
    /// of its target (Moho's attacker has its desired target then): from
    /// now on it ends once the unit is GuardReturnRadius from its anchor.
    /// Runtime state.
    bool leash_armed = false;
    /// That leash's anchor: the guarded unit, while it lives (0: none),
    /// else the point (Moho's GuardedPos: a guarded point, or where a patrol
    /// broke off). Runtime state.
    EntityId leash_anchor_id{};
    Vector3 leash_anchor_pos;
    /// A formation order's place for its unit, or the goal a factory-issued
    /// move that was the unit's last order settled on, as it started, and the
    /// target it was for (runtime state; see Unit::begin_order). A Guard's:
    /// its place by what it guards (Unit::guard_place), kept once its
    /// reservation is freed, or in its formation (Unit::guard_point_place).
    bool goal_prepared = false;
    Vector3 prepared_goal;
    Vector3 prepared_for;
};

inline EntityId load_transport(const UnitCommand& c) {
    return c.assigned_id ? c.assigned_id : c.target_id;
}

/// Moho's UNITCOMMAND number of order `c` (see the CommandType overload): an
/// unload of chosen cargo is TransportUnloadSpecificUnits. The engine has no
/// order Moho numbers 9 (BuildAssist: a build helped is a Repair here), 26,
/// 31, 33, 37 or 38.
inline int moho_command_number(const UnitCommand& c) {
    if (c.type == CommandType::TransportUnload && !c.unload_ids.empty()) return 25;
    return moho_command_number(c.type, c.formed || c.form_attack);
}

} // namespace osc::sim
