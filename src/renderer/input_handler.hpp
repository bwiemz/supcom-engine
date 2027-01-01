#pragma once

#include <functional>

#include "core/types.hpp"
#include "renderer/build_template.hpp"
#include "renderer/recon_view.hpp"
#include "sim/build_placement.hpp"
#include "sim/formation.hpp"
#include "sim/sim_callback_queue.hpp"
#include "sim/entity.hpp" // Vector3
#include "sim/unit_command.hpp"
#include "sim/world_snapshot.hpp"

#include <array>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace osc::sim {
class SimState;
class Unit;
}

namespace osc::sim {
struct BoneData;
}

namespace osc::renderer {

class Frustum;

// renderer/command_graph_renderer.hpp has it, but reaches Vulkan (and VMA), which the Lua
// bindings that include this header don't build with
struct CommandGraphNode;

class Camera;
class ReconView;
class Renderer;
struct BuildGhost;

/// FA's command mode (/lua/ui/game/commandmode.lua): what a world click
/// does after the player picked a build icon or an order button.
/// Whether (x, z) is inside the convex quad `q` on the ground (corners in
/// order, either way round)
bool inside_ground_quad(const std::array<sim::Vector3, 4>& q, f32 x, f32 z);

/// A ray: where it starts and its direction, of unit length.
struct PickRay {
    sim::Vector3 origin;
    sim::Vector3 dir;
};

/// A unit blueprint's fields CUIWorldView::UpdateSelection picks by, and
/// SelectionDragger::DragRelease boxes by
struct PickBlueprint {
    f32 oob_test_zoom = 0.0f;
    f32 y_offset = 0.5f;
    f32 use_top_amount = 0.0f;
    f32 mesh_scale_x = 1.0f;
    f32 mesh_scale_y = 1.0f;
    f32 mesh_scale_z = 1.0f;
};
using PickBlueprintOf = std::function<PickBlueprint(const std::string& bp)>;

/// What the camera sees through a square of the screen: four planes
/// through the eye, their normals facing in.
struct PickSolid {
    sim::Vector3 eye;
    std::array<sim::Vector3, 4> inward;
};

bool solid_meets_box(const PickSolid& solid, const sim::Vector3& lo, const sim::Vector3& hi);

/// How far along `ray` it first meets the box centred at `centre`, turned
/// by `orient`, with half sizes `half` along its own axes; nothing if it
/// misses (or the box is wholly behind it). From inside, 0.
std::optional<f32> ray_box_distance(const PickRay& ray, const sim::Vector3& centre,
                                    const sim::Quaternion& orient, const sim::Vector3& half);

/// Where world point `p` is on a `width` x `height` screen by the camera's
/// `view_proj` (column-major, as Camera::view_proj), in pixels from the top
/// left; nothing behind the camera.
std::optional<std::array<f32, 2>> screen_point(const std::array<f32, 16>& view_proj,
                                               const sim::Vector3& p, f32 width, f32 height);

/// Rejected by Moho's UserUnit::IsSelectable.
bool aboard(const sim::Unit& unit);

/// Whether the player may select `e`: a live unit not made unselectable
/// (SetUnSelectable), not aboard, not still being built, and not
/// INSIGNIFICANTUNIT (the Cybran build bots, which Moho's selection skips)
bool selectable(const sim::Entity& e);

struct WorldBox {
    std::array<f32, 3> lo;
    std::array<f32, 3> hi;
};

/// The box in the world around `model`'s mesh (which it must have), placed,
/// turned and scaled so.
WorldBox mesh_world_box(const sim::BoneData& model, const sim::Vector3& position,
                        const sim::Quaternion& orientation, const sim::Vector3& scale);

/// Whether a unit's mesh box meets the view; without a mesh, whether its
/// position is inside (Moho's SpatialDB::CollectInView).
bool in_view(const Frustum& view, const sim::Entity& e);

sim::EntityId carrier_of(const sim::Entity& e);

std::vector<sim::EntityId>
highest_selection_priority(const std::vector<std::pair<sim::EntityId, int>>& units);

/// A unit's priority in a drag box, the lowest number taken: its
/// General.SelectionPriority. On FAF's data an unfinished LOWSELECTPRIO unit's
/// is 6, after every other (FA-Binary-Patches section/selectionPriority.cpp).
int drag_selection_priority(const sim::Unit& unit, bool faf_exe);

/// A Script order as UserScriptCommand.lua's VerifyScriptCommand let it go:
/// its AuthorizedUnits, and the rest of its answer, the task's data, as
/// sim::lua_to_bytes writes it.
struct VerifiedScript {
    std::vector<sim::EntityId> units;
    std::string args;
};

struct CommandMode {
    std::string mode; ///< "build", "order", "ping"...; empty for none
    std::string name; ///< blueprint id (build) or order cap, e.g. RULEUCC_Attack
    f32 footprint_x = 1.0f; ///< build: the structure's footprint
    f32 footprint_z = 1.0f;
    bool drag_build = false; ///< build: a drag lays a line of it (DRAGBUILD)
    f32 drag_spacing = 0.0f; ///< build: the line's spacing, its skirt
    /// build: Physics.BuildRestriction's deposit, which the cursor snaps to
    sim::PlacementRules::Deposit deposit = sim::PlacementRules::Deposit::None;
    /// An ability's order (RULEUCC_Script, M206w): Moho's
    /// UI_VerifyScriptCommand, given the selection, the target (a unit, else
    /// 0 and the point) and whether the order replaces the units' queues.
    /// Its verdict, VerifyScriptCommand's in /lua/user/UserScriptCommand.lua:
    /// none, or the units it goes to and the task's data.
    std::function<std::optional<VerifiedScript>(const std::vector<sim::EntityId>& units,
                                                sim::EntityId target_id, const sim::Vector3& at,
                                                bool clear)>
        verify_script{};
};

/// A command a command-mode click issued, as FA's OnCommandIssued sees it.
struct IssuedCommand {
    std::string type;      ///< "BuildMobile", "Move", "Attack", ...
    sim::Vector3 position; ///< target point (build: the snapped center)
    sim::EntityId target_id{}; ///< target entity, if any
    std::string blueprint; ///< build: blueprint id
    bool clear = true;     ///< replaced the units' queues (no Shift)
    std::vector<sim::EntityId> units; ///< the units it was issued to
    bool targeted = true;             ///< false: none (Target.Type "None")
    std::string lua_params;           ///< its Lua data, as sim::lua_to_bytes writes it; empty: none
};

/// The engine side of FA's command mode, provided by the game loop (the
/// renderer layer does not talk to Lua): the current mode, the report of an
/// issued command (commandmode.OnCommandIssued), and a cancel
/// (EndCommandMode) for a right-click.
struct CommandModeHooks {
    std::function<CommandMode()> current;
    std::function<void(const IssuedCommand&)> issued;
    std::function<void()> cancel;
    /// Whether army `army` may build structure `bp` centred at (x, z)
    /// (StructurePlacement's `moving`); none: anywhere
    std::function<bool(i32 army, const std::string& bp, f32 x, f32 z, u32 moving)> can_place;
    /// commandgraph.lua's OnCommandDragBegin() and OnCommandDragEnd(event, cmdId)
    std::function<void()> drag_begin;
    std::function<void(u32 command, f32 mx, f32 my)> drag_end;
    /// A blueprint's footprint, for a build template's structures (none: 1x1)
    FootprintOf footprint;
    PickBlueprintOf pick_blueprint;
    /// /lua/formations.lua's AirFormations for `air`, else SurfaceFormations; unset: orders carry
    /// no formation
    std::function<std::vector<std::string>(bool air)> formation_scripts;
    std::function<std::vector<sim::FormationSlot>(const std::vector<sim::FormationMember>&,
                                                  const std::string& script, f32 facing)>
        formation_slots;
    /// gamemain.IsNISMode: a campaign's cinematic, which ends a formation drag
    std::function<bool()> nis_mode;
    /// uimain.lua's StartCursorText(x, y, text, color, seconds, flash) and StopCursorText()
    std::function<void(f32 x, f32 y, const char* text, const char* color, f32 seconds, bool flash)>
        start_cursor_text;
    std::function<void()> stop_cursor_text;
};

/// Moho's CFormation: the right button's drag formation
struct FormationDrag {
    static constexpr f32 kWait = 0.5f;
    sim::Vector3 at;
    sim::Vector3 mouse;
    f32 facing = 0;
    f32 wait = kWait;
    std::vector<sim::EntityId> units;
    std::string script;
    bool settled() const { return wait <= 0; }
};

/// A unit's place in a settled drag formation (CWldSession::RenderMeshPreviews); a unit its script
/// gives no slot has none
struct FormationGhost {
    std::string blueprint_id;
    sim::Vector3 position;
    f32 heading = 0;
};

/// A command graph waypoint dragged (Moho's UICommandDragger): where it is
/// drawn, and whether it may be dropped there; after the drop, until the
/// view shows the order moved
struct OrderDrag {
    u32 command_id = 0;
    sim::Vector3 at;
    bool valid = true;
    bool held = true;
};

/// Handles player input on the world: unit selection, command dispatch and
/// the drag selection box. The keys are FA's key map's (control groups
/// included).
class InputHandler {
public:
    /// A double-click's second click comes this soon after the first, and
    /// this near on screen (Windows' GetDoubleClickTime and SM_CXDOUBLECLK).
    static constexpr f64 kDoubleClickSeconds = 0.5;
    static constexpr f32 kDoubleClickPixels = 2.0f;

