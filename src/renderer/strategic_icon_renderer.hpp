#pragma once

#include "renderer/vk_types.hpp"
#include "renderer/ui_renderer.hpp" // UIInstance, UIDrawGroup
#include "core/interned_string.hpp"
#include "core/types.hpp"
#include "sim/entity_id.hpp"
#include "sim/game_colors.hpp"

#include <array>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

struct lua_State;

namespace osc::sim {
class FrameView;
struct EntityRecord;
} // namespace osc::sim

namespace osc::renderer {

class Camera;
class ReconView;
class TextureCache;
struct GPUTexture;
struct MapArea;

/// Icon types derived from unit categories.
enum class StrategicIconType : u8 {
    Land = 0,
    Air,
    Naval,
    Engineer,
    Commander,
    Structure,
    Generic,
    COUNT
};

/// A projectile's StrategicIconName texture, drawn into the scene before the bloom with its glow
/// (CWldSession::RenderProjectileIcons); glow < 0: none.
struct ProjectileIcon {
    f32 x = 0, y = 0, w = 0, h = 0;
    f32 glow = -1.0f;
    std::string path;
    VkDescriptorSet ds = VK_NULL_HANDLE;
};

/// UI_RenProjectileGlowMin, UI_RenProjectileGlowMax, UI_RenProjectileGlowPeriod
inline constexpr f32 kProjectileGlowMin = 0.01f;
inline constexpr f32 kProjectileGlowMax = 0.15f;
inline constexpr f32 kProjectileGlowPeriod = 2.0f;

f32 projectile_icon_glow(f32 time);

/// Draws FA's strategic icons, as Moho's CWldSession::RenderStrategicIcons
/// (M215c): each unit's blueprint icon (StrategicIconName: its rest or
/// selected texture, at the texture's own size, tinted by its army's
/// colour) once the camera is out past its mesh's IconFadeInZoom; a blip's
/// at any zoom, generic (structure, land, naval, air) in UnidentifiedColor
/// until it's been seen. Ground icons first, then air, then high-priority
/// (StrategicIconSortPriority under 'A'), then the selected; a stunned
/// unit's badge over its icon, and the pause badge over a friendly unit's
/// paused or with a toggle switched off, at any zoom.
class StrategicIconRenderer {
public:
    void init(VkDevice device, VmaAllocator allocator);

    /// Build the procedural icon atlas texture (called once after TextureCache ready).
    void build_atlas(TextureCache& tex_cache);

    /// The player's intel: its blips show as icons at any zoom, and what it
    /// doesn't see not at all (null: everything seen; M215a).
    void set_recon(const ReconView* recon) { recon_ = recon; }

    /// Update icon quads from the world as `view` draws it; `L` holds the
    /// blueprints (__blueprints) and imports strategicIcons.lua. Returns true
    /// if strategic zoom is active (meshes give way to icons).
    bool update(const sim::FrameView& view, const Camera& camera,
                const std::array<f32, 16>& vp_matrix,
                const std::unordered_set<sim::EntityId>* selected_ids, TextureCache& tex_cache,
                u32 viewport_w, u32 viewport_h, lua_State* L = nullptr, f32 frame_seconds = 0.0f);

    /// A minimap's icons, the map drawn at `area`: its own world view through
    /// the same pass (faf-re CUIWorldView::Render), fully zoomed out. The
    /// units' only with `icon_pass`, that view's gate; the projectiles'
    /// regardless.
    void paint_map(const sim::FrameView& view, const MapArea& area, f32 map_w, f32 map_h,
                   const std::unordered_set<sim::EntityId>* selected_ids, TextureCache& tex_cache,
                   lua_State* L, std::vector<UIQuad>& out, bool icon_pass = true);

    /// Forget what the last game's blueprints and strategicIcons.lua said:
    /// the next game's may differ (a scene rebuilt for it).
    f32 fade_in_zoom(const std::string& blueprint_id, lua_State* L) {
        return icon_blueprint(blueprint_id, L).fade_in_zoom;
    }
    f32 fade_in_zoom(InternedString blueprint_id, lua_State* L) {
        return icon_blueprint(blueprint_id, L).fade_in_zoom;
    }

