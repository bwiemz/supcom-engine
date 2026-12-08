#pragma once

#include "core/types.hpp"
#include "renderer/vk_types.hpp"
#include "renderer/world_quad_batch.hpp"
#include "sim/entity.hpp"
#include "sim/unit_command.hpp"
#include "sim/world_snapshot.hpp"

#include <vulkan/vulkan.h>

#include <array>
#include <functional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

struct lua_State;

namespace osc::sim {
class FrameView;
struct WorldSnapshot;
struct EntityRecord;
struct CommandRecord;
} // namespace osc::sim

namespace osc::renderer {

class Camera;
class TextureCache;

/// How an order of one kind is drawn: its CommandGraphParams entry
/// (/lua/ui/game/commandgraphparams.lua), the keys Moho's UICommandGraph
/// reads. Colours are RGBA, 0 to 1.
struct CommandGraphStyle {
    std::string line_texture;
    f32 uv_aspect = 1.0f; ///< orderline_uv_aspect_ratio
    f32 anim_rate = 0.0f; ///< orderline_anim_rate: U scrolled per second
    std::array<f32, 4> line_color{};
    std::array<f32, 4> line_selected_color{};
    std::string waypoint_texture; ///< none: no waypoint drawn
    std::array<f32, 4> waypoint_color{};
    std::array<f32, 4> waypoint_selected_color{};
    f32 waypoint_scale = 1.0f;
    f32 waypoint_selected_scale = 1.0f;
    std::array<f32, 4> waypoint_highlight_color{};
    f32 waypoint_highlight_scale = 1.0f;
};

/// The entry `name` of the CommandGraphParams table at stack index
/// `params`: each key its own, else its inherit_from entry's, else
/// `default`'s, as the table's header says.
CommandGraphStyle command_graph_style(lua_State* L, int params, const std::string& name);

/// The CommandGraphParams key of an order's kind ("UNITCOMMAND_Move"...);
/// empty for one Moho draws no line for.
std::string command_graph_key(sim::CommandType type);

/// A segment's strip on the ground: its corners, `half_width` either side of
/// the segment from `a` to `b`. False for a segment with no length across the
/// ground.
bool command_strip(const sim::Vector3& a, const sim::Vector3& b, f32 half_width,
                   std::array<sim::Vector3, 4>& corners);

struct CommandCurvePoint {
    sim::Vector3 position;
    sim::Vector3 tangent; ///< the curve's unit direction; zero where it has none
};

/// A leg from `a` to `b` as Moho's UICommandGraph bends it, in `segments` + 1
/// points: a cubic Hermite curve along the unit tangents `ta` and `tb` (the
/// leg's direction where zero), a quarter of the leg long, at most
/// `smoothness` × `width`.
std::vector<CommandCurvePoint> command_curve(const sim::Vector3& a, const sim::Vector3& b,
                                             const sim::Vector3& ta, const sim::Vector3& tb,
                                             u32 segments, f32 width, f32 smoothness = 50.0f);

/// The ribbon along `curve` as Moho's EmitHermiteRibbonSegments lays it, a
/// quad per two points, corners as command_strip's: each point's edge
/// `half_width` either side across its own tangent, level with the ground
std::vector<std::array<sim::Vector3, 4>> command_ribbon(const std::vector<CommandCurvePoint>& curve,
                                                        f32 half_width);

/// CommandWaypointParams' ui_CurveSegments and ui_CurveSmoothness
/// (/lua/ui/game/commandwaypoint.lua), as Moho's
/// UICommandGraph::LoadWaypointParams reads them
struct CommandCurveParams {
    u32 segments = 20;
    f32 smoothness = 50.0f;
};

/// Read from the CommandWaypointParams table at stack index `params`
CommandCurveParams command_curve_params(lua_State* L, int params);

/// A structure's pad from its footprint and skirt (Physics.SkirtSizeX/Z,
/// SkirtOffsetX/Z), centred at (x, z): {x0, z0, x1, z1}
std::array<f32, 4> build_pad(f32 x, f32 z, f32 size_x, f32 size_z, f32 skirt_x, f32 skirt_z,
                             f32 off_x, f32 off_z);

/// The units whose orders the command graph shows, each with whether it is
/// selected: the selected ones, and the army's others
std::vector<std::pair<const sim::EntityRecord*, bool>>
command_graph_units(const sim::WorldSnapshot& world,
                    const std::unordered_set<sim::EntityId>* selected, i32 player_army);

struct PlannedSite {
    std::string blueprint;
    sim::Vector3 position;
};

/// Whether the structure of `builder`'s `index`-th order stands: its builder
/// is at it, or one of the army's is on the site
bool build_started(const sim::WorldSnapshot& world, const sim::EntityRecord& builder, size_t index,
                   const sim::CommandRecord& order);

std::vector<PlannedSite> planned_build_sites(const sim::WorldSnapshot& world,
                                             const std::unordered_set<sim::EntityId>* selected,
                                             i32 player_army);

/// One of a unit's queues as the graph draws it, its own orders or a
/// stationary factory's rally orders: the places from the unit through each
/// order's target, and each leg's order and colours
struct CommandGraphPath {
    struct Leg {
        sim::CommandRecord order;
        size_t index = 0; ///< in the unit's orders, then its rally orders
        const CommandGraphStyle* style = nullptr;
        std::array<f32, 4> line_color{};
        bool closes = false; ///< the leg back to the loop's first order
    };
    const sim::EntityRecord* unit = nullptr;
    bool chosen = false;
    std::vector<sim::Vector3> chain;
    std::vector<Leg> legs;
};

/// The paths of command_graph_units: a selected unit's in its style's
/// selected colours, another's in its plain ones. Each unit's own orders are
/// one path, and a stationary factory's rally orders a second one from it
/// (Moho's RebuildCommandQueueNodes). A path whose first patrol, guard or
/// ground attack is not its last runs back to it, as Moho's
/// AddCommandQueueToCommandGraph links the loop.
std::vector<CommandGraphPath>
command_graph_paths(const sim::FrameView& view, const std::unordered_set<sim::EntityId>* selected,
                    i32 player_army,
                    const std::function<const CommandGraphStyle*(sim::CommandType)>& style_of);

/// One waypoint for an order, shared by the units given it together (Moho's
/// UICommandGraphDrawNode)
struct CommandGraphNode {
    sim::CommandRecord order;
    const CommandGraphStyle* style = nullptr;
    sim::Vector3 position;
    f32 unit_scale = 1.0f;
    std::vector<sim::EntityId> units;
    bool chosen = false;
    bool highlighted = false;
    std::array<f32, 4> color{};
    f32 scale = 1.0f;
};

/// A leg between two nodes, drawn once for all the units that run it
/// (Moho's CommandGraphEdge)
struct CommandGraphEdge {
    sim::Vector3 from, to;
    sim::Vector3 from_tangent, to_tangent;
    u32 units = 0;
    sim::CommandType type = sim::CommandType::Move;
    const CommandGraphStyle* style = nullptr;
    std::array<f32, 4> color{};
};

struct CommandGraph {
    std::vector<CommandGraphNode> nodes;
    std::vector<CommandGraphEdge> edges;
};

/// The paths' orders, a node each: at the mean of its units' targets, as
/// big as the square root of its busier side's distinct legs
/// (RecomputeDrawNodeOrientation, ui_CommandGraphMaxNodeUnits = 1).
/// Highlighted: order `highlight`'s, or one of `hovered_unit`'s
/// (ResolveDrawNodeHighlightState).
/// The legs run from the mean of the units whose queues start with the same
/// order, then node to node (AddCommandQueueToCommandGraph), in the colours
/// of the order they lead to.
CommandGraph command_graph(const std::vector<CommandGraphPath>& paths, u32 highlight = 0,
                           sim::EntityId hovered_unit = {});

std::vector<CommandGraphNode> command_graph_nodes(const std::vector<CommandGraphPath>& paths,
                                                  u32 highlight = 0,
                                                  sim::EntityId hovered_unit = {});

/// The paths with order `command_id`'s targets moved so its node is at `at`
void preview_paths(std::vector<CommandGraphPath>& paths, u32 command_id, const sim::Vector3& at);

struct WaypointOnScreen {
    u32 command_id = 0;
    f32 x = 0, y = 0;
    f32 size_px = 0;
    bool chosen = false;
};

std::vector<WaypointOnScreen> waypoints_on_screen(const std::vector<CommandGraphNode>& nodes,
                                                  const Camera& camera, f32 width, f32 height);

/// The order whose waypoint is under (mx, my), as Moho's
/// ResolveCursorHighlightCommandId picks it; 0 for none
u32 waypoint_under_cursor(const std::vector<WaypointOnScreen>& waypoints, f32 mx, f32 my);

/// Draws the army's units' order lines and waypoints as Moho's
/// UICommandGraph does, while Shift is held: each leg a textured strip on
/// the ground, in its order's colours; each order's waypoint icon lying at
/// its end.
/// primbatcher.fx's TCommand: texture × colour, alpha blended, over the
/// world (no depth test), writing no alpha (no glow).
class CommandGraphRenderer {
public:
    void init(VkDevice device, VmaAllocator allocator, VkRenderPass render_pass,
              VkDescriptorSetLayout texture_ds_layout);

