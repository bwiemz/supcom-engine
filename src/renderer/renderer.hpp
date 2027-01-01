#pragma once

#include "core/cursor.hpp"
#include "map/heightmap.hpp"
#include "map/scmap_parser.hpp"

#include "renderer/gpu_queries.hpp"
#include "renderer/vk_cmd.hpp"
#include "renderer/camera.hpp"
#include "renderer/scene_views.hpp"
#include "renderer/gpu_uploads.hpp"
#include "renderer/mesh_cache.hpp"
#include "renderer/terrain_mesh.hpp"
#include "renderer/terrain_time.hpp"
#include "renderer/texture_cache.hpp"
#include "renderer/font_cache.hpp"
#include "renderer/movie_textures.hpp"
#include "renderer/ui_renderer.hpp"
#include "renderer/overlay_renderer.hpp"
#include "renderer/minimap_renderer.hpp"
#include "renderer/economy_overlay_renderer.hpp"
#include "renderer/strategic_icon_renderer.hpp"
#include "renderer/resource_icon_renderer.hpp"
#include "renderer/projectile_icon_renderer.hpp"
#include "renderer/hud_renderer.hpp"
#include "renderer/profile_overlay.hpp"
#include "renderer/selection_info_renderer.hpp"
#include "ui/ui_dispatch.hpp"
#include "renderer/playable_rect.hpp"
#include "renderer/recon_view.hpp"
#include "renderer/unit_renderer.hpp"
#include "renderer/window.hpp"
#include "renderer/sky_renderer.hpp"
#include "renderer/boundary_renderer.hpp"
#include "renderer/cartographic_renderer.hpp"
#include "renderer/cartographic_technique.hpp"
#include "renderer/water_renderer.hpp"
#include "renderer/particle_system.hpp"
#include "renderer/wave_system.hpp"
#include "renderer/particle_renderer.hpp"
#include "renderer/decal_math.hpp"
#include "renderer/runtime_decal_renderer.hpp"
#include "renderer/shadow_camera.hpp"
#include "renderer/shadow_map.hpp"
#include "renderer/shadow_casters.hpp"
#include "renderer/bloom_renderer.hpp"
#include "renderer/frame_targets.hpp"
#include "renderer/beam_blueprint.hpp"
#include "renderer/beam_renderer.hpp"
#include "renderer/command_feedback.hpp"
#include "renderer/world_quad_batch.hpp"
#include "renderer/world_shapes.hpp"
#include "renderer/command_graph_renderer.hpp"
#include "renderer/range_renderer.hpp"
#include "renderer/vision_renderer.hpp"
#include "renderer/input_handler.hpp"
#include "renderer/selection_renderer.hpp"
#include "renderer/trail_blueprint.hpp"
#include "renderer/trail_renderer.hpp"
#include "renderer/emitter_blueprint.hpp"
#include "renderer/vk_types.hpp"
#include "core/image.hpp"
#include "core/types.hpp"

#include <algorithm>
#include <array>
#include <memory>
#include <atomic>
#include <functional>
#include <optional>
#include <iosfwd>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

struct GLFWcursor;
struct lua_State;

namespace vkb {
struct Instance;
}

namespace osc::vfs {
class VirtualFileSystem;
}

namespace osc::sim {
class FrameView;
struct WorldEvents;
}

namespace osc::map {
class Terrain;
struct StratumInfo;
}

namespace osc::blueprints {
class BlueprintStore;
}

namespace osc::renderer {

struct TerrainNormalMaps;

/// A structure being placed: drawn translucent at its snapped spot, green
/// where it can be built and red where it can't. Input works it out.
struct BuildGhost {
    std::string blueprint_id;
    f32 x = 0, y = 0, z = 0;
    f32 cursor_x = 0, cursor_z = 0; ///< the cursor on the ground (the range overlays' centre)
    f32 pad_x0 = 0, pad_z0 = 0, pad_x1 = 0, pad_z1 = 0; ///< its skirt
    bool valid = true;
    std::vector<BuildGhost> line; ///< a build drag's other sites
};

class Renderer {
public:
    /// Initialize Vulkan, GLFW window, and all pipelines.
    /// Returns false if Vulkan is unavailable (fall back to headless).
    /// Create the window and Vulkan device.
    ///
    /// offscreen: for scripted captures (screenshots, golden images). The GLFW
    /// window is never shown -- showing blocks until the compositor maps the
    /// window, which never happens with the screen locked -- so nothing
    /// appears and focus is never taken. Rendering still targets the hidden
    /// window's surface. With OSC_HEADLESS_SURFACE=1 it targets a
    /// VK_EXT_headless_surface instead (Mesa drivers incl. lavapipe; not
    /// NVIDIA's proprietary driver), for machines without any display.
    bool init(u32 width, u32 height, const std::string& title,
              bool offscreen = false);
    void set_offscreen_scale(f32 scale) { offscreen_scale_ = scale; }

    /// One-time scene upload (terrain mesh, static buffers, and the meshes
    /// of `preload`, e.g. sim::world_blueprints).
    void build_scene(const map::Terrain* terrain, blueprints::BlueprintStore* store,
                     const std::vector<std::string>& preload,
                     vfs::VirtualFileSystem* vfs, lua_State* L);

    /// Tear down scene-specific GPU resources for map reload.
    void clear_scene();
    /// The UI's controls are being replaced with a new UI state's.
    void forget_ui_controls() {
        ui_dispatch_.forget_controls();
        movie_textures_.forget();
        cached_world_shapes_.clear();
        scene_views_.clear();
    }
    /// The UI's input, as the window's callbacks feed it (a scripted test
    /// clicks through it as a player would).
    ui::UIDispatch& ui_dispatch() { return ui_dispatch_; }
    /// The window, or null before init. A test reads its callbacks through it.
    GLFWwindow* glfw_window() const { return window_.get(); }

    /// Render one frame from the world as `view` draws it, between the
    /// sim's last two ticks. It shows (and takes) the death flashes and
    /// camera shakes in `events`, and draws `ghost` when placing a structure.
    /// Equivalent to calling `prepare_live_and_ui(...)` followed by
    /// `render_snapshot(...)`.
    void render(const sim::FrameView& view, sim::WorldEvents& events, const BuildGhost* ghost,
                lua_State* L, ui::UIControlRegistry* ui_registry = nullptr,
                const std::unordered_set<sim::EntityId>* selected_ids = nullptr);

    /// Phase A of rendering (runs on the main thread while live SimState is idle,
    /// BEFORE launching `SimThread` and BEFORE waiting on the GPU frame fence):
    /// syncs terrain deformations, applies camera follows and shakes, runs UI frame
    /// scripts and CPU-only UI collection (`UIRenderer::collect_ui`), runs
    /// `OnRenderWorld` and build-adjacency outlines post-shake, pre-warms newly seen
    /// effect blueprints, and drains render events into a frame-local buffer.
    /// Performs NO writes to per-frame GPU slot `fi` resources.
    void prepare_live_and_ui(const sim::FrameView& view, sim::WorldEvents& events,
                             const BuildGhost* ghost, lua_State* L,
                             ui::UIControlRegistry* ui_registry = nullptr,
                             const std::unordered_set<sim::EntityId>* selected_ids = nullptr);

    /// Phase B of rendering (runs concurrently with `SimThread` under
    /// `RenderScriptScope(SnapshotOnly)` / `live_sim_locked() == true`):
    /// waits on the frame fence and acquires a swapchain image, performs all
    /// post-fence slot-`fi` GPU uploads (movies, minimap, UI quads, world shapes,
    /// units, effects, fog, overlays), records commands, submits, and presents.
    /// Touches no live `SimState` or `sim_lua_state`.
    void render_snapshot(const sim::FrameView& view, const BuildGhost* ghost, lua_State* L,
                         ui::UIControlRegistry* ui_registry = nullptr,
                         const std::unordered_set<sim::EntityId>* selected_ids = nullptr);

    /// Everything the last render() generated from the world -- mesh
    /// instances and bone poses, overlay, strategic-icon, minimap and HUD
    /// quads, emitter origins -- as sorted text lines, so two runs (or two
    /// implementations) can be compared exactly.
    void dump_frame(std::ostream& out) const;
    /// Opt in before drawing to include mesh dispatch decisions in frame dumps.
    void set_record_dispatch(bool record);

    /// Render only the UI layer (no 3D scene, no bloom).
    /// Used during the loading screen and front end, when there is no world.
    void render_ui_only(lua_State* L, ui::UIControlRegistry* ui_registry);
    /// The UI's frame ahead of the draw (OE-134): its controls' frames
    /// (their callbacks and animations) and its events, which run its
    /// scripts, and they may read the live sim: run while no tick runs on
    /// the sim's thread. The frame's step is taken here; the next render or
    /// render_ui_only draws with it and doesn't run them again.
    void run_ui_frame(lua_State* L, ui::UIControlRegistry* ui_registry);
    /// A frame drawn while the sim's ticks run (its UI scripts may read the
    /// live sim): the frame's step is taken, and its UI frame callbacks,
    /// events and animations wait for the next frame that runs them.
    void skip_ui_frame();

    /// An order's feedback blip from the UI (AddCommandFeedbackBlip), made
    /// at the newest game tick and shown for its duration.
    void add_command_feedback_blip(FeedbackBlipSpec spec);
    /// The order marks now showing.
    const CommandFeedbackBlips& feedback_blips() const { return feedback_blips_; }

    /// Initialize texture/font caches without a full scene build.
    /// Used for UI-only rendering when no map is loaded.
    void init_ui_caches(vfs::VirtualFileSystem* vfs);

    /// Access texture cache (for MapPreview uploads).
    TextureCache& texture_cache() { return texture_cache_; }
    MeshCache& mesh_cache() { return mesh_cache_; }
    const GpuUploads& gpu_uploads() const { return uploads_; }
    const FontCache& font_cache() const { return font_cache_; }
    FontCache& font_cache() { return font_cache_; }

    /// Returns true if the window close was requested.
    bool should_close() const;
    bool iconified() const;
    void keep_open();

    /// Poll window events and update camera.
    void poll_events(f64 dt);
    /// Moho's FlushEvents: the window's queued input is pumped through, then
    /// the UI's undelivered events are dropped.
    void flush_events();
    /// Moho's mouse scrubbing: the pointer is pinned to a world view's centre
    /// while its camera's spin or middle drag asks (Camera::scrubs), and put
    /// back where it was after; meanwhile FA's cursor is hidden, and the
    /// world view's hover isn't updated.
    bool mouse_scrubbing() const { return scrub_.has_value(); }
    /// Whether the scrub began (true) or ended (false) since last asked.
    std::optional<bool> take_scrub_change() { return std::exchange(scrub_change_, std::nullopt); }