    void forget_blueprints();

    /// Load these blueprints' icons (and the generic, pause and stunned ones) now,
    /// as Moho loads a blueprint's icons with the blueprint.
    void preload(const std::vector<std::string>& blueprint_ids, TextureCache& tex_cache,
                 lua_State* L);

    /// Blit any newly discovered strategic icon textures into the runtime 2D GPU
    /// texture atlas. Must be called OUTSIDE any active render pass (e.g. alongside
    /// movie_textures_.record(cmd)). No-op when no new icons were queued since the
    /// last call; icons fall back cleanly to individual descriptors until baked.
    void record_atlas_updates(VkCommandBuffer cmd);

    /// Issue draw calls. Caller must have the UI pipeline bound.
    void render(VkCommandBuffer cmd, VkPipelineLayout layout, const VkRect2D& area,
                f32 scale = 1.0f) const;

    void destroy(VkDevice device, VmaAllocator allocator);

    void set_frame_index(u32 fi) { fi_ = fi; }
    /// This frame's quads (the render-state dump reads them), and each one's
    /// texture (materialized lazily so normal gameplay allocates zero strings).
    const std::vector<UIInstance>& quads() const { return quads_; }
    const std::vector<std::string>& quad_textures() const;
    const std::vector<ProjectileIcon>& projectile_icons() const { return projectile_icons_; }
    /// UI_CurGlowTime
    f32 glow_time() const { return glow_time_; }

    u32 quad_count() const { return quad_count_; }
    u32 group_count() const { return static_cast<u32>(groups_.size()); }
    u32 instance_capacity(u32 fi) const { return fi < FRAMES_IN_FLIGHT ? instance_cap_[fi] : 0; }
    u32 packed_atlas_icon_count() const { return packed_atlas_icons_; }
    bool has_pending_atlas_updates() const { return !pending_atlas_bakes_.empty(); }
    VkDescriptorSet icon_atlas_descriptor() const { return icon_atlas_ds_; }
    /// Whether `q` draws icon texture `src_ds` (either directly or via its baked
    /// slot in the 2D icon atlas), with vertical UV orientation `flipped_v`.
    bool quad_matches_texture(const UIQuad& q, VkDescriptorSet src_ds,
                              bool flipped_v = false) const;
    bool is_strategic_zoom() const { return strategic_zoom_active_; }
    /// ui_AlwaysRenderStrategicIcons (M217i): icons at every zoom, over the
    /// meshes, past no IconFadeInZoom.
    void set_always(bool on) { always_ = on; }
    bool always() const { return always_; }
    /// A cartographic main view's: Cartographic::Render turns
    /// ui_AlwaysRenderStrategicIcons on while it draws, and back after.
    void set_forced(bool on) { forced_ = on; }
    /// ui_NisRenderIcons ("nis toggle for strat icons"): off, no icons at
    /// all, as a campaign's NIS turns them off.
    void set_nis_icons(bool on) { nis_icons_ = on; }
    bool nis_icons() const { return nis_icons_; }
    /// FAF's patched game's ui_StrategicIconScale and ui_ProjectileIconScale:
    /// an icon's half size, and a projectile's, times this (1 as retail).
    void set_icon_scale(f32 s) { icon_scale_ = s; }
    f32 icon_scale() const { return icon_scale_; }
    void set_projectile_icon_scale(f32 s) { projectile_icon_scale_ = s; }
    f32 projectile_icon_scale() const { return projectile_icon_scale_; }
    /// UI_forceWeaponsToYellow
    void set_weapons_yellow(bool on) { weapons_yellow_ = on; }
    bool weapons_yellow() const { return weapons_yellow_; }
    /// TeamColorMode, as Moho's RenderUnitIcon reads it.
    void set_team_color_mode(bool on) { team_color_mode_ = on; }
    void set_focus_army(i32 army) { focus_army_ = army; }
    i32 focus_army() const { return focus_army_; }
    const ReconView* recon() const { return recon_; }
    bool team_color_mode() const { return team_color_mode_; }
    void set_team_colors(const sim::TeamColors& colors) { team_colors_ = colors; }
    void set_team_palette(std::vector<u32> palette) { team_palette_ = std::move(palette); }
    const std::vector<u32>& team_palette() const { return team_palette_; }
    /// UI_RenProjectileIcons
    void set_projectile_icons(bool on) { projectile_icons_on_ = on; }
    void set_sync_textures(bool sync) { sync_textures_ = sync; }
    bool projectile_icons_on() const { return projectile_icons_on_; }
    /// UI_RenProjectileGlow
    void set_projectile_glow(bool on) { projectile_glow_ = on; }
    bool projectile_glow() const { return projectile_glow_; }
    VkDescriptorSet atlas_descriptor() const { return atlas_ds_; }