    /// Set which army the player controls (0-based).
    void set_player_army(i32 army) { player_army_ = army; }
    i32 player_army() const { return player_army_; }

    /// Process input each frame. Call after poll_events.
    /// `mouse_over_ui` says whether the cursor is over FA's UI rather than
    /// the world (a WorldView or nothing); it is asked only when a button
    /// goes down. A press that starts over the UI is the UI's and never
    /// selects, drags or orders in the world.
    void update(Renderer& renderer, sim::SimState& sim, f64 dt,
                const std::function<bool()>& mouse_over_ui = {});

    /// Currently selected unit IDs.
    const std::unordered_set<sim::EntityId>& selected() const { return selected_; }
    /// The session's extra select list (Moho's CWldSession mExtraSelection):
    /// the cargo the construction panel picks out of a selected transport.
    std::set<sim::EntityId>& extra_select() { return extra_select_; }
    const std::set<sim::EntityId>& extra_select() const { return extra_select_; }
    /// The session's active build template (Moho's CWldSession one), empty
    /// when none: GenerateBuildTemplateFromSelection, Set/Get and
    /// ClearBuildTemplates keep it.
    BuildTemplate& build_template() { return build_template_; }

    /// The structure being placed (the sim's build ghost), at the snapped
    /// spot under the cursor with whether it can be built there, or
    /// nothing when no structure is being placed.
    std::optional<BuildGhost> build_ghost(const Renderer& renderer,
                                          const sim::SimState& sim) const;