    /// Clean up all Vulkan resources.
    void shutdown();
    ~Renderer() { shutdown(); }

    /// The window's wheel: the UI's, with the modifier keys held now.
    void on_scroll(f64 x_offset, f64 y_offset);

    /// Check if a GLFW key is currently pressed.
    bool is_key_pressed(int glfw_key) const;
    void set_ui_keys_blocked(bool blocked) { ui_keys_blocked_ = blocked; }
    bool ui_keys_blocked() const { return ui_keys_blocked_; }
    bool command_graph_held() const;

    /// The FA technique (mesh.fx) that draws a blueprint's mesh (M211b).
    MeshTechnique mesh_technique(const std::string& blueprint_id, lua_State* L);

    /// Update the window title bar text.
    void set_window_title(const char* title);

    Camera& camera() { return camera_; }
    const Camera& camera() const { return camera_; }
    CameraSet& cameras() { return cameras_; }
    Camera& add_camera(const std::string& name);
    std::vector<SceneView> drawn_views() const;
    const std::vector<SceneView>& scene_views() const { return scene_views_; }
    SceneView view_of(const Camera* camera) const;
    std::vector<SceneView> ui_views() const;
    SceneView ui_view_at(f32 x, f32 y) const;
    SceneView ui_view_of(const Camera* camera) const;
    void set_mouse_over_ui(bool over) { mouse_over_ui_ = over; }
    /// A campaign's cinematic runs (gamemain.IsNISMode): the cameras' drag
    /// doesn't pan while it does.
    void set_nis_mode(bool on) { nis_mode_ = on; }
    /// The player's army (0-based), whose fog of war and intel the view
    /// shows; -1 for an observer, who sees everything.
    void set_player_army(i32 army) { player_army_ = army; }
    i32 player_army() const { return player_army_; }
    /// What the player's army sees of the world as of the last frame (M215a).
    const ReconView& recon() const { return recon_; }
    /// The user side's playable rect, which SyncPlayableRect syncs (M209).
    UserPlayableRect& playable_rect() { return playable_rect_; }
    const UserPlayableRect& playable_rect() const { return playable_rect_; }
    /// The effects' emitters and particles (tests read them).
    const ParticleSystem& particle_system() const { return particle_system_; }
    /// The emitter blueprint the particles draw an effect naming `path` with,
    /// read in `L`, the scene's Lua state; null for none (--mods-flow-test
    /// reports it).
    const EmitterBlueprintData* emitter_blueprint(const std::string& path, lua_State* L) {
        return emitter_bp_cache_.get(path, L);
    }
    /// The meshes this frame draws, in their groups (M211k's tests).
    const UnitRenderer& unit_renderer() const { return unit_renderer_; }
    /// Each frame slot's bone set was written with the unit renderer's SSBO
    /// for that slot as it is now (it is a new buffer once it grows).
    bool bone_sets_current() const {
        for (u32 fi = 0; fi < FRAMES_IN_FLIGHT; ++fi)
            if (bone_ds_[fi] && bone_ds_generation_[fi] != unit_renderer_.bone_ssbo_generation(fi))
                return false;
        return true;
    }
    /// The last frame's mesh draw calls in the view (the water's reflection
    /// not counted) drawn as `technique`, each pass one: Cybran's shield
    /// draws twice (M211k); a personal shield's unit counts as its base
    /// technique, its shell as its own (M211l).
    u32 mesh_draws(MeshTechnique technique) const {
        const auto i = static_cast<size_t>(technique);
        return i < mesh_draws_.size() ? mesh_draws_[i] : 0;
    }
    /// The last frame's cartographic mesh passes drawn with `technique`
    /// (a Unit group's two count twice).
    u32 cartographic_mesh_draws(CartographicTechnique technique) const {
        const auto i = static_cast<size_t>(technique);
        return i < cartographic_mesh_draws_.size() ? cartographic_mesh_draws_[i] : 0;
    }
    /// FAF's patched game (its data in use): while cam_DefaultMiniLOD is 0
    /// the cartographic minimap draws no meshes (FA-Binary-Patches
    /// MinimapMesh.cpp), as FAF's minimap toggle has it.
    void set_faf_exe(bool on) { faf_exe_ = on; }
    /// What placing a structure asks of each structure beside it before its
    /// outline lights (gamemain.OnDetectAdjacencyBonus, through the app); none:
    /// nothing lights, as Moho's with no session
    void set_adjacency_bonus(AdjacencyBonus bonus) { adjacency_bonus_ = std::move(bonus); }
    /// The cartographic minimap's meshes the last frame (minimap_meshes.hpp):
    /// whether they were gathered (not without a cartographic minimap, or
    /// with FAF's toggle off), the minimap camera's LOD metric, the instances
    /// gathered, and the passes drawn with `technique`.
    bool minimap_meshes_gathered() const { return minimap_meshes_gathered_; }
    f32 minimap_lod_metric() const { return minimap_lod_metric_; }
    u32 minimap_mesh_instances() const;
    u32 minimap_mesh_draws(CartographicTechnique technique) const {
        const auto i = static_cast<size_t>(technique);
        return i < minimap_mesh_draws_.size() ? minimap_mesh_draws_[i] : 0;
    }
    /// The minimap's gathered meshes, in their groups (tests read them).
    const UnitRenderer& minimap_units() const { return minimap_units_; }
    /// The terrain shader's Time, TTerrainGlow's scroll (tests read it;
    /// M212f).
    f32 terrain_time() const { return terrain_time_.value(); }
    /// The published terrain used by rendering, independent of sim writes.
    const map::Terrain* rendered_terrain() const { return terrain_; }
    /// The shoreline's wave generators (tests read them; M213c).
    const WaveSystem& wave_system() const { return wave_system_; }
    /// The beams drawn last frame (tests read them; M214a).
    const BeamRenderer& beam_renderer() const { return beam_renderer_; }
    const CommandGraphRenderer& command_graph_renderer() const { return command_graph_renderer_; }
    /// What the world view's OnRenderWorld drew this frame (FAF's
    /// UI_DrawLine and kin)
    const WorldShapes& world_shapes() const { return world_shapes_; }
    const SelectionRenderer& selection_renderer() const { return selection_renderer_; }
    /// AddBlinkyBox: `unit`'s brackets flash (SelectionRenderer::add_blinky_box).
    void add_blinky_box(sim::EntityId unit, f32 on_time, f32 off_time, f32 total_time) {
        selection_renderer_.add_blinky_box(unit, on_time, off_time, total_time);
    }
    /// FA's range overlays: the profiles and filters its UI sets and the
    /// range convars (Moho's viewport keeps them), and what they drew.
    RangeOverlays& range_overlays() { return *range_overlays_; }
    void share_range_overlays(RangeOverlays& overlays) { range_overlays_ = &overlays; }
    const RangeRenderer& range_renderer() const { return range_renderer_; }
    /// The cartographic minimap's range rings and fog, drawn into its frame
    /// (Moho's Cartographic::Render), as last updated.
    const RangeRenderer& minimap_ranges() const { return minimap_ranges_; }
    const VisionRenderer& minimap_vision() const { return minimap_vision_; }
    /// The world's fog of war, as last updated
    const VisionRenderer& world_vision() const { return vision_renderer_; }
    /// Whether the last frame drew the main view cartographic (its world
    /// view's SetCartographic: the camera ortho), and the range rings drawn
    /// into that frame.
    bool cartographic_main() const { return cartographic_main_; }
    const RangeRenderer& main_frame_ranges() const { return main_frame_ranges_; }
    /// The unit under the cursor (0: none) and the drag box's corners on the
    /// ground, for the next render()
    void set_command_highlight(u32 command_id) { highlight_command_ = command_id; }
    void set_command_preview(u32 command_id, const sim::Vector3& at, bool valid, bool held) {
        command_graph_renderer_.set_preview(command_id, at, valid);
        command_drag_held_ = held && command_id != 0;
    }
    void set_formation_ghosts(std::vector<FormationGhost> ghosts) {
        formation_ghosts_ = std::move(ghosts);
    }
    void set_selection_marks(sim::EntityId hovered,
                             std::optional<std::array<sim::Vector3, 4>> drag) {
        hovered_ = hovered;
        drag_box_ = drag;
    }
    /// The trail segments drawn last frame (tests read them; M214b).
    const TrailRenderer& trail_renderer() const { return trail_renderer_; }
    /// The map's water (tests read its water map and Fresnel table; M213a).
    const WaterRenderer& water_renderer() const { return water_renderer_; }
    const SkyRenderer& sky_renderer() const { return sky_renderer_; }
    /// The cartographic frame (the minimap's map) as it stands.
    const CartographicRenderer& cartographic() const { return cartographic_; }
    /// The cartographic frame's two stages, read back: 8-bit RGBA, row-major
    /// from the top.
    struct CartographicImages {
        u32 width = 0, height = 0;
        std::vector<u8> frame;  ///< Stage 0: the ramp's colour, the band's shade in alpha
        std::vector<u8> output; ///< Stage 1: with the contour lines, alpha 0
    };
    /// What a capture draws over Stage 0, as the minimap's frame has it:
    /// range batches (for a map whose playable rect's larger side is
    /// `ring_span`, at the minimap's full zoom) and the fog's vision circles
    /// (none: no fog).
    struct CartographicOverlayInput {
        std::vector<RangeBatch> rings;
        f32 ring_span = 0.0f;
        std::optional<std::vector<RangeRing>> fog;
    };
    /// Draw `terrain`'s cartographic frame for `view` now, outside any frame,
    /// built from its heights as they are, and read both stages back (tests
    /// of the port). Nothing without a device, or before the texture cache is
    /// up (a scene built, or init_ui_caches). `with_meshes`: the output takes
    /// the minimap's meshes the last frame gathered too (draw_minimap_meshes).
    std::optional<CartographicImages>
    capture_cartographic(const map::Terrain& terrain, const CartographicRenderer::View& view,
                         const CartographicOverlayInput* overlays = nullptr,
                         bool with_meshes = false);
    /// Off, the fog of war neither dims the world nor hides what's in it.
    void set_fog_enabled(bool enabled) { fog_enabled_ = enabled; }
    bool fog_enabled() const { return fog_enabled_; }
    void set_decals_enabled(bool enabled) { decals_enabled_ = enabled; }
    bool decals_enabled() const { return decals_enabled_; }
    /// The session's economy overlay flag (Moho's DisplayEconomyOverlay,
    /// RenderOverlayEconomy): the MFD's economy toggle, off during a NIS.
    void set_economy_overlay(bool on) { economy_overlay_renderer_.set_enabled(on); }
    bool economy_overlay() const { return economy_overlay_renderer_.enabled(); }
    /// SetUIControlsAlpha/GetUIControlsAlpha: the UI controls' alpha
    /// multiplier, kept for the process as Moho's UI manager keeps it.
    void set_ui_controls_alpha(f32 alpha) { ui_renderer_.set_controls_alpha(alpha); }
    f32 ui_controls_alpha() const { return ui_renderer_.controls_alpha(); }
    const EconomyOverlayRenderer& economy_overlay_renderer() const {
        return economy_overlay_renderer_;
    }
    void set_bloom_enabled(bool b) { bloom_enabled_ = b; }
    /// ui_AlwaysRenderStrategicIcons (M217i).
    void set_icons_always(bool on) { strategic_icon_renderer_.set_always(on); }
    bool icons_always() const { return strategic_icon_renderer_.always(); }
    /// The switches a campaign's NIS turns off (gamemain.NISMode):
    /// ui_RenderUnitBars, ui_NisRenderIcons and ren_SelectBoxes.
    void set_unit_bars(bool on) { overlay_renderer_.set_unit_bars(on); }
    bool unit_bars() const { return overlay_renderer_.unit_bars(); }
    /// The show_attached_unit_lifebars option, as each frame reads it.
    void set_attached_lifebars(bool on) { overlay_renderer_.set_attached_lifebars(on); }
    bool attached_lifebars() const { return overlay_renderer_.attached_lifebars(); }
    void set_nis_icons(bool on) { strategic_icon_renderer_.set_nis_icons(on); }
    bool nis_icons() const { return strategic_icon_renderer_.nis_icons(); }
    /// FAF's patched game's icon scales (ui_StrategicIconScale,
    /// ui_ProjectileIconScale, ui_DepositIconScale): 1 as retail draws them.
    void set_strategic_icon_scale(f32 s) { strategic_icon_renderer_.set_icon_scale(s); }
    f32 strategic_icon_scale() const { return strategic_icon_renderer_.icon_scale(); }
    void set_projectile_icon_scale(f32 s) { strategic_icon_renderer_.set_projectile_icon_scale(s); }
    f32 projectile_icon_scale() const { return strategic_icon_renderer_.projectile_icon_scale(); }
    void set_deposit_icon_scale(f32 s) {
        resource_icon_renderer_.set_scale(s);
        minimap_renderer_.set_deposit_icon_scale(s);
    }
    f32 deposit_icon_scale() const { return resource_icon_renderer_.scale(); }
    void set_weapons_yellow(bool on) { strategic_icon_renderer_.set_weapons_yellow(on); }
    bool weapons_yellow() const { return strategic_icon_renderer_.weapons_yellow(); }
    void set_team_color_mode(bool on) { strategic_icon_renderer_.set_team_color_mode(on); }
    bool team_color_mode() const { return strategic_icon_renderer_.team_color_mode(); }
    void set_team_palette(std::vector<u32> palette) {
        strategic_icon_renderer_.set_team_palette(std::move(palette));
    }
    const std::vector<u32>& team_palette() const { return strategic_icon_renderer_.team_palette(); }
    void set_projectile_icons(bool on) { strategic_icon_renderer_.set_projectile_icons(on); }
    bool projectile_icons_on() const { return strategic_icon_renderer_.projectile_icons_on(); }
    void set_projectile_glow(bool on) { strategic_icon_renderer_.set_projectile_glow(on); }
    bool projectile_glow() const { return strategic_icon_renderer_.projectile_glow(); }
    const std::vector<ProjectileIcon>& projectile_icons() const {
        return strategic_icon_renderer_.projectile_icons();
    }
    f32 projectile_glow_time() const { return strategic_icon_renderer_.glow_time(); }
    void set_select_boxes(bool on) {
        overlay_renderer_.set_select_boxes(on);
        selection_renderer_.set_enabled(on);
    }
    bool select_boxes() const { return overlay_renderer_.select_boxes(); }
    /// ren_PlayableBoundary (Moho's default on): outside a playable rect
    /// smaller than the map, the world blacked out (RenderPlayableBoundary)
    void set_playable_boundary(bool on) { playable_boundary_ = on; }
    bool playable_boundary() const { return playable_boundary_; }
    /// The world's boundary, as last updated (tests read it)
    const BoundaryRenderer& world_boundary() const { return boundary_renderer_; }
    /// The strategic icons drawn last frame (tests read them).
    const StrategicIconRenderer& strategic_icons() const { return strategic_icon_renderer_; }
    const ResourceIconRenderer& resource_icons() const { return resource_icon_renderer_; }
    f32 resource_icon_time() const { return resource_icon_time_; }
    /// The video options (M217i): ren_Skydome, whether the sky dome draws;
    /// and those the renderer keeps but doesn't draw by yet:
    /// graphics_Fidelity, shadow_Fidelity, ren_MipSkipLevels,
    /// SC_CameraScaleLOD, SC_AntiAliasingSamples.
    struct VideoOptions {
        bool skydome = true;
        bool skirt = true;
        int graphics_fidelity = 2;
        int shadow_fidelity = 3;
        bool shadow_blur = true; ///< ren_ShadowBlur (M211m)
        int mip_skip_levels = 0;
        f32 camera_scale_lod = 1.0f;
        int antialiasing = 0;
        // Optional Ultra / enhanced visual fidelity knobs (defaults preserve exact retail parity).
        u32 shadow_map_size = kShadowSize; ///< ren_ShadowSize (512..4096, power-of-two)
        f32 shadow_lod = kShadowLod;       ///< ren_ShadowLOD (max zoom distance for shadows)
        f32 shadow_coeff = kShadowCoeff;   ///< ren_ShadowCoeff (shadow frustum depth multiplier)
        f32 shadow_bias = kShadowBias;     ///< ren_ShadowBias (light-space depth bias)
        f32 anisotropy = 8.0f;             ///< ren_Anisotropy (1..device max, up to 16x)
        f32 mip_lod_bias = 0.0f;           ///< ren_MipLodBias (-2..2, negative sharpens textures)
        f32 lod_scale = 1.0f;              ///< ren_LODScale (0.25..8, >1 keeps LOD0 farther out)
        f32 camera_lod_scale = 1.0f;       ///< cam_SetLOD (<1 keeps LOD0 farther out, e.g. 0.70)
        f32 vfx_lod_scale = 1.0f;   ///< ren_VfxLODScale (0.25..8, scales VFX cutoff distance)
        bool fxaa = false;          ///< ren_FXAA (scene-pass FXAA before UI overlay)
        bool ultra_visuals = false; ///< ren_UltraVisuals (one-switch Ultra visual preset)
    };
    VideoOptions& video_options() { return video_options_; }
    const VideoOptions& video_options() const { return video_options_; }
    /// Clamp/round a requested shadow map edge length to a valid power-of-two in [512, min(4096,
    /// max_dim)].
    static u32 sanitize_shadow_map_size(u32 requested, u32 max_dim = 4096u);
    /// Apply or reset the optional Ultra visual fidelity preset onto `opts`.
    static void apply_ultra_visuals_preset(VideoOptions& opts, bool enable,
                                           f32 max_anisotropy = 16.0f, u32 max_image_dim = 4096u);
    /// Enable or disable the Ultra visual fidelity preset on this renderer.
    void set_ultra_visuals(bool enable);
    /// Effective perspective LOD metric multiplier (`camera_lod_scale / lod_scale`, 1.0 = retail).
    f32 effective_lod_metric_scale() const;
    /// Effective VFX cutoff distance multiplier (`vfx_lod_scale / camera_lod_scale`, 1.0 = retail).
    f32 effective_vfx_lod_scale() const;
    /// Effective shadow map edge resolution in pixels (1024 at retail defaults).
    u32 effective_shadow_map_size() const;
    /// Currently allocated shadow map resolution in pixels.
    u32 active_shadow_map_size() const { return shadow_map_.size(); }
    /// Active 3D texture sampler settings and GPU limits.
    f32 max_anisotropy() const { return max_anisotropy_; }
    u32 max_image_dim() const { return max_image_dim_; }
    /// The highest graphics fidelity the device draws (Moho's
    /// graphics_FidelitySupported: 2, High, wherever ps_2_a runs).
    static constexpr int kFidelitySupported = 2;
    /// graphics_Fidelity as Moho draws by it: clamped to 0 (Low) through
    /// the supported (M213d).
    int fidelity() const {
        return std::clamp(video_options_.graphics_fidelity, 0, kFidelitySupported);
    }
    /// shadow_Fidelity as Moho draws by it, clamped to 0 (none) through 4:
    /// 0 casts nothing, 1 shades the terrain alone, 2 and 3 the meshes too
    /// (one tap; High's five at 3 with ren_ShadowBlur), 4 Ultra (2K+ map and
    /// 9-tap Gaussian PCF).
    static constexpr int kShadowFidelitySupported = 4;
    int shadow_fidelity() const {
        return std::clamp(video_options_.shadow_fidelity, 0, kShadowFidelitySupported);
    }
    /// SC_ToggleCursorClip (M217i): the cursor held inside a window (not full
    /// screen), or let go.
    void set_cursor_clip(bool on);
    bool cursor_clipped() const { return cursor_clipped_; }
    /// Whether the system's cursor shows over the window (it should not)
    bool system_cursor_shown() const;
    bool bloom_enabled() const { return bloom_enabled_; }
    /// What the scene clears to: Moho's black, with no glow (M210b). The sky
    /// dome draws over it; a test's own scenery may set another backdrop.
    static constexpr std::array<f32, 4> kClearColor = {0.0f, 0.0f, 0.0f, 0.0f};
    void set_clear_color(const std::array<f32, 4>& rgba) { clear_color_ = rgba; }
    u32 stored_decal_count() const { return static_cast<u32>(stored_decals_.size()); }
    /// The runtime decals and splats (M212c), as the last frame drew them.
    const RuntimeDecalRenderer& runtime_decals() const { return runtime_decals_; }
    /// The unit meshes the last frame drew (not the map's border, there in
    /// every frame), and the cubes drawn for those with none.
    u32 mesh_instance_count() const;
    u32 cube_instance_count() const { return unit_renderer_.cube_instance_count(); }
    const MinimapRenderer& minimap() const { return minimap_renderer_; }
    /// The quads FA's minimap views painted last frame, in order (the map
    /// first, then resources, icons and the camera's outline).
    const std::vector<UIQuad>& painted_minimap() const { return painted_minimap_; }
    const std::optional<CartographicRenderer::View>& minimap_frame() const {
        return cartographic_view_;
    }