    /// Camera distance past which meshes give way to icons altogether.
    static constexpr f32 ZOOM_THRESHOLD = 250.0f;
    /// UI_StrategicProjectileLOD
    static constexpr f32 kStrategicProjectileLod = 128.0f;
    /// Where FA's strategic icon textures live (REntityBlueprint).
    static constexpr const char* kIconDirectory = "/textures/ui/common/game/strategicicons/";
    /// Initial per-frame instance buffer capacity; grows dynamically as needed.
    static constexpr u32 INITIAL_ICON_QUADS = 4096;
    static constexpr u32 MAX_ICON_QUADS = INITIAL_ICON_QUADS; // legacy alias
    static constexpr u32 HARD_MAX_ICON_QUADS = 262144;
    static constexpr u32 FRAMES_IN_FLIGHT = 2;

    /// Runtime 2D GPU texture atlas dimensions for real FA strategic icons.
    static constexpr u32 kIconAtlasSize = 1024;
    static constexpr u32 kIconAtlasGutter = 1;
    static constexpr u32 kMaxAtlasIconDim = 128;

    /// Classify a unit into an icon type based on its categories.
    static StrategicIconType classify_unit(const sim::EntityRecord& unit);

    /// A never-seen blip's icon: a structure's, or by what it moves on (air,
    /// naval, else land), as Moho's generic blip icons.
    static StrategicIconType classify_blip(const sim::EntityRecord& unit);

    /// Atlas layout constants (public for reuse by SelectionInfoRenderer).
    static constexpr u32 ICON_CELL_SIZE = 32;
    static constexpr u32 ATLAS_COLS = static_cast<u32>(StrategicIconType::COUNT);
    static constexpr u32 ATLAS_W = ATLAS_COLS * ICON_CELL_SIZE; // 7 * 32 = 224
    static constexpr u32 ATLAS_H = ICON_CELL_SIZE;              // single row

private:
    /// Project world position to screen pixel coordinates.
    static bool world_to_screen(f32 wx, f32 wy, f32 wz, const std::array<f32, 16>& vp, f32 sw,
                                f32 sh, f32& out_x, f32& out_y);

    /// A texture's quad centred at (x, y), at its own size, tinted.
    static UIInstance icon_quad(f32 x, f32 y, const GPUTexture& tex, f32 r, f32 g, f32 b,
                                f32 scale = 1.0f);
    struct ResolvedIcon {
        VkDescriptorSet ds = VK_NULL_HANDLE;
        std::array<f32, 4> uv = {0.0f, 0.0f, 1.0f, 1.0f};
    };
    /// Resolve `tex` to its packed 2D atlas UV + descriptor if baked, or queue
    /// it for GPU packing on the next record_atlas_updates() and fall back cleanly.
    ResolvedIcon resolve_icon_texture(const GPUTexture& tex, TextureCache& tex_cache);
    void queue_for_atlas(const GPUTexture* tex, TextureCache& tex_cache);
    void ensure_icon_atlas_resources();
    void ensure_icon_atlas_descriptor(TextureCache& tex_cache);
    void reset_atlas_tracking();
    void destroy_icon_atlas();
    bool ensure_instance_capacity(u32 fi, u32 needed);
    void emit_icon(f32 x, f32 y, const std::string& path, const GPUTexture& tex,
                   TextureCache& tex_cache, f32 r, f32 g, f32 b);

