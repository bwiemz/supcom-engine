#pragma once

#include "renderer/vk_types.hpp"
#include "renderer/ui_renderer.hpp" // UIInstance, UIDrawGroup, ClipRect
#include "renderer/frustum.hpp"
#include "core/types.hpp"
#include "sim/build_placement.hpp"

#include <array>
#include <functional>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace osc::sim {
class FrameView;
struct WorldSnapshot;
struct WorldEvents;
struct EntityRecord;
struct Vector3;
}

namespace osc::renderer {

struct BuildGhost;

class BeamRenderer;
class TrailRenderer;
class ParticleSystem;
class Camera;
class ReconView;
class TextureCache;

/// Every intel type a selected unit can show a range ring for.
inline const std::unordered_set<std::string> kAllIntelRingTypes{"Radar", "Sonar", "Omni",
                                                                 "Vision"};

/// A screen line `thick` either side of the segment from (x0, y0) to
/// (x1, y1), as the axis-aligned rects (x, y, w, h) the overlay draws: one
/// along the line's main axis per step of its other, no more than
/// `max_runs` of them.
std::vector<std::array<f32, 4>> line_runs(f32 x0, f32 y0, f32 x1, f32 y1, f32 thick,
                                          u32 max_runs = 256);

/// A convex quad on screen (corners in order) as rows `row` high, each
/// {x, y, w, h}
std::vector<std::array<f32, 4>> convex_rows(const std::array<f32, 4>& xs,
                                            const std::array<f32, 4>& ys, f32 row);

/// A structure's pad (skirt), outlined while a structure is placed: the
/// structure, and where it stands
struct StructurePad {
    sim::StructureSite site;
    f32 x = 0, y = 0, z = 0; ///< where it stands
    sim::EntityId id{};
};

/// The pads of `army`'s live structures, standing or under way: those
/// Moho outlines while a structure is placed (its camera's list of the
/// focus army's units, GetArmyUnitsInFrustum)
std::vector<StructurePad> structure_pads(const sim::FrameView& view, i32 army);

/// Whether structure `unit` gives a structure of `blueprint` placed beside
/// it an adjacency bonus (gamemain.OnDetectAdjacencyBonus)
using AdjacencyBonus = std::function<bool(sim::EntityId unit, const std::string& blueprint)>;

/// A pad outlined while a structure is placed: on the ground at `y`, in a
/// packed ARGB colour
struct PadOutline {
    sim::StructureSite site;
    f32 y = 0;
    u32 color = 0;
};
/// Outline colours: bright where a site that can be built and a structure
/// would be adjacent, dim otherwise; a site that can't be built is dim red
inline constexpr u32 kOutlineLit = 0xFF00FF00u;
inline constexpr u32 kOutlineDim = 0xD800D800u;
inline constexpr u32 kOutlineInvalid = 0xD8D80000u;

/// The adjacency outlines while placing a build (`ghost` and its line): each
/// site's pad, then the `pads` (structure_pads). Drawn as world shapes, four
/// quads each: the screen-space overlay had spent a quad per pixel row of
/// every pad in the world, and ran out of its budget in a built-up base.
/// Lit as Moho's CUIWorldView lights them (DrawBuildDragAdjacencyHighlights,
/// 0x00854B70): each pad by the first site, in order, that it touches, that
/// can be built, that no pad before it has lit and that its `bonus` allows;
/// that site is lit with it.
std::vector<PadOutline> build_outlines(const std::vector<StructurePad>& pads,
                                       const BuildGhost& ghost, const AdjacencyBonus& bonus);

/// Renders game overlays: health bars, selection rings, command lines.
/// Uses the same UI pipeline (UIInstance quads, pixel coords, fallback white texture).
class OverlayRenderer {
public:
    void init(VkDevice device, VmaAllocator allocator);

    /// Build overlay quads from the world as `view` draws it (between the
    /// last two ticks), the selection and the camera. Death flashes come
    /// from `events`, which this takes.
    /// game_result: 0=in progress, 1=victory, 2=defeat, 3=draw.
    void update(const sim::FrameView& view, sim::WorldEvents& events, const Camera& camera,
                const std::array<f32, 16>& vp_matrix,
                const std::unordered_set<sim::EntityId>* selected_ids, TextureCache& tex_cache,
                u32 viewport_w, u32 viewport_h, i32 game_result = 0, f32 dt = 0.0f,
                const Frustum* frustum = nullptr);

    struct Drawn {
        u32 quads = 0;
        u32 slot = 0;
    };
    Drawn drawn() const { return {quad_count_, fi_}; }

    /// Issue draw calls. Caller must have the UI pipeline bound.
    void render(VkCommandBuffer cmd, VkPipelineLayout layout, const Drawn& drawn,
                const VkRect2D& area, f32 scale = 1.0f) const;

    void destroy(VkDevice device, VmaAllocator allocator);

    void set_frame_index(u32 fi) { fi_ = fi; }
    /// This frame's quads (the render-state dump reads them).
    const std::vector<UIInstance>& quads() const { return quads_; }

    /// Intel types whose range rings selected units show ("Radar", "Sonar",
    /// "Omni", "Vision"). FA shows them per its range-overlay filters; the
    /// C++ HUD (no FA game UI, or --legacy-hud) shows them all.
    void set_intel_ring_types(std::unordered_set<std::string> types) {
        intel_ring_types_ = std::move(types);
    }