    /// The active build template's ghosts for a build drag from (x0, z0) to
    /// (x1, z1) (a click: both the same): the first, the rest in its `line`,
    /// each green or red on its own, none for a structure off the playable
    /// area (Moho's CBuildDragPreview); nothing when none is on it.
    std::optional<BuildGhost> template_ghost(const sim::SimState& sim, const CommandMode& mode,
                                             f32 x0, f32 z0, f32 x1, f32 z1) const;

    /// The structure being placed, centred at (wx, wz)
    BuildGhost ghost_at(const sim::SimState& sim, f32 wx, f32 wz) const;
    /// Structure `bp` (footprint `size_x` x `size_z`) centred at (wx, wz)
    BuildGhost ghost_at(const sim::SimState& sim, const std::string& bp, f32 size_x, f32 size_z,
                        f32 wx, f32 wz) const;

    /// Where this frame draws the world: clicks pick the unit the player
    /// sees under the cursor, not its position at the last tick. Without
    /// one (headless clicks) the live sim is used.
    void set_frame_view(const sim::FrameView& view) { view_ = view; }

    /// The player's intel: a click can't target a unit it doesn't show (a
    /// blip or a remembered structure it can; null: everything; M215b).
    void set_recon(const ReconView* recon) { recon_ = recon; }
    const ReconView* recon() const { return recon_; }
    /// How the player's army sees `e`: Seen without recon or a record of it.
    Sight sight(const sim::Entity& e) const;