    struct Icon {
        f32 x = 0, y = 0;
        const std::string* path = nullptr;
        const GPUTexture* tex = nullptr;
        f32 r = 1, g = 1, b = 1;
        bool stunned = false;
        bool paused = false;
        bool base = true;
        const std::string* underlay_path = nullptr;
        const GPUTexture* underlay = nullptr;
    };
    /// Moho's four runs, drawn in this order: ground, air, high-priority,
    /// selected.
    using Runs = std::array<std::vector<Icon>, 4>;
    template <class Place>
    void collect(const sim::FrameView& view, const std::unordered_set<sim::EntityId>* selected_ids,
                 TextureCache& tex_cache, lua_State* L, bool fade, f32 cam_dist, f32 fade_cap,
                 Place&& place, Runs& runs);
    template <class Emit> void emit_runs(const Runs& runs, TextureCache& tex_cache, Emit&& emit);
    /// CWldSession::RenderProjectileIcons: a square, or an icon at (x, y) with its texture
    template <class Place, class SquareFn, class IconFn>
    void projectile_marks(const sim::FrameView& view, lua_State* L, TextureCache& tex_cache,
                          Place&& place, SquareFn&& square, IconFn&& icon);
    static UIInstance square_quad(f32 x, f32 y, f32 size, f32 r, f32 g, f32 b);

    /// What a blueprint's icon draws with (Moho's REntityBlueprint fields).
    struct IconBlueprint {
        std::string rest, selected; ///< its textures; empty: no icon
        mutable const GPUTexture* rest_tex = nullptr;
        mutable const GPUTexture* selected_tex = nullptr;
        u8 sort_priority = 0;        ///< StrategicIconSortPriority, a byte
        bool can_fly = false;        ///< Air.CanFly: the air run
        f32 fade_in_zoom = 0;        ///< its mesh's IconFadeInZoom
        bool projectile = false;     ///< in category PROJECTILE
        f32 icon_size = 1.0f;        ///< Display.StrategicIconSize
        std::string projectile_icon; ///< a projectile's StrategicIconName, a texture
    };
    const IconBlueprint& icon_blueprint(const std::string& id, lua_State* L);
    const IconBlueprint& icon_blueprint(InternedString id, lua_State* L);
    /// An underlay's texture (Unit:SetStrategicUnderlay's name, as a
    /// strategic icon's: under the icons' directory unless absolute).
    struct UnderlayEntry {
        std::string path;
        const GPUTexture* tex = nullptr;
    };
    UnderlayEntry& underlay_entry(InternedString name);
    /// strategicIcons.lua's GenericIcons, PauseIcons and StunnedIcons, read once.
    void load_generic_icons(lua_State* L);
    const GPUTexture* cached_texture(const std::string& path, const GPUTexture*& slot,
                                     TextureCache& tex_cache);
    void clear_texture_pointers();

    std::optional<u32> team_color(const sim::FrameView& view, i32 army) const;

    /// Generate a single icon shape into pixel buffer.
    static void draw_icon_shape(u8* pixels, u32 atlas_w,
                                u32 cell_x, u32 cell_y, u32 cell_size,
                                StrategicIconType type);

    VkDevice device_ = VK_NULL_HANDLE;
    VmaAllocator allocator_ = VK_NULL_HANDLE;
    AllocatedBuffer instance_buf_[FRAMES_IN_FLIGHT] = {};
    void* instance_mapped_[FRAMES_IN_FLIGHT] = {};
    u32 instance_cap_[FRAMES_IN_FLIGHT] = {};
    u32 fi_ = 0;