    /// --legacy-hud: keep drawing the engine's C++ HUD placeholders (economy
    /// bars, minimap, selection panel, game-over banner) while FA's own game
    /// interface is up. Without it they only stand in when there is none.
    void set_legacy_hud(bool enabled) { legacy_hud_ = enabled; }
    /// Whether this frame draws the C++ HUD placeholders.
    bool legacy_hud_active() const { return legacy_hud_active_; }
    u32 width() const { return window_width_; }
    u32 height() const { return window_height_; }
    f32 ui_scale() const { return ui_scale_; }
    u32 ui_width() const { return core::ui_extent(window_width_, window_height_, ui_scale_)[0]; }
    u32 ui_height() const { return core::ui_extent(window_width_, window_height_, ui_scale_)[1]; }

    /// Get current mouse position in framebuffer pixels.
    void mouse_position(f64& x, f64& y) const;
    void ui_mouse_position(f64& x, f64& y) const;
    /// Put `text` (UTF-8) on the desktop's clipboard (FAF's CopyToClipboard).
    /// False without a window, and offscreen, so that a scripted run never
    /// replaces what the player copied.
    bool copy_to_clipboard(const std::string& text);

    // ── The window (M217h) ──
    /// Full screen on the primary display at a mode (FA's primary_adapter
    /// "w,h,fps"), or a decorated window at a size, placed there (else where
    /// it is), maximized or not ("windowed").
    void set_fullscreen(u32 width, u32 height, u32 rate);
    void set_windowed(u32 width, u32 height, std::optional<std::array<i32, 2>> position,
                      bool maximized);
    bool fullscreen() const;
    /// The primary display's modes (width, height, refresh), as it lists them.
    std::vector<std::array<u32, 3>> display_modes() const;
    /// The window's place and size while windowed (Moho's Windows.Main.*);
    /// nothing while full screen or without a window.
    struct WindowGeometry {
        i32 x = 0, y = 0;
        u32 width = 0, height = 0;
        bool maximized = false;
    };
    std::optional<WindowGeometry> windowed_geometry() const;
    /// vsync: FIFO; off, MAILBOX (IMMEDIATE where there's none). The
    /// swapchain is rebuilt before the next frame.
    void set_vsync(bool on);
    bool vsync() const { return vsync_; }
    VkPresentModeKHR present_mode() const { return present_mode_; }
    /// The framebuffer's size changed (the window resized): the swapchain is
    /// rebuilt before the next frame.
    void on_framebuffer_resized() { swapchain_stale_ = true; }
    /// Whether the next frame rebuilds the swapchain (tests read it).
    bool swapchain_stale() const { return swapchain_stale_; }
    /// True once Vulkan reports VK_ERROR_DEVICE_LOST; rendering halts cleanly.
    bool device_lost() const { return device_lost_; }
    /// Whether the swapchain's size changed since the last call (the UI's
    /// root frame follows it).
    bool take_resized() {
        const bool r = resized_;
        resized_ = false;
        return r;
    }