    void set_command_mode_hooks(CommandModeHooks hooks) { mode_hooks_ = std::move(hooks); }

    /// A left-click at world (wx, wz) under command mode `mode`: route its
    /// order to the selected units. Build places `mode.name` at the snapped
    /// point (builders only); an order issues that cap, at the unit under the
    /// click when the order targets one, but a move is a patrol_click when it
    /// can be, and a ferry goes to the air transports, from where they are
    /// unless they all run a route already; a guard on no unit goes to the
    /// mobile ones. Formations go as Moho's DispatchOrderCommandMode gives them.
    /// Nothing when the mode has no world click (none, ping) or nothing takes
    /// the order.
    std::optional<IssuedCommand> click_in_command_mode(sim::SimState& sim, const CommandMode& mode,
                                                       f32 wx, f32 wz, bool shift,
                                                       bool ctrl = false);

    /// A plain right-click at world (wx, wz): each selected unit's default
    /// order there, as FA gives it. On an enemy: Attack (Capture for a unit
    /// that can capture but not attack). On an ally: Assist (Guard); Repair
    /// for an engineer on one under construction; a load for a unit it can
    /// carry; a Dock for an aircraft at a staging platform. On a wreck:
    /// Reclaim for an engineer. Units that can't take the order, and every
    /// unit on open ground, move there. One order per kind, routed to its
    /// units; what was issued comes back (headless clicks and tests).
    std::vector<IssuedCommand> right_click_at(sim::SimState& sim, f32 wx, f32 wz, bool shift);

    /// CUIWorldView's right button: the orders picked at the press, issued at the release, but a
    /// move pressed over a waypoint that starts a patrol starts it instead
    void right_press(sim::SimState& sim, f32 wx, f32 wz, bool shift, bool ctrl = false);
    void right_drag(std::optional<std::array<f32, 2>> cursor, f64 dt);
    std::vector<IssuedCommand> right_release(sim::SimState& sim);
    /// CFormation::LuaFinalize
    bool cycle_formation();
    const std::optional<FormationDrag>& formation_drag() const { return formation_; }
    const std::vector<FormationGhost>& formation_ghosts(const sim::SimState& sim);

    /// A build mode's press from (x0, z0) released at (x1, z1), as Moho lays
    /// a build drag: the structure along the line (at the press alone unless
    /// it is DRAGBUILD), each site it may stand on a build order for the
    /// selection's mobile builders; the first clears their queues unless
    /// `shift`, the rest queue. Reported, only the last clears.
    /// With a build template active, each of its structures instead, copy by
    /// copy (template_sites); one that can't stand where it falls is left
    /// out, the rest still ordered (Moho's IssueBuildDragOrders).
    std::vector<IssuedCommand> build_line(sim::SimState& sim, const CommandMode& mode, f32 x0,
                                          f32 z0, f32 x1, f32 z1, bool shift);

    /// Whether a build mode places the active build template rather than its
    /// one structure.
    bool placing_template(const CommandMode& mode) const {
        return mode.mode == "build" && !build_template_.entries.empty();
    }

    /// The build line being dragged ({x0, z0, x1, z1}), while the button is held
    std::optional<std::array<f32, 4>> build_line_drag() const { return build_line_; }

    /// The orders a right-click at (wx, wz) would give the selection, each
    /// with its units, unissued
    std::vector<std::pair<sim::UnitCommand, std::vector<sim::EntityId>>>
    right_click_orders(sim::SimState& sim, f32 wx, f32 wz, bool* invalid = nullptr) const;