    std::vector<UIInstance> quads_;
    std::vector<const std::string*> quad_texture_ptrs_;
    mutable std::vector<std::string> quad_textures_cache_;
    mutable bool quad_textures_dirty_ = false;
    std::vector<ProjectileIcon> projectile_icons_;
    f32 glow_time_ = 0.0f;
    u32 quad_count_ = 0;
    /// Runs of quads that share a texture, in draw order.
    struct Group {
        VkDescriptorSet ds = VK_NULL_HANDLE;
        u32 first = 0, count = 0;
    };
    std::vector<Group> groups_;
    Runs scratch_runs_;
    struct ArmyRgb {
        f32 r = 0.7f, g = 0.7f, b = 0.7f;
        f32 team_r = 0.7f, team_g = 0.7f, team_b = 0.7f;
    };
    std::vector<ArmyRgb> army_rgb_lut_;

    std::unordered_map<std::string, IconBlueprint> icon_blueprints_;
    std::unordered_map<const std::string*, const IconBlueprint*> interned_blueprints_;
    std::unordered_map<std::string, UnderlayEntry> underlay_textures_;
    std::unordered_map<const std::string*, UnderlayEntry*> interned_underlays_;
    bool generic_loaded_ = false;
    bool sync_textures_ = true;
    std::string generic_structure_, generic_land_, generic_naval_, generic_air_, pause_, stunned_;
    const GPUTexture* generic_structure_tex_ = nullptr;
    const GPUTexture* generic_land_tex_ = nullptr;
    const GPUTexture* generic_naval_tex_ = nullptr;
    const GPUTexture* generic_air_tex_ = nullptr;
    const GPUTexture* pause_tex_ = nullptr;
    const GPUTexture* stunned_tex_ = nullptr;

    // Runtime 2D GPU texture atlas for real FA strategic icon DDS textures
    struct AtlasSlot {
        std::array<f32, 4> uv = {0.0f, 0.0f, 1.0f, 1.0f};
        bool baked = false;
        bool ineligible = false; ///< too large or atlas full: use fallback ds
    };
    struct PendingAtlasBake {
        VkDescriptorSet src_ds = VK_NULL_HANDLE;
        u32 x = 0, y = 0, w = 0, h = 0;
    };
    const TextureCache* tex_cache_owner_ = nullptr;
    AllocatedImage icon_atlas_image_{};
    VkDescriptorSet icon_atlas_ds_ = VK_NULL_HANDLE;
    VkRenderPass icon_atlas_clear_pass_ = VK_NULL_HANDLE;
    VkRenderPass icon_atlas_load_pass_ = VK_NULL_HANDLE;
    VkFramebuffer icon_atlas_fb_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout icon_atlas_ds_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout icon_atlas_pipeline_layout_ = VK_NULL_HANDLE;
    VkPipeline icon_atlas_pipeline_ = VK_NULL_HANDLE;
    bool icon_atlas_initialized_ = false;
    u32 atlas_cursor_x_ = kIconAtlasGutter;
    u32 atlas_cursor_y_ = kIconAtlasGutter;
    u32 atlas_shelf_h_ = 0;
    u32 packed_atlas_icons_ = 0;
    std::unordered_map<VkDescriptorSet, AtlasSlot> atlas_slots_;
    std::vector<PendingAtlasBake> pending_atlas_bakes_;

    VkDescriptorSet atlas_ds_ = VK_NULL_HANDLE;
    bool strategic_zoom_active_ = false;
    bool nis_icons_ = true;
    bool weapons_yellow_ = true;
    f32 icon_scale_ = 1.0f;
    f32 projectile_icon_scale_ = 1.0f;
    bool projectile_icons_on_ = true;
    bool projectile_glow_ = true;
    bool always_ = false;
    bool forced_ = false;
    bool team_color_mode_ = false;
    i32 focus_army_ = -1;
    sim::TeamColors team_colors_;
    std::vector<u32> team_palette_;
    const ReconView* recon_ = nullptr;
};

} // namespace osc::renderer