    /// Check if a mouse button is currently pressed.
    bool is_mouse_pressed(int glfw_button) const;
    void set_scripted_pointer(const core::ScriptedPointer& pointer) { scripted_pointer_ = pointer; }

    /// Receives a captured frame (RGBA8, rows top to bottom).
    using CaptureCallback = std::function<void(ImageRGBA8)>;

    /// Capture the next frame exactly as presented: after bloom, HUD and UI,
    /// from either render() or render_ui_only(). The callback runs on this
    /// thread once the GPU has finished that frame. Returns false if the
    /// swapchain cannot be read back on this driver (no TRANSFER_SRC usage).
    bool request_capture(CaptureCallback on_captured);

    /// The scene as drawn, before the bloom and the UI: its colour and, in
    /// alpha, what glows (M211e), as floats.
    struct SceneImage {
        u32 width = 0, height = 0;
        std::vector<f32> rgba; ///< width*height*4, row-major from the top
    };
    using SceneCallback = std::function<void(SceneImage)>;
    /// Capture the next render() frame's scene (tests of what glows; M212d).
    /// The callback runs on this thread once the GPU has finished it.
    void request_scene_capture(SceneCallback on_captured) {
        pending_scene_capture_ = std::move(on_captured);
    }

    /// Vulkan validation errors reported so far (0 when validation is off).
    /// Screenshot / golden runs fail if this is non-zero.
    static u32 validation_error_count() { return validation_errors_.load(); }

    /// Advance the renderer's animation clock (UI animations, water, effects)
    /// by a fixed step per frame instead of wall-clock time, so frame N looks
    /// the same on every run. 0 restores wall-clock timing.
    void set_fixed_frame_dt(f32 dt) { fixed_frame_dt_ = dt; }

    /// Moho's shadow map (ren_ShadowSize, M210c).
    static constexpr u32 SHADOW_MAP_SIZE = kShadowSize;
    /// Whether the last frame had a light camera: none at shadow fidelity
    /// 0, past ren_ShadowLOD, or with no terrain in view (M210c).
    bool shadow_camera_valid() const { return shadow_camera_valid_; }
    static constexpr u32 FRAMES_IN_FLIGHT = 2;

    /// What the last frame cost (M223b's render benchmark reads it after
    /// each render()): its draws and state changes, how long the CPU waited
    /// on the GPU's fence first, and the GPU's own figures for the latest
    /// frame whose results are in (a frame in flight behind).
    const CommandCounts& last_command_counts() const { return last_command_counts_; }
    f64 last_gpu_wait_ms() const { return last_gpu_wait_ms_; }
    const GpuFrameQueries::Frame& last_gpu_frame() const { return gpu_queries_.latest(); }
    /// The GPU's time split by pass in last_gpu_frame(), at a cost to the frame.
    void set_timing_passes(bool on) { gpu_queries_.set_timing_passes(on); }
    bool gpu_timestamps_supported() const { return gpu_queries_.timestamps_supported(); }
    /// Whether to record GPU pipelineStatistics queries (off by default for
    /// interactive gameplay; enabled for --render-bench / GPU profiling).
    void set_counting_statistics(bool on) { gpu_queries_.set_counting_statistics(on); }
    bool counting_statistics() const { return gpu_queries_.counting_statistics(); }
    bool gpu_statistics_supported() const { return gpu_queries_.statistics_supported(); }
    /// Monotonic counters of recorded passes (for dead-pass skip and minimap
    /// throttling verification in tests).
    u64 shadow_passes_recorded() const { return shadow_passes_recorded_; }
    u64 normal_passes_recorded() const { return normal_passes_recorded_; }
    u64 reflection_passes_recorded() const { return reflection_passes_recorded_; }
    u64 minimap_renders_recorded() const { return minimap_renders_recorded_; }
    /// How many world frames render() has recorded (the GPU figures name one).
    u64 frame_sequence() const { return frame_sequence_; }
    /// VRAM over the device-local heaps (VMA): what the renderer allocated,
    /// the memory blocks holding it (VMA's estimate of use without
    /// VK_EXT_memory_budget), and the budget.
    struct VramUsage {
        u64 allocated_bytes = 0;
        u64 used_bytes = 0;
        u64 budget_bytes = 0;
    };
    VramUsage vram_usage() const;
    /// The profiler's on-screen overlay, drawn while the profiler runs
    /// unless hidden (the render benchmark times zones without it).
    void set_profile_overlay_hidden(bool hidden);
    /// The GPU's name, as the driver gives it.
    const std::string& device_name() const { return device_name_; }

private:
    /// The frame's step: the one run_ui_frame took, else the clock's.
    f32 take_frame_dt();
    f32 consume_ui_dt(f32 raw_dt);
    bool scripts_suspended_ = false;
    bool ui_ran_early_ = false; ///< run_ui_frame ran this frame
    f32 early_dt_ = 0.0f;       ///< the step it took
    f32 ui_dt_accum_ = 0.0f;    ///< elapsed time across skipped UI frames
    bool frame_prepared_ = false;
    bool ui_collected_this_frame_ = false;
    bool main_world_view_resources_ = true;
    u64 last_prewarmed_effect_serial_ = 0;
    std::vector<SceneView> prepared_views_;
    sim::WorldEvents frame_events_;


    static VkBool32 VKAPI_CALL vulkan_debug_callback(
        VkDebugUtilsMessageSeverityFlagBitsEXT severity,
        VkDebugUtilsMessageTypeFlagsEXT type,
        const VkDebugUtilsMessengerCallbackDataEXT* data, void* user);
    static std::atomic<u32> validation_errors_;

    /// Record a copy of swapchain image `image_index` into the readback
    /// buffer (after the final render pass). Returns false if not recorded.
    bool record_capture(VkCommandBuffer cmd, u32 image_index);
    /// Wait for the GPU, convert the readback buffer to RGBA8, and hand it to
    /// the pending callback.
    void deliver_capture();

    CaptureCallback pending_capture_;
    /// A requested scene capture (request_scene_capture): recorded after the
    /// scene pass, before the bloom reads it.
    bool record_scene_capture(VkCommandBuffer cmd);
    void deliver_scene_capture();
    SceneCallback pending_scene_capture_;
    AllocatedBuffer scene_capture_buf_{};
    VkDeviceSize scene_capture_buf_size_ = 0;
    f32 fixed_frame_dt_ = 0.0f;
    bool capture_supported_ = false;
    bool vsync_ = true;
    std::optional<core::ScriptedPointer> scripted_pointer_;
    VkPresentModeKHR present_mode_ = VK_PRESENT_MODE_FIFO_KHR;
    bool swapchain_stale_ = false; ///< rebuild before the next frame
    bool device_lost_ = false;     ///< Vulkan reported VK_ERROR_DEVICE_LOST
    bool resized_ = false;         ///< the swapchain's size changed
    AllocatedBuffer capture_buf_{};
    VkDeviceSize capture_buf_size_ = 0;

    bool create_swapchain(u32 width, u32 height);
    void create_depth_image();
    void create_render_pass();
    void create_framebuffers();
    void create_pipelines();
    void recreate_swapchain();
    void note_device_lost(const char* where);
    /// Wait for frame slot `fi`'s last GPU work, then take the next
    /// swapchain image, each for at most a moment: false means skip this
    /// frame (the slot is untouched; the next frame tries it again).
    bool begin_frame_slot(u32 fi, u32& image_index);

    // create_pipelines' groups, given the shaders it compiled for them.
    /// The terrain's pipelines: high and low fidelity, its skirt, and the
    /// normal pass's.
    void create_terrain_pipelines(VkShaderModule tv, VkShaderModule tf);
    /// The instanced cubes drawn for units without a mesh.
    void create_unit_pipeline(VkShaderModule uv, VkShaderModule uf);
    /// The mesh pipelines (opaque, fading, overlay, build cube, order marks)
    /// and the shields' states (M211k), on the meshes' vertex input.
    void create_mesh_pipelines(VkShaderModule mv, VkShaderModule mf);
    /// The map's decals' pipelines: albedo, glow, glow mask, normals and
    /// the water's albedo.
    void create_decal_pipelines(VkShaderModule dv, VkShaderModule df);
    /// FA's interface's quads, on the swapchain's pass (its own shaders).
    void create_ui_pipeline();