    /// Moho's RULEUCC_Invalid: on an enemy no selected unit can hit, no order
    bool right_click_invalid(sim::SimState& sim, f32 wx, f32 wz) const;

    /// What the right button would order at (wx, wz), as the world view's
    /// GetRightMouseButtonOrder asks at the cursor: the first order not a
    /// move, else a move; none without a selection
    std::optional<sim::CommandType> right_button_order(sim::SimState& sim, f32 wx, f32 wz) const;

    /// Where the cursor points on the ground, while over the world
    std::optional<std::array<f32, 2>> cursor_world() const { return cursor_world_; }

    void left_click_at(sim::SimState& sim, f32 wx, f32 wz, bool shift, bool ctrl = false);
    /// A left click on the world at (wx, wz) as the release of a click
    /// ends it: a double-click's second selects like units in view, any
    /// other selects (or with Shift toggles) the unit there, with Ctrl its
    /// blueprint's units.
    void world_click(sim::SimState& sim, f32 wx, f32 wz, bool shift, bool ctrl, bool double_click,
                     const std::array<f32, 16>& view_proj);
    /// A double-click on the player's unit at (wx, wz): every unit of its
    /// blueprint `view_proj` shows joins the selection (Moho's
    /// CWldSession::HandleDoubleClickSelection). Not on a wall.
    void select_similar_in_view(sim::SimState& sim, f32 wx, f32 wz,
                                const std::array<f32, 16>& view_proj);

    /// Moho's CWldSession::ReleaseDrag with Ctrl held.
    void select_blueprint_of(sim::SimState& sim, sim::EntityId picked, bool shift);

    /// A unit that boards (Moho's UserUnit::UpdateUnitData), dies or is gone
    /// (its selection refresh keeps no dead unit) leaves the selection; a selected
    /// unit's RequestRefreshUI reports the selection again
    /// (CWldSession::CheckForNecessaryUIRefresh).
    void prune_selection(const sim::EntityRegistry& registry);

    /// Replace the current selection (called from Lua SelectUnits).
    void set_selected(const std::unordered_set<sim::EntityId>& sel) {
        selected_ = sel;
        selection_event_ = true;
    }

    /// Whether a selection action happened since the last call (and reset).
    /// Moho reports every selection action to the UI, unchanged or not:
    /// retail's OnSelectionChanged checks for an unchanged selection itself.
    bool take_selection_event() {
        const bool e = selection_event_;
        selection_event_ = false;
        return e;
    }

    /// Whether a drag-selection box is active.
    bool is_dragging() const { return dragging_; }

    /// The drag box's corners on the ground, while dragging
    std::optional<std::array<sim::Vector3, 4>> drag_box() const {
        return dragging_ ? std::optional(drag_quad_) : std::nullopt;
    }

    /// The unit under the cursor, of any army (0: none)
    sim::EntityId hovered() const { return hovered_; }
    void set_hovered(sim::EntityId id) { hovered_ = id; }

    /// The order whose command graph waypoint is under the cursor, while
    /// Shift shows the graph (0: none)
    u32 hovered_command() const { return hovered_command_; }
    /// The waypoint under the cursor, as update() takes it each frame (tests
    /// set it).
    void set_hovered_command(u32 command_id) { hovered_command_ = command_id; }

    std::vector<CommandGraphNode> command_graph_nodes() const;

    bool begin_order_drag(u32 command_id);
    void drag_order_to(sim::SimState& sim, f32 wx, f32 wz);
    /// UICommandDragger::DragRelease: one __osc_SetCommandTarget for the
    /// order, as ProcessCommandDrag resolves the drop; nothing for a drag
    /// that never moved or a build that can't stand there
    std::optional<sim::SimCallbackEntry> release_order_drag(sim::SimState& sim, f32 wx, f32 wz);
    std::optional<OrderDrag> order_drag() const;