    u32 quad_count() const { return quad_count_; }

    /// ui_RenderUnitBars: the units' bars (health, progress, and the marks
    /// drawn with them); a campaign's NIS turns them off.
    void set_unit_bars(bool on) { unit_bars_ = on; }
    bool unit_bars() const { return unit_bars_; }
    /// The show_attached_unit_lifebars option (on, options.lua's default):
    /// a unit riding a transport has its lifebar too.
    void set_attached_lifebars(bool on) { attached_lifebars_ = on; }
    bool attached_lifebars() const { return attached_lifebars_; }
    /// ren_SelectBoxes: the selection's marks; a NIS turns them off too.
    void set_select_boxes(bool on) { select_boxes_ = on; }
    bool select_boxes() const { return select_boxes_; }

    /// The player's intel: a unit's health bar, selection ring and work
    /// beams show only while it is in sight, a death's flash only where the
    /// player's army sees (null: everything seen; M215a).
    void set_recon(const ReconView* recon) { recon_ = recon; }
    /// The unit under the cursor: another army's shows its lifebars then.
    void set_hovered(sim::EntityId id) { hovered_ = id; }

    /// FA's beams: a beam they draw needs no placeholder here (M214a).
    void set_beams(const BeamRenderer* beams) { beams_ = beams; }
    /// FA's trails: nor does a trail they draw (M214b).
    void set_trails(const TrailRenderer* trails) { trails_ = trails; }
    /// FA's particles: nor does an emitter they draw (M214c).
    void set_particles(const ParticleSystem* particles) { particles_ = particles; }

    static constexpr u32 MAX_OVERLAY_QUADS = 8192;
    static constexpr u32 FRAMES_IN_FLIGHT = 2;

private:
    std::unordered_set<std::string> intel_ring_types_ = kAllIntelRingTypes;
    bool unit_bars_ = true;
    bool attached_lifebars_ = true;
    bool select_boxes_ = true;
    const ReconView* recon_ = nullptr;
    sim::EntityId hovered_{};
    const BeamRenderer* beams_ = nullptr;
    const TrailRenderer* trails_ = nullptr;
    const ParticleSystem* particles_ = nullptr;
    /// Project world position to screen pixel coordinates.
    /// Returns false if behind camera.
    static bool world_to_screen(f32 wx, f32 wy, f32 wz, const std::array<f32, 16>& vp, f32 sw,
                                f32 sh, f32& out_x, f32& out_y);

    void emit_quad(f32 x, f32 y, f32 w, f32 h,
                   f32 r, f32 g, f32 b, f32 a);
    /// A quad from (left, top) to (right, bottom) in an 0xAARRGGBB colour.
    void emit_argb(f32 left, f32 top, f32 right, f32 bottom, u32 argb);
    // The frame's overlays, in update's order. `vp_matrix`, `sw` and `sh`
    // project world to screen.
    /// Each unit in view: its lifebars, veterancy chevrons and cargo dots.
    void add_unit_overlays(const sim::FrameView& view, const sim::WorldSnapshot& snap,
                           const Camera& camera, const std::array<f32, 16>& vp_matrix,
                           const std::unordered_set<sim::EntityId>* selected_ids,
                           const Frustum* frustum, f32 sw, f32 sh, f32 cam_dist);
    /// The selected units' intel range rings (radar, sonar, omni, vision).
    void add_intel_rings(const sim::FrameView& view, const sim::WorldSnapshot& snap,
                         const std::array<f32, 16>& vp_matrix,
                         const std::unordered_set<sim::EntityId>* selected_ids, f32 sw, f32 sh);
    /// Collision beams not drawn as FA's (BeamRenderer), as lines, within 600
    /// of the eye.
    void add_beams(const sim::FrameView& view, const std::array<f32, 16>& vp_matrix, f32 sw, f32 sh,
                   f32 eye_x, f32 eye_z);
    /// The effects (IEffect) no other renderer draws or leaves out, as
    /// billboards: not decals or splats, nor the beams, trails and emitters
    /// drawn as FA's.
    void add_effect_particles(const sim::FrameView& view, const sim::WorldSnapshot& snap,
                              const std::array<f32, 16>& vp_matrix, f32 sw, f32 sh, f32 eye_x,
                              f32 eye_z);
    /// The game-over banner: `game_result` says which.
    void add_game_over_banner(i32 game_result, f32 sw, f32 sh);
    /// A unit's lifebar stack, as Moho's DrawUnitLifebars (faf-re), if it
    /// gets one; uses pre-projected center `(cx, cy)` and camera basis vectors.
    void emit_lifebars(const sim::EntityRecord& e, const sim::Vector3& pos, f32 cx, f32 cy,
                       const f32 right[3], const f32 up[3], const std::array<f32, 16>& vp, f32 sw,
                       f32 sh, bool fuel_blink);
    /// A line, as line_runs lays it
    void emit_line(f32 x0, f32 y0, f32 x1, f32 y1, f32 thick, f32 r, f32 g, f32 b, f32 a);

    AllocatedBuffer instance_buf_[FRAMES_IN_FLIGHT] = {};
    void* instance_mapped_[FRAMES_IN_FLIGHT] = {};
    u32 fi_ = 0;

    std::vector<UIInstance> quads_;
    u32 quad_count_ = 0;

    VkDescriptorSet white_ds_ = VK_NULL_HANDLE;

};

} // namespace osc::renderer