    // init's stages, in its order; each that can fail logs why and returns
    // false, as init does.
    /// GLFW, the window (hidden offscreen), the camera's viewport and entity
    /// lookup, and the window's callbacks.
    bool create_window(u32 width, u32 height, const std::string& title, bool offscreen);
    /// The Vulkan instance (validation as the build and OSC_VK_VALIDATION
    /// say; headless offscreen with OSC_HEADLESS_SURFACE) into `vkb_inst`.
    bool create_instance(bool offscreen, vkb::Instance& vkb_inst);
    /// The window's surface, or a headless one offscreen.
    bool create_surface(bool offscreen);
    /// The GPU (BC textures, anisotropy; pipeline statistics if present), the
    /// device, its graphics queue, the GPU queries and the VMA allocator.
    bool create_logical_device(const vkb::Instance& vkb_inst);
    /// The command pool, and a command buffer, fence and semaphore for each
    /// frame slot.
    void create_command_objects();
    /// The texture (set 0), bone SSBO (set 1) and terrain descriptor set
    /// layouts.
    void create_descriptor_layouts();
    /// The repeating texture sampler and the clamping lookup sampler.
    void create_samplers();
    /// The sub-renderers on the device and passes made before them, and
    /// what they share (the recon, the beams, trails and particles).
    void init_sub_renderers();
    void create_shadow_resources();

    // build_scene's stages, each for the map it is given.
    /// The bone SSBOs' descriptor pool, and a set for each frame slot.
    void create_bone_descriptors();
    /// The terrain's descriptor set: its strata's UBO and textures (the two
    /// blend maps, nine albedos and nine normals), the upper stratum, and
    /// the water's ramp and depth under it.
    void bind_terrain_strata(const map::Terrain& terrain, const TerrainNormalMaps& normal_maps);
    /// The terrain set's first 20 image views: [blend0, blend1, stratum 0-8
    /// albedo, stratum 0-8 normal], loaded now (the set is written once),
    /// and whether each blend map loaded.
    struct TerrainStrataViews {
        std::array<VkImageView, 20> views{};
        bool blend0 = false;
        bool blend1 = false;
    };
    TerrainStrataViews terrain_strata_views(const map::Terrain& terrain);
    /// The terrain's set's binding 20, which nothing reads now (it held the
    /// fog of war's grid): white, so the set is whole.
    void bind_unused_terrain_slot();
    /// This frame's fog of war: the focus army's vision circles, for the
    /// world's and the minimap's vision renderers.
    void update_fog(const sim::FrameView& view, u32 fi);
    /// The map's normal maps into the terrain's set (binding 21), and the
    /// normal target the normal pass draws (binding 26).
    void bind_terrain_normal_maps(const TerrainNormalMaps& normal_maps);
    /// The map's lit decals, their terrain indices and textures, and
    /// retail's decal mask (M212b/c).
    void load_map_decals(const map::Terrain& terrain);

    /// This frame's scene on the CPU, before any command is recorded: what
    /// the focus army sees, the order graph, the meshes and the build ghost,
    /// the UI's controls, the fog, the effects, the range overlays and
    /// overlays, the water's, sky's and terrain's time, the scripts' decals,
    /// the legacy HUD, the strategic icons and the profile overlay -- in that
    /// order, into frame slot `fi`'s buffers.
    /// Phase A (CPU-only, live sim idle): collect `world_shapes_` from debug
    /// lines, build-adjacency outlines (`adjacency_bonus_`), and `OnRenderWorld`
    /// into `cached_world_shapes_[view_world_view_]`.
    void prepare_world_shapes(lua_State* L, const sim::FrameView& frame, const Frustum& frustum,
                              const BuildGhost* ghost);
    /// Phase B (post-fence): convert `cached_world_shapes_[view_world_view_]` to
    /// quads and upload into slot `fi`.
    void upload_world_shapes(u32 fi);
    void update_frame_scene(u32 fi, const std::array<f32, 16>& vp, const Frustum& frustum,
                            const sim::FrameView& view, sim::WorldEvents& events,
                            const BuildGhost* ghost, lua_State* L,
                            ui::UIControlRegistry* ui_registry,
                            const std::unordered_set<sim::EntityId>* selected_ids);
    /// The cartographic minimap's range rings this frame (its view drawn,
    /// so cartographic_view_ set): Moho's range renderer with the minimap's
    /// camera. Its fog, the world's circles, update_fog gives it.
    void update_minimap_overlays(const sim::FrameView& view, const BuildGhost* ghost, lua_State* L,
                                 const std::unordered_set<sim::EntityId>* selected_ids, f32 span,
                                 u32 fi);
    MinimapWorld minimap_world(const ui::WorldView& wv, const MapArea& shown);
    CameraInput camera_input();
    bool over_minimap(const CameraInput& in) const;
    void drive_minimap_cameras(const CameraInput& in, f64 dt);
    std::vector<SceneView> with_minimaps(std::vector<SceneView> views) const;
    /// The minimap's rings and fog into its cartographic frame (record()'s
    /// overlays), frame slot `fi`'s.
    void draw_minimap_overlays(VkCommandBuffer cmd, const f32* view_proj, const VkRect2D& area,
                               u32 fi) const;
    /// The heights the range and fog volumes span: from 5 below the map's
    /// lowest point to its highest (FAF's Sim::Create_exxt).
    void set_volume_heights(const map::Heightmap& heights);
    void update_view_units(u32 fi, const Frustum& frustum, const sim::FrameView& view,
                           const BuildGhost* ghost, lua_State* L,
                           const std::unordered_set<sim::EntityId>* selected_ids);
    void update_view_effects(u32 fi, const std::array<f32, 16>& vp, const Frustum& frustum,
                             const sim::FrameView& view, sim::WorldEvents& events,
                             const BuildGhost* ghost, lua_State* L,
                             const std::unordered_set<sim::EntityId>* selected_ids, bool primary);
    void record_view(u32 fi, const std::array<f32, 16>& vp, const Frustum& frustum, f32 ticks,
                     bool after_another);
    void keep_scene_drawn();
    void use_view(const SceneView& view);
    f32 view_aspect() const;
    std::array<u32, 2> view_points() const;
    void set_frame_slot(u32 fi);

    // A frame's command stages, in render()'s order (render_ui_only takes the
    // first, the swapchain pass and the last).
    /// Frame slot `fi`'s command buffer, reset and begun (one submission).
    void begin_commands(u32 fi);
    /// The window's viewport and scissor, on `cmd` (the pipelines' dynamic
    /// state).
    void set_window_viewport(VkCommandBuffer cmd) const;
    /// The swapchain image's pass begun, cleared black, at the window's
    /// viewport: the scene's composite and the screen's layers go into it.
    void begin_swapchain_pass(u32 fi, u32 image_index);
    /// Moho's DrawTerrainNormal (M212e): the terrain's normals into the
    /// normal target (its strata's in RG, the map's normal maps' in BA),
    /// then the normal decals blended into RG, which the scene then reads
    /// at each pixel. The scene's pass and depth draw it; the scene clears
    /// the depth again after.
    void record_normal_pass(u32 fi, const std::array<f32, 16>& vp);
    /// Moho's RenderReflections (M213b): the units mirrored in the water's
    /// plane, for the high fidelity water.
    void record_reflection_pass(u32 fi, const std::array<f32, 16>& vp, const Frustum& frustum);
    /// The world's scene into the offscreen scene target, as Moho's frame
    /// draws it: the sky, the terrain and its decals, the range overlays,
    /// the meshes either side of the water, the effects, the order lines and
    /// selection, the refracting effects. Its pass is left open (the
    /// composite ends it).
    void record_main_pass(u32 fi, const std::array<f32, 16>& vp, bool after_another);
    /// A cartographic main view's scene in its place, in the open pass (the
    /// rest of Moho's Cartographic::Render): the frame's Stage 1, the light
    /// particles, then the world view's own drawing. No sky, terrain, water,
    /// meshes or other effects; the range rings and fog are in the frame.
    void record_cartographic_main(u32 fi, const std::array<f32, 16>& vp);
    void record_view_drawing(VkCommandBuffer cmd, u32 fi, const std::array<f32, 16>& vp);
    /// The meshes a cartographic main view draws (MeshRenderer::
    /// RenderCartographic): each group by its material's cartographic
    /// technique at this fidelity (none: not drawn), over the frame, with
    /// no lighting, shadow or terrain.
    void draw_cartographic_meshes(VkCommandBuffer cmd, u32 fi, const std::array<f32, 16>& vp);
    /// The cartographic minimap's (RenderMeshes after Stage 1), into its
    /// output: what update_minimap_meshes gathered for slot `fi`.
    void draw_minimap_meshes(VkCommandBuffer cmd, u32 fi, const f32* view_proj);
    /// Either's groups, each by its cartographic technique at this
    /// fidelity, `draws` counting the passes.
    void draw_cartographic_groups(VkCommandBuffer cmd, const UnitRenderer& units,
                                  VkDescriptorSet bones,
                                  const std::array<VkPipeline, kCartographicMeshStates>& pipelines,
                                  VkPipelineLayout layout, const f32* view_proj,
                                  std::array<u32, 7>& draws);
    /// The minimap's meshes for this frame (Cartographic::RenderMeshes'
    /// Batch through its camera): every entity whose mesh reaches the
    /// camera's LOD metric, its view's width times the LOD scale the view
    /// was made with. None when FAF's toggle turns them off.
    void update_minimap_meshes(const sim::FrameView& view, lua_State* L, u32 fi);
    /// The cartographic mesh pipeline for `state` in `pass` (the scene's,
    /// or the minimap output's).
    VkPipeline build_cartographic_mesh_pipeline(VkShaderModule cv, VkShaderModule cf,
                                                CartographicMeshState state, VkRenderPass pass,
                                                VkPipelineLayout* layout);
    /// The minimap's set of them, once the cartographic renderer is made.
    void create_minimap_mesh_pipelines();
    struct ScreenLayers {
        VkRect2D area{};
        OverlayRenderer::Drawn overlays;
    };
    /// The screen's 2D layers over the composited scene: the overlays, the
    /// legacy HUD, FA's interface, then the profile overlay on top.
    void record_screen_layers(const std::vector<ScreenLayers>& views);
    /// End slot `fi`'s commands, submit them and present `image_index`,
    /// delivering the captures recorded (`capturing`, `scene_capturing`)
    /// once it is presented, and move on to the next slot. A `world` frame
    /// counts its commands and its sequence (a UI-only frame's aren't one).
    void submit_and_present(u32 fi, u32 image_index, bool world, bool capturing,
                            bool scene_capturing);
    void refresh_ui_scale();