    /// Whether a right button over waypoint `hovered` takes its order off
    /// (CUIWorldView::HandleEvent: Shift+Ctrl, not an observer)
    bool removes_order(u32 hovered, bool shift, bool ctrl) const {
        return hovered != 0 && shift && ctrl && player_army_ >= 0;
    }
    /// __osc_RemoveCommand for every unit of order `command_id`
    std::optional<sim::SimCallbackEntry> remove_order(sim::SimState& sim, u32 command_id);

    /// CanRestartMoveCommandAsPatrol: the moves from waypoint `hovered` on
    /// that a click makes a patrol; none if the selection's queues can't
    std::vector<u32> moves_to_patrol(sim::SimState& sim, u32 hovered) const;
    /// RestartMoveCommandAsPatrol: an __osc_SetCommandType for each of them
    std::vector<sim::SimCallbackEntry> restart_as_patrol(sim::SimState& sim, u32 hovered);
    /// Whether the waypoint under the cursor would start a patrol
    /// (CUIWorldView's ShowConvertToPatrolCursor)
    bool converts_to_patrol() const { return converts_to_patrol_; }
    /// CUIWorldView::HandleEvent's patrol cursor and cursor text, a mouse event at (mx, my)
    void world_mouse_event(sim::SimState& sim, const CommandMode& mode, f32 mx, f32 my);

    /// The shown unit the cursor is on, as it is drawn (an aircraft where it
    /// flies): of those whose box (its mesh's bounds, turned with it) the
    /// view kSelectTolerance pixels about the cursor meets, or for a mobile
    /// unit closer than its UseOOBTestZoom the cursor's ray, the one drawn
    /// nearest the cursor (Moho's CUIWorldView::UpdateSelection). For a
    /// world point the cursor isn't on (a script's click), the nearest box a
    /// ray straight down onto (wx, wz) meets; a jammer's fake blip the player can't tell from real
    /// by its blip's id, picked by the jammer's box. 0 for none.
    sim::EntityId unit_under(sim::SimState& sim, f32 wx, f32 wz, bool own_only = false) const;
    /// `id` as the player's session names it: another army's unit by the focus army's recon
    /// blip of it (Moho's ReconBlip::CreateInterface), anything else by its own id.
    sim::EntityId session_id(const sim::SimState& sim, sim::EntityId id) const;
    /// worldview.lua's WorldViewParams.ui_SelectTolerance
    static constexpr f32 kSelectTolerance = 7.0f;
    /// The cursor at (mx, my) on a `width` x `height` view of `camera`, and
    /// the world point (wx, wz) it is on, as update() takes them each frame.
    void set_cursor_view(const Camera& camera, f32 width, f32 height, f32 mx, f32 my, f32 wx,
                         f32 wz);
    /// The cursor's ray and the world point it is on, as update() takes them
    /// each frame (tests set it).
    void set_cursor_ray(const PickRay& ray, f32 wx, f32 wz) {
        cursor_ray_ = ray;
        cursor_ray_ground_ = {wx, wz};
        cursor_solid_.reset();
    }
    /// The camera's target zoom, as update() takes it each frame (tests set it).
    void set_camera_zoom(f32 zoom) { camera_zoom_ = zoom; }
    /// Select the player's units whose mesh box, where it is drawn, the view
    /// through the screen box (x0, y0)-(x1, y1) of the camera's `view_proj`
    /// on a `width` x `height` screen meets: without `shift` with the box
    /// scaled by its blueprint's SelectionMeshScale, those of the highest
    /// selection priority there; with `shift` all of them added to the
    /// selection (Moho's SelectionDragger::DragRelease).
    void select_in_box(sim::SimState& sim, const std::array<f32, 16>& view_proj, f32 width,
                       f32 height, f32 x0, f32 y0, f32 x1, f32 y1, bool shift);

    /// Drag box corners in screen pixels (valid when is_dragging).
    void drag_rect(f32& x0, f32& y0, f32& x1, f32& y1) const {
        x0 = drag_start_x_; y0 = drag_start_y_;
        x1 = drag_end_x_; y1 = drag_end_y_;
    }