    /// Build this frame's strips for the units in `selected` (may be null).
    /// `L` is the UI state, whose CommandGraphParams give the styles (read
    /// once); `time` in seconds scrolls an animated line. `shown`: Shift is
    /// held; the strips draw only then, the planned sites are kept either way.
    void update(const sim::FrameView& view, const Camera& camera,
                const std::unordered_set<sim::EntityId>* selected, i32 player_army,
                TextureCache& tex_cache, lua_State* L, f32 time, u32 viewport_h, bool shown,
                u32 fi);

    void render(VkCommandBuffer cmd, const VkRect2D& area, const f32* view_proj, u32 fi) const;

    void destroy(VkDevice device, VmaAllocator allocator);

    void set_highlight(u32 command_id, sim::EntityId hovered_unit) {
        highlight_ = command_id;
        hovered_unit_ = hovered_unit;
    }
    /// Order `command_id`'s waypoint drawn at `at` (0: none), hidden if not `valid`
    void set_preview(u32 command_id, const sim::Vector3& at, bool valid) {
        preview_ = command_id;
        preview_at_ = at;
        preview_valid_ = valid;
    }

    /// A leg drawn this frame (tests read them)
    struct Leg {
        u32 units = 0;
        sim::CommandType type = sim::CommandType::Move;
        sim::Vector3 from, to;
        std::array<f32, 4> color{};
        std::string texture;
    };
    const std::vector<Leg>& legs() const { return legs_; }