    // GLFW
    WindowPtr window_;
    u32 window_width_ = 0;
    u32 window_height_ = 0;
    f32 ui_scale_ = 1.0f;
    f32 offscreen_scale_ = 1.0f;

    // Vulkan core
    VkInstance instance_ = VK_NULL_HANDLE;
    VkDebugUtilsMessengerEXT debug_messenger_ = VK_NULL_HANDLE;
    VkSurfaceKHR surface_ = VK_NULL_HANDLE;
    VkPhysicalDevice physical_device_ = VK_NULL_HANDLE;
    VkDevice device_ = VK_NULL_HANDLE;
    VkQueue graphics_queue_ = VK_NULL_HANDLE;
    u32 graphics_queue_family_ = 0;
    VmaAllocator allocator_ = VK_NULL_HANDLE;

    // Swapchain
    VkSwapchainKHR swapchain_ = VK_NULL_HANDLE;
    VkFormat swapchain_format_ = VK_FORMAT_B8G8R8A8_UNORM;
    std::vector<VkImage> swapchain_images_;
    std::vector<VkImageView> swapchain_image_views_;

    // Depth
    AllocatedImage depth_image_{};
    VkImageView depth_only_view_ = VK_NULL_HANDLE; ///< depth-aspect view for shader sampling (fog)
    VkFormat depth_format_ = VK_FORMAT_D32_SFLOAT; ///< with a stencil, where the device has one
    bool depth_sampled_supported_ = false;
    bool has_stencil() const { return depth_format_ != VK_FORMAT_D32_SFLOAT; }

    // Render pass & framebuffers
    VkRenderPass render_pass_ = VK_NULL_HANDLE;
    std::vector<VkFramebuffer> framebuffers_;

    // Command pool & per-frame command buffers
    VkCommandPool cmd_pool_ = VK_NULL_HANDLE;
    VkCommandBuffer cmd_buf_[FRAMES_IN_FLIGHT] = {};

    // Per-frame sync objects
    VkFence render_fence_[FRAMES_IN_FLIGHT] = {};
    VkSemaphore present_semaphore_[FRAMES_IN_FLIGHT] = {};
    /// Render-finished semaphores, one per SWAPCHAIN IMAGE (not per frame in
    /// flight): presentation holds a semaphore until that image is presented
    /// again, so a per-frame one could be re-signalled while still pending.
    std::vector<VkSemaphore> render_finished_;

    // Pipelines
    VkPipeline terrain_pipeline_ = VK_NULL_HANDLE;
    VkPipelineLayout terrain_layout_ = VK_NULL_HANDLE;
    // The low fidelity terrain (M212h): terrain_layout_'s sets and push block
    VkPipeline terrain_low_pipeline_ = VK_NULL_HANDLE;
    VkPipelineLayout terrain_low_layout_ = VK_NULL_HANDLE;
    VkPipeline terrain_skirt_pipeline_ = VK_NULL_HANDLE;
    VkPipelineLayout terrain_skirt_layout_ = VK_NULL_HANDLE;
    VkPipeline unit_pipeline_ = VK_NULL_HANDLE;
    VkPipelineLayout unit_layout_ = VK_NULL_HANDLE;
    VkPipeline mesh_pipeline_ = VK_NULL_HANDLE;
    VkPipelineLayout mesh_layout_ = VK_NULL_HANDLE;
    VkPipeline mesh_fade_pipeline_ = VK_NULL_HANDLE; // fading instances (M211e)
    VkPipelineLayout mesh_fade_layout_ = VK_NULL_HANDLE;
    /// The build techniques' overlays that write alpha: colour and alpha
    /// blended by the source's alpha (M211f).
    VkPipeline mesh_overlay_pipeline_ = VK_NULL_HANDLE;
    VkPipelineLayout mesh_overlay_layout_ = VK_NULL_HANDLE;
    /// UEFBuildCube: blended, colour only, depth tested but not written (M211g).
    VkPipeline mesh_cube_pipeline_ = VK_NULL_HANDLE;
    VkPipelineLayout mesh_cube_layout_ = VK_NULL_HANDLE;
    /// The order marks' (CommandFeedback): blended colour, no depth test.
    VkPipeline mesh_feedback_pipeline_ = VK_NULL_HANDLE;
    VkPipelineLayout mesh_feedback_layout_ = VK_NULL_HANDLE;
    /// The map border's glow pass (MapImager's P1, AlphaBlend_Disable_Write_A):
    /// alpha alone, unblended, depth tested and written.
    VkPipeline mesh_glow_pipeline_ = VK_NULL_HANDLE;
    VkPipelineLayout mesh_glow_layout_ = VK_NULL_HANDLE;
    /// OuterCloud: the cube's state, but depth tested strictly less.
    VkPipeline mesh_outer_cloud_pipeline_ = VK_NULL_HANDLE;
    VkPipelineLayout mesh_outer_cloud_layout_ = VK_NULL_HANDLE;
    VkPipeline mesh_nuke_emp_pipeline_ = VK_NULL_HANDLE;
    VkPipelineLayout mesh_nuke_emp_layout_ = VK_NULL_HANDLE;
    VkPipeline mesh_nuke_quantum_pipeline_ = VK_NULL_HANDLE;
    VkPipelineLayout mesh_nuke_quantum_layout_ = VK_NULL_HANDLE;
    VkPipeline mesh_phalanx_pipeline_ = VK_NULL_HANDLE;
    VkPipelineLayout mesh_phalanx_layout_ = VK_NULL_HANDLE;
    VkPipeline mesh_quantum_gate_pipeline_ = VK_NULL_HANDLE;
    VkPipelineLayout mesh_quantum_gate_layout_ = VK_NULL_HANDLE;
    /// Explosion: the fading pipeline's state, but depth tested strictly less
    /// (Depth_Enable_Less, its depth written).
    VkPipeline mesh_explosion_pipeline_ = VK_NULL_HANDLE;
    VkPipelineLayout mesh_explosion_layout_ = VK_NULL_HANDLE;
    /// The shields' pipelines (M211k), one per ShieldState: blended (Cybran,
    /// Aeon), blended unculled (UEF, Cybran's impact), added colour
    /// (Seraphim), added colour and glow (the impact), the fill's depth, and
    /// the personal shields' shells, blended with depth written (M211l).
    static constexpr u32 kShieldStates = 6;
    std::array<VkPipeline, kShieldStates> shield_pipelines_{};
    std::array<VkPipelineLayout, kShieldStates> shield_layouts_{};
    /// A cartographic view's mesh pipelines, one per CartographicMeshState
    /// (cartographic P6)
    std::array<VkPipeline, kCartographicMeshStates> cartographic_mesh_pipelines_{};
    std::array<VkPipelineLayout, kCartographicMeshStates> cartographic_mesh_layouts_{};
    /// This frame's mesh draw calls by technique (mesh_draws).
    std::array<u32, static_cast<size_t>(MeshTechnique::EditorMarker) + 1> mesh_draws_{};
    /// And a cartographic view's, by CartographicTechnique, a pass each
    std::array<u32, 7> cartographic_mesh_draws_{};
    /// The cartographic minimap's mesh pipelines (its output's pass), and
    /// its passes drawn last frame
    std::array<VkPipeline, kCartographicMeshStates> minimap_mesh_pipelines_{};
    std::array<VkPipelineLayout, kCartographicMeshStates> minimap_mesh_layouts_{};
    std::array<u32, 7> minimap_mesh_draws_{};
    VkPipeline decal_pipeline_ = VK_NULL_HANDLE;
    VkPipelineLayout decal_layout_ = VK_NULL_HANDLE;
    // The glowing and glow-mask decals' (M212d): decal_layout_'s sets and push
    // block, each with a layout of its own that matches it.
    VkPipeline decal_glow_pipeline_ = VK_NULL_HANDLE;
    VkPipelineLayout decal_glow_layout_ = VK_NULL_HANDLE;
    VkPipeline decal_glow_mask_pipeline_ = VK_NULL_HANDLE;
    VkPipelineLayout decal_glow_mask_layout_ = VK_NULL_HANDLE;
    // The water's albedo decals (M212g), on its surface after it
    VkPipeline decal_water_pipeline_ = VK_NULL_HANDLE;
    VkPipelineLayout decal_water_layout_ = VK_NULL_HANDLE;
    // The normal pass (M212e): the terrain's normals and the normal decals,
    // into the normal target the scene then reads.
    VkPipeline terrain_normal_pipeline_ = VK_NULL_HANDLE;
    VkPipelineLayout terrain_normal_layout_ = VK_NULL_HANDLE;
    VkPipeline decal_normal_pipeline_ = VK_NULL_HANDLE;
    VkPipelineLayout decal_normal_layout_ = VK_NULL_HANDLE;
    /// Point the terrain set's binding 26 at the normal target (a new scene,
    /// or a new target after a resize).
    void bind_normal_target();

    // Texture infrastructure
    VkDescriptorSetLayout texture_ds_layout_ = VK_NULL_HANDLE;
    VkSampler texture_sampler_ = VK_NULL_HANDLE;
    VkSampler ui_sampler_ = VK_NULL_HANDLE;
    f32 max_anisotropy_ = 8.0f;
    f32 max_mip_lod_bias_ = 2.0f;
    u32 max_image_dim_ = 4096u;
    f32 active_anisotropy_ = 8.0f;
    f32 active_mip_lod_bias_ = 0.0f;
    std::array<VkImageView, 20> terrain_tex_views_{};
    VkImageView terrain_upper_view_ = VK_NULL_HANDLE;

    /// Rebuild dynamic shadow map / 3D texture sampler when Ultra visual
    /// options change at runtime.
    void sync_dynamic_visual_resources();
    void update_shadow_descriptors();
    void update_terrain_samplers();

    // Bone SSBO infrastructure (set=1 for mesh pipeline, per-frame)
    VkDescriptorSetLayout bone_ds_layout_ = VK_NULL_HANDLE;
    VkDescriptorPool bone_ds_pool_ = VK_NULL_HANDLE;
    VkDescriptorSet bone_ds_[FRAMES_IN_FLIGHT] = {};
    /// The unit renderer's bone SSBO each set was last written with
    /// (bone_ssbo_generation): the SSBO is a new buffer when it grows.
    u32 bone_ds_generation_[FRAMES_IN_FLIGHT] = {};
    /// Point slot `fi`'s bone set at the unit renderer's SSBO for that slot.
    void write_bone_descriptor(u32 fi);
    /// The minimap's units' bone sets, likewise.
    VkDescriptorSet minimap_bone_ds_[FRAMES_IN_FLIGHT] = {};
    u32 minimap_bone_ds_generation_[FRAMES_IN_FLIGHT] = {};
    void write_minimap_bone_descriptor(u32 fi);