    /// Drag box corners in world XZ (for rendering).
    void drag_world_rect(f32& x0, f32& z0, f32& x1, f32& z1) const {
        x0 = drag_world_x0_; z0 = drag_world_z0_;
        x1 = drag_world_x1_; z1 = drag_world_z1_;
    }

    /// Where the cursor at (mx, my) points on the ground: the terrain, or
    /// the water over it (M217a). Every click and drag resolves through it.
    void snap_to_deposit(const sim::SimState& sim, const CommandMode& mode, f32& x, f32& z) const;
    /// Whether a build's cursor snaps to a deposit: a structure's always, a
    /// build template's only on FAF's data, with its lead on a mass deposit
    bool snaps_to_deposit(const sim::SimState& sim, const CommandMode& mode) const;
    /// Blueprint `bp`'s footprint for a template's structure: the hook's,
    /// else 1x1
    std::array<f32, 2> footprint_of(const std::string& bp) const;
    /// The active template's structures for a build drag (template_sites)
    std::vector<TemplateSite> template_sites_for(const CommandMode& mode, f32 x0, f32 z0, f32 x1,
                                                 f32 z1) const;
    void measure_snap_radius(const Renderer& renderer, const sim::SimState& sim, f32 mx, f32 my);
    static bool world_at(const Renderer& renderer, const sim::SimState& sim, f32 mx, f32 my,
                         f32& wx, f32& wz);

private:
    i32 player_army_ = 0;
    sim::FrameView view_;
    const ReconView* recon_ = nullptr;
    /// Whether the player's intel shows `e` (anything, without a view).
    bool shown(const sim::Entity& e) const;
    /// CursorPicks.
    bool cursor_picks(const sim::SimState& sim, const sim::Unit& unit,
                      const sim::Vector3& at) const;
    std::unordered_set<sim::EntityId> selected_;
    std::set<sim::EntityId> extra_select_;
    std::unordered_map<sim::EntityId, u32> refresh_requests_;
    BuildTemplate build_template_;
    bool selection_event_ = false;

    // Left mouse state (selection)
    bool lmb_was_pressed_ = false;
    /// The input's clock (the frames' time) and its last world click, which
    /// a second within kDoubleClickSeconds and kDoubleClickPixels makes a
    /// double-click (Windows' defaults, which wx gave Moho).
    f64 clock_ = 0.0;
    f64 last_click_time_ = -1.0;
    f32 last_click_x_ = 0.0f;
    f32 last_click_y_ = 0.0f;
    bool last_click_double_ = false;
    bool lmb_on_ui_ = false;     // current left press began over the UI
    bool lmb_raw_prev_ = false;  // left button last frame, whoever owned it
    bool lmb_on_minimap_ = false; // current left press began on the minimap
    bool dragging_ = false;
    /// This frame's cursor ray, and the world point under it it was made for
    std::optional<PickRay> cursor_ray_;
    std::array<f32, 2> cursor_ray_ground_{};
    std::optional<PickSolid> cursor_solid_;
    std::array<f32, 16> cursor_view_proj_{};
    std::array<f32, 2> cursor_screen_{};
    std::array<f32, 2> screen_size_{};
    f32 cursor_reach_ = 0.0f; ///< the view's reach about the cursor's ground point
    f32 camera_zoom_ = 0.0f;
    f32 drag_start_x_ = 0, drag_start_y_ = 0;
    f32 drag_end_x_ = 0, drag_end_y_ = 0;
    f32 drag_world_x0_ = 0, drag_world_z0_ = 0;
    f32 drag_world_x1_ = 0, drag_world_z1_ = 0;
    std::array<sim::Vector3, 4> drag_quad_{};
    sim::EntityId hovered_{};
    u32 hovered_command_ = 0;
    bool converts_to_patrol_ = false;
    bool in_view_ = false;
    std::array<f32, 2> mouse_at_{};
    std::optional<OrderDrag> order_drag_;
    bool order_drag_moved_ = false;
    std::optional<OrderDrag> dropped_;
    sim::Vector3 dropped_from_;
    f64 dropped_for_ = 0;
    bool rmb_removes_ = false;
    std::optional<CommandGraphNode> graph_node(u32 command_id) const;
    std::vector<sim::EntityId> own_units(sim::SimState& sim,
                                         const std::vector<sim::EntityId>& ids) const;
    /// IssueMoveOrderForDrag over a waypoint that starts a patrol: the moves restarted as one, and
    /// the cursor text saying so at the last mouse event; whether it was such a waypoint
    bool patrol_click(sim::SimState& sim);
    /// The moves from waypoint `command` on restarted as a patrol, the cursor text at `text_at`
    void initiate_patrol(sim::SimState& sim, u32 command, const std::array<f32, 2>& text_at);
    /// Moho's UI ISSUE_SetCommandTarget: what it refuses as a dragged order's new target
    bool may_move_order_to(const sim::SimState& sim, sim::CommandType type, sim::EntityId target,
                           const sim::Vector3& at) const;
    OrderDrag order_drop(sim::SimState& sim, const CommandGraphNode& node, f32 wx, f32 wz,
                         bool released, sim::EntityId& target) const;
    static constexpr f32 DRAG_THRESHOLD = 5.0f; // pixels before drag starts
    std::optional<std::array<f32, 4>> build_line_;
    f32 snap_radius_ = 4.0f;
    bool line_drag_build_ = false;
    f32 line_spacing_ = 0.0f;
    std::optional<std::array<f32, 2>> cursor_world_;