    const std::vector<PlannedSite>& planned_sites() const { return planned_; }

    static constexpr u32 MAX_QUADS = 32768;
    /// A leg's width in the world for one unit; for n, √n of it, at most 10
    /// (commandwaypoint.lua's CalculateWaypointLineWidth)
    static constexpr f32 kLineWidth = 1.0f;
    /// A waypoint's size in the world, and its least and most on the screen
    /// (ui_MinWaypointSize, ui_MaxWaypointSize)
    static constexpr f32 kWaypointSize = 1.5f;
    static constexpr f32 kMinWaypointPx = 7.0f;
    static constexpr f32 kMaxWaypointPx = 100.0f;
    /// A build site's outline: its width on the screen, and colour
    static constexpr f32 kPadOutlinePx = 2.0f;
    static constexpr std::array<f32, 4> kPadOutlineColor = {0.15f, 0.45f, 0.95f, 1.0f};

private:
    const CommandGraphStyle* style(sim::CommandType type, lua_State* L);

    WorldQuadBatch batch_;
    std::vector<Leg> legs_;
    std::vector<PlannedSite> planned_;
    bool planned_cache_valid_ = false;
    u64 planned_cache_serial_ = 0;
    u32 planned_cache_tick_ = 0;
    u64 planned_cache_pending_serial_ = 0;
    i32 planned_cache_army_ = -1;
    std::vector<sim::EntityId> planned_cache_selected_;
    /// A structure blueprint's footprint and skirt: size x, z, skirt x, z,
    /// offset x, z
    const std::array<f32, 6>& pad_of(const std::string& bp, lua_State* L);

    std::unordered_map<std::string, CommandGraphStyle> styles_;
    std::unordered_map<std::string, std::array<f32, 6>> pads_;
    CommandCurveParams curve_;
    bool styles_read_ = false;
    u32 highlight_ = 0;
    sim::EntityId hovered_unit_{};
    u32 preview_ = 0;
    sim::Vector3 preview_at_;
    bool preview_valid_ = true;
};

} // namespace osc::renderer