    // Terrain texture infrastructure (set=0 for terrain pipeline: 11 samplers)
    VkDescriptorSetLayout terrain_tex_ds_layout_ = VK_NULL_HANDLE;
    VkDescriptorPool terrain_tex_ds_pool_ = VK_NULL_HANDLE;
    VkDescriptorSet terrain_tex_ds_ = VK_NULL_HANDLE;
    f32 terrain_map_width_ = 0;
    f32 terrain_map_height_ = 0;
    /// The terrain shader's TerrainStrata block (std140, binding 23): each
    /// stratum's size, albedo (0-8, then the upper stratum) and normal (0-8).
    struct TerrainStrataData {
        f32 albedo_size[12]; ///< 0-8, 9: the upper stratum, 10-11: padding
        f32 normal_size[12]; ///< 0-8, 9-11: padding
    };
    static_assert(sizeof(TerrainStrataData) == 96, "six vec4s, as the shader's block");
    static constexpr u32 kTerrainStrataBinding = 23;
    AllocatedBuffer terrain_strata_ubo_{};
    /// Made per scene, with the terrain's descriptor set.
    void create_terrain_strata_ubo(const std::vector<map::StratumInfo>& strata, u32 normal_tile_w,
                                   u32 normal_tile_h);
    void destroy_terrain_strata_ubo();

    // Sub-renderers
    TerrainMesh terrain_mesh_;
    UnitRenderer unit_renderer_;
    /// The UI's order marks now showing (AddCommandFeedbackBlip).
    CommandFeedbackBlips feedback_blips_;
    /// This frame's marks and world meshes, into the unit renderer's instances.
    void inject_feedback_blips(lua_State* L, const std::vector<WorldMeshDraw>& world_meshes);
    /// The map's border meshes (MapBorderAdd's), likewise.
    void inject_map_border(lua_State* L, const std::vector<std::string>& meshes);
    /// FA's cursor as the window's own (Moho's hardware cursor): made from
    /// the UI cursor's image and hotspot, one per pair, while the window is
    /// the player's. An offscreen capture draws it with the UI instead.
    void update_system_cursor(lua_State* L);
    std::unordered_map<std::string, GLFWcursor*> system_cursors_;
    std::string system_cursor_key_; ///< the one set now ("" none)
    bool system_cursor_set_ = false;
    bool offscreen_ = false;
    bool record_dispatch_ = false;
    std::vector<std::string> dump_views_;
    void clear_dispatch();
    void capture_view_dispatch(u32 view);
    vfs::VirtualFileSystem* vfs_ = nullptr; ///< where the cursor's images are read
    WaterRenderer water_renderer_;
    SkyRenderer sky_renderer_; // the map's sky dome (M210b)
    CartographicRenderer cartographic_; ///< the minimap's map, and a main view's
    /// This frame's: the main view is cartographic, its frame drawn (from
    /// when the frame is recorded; set_forced the icons before that)
    bool cartographic_main_ = false;
    /// The cartographic frame a minimap view draws this frame (the first
    /// cartographic one painted), recorded before the scene's passes.
    std::optional<CartographicRenderer::View> cartographic_view_;
    f32 minimap_zoom_ratio_ = 1.0f;
    std::vector<SceneView> minimap_views_;
    /// Dirty key governing cartographic minimap & minimap_units_ re-rendering.
    struct MinimapCacheKey {
        u64 snapshot_serial = 0;
        u32 tick = 0;
        u32 view_width = 0, view_height = 0;
        f32 x0 = 0, z0 = 0, x1 = 0, z1 = 0;
        f32 lod_scale = 0;
        f32 default_mini_lod = 0;
        f32 ring_span = 0;
        bool faf_exe = false;
        bool fog_on = false;
        i32 player_army = -1;
        int fidelity = 2;
        bool playable_boundary = false;
        bool has_playable_rect = false;
        i32 pr_x0 = 0, pr_z0 = 0, pr_x1 = 0, pr_z1 = 0;
        size_t ground_flattenings = 0;
        u64 ground_resets = 0;
        sim::EntityId hovered{};
        size_t selection_count = 0;
        u64 selection_xor = 0;
        u64 selection_sum = 0;
        bool has_ghost = false;
        std::string ghost_bp;
        f32 ghost_x = 0, ghost_z = 0;
        u64 range_digest = 0;
        bool operator==(const MinimapCacheKey&) const = default;
    };
    MinimapCacheKey
    make_minimap_cache_key(const sim::FrameView& view, const CartographicRenderer::View& frame,
                           f32 lod_scale, const BuildGhost* ghost,
                           const std::unordered_set<sim::EntityId>* selected_ids) const;
    u32 active_carto_slot_ = 0;
    bool has_active_carto_ = false;
    MinimapCacheKey active_carto_key_{};
    MinimapCacheKey pending_carto_key_{};
    std::optional<u32> minimap_record_slot_;
    /// That minimap view's camera's LOD scale (cam_DefaultMiniLOD when made)
    f32 minimap_lod_scale_ = 1.8f;
    /// The minimap's meshes, gathered through its camera apart from the
    /// world view's (their own instances and bones)
    UnitRenderer minimap_units_;
    bool minimap_meshes_gathered_ = false;
    f32 minimap_lod_metric_ = 0.0f;
    u32 minimap_fi_ = 0; ///< the slot the last gather filled
    bool faf_exe_ = false;
    AdjacencyBonus adjacency_bonus_;
    VisionRenderer vision_renderer_; ///< the world's fog of war (scene pass)
    bool fog_on_ = false;            ///< this frame's: a focus army, fog of war
    std::vector<RangeRing> fog_circles_;
    u64 fog_circles_serial_ = 0;
    i32 fog_circles_army_ = -2;
    UIRenderer ui_renderer_;
    MovieTextures movie_textures_; ///< Movie controls' frames (M216a)
    OverlayRenderer overlay_renderer_;
    MinimapRenderer minimap_renderer_;
    std::vector<UIQuad> painted_minimap_; // FA minimap window's quads this frame (dump)
    StrategicIconRenderer strategic_icon_renderer_;
    EconomyOverlayRenderer economy_overlay_renderer_;
    ResourceIconRenderer resource_icon_renderer_;
    ProjectileIconRenderer projectile_icon_renderer_;
    f32 resource_icon_time_ = 0.0f;
    VideoOptions video_options_;
    bool cursor_clipped_ = false;
    struct WindowedPlace {
        u32 width = 0, height = 0;
        std::optional<std::array<i32, 2>> position;
        bool maximized = false;
    };
    void apply_windowed(const WindowedPlace& place);
    void settle_native_fullscreen();
    std::optional<bool> native_fullscreen_request_;
    std::optional<WindowedPlace> windowed_pending_;
    HudRenderer hud_renderer_;
    SelectionInfoRenderer selection_info_renderer_;
    ProfileOverlay profile_overlay_;
    bool profile_overlay_hidden_ = false;
    ui::UIDispatch ui_dispatch_;
    f64 last_frame_time_ = 0.0;
    f32 total_time_ = 0.0f;
    f32 frame_dt_ = 0.0f;
    /// The waves' system clock: the frames' steps summed, so a test's fixed
    /// step runs it as it runs the particles (M213c).
    f64 wave_clock_ = 0.0;
    GpuUploads uploads_;
    MeshCache mesh_cache_;
    TextureCache texture_cache_;
    FontCache font_cache_;
    Camera camera_;
    CameraSet cameras_{camera_};
    std::vector<SceneView> scene_views_;
    Camera* view_camera_ = &camera_;
    const ui::WorldView* view_world_view_ = nullptr;
    VkRect2D view_area_{};
    bool view_resources_ = true;
    std::vector<WorldMeshDraw> world_meshes_;
    std::vector<std::string> border_meshes_;
    bool split_ = false;
    bool split_last_frame_ = false;
    bool mouse_over_ui_ = false;
    bool nis_mode_ = false; // gamemain.IsNISMode, this frame
    /// A scrub's pointer, in the window's units: where it was (put back
    /// after), the view's centre it is pinned to, and where it landed when
    /// last put there (func_StartMouseScrubbing's sMouseMoveStart,
    /// sMouseScrubAnchor, sMouseScrubLanded)
    struct MouseScrub {
        f64 start_x = 0, start_y = 0;
        f64 anchor_x = 0, anchor_y = 0;
        f64 landed_x = 0, landed_y = 0;
    };
    std::optional<MouseScrub> scrub_;
    std::optional<bool> scrub_change_;
    /// func_ProcessMouseScrubbing: this frame's motion of a pinned pointer
    /// into `in`, and the pointer back to its pin.
    void take_scrub(CameraInput& in);
    /// Pins the pointer, or lets it go, as the views' cameras now ask.
    void settle_scrub(const std::vector<SceneView>& views);
    VkCommandBuffer cmd_ = VK_NULL_HANDLE;
    i32 player_army_ = 0;
    ReconView recon_;
    UserPlayableRect playable_rect_;
    bool fog_enabled_ = true;
    bool decals_enabled_ = true;