    // Right mouse state (commands)
    bool rmb_was_pressed_ = false;
    bool rmb_on_ui_ = false;     // current right press began over the UI
    bool rmb_raw_prev_ = false;
    struct PendingRight {
        std::vector<std::pair<sim::UnitCommand, std::vector<sim::EntityId>>> orders;
        sim::Vector3 at;
        bool shift = false;
        bool ctrl = false;
        u32 hovered_command = 0;
        std::array<f32, 2> mouse_at{};
    };
    std::optional<PendingRight> pending_right_;
    std::optional<FormationDrag> formation_;
    size_t formation_index_ = 0;
    std::vector<std::string> formation_scripts_;
    std::vector<FormationGhost> formation_ghosts_;
    std::optional<std::pair<std::string, f32>> formation_ghosts_for_;
    std::vector<IssuedCommand> issue_right_orders(
        sim::SimState& sim,
        const std::vector<std::pair<sim::UnitCommand, std::vector<sim::EntityId>>>& orders,
        bool shift, bool ctrl, const FormationDrag* formation);
    std::vector<sim::EntityId> selected_units(const sim::SimState& sim) const;
    /// CFormation::ChooseFormation for the selection's units with no rally point, going to `at`
    /// (with `shift`, from where their queues end); none without such units or a script
    std::optional<FormationDrag> choose_formation(const sim::SimState& sim, const sim::Vector3& at,
                                                  bool shift);

    void handle_drag_select(Renderer& renderer, sim::SimState& sim);

    /// What an order of `type` clicked at (wx, wz) targets: the unit under the
    /// cursor if the order takes it, else for Reclaim a prop there. 0 for none.
    sim::EntityId target_under(sim::SimState& sim, f32 wx, f32 wz, sim::CommandType type) const;
    /// The Transport order clicked with `cmd.target_id` under the cursor
    /// (Moho's IssueTransportOrderForDrag): its type, target and units.
    void transport_order(sim::SimState& sim, sim::UnitCommand& cmd, IssuedCommand& out,
                         std::vector<sim::EntityId>& ids);
    /// The reclaimable prop (tree, rock, wreck) whose footprint holds (wx, wz), or 0;
    /// none past zoom 150, where Moho's UpdateSelection collects only units.
    sim::EntityId prop_under(sim::SimState& sim, f32 wx, f32 wz) const;
    CommandModeHooks mode_hooks_;
};

} // namespace osc::renderer