    // The map's decals, projected and lit (M212b): each draws the terrain's
    // own triangles under it, a range of decal_indices_ over the terrain's
    // vertices, projected by its texture matrix.
    struct StoredDecal {
        std::string albedo_path;
        std::string spec_path; ///< empty: none (no specular)
        DecalTechnique technique = DecalTechnique::Albedo;
        f32 rotation_y = 0; ///< its turn, which turns a normal decal's normals (M212e)
        f32 u[4] = {};      ///< the texture matrix's u column (DecalsVS)
        f32 v[4] = {};      ///< its v (world z) column
        f32 mid_x = 0, mid_z = 0;
        f32 ground_y = 0; ///< cached terrain height at (mid_x, mid_z)
        f32 radius = 0;   ///< its bounds' half diagonal, for the view's cull
        f32 cut_off_lod = 1000.0f;
        f32 near_cut_off_lod = 0.0f;
        u32 first_index = 0, index_count = 0;
        VkDescriptorSet cached_albedo_ds = VK_NULL_HANDLE;
        VkDescriptorSet cached_spec_ds = VK_NULL_HANDLE;
        u64 cached_tex_epoch = 0;
        bool animated_albedo = false;
        bool animated_spec = false;
    };
    std::vector<StoredDecal> stored_decals_;
    /// A decal this frame draws: the map's or a script's, its technique,
    /// textures, matrix, alpha (its LOD fade times its own), turn and
    /// triangles, from the map's index buffer or the scripts'.
    struct FrameDecal {
        DecalTechnique technique = DecalTechnique::Albedo;
        const std::string* albedo = nullptr;
        const std::string* spec = nullptr;
        VkDescriptorSet albedo_ds = VK_NULL_HANDLE;
        VkDescriptorSet spec_ds = VK_NULL_HANDLE;
        const f32* u = nullptr;
        const f32* v = nullptr;
        f32 alpha = 1, rotation_y = 0;
        u32 first_index = 0, index_count = 0;
        bool runtime = false;
    };
    static constexpr size_t kDecalTechniqueCount = 6;
    std::array<std::vector<FrameDecal>, kDecalTechniqueCount> frame_decals_;
    /// This frame's decals, the map's then the scripts', seen and not faded
    /// out (M212e: the normal pass and the colour passes both draw them), at
    /// `ticks` (the sim's, and the frame's fraction of the next), which picks
    /// an animated texture's frame (M212g).
    void collect_frame_decals(const Frustum& frustum, f32 ticks);
    /// A decal texture's frames (Moho's CAnimTexture, M212g), by its name: it
    /// alone, or its numbered sequence. Each frame's load is begun when the
    /// list is made.
    std::map<std::string, std::vector<std::string>> decal_frames_;
    const std::vector<std::string>& decal_frames(const std::string& path);
    /// The texture a decal shows at `ticks`: `path`'s frame then, or `path`
    /// itself (empty, or one frame).
    const std::string* decal_frame(const std::string& path, f32 ticks);
    /// Draw this frame's decals of `technique` with `pipeline`, over the
    /// terrain's vertices, in the render pass open (the normal pass, or the
    /// scene's).
    void record_decals(VkCommandBuffer cmd, u32 fi, DecalTechnique technique, VkPipeline pipeline,
                       const std::array<f32, 16>& view_proj);
    AllocatedBuffer decal_indices_{};
    /// Retail's mask, which every decal's alpha takes (TerrainCommon).
    VkDescriptorSet decal_mask_ds_ = VK_NULL_HANDLE;
    /// Free the decals' index buffer (build_scene makes it for a map with
    /// decals). The device must be idle.
    void destroy_decal_buffers();

    // UI 2D pipeline
    VkPipeline ui_pipeline_ = VK_NULL_HANDLE;
    VkPipelineLayout ui_layout_ = VK_NULL_HANDLE;
    VkPipeline scene_ui_pipeline_ = VK_NULL_HANDLE;
    VkPipelineLayout scene_ui_layout_ = VK_NULL_HANDLE;

    // Shadow mapping (Moho's, M210c): the map, its depth and the blur's
    // targets (shadow_map.hpp); B of the second is the terrain's mask.
    ShadowMap shadow_map_;
    /// The heightfield's min/max pyramid the light camera fits to (built
    /// with the scene's terrain).
    std::unique_ptr<HeightBounds> height_bounds_;
    /// Whether this frame has a light camera (none past ren_ShadowLOD, or
    /// with no terrain in view): without one, nothing is shadowed.
    bool shadow_camera_valid_ = false;
    /// Record the shadow map, its blur and the light UBO's shadow state.
    void record_shadow_pass(u32 fi, const std::array<f32, 16>& view_proj);

    /// What draws into the map: the terrain, meshes and cubes.
    ShadowCasters shadow_casters_;

    VkDescriptorSetLayout shadow_ds_layout_ = VK_NULL_HANDLE;
    VkDescriptorPool shadow_ds_pool_ = VK_NULL_HANDLE;
    VkDescriptorSet shadow_ds_[FRAMES_IN_FLIGHT] = {};

    AllocatedBuffer light_ubo_[FRAMES_IN_FLIGHT] = {};
    void* light_ubo_mapped_[FRAMES_IN_FLIGHT] = {};
    /// The lit shaders' LightUBO (std140): the shadow matrix, then the map's
    /// lighting as FA's shaders read it (M210a).
    struct LightUboData {
        f32 light_vp[16];
        f32 sun_direction[4]; ///< xyz toward the sun
        f32 sun_color[4];     ///< rgb; w: LightingMultiplier
        f32 sun_ambience[4];  ///< rgb; w: 1 for the TTerrainXP terrain shader
        f32 shadow_fill[4];   ///< rgb
        f32 specular[4];      ///< SpecularColor
        f32 shadow[4]; ///< x: a light camera this frame, y: the meshes' bias, z: the map's size
    };
    /// The scene's ground, for the camera's focus (M217a).
    std::optional<map::Heightmap> ground_;
    size_t ground_flattenings_ = 0;
    u32 ground_resets_ = 0;
    void record_terrain_sync(VkCommandBuffer cmd);
    /// The last frame's view of the world, whose entities the camera's
    /// targets follow (M217g): the app's history outlives it; a test drawing
    /// from its own snapshots must keep them while it polls.
    sim::FrameView camera_view_;
    /// Its game time, (tick + interpolant) x 0.1: the camera's game clock.
    f64 camera_game_time_ = 0.0;
    /// Bind the map's environment cubes and FA's lookups for meshes (M211a/b).
    void bind_mesh_environment(const map::ScmapEnvironment& environment);
    /// Clamped, for FA's lookup textures.
    VkSampler lookup_sampler_ = VK_NULL_HANDLE;
    /// The scene's lighting: its map's, else SCMP_009's.
    map::ScmapLighting lighting_{};
    bool terrain_xp_ = false;
    bool terrain_glow_ = false; ///< TTerrainGlow (M212f)
    TerrainTime terrain_time_;  ///< the terrain shader's Time (M212f)
    /// Write the lighting into every frame's UBO.
    void upload_lighting();

    // Particle system
    ParticleSystem particle_system_;
    WaveSystem wave_system_;
    std::vector<WaveParticle> waves_emitted_; ///< this frame's, for the particles
    ParticleRenderer particle_renderer_;
    RuntimeDecalRenderer runtime_decals_; // scripts' decals and splats (M212c)
    EmitterBlueprintCache emitter_bp_cache_;
    /// The map build_scene drew (its water, for particles; M214c).
    const map::Terrain* terrain_ = nullptr;
    const map::Terrain* terrain_source_ = nullptr; ///< read only on settled frames
    std::unique_ptr<map::Terrain> terrain_snapshot_;
    BeamRenderer beam_renderer_;
    CommandGraphRenderer command_graph_renderer_;
    std::unordered_map<const ui::WorldView*, std::vector<ShapeQuad>> cached_world_shapes_;
    WorldShapes world_shapes_;          ///< FAF's world drawing, this frame
    WorldQuadBatch world_shapes_batch_; ///< and drawn
    std::vector<WorldQuadBatch::Quad> world_shapes_quads_;
    bool ui_keys_blocked_ = false;
    SelectionRenderer selection_renderer_;
    RangeOverlays own_range_overlays_;
    RangeOverlays* range_overlays_ = &own_range_overlays_;
    RangeRenderer range_renderer_;
    RangeRenderer minimap_ranges_; ///< in the cartographic frame's pass
    /// The cartographic frames' fog (the minimap's, and a main view's: the
    /// same circles)
    VisionRenderer minimap_vision_;
    RangeRenderer main_frame_ranges_;    ///< a cartographic main view's, likewise
    BoundaryRenderer boundary_renderer_; ///< the world's playable boundary (scene pass)
    /// The cartographic frames' (the minimap's, a main view's)
    BoundaryRenderer frame_boundary_;
    bool playable_boundary_ = true; ///< ren_PlayableBoundary
    RangeBlueprints range_blueprints_;
    sim::EntityId hovered_{};
    u32 highlight_command_ = 0;
    bool command_drag_held_ = false;
    std::vector<FormationGhost> formation_ghosts_;
    std::optional<std::array<sim::Vector3, 4>> drag_box_;
    BeamBlueprintCache beam_bp_cache_;
    TrailRenderer trail_renderer_;
    TrailBlueprintCache trail_bp_cache_;

    // Bloom post-processing
    bool bloom_enabled_ = true;
    std::array<f32, 4> clear_color_ = kClearColor;
    bool legacy_hud_ = false;        // --legacy-hud
    bool legacy_hud_active_ = true;  // this frame (no FA game UI, or legacy_hud_)

    /// The frame's own targets (the scene, the water's refraction and
    /// reflection, the normal target), the scene's passes and framebuffers.
    FrameTargets frame_;
    bool reflection_dirty_ = true;
    bool reflection_layout_ready_ = false;

    /// FA's bloom (M211e): its half-size targets, and the composite that
    /// puts the scene on the screen.
    BloomRenderer bloom_;

    /// The frame's targets, which follow the window's size: the scene,
    /// the water's refraction and reflection, the normal target, the scene's
    /// passes and framebuffers, and the bloom's.
    void create_frame_targets();
    void destroy_frame_targets();
    /// Copy the frame drawn so far for the water to refract, between the
    /// scene's two passes (M213a).
    void copy_refraction(VkCommandBuffer cmd);
    /// End the scene pass open, copy the frame (copy_refraction), and go on
    /// drawing in `next`, one of the scene's passes that load (M214d).
    void copy_and_continue(VkCommandBuffer cmd, VkRenderPass next);
    /// The role of the pipeline actually selected for a world mesh draw.
    const char* mesh_pipeline_role(VkPipeline pipeline) const;
    /// Which meshes a draw_meshes call draws (M213b): Moho's buckets
    /// before and after the water, or the units in its reflection.
    /// Moho's mesh stages: before the water, after it, into its reflection,
    /// after the effects above it, the shields' (M211k), and after the
    /// effects under it but before it, UnderwaterClutter's (RenderMeshes(0x18)).
    /// Dry maps use the same stages.
    using MeshPass = MeshStage;
    /// The mesh instances' draws, with the scene's pipelines, seen by `vp`
    /// (for the reflection, already mirrored).
    void draw_meshes(VkCommandBuffer cmd, u32 fi, const std::array<f32, 16>& vp, MeshPass stage);

    // Frame-in-flight tracking
    u32 frame_index_ = 0;

    // A frame's cost, for the render benchmark (M223b)
    GpuFrameQueries gpu_queries_;
    std::string device_name_;
    CommandCounts last_command_counts_;
    f64 last_gpu_wait_ms_ = 0;
    u64 frame_sequence_ = 0;
    u64 shadow_passes_recorded_ = 0;
    u64 normal_passes_recorded_ = 0;
    u64 reflection_passes_recorded_ = 0;
    u64 minimap_renders_recorded_ = 0;

    // Cleanup
    DeletionQueue deletion_queue_;
    bool initialized_ = false;
    bool caches_initialized_ = false;
    ui::UIControlRegistry* frame_ui_registry_ = nullptr;
};

} // namespace osc::renderer
