#pragma once

#include "renderer/vk_types.hpp"
#include "renderer/cartographic_renderer.hpp"
#include "renderer/ui_renderer.hpp" // UIInstance
#include "renderer/playable_rect.hpp"
#include "renderer/resource_icon_renderer.hpp"
#include "renderer/strategic_icon_renderer.hpp"
#include "core/types.hpp"

#include <array>
#include <optional>
#include <span>
#include <unordered_set>
#include <vector>

namespace osc::map {
class Terrain;
}

namespace osc::sim {
class FrameView;
}

namespace osc::renderer {

class Camera;
class TextureCache;

/// Screen rect of the drawn map, in pixels.
struct MapArea {
    f32 x = 0, y = 0, w = 0, h = 0;
};

/// The largest rect with the map's aspect ratio centred in (x, y, w, h):
/// where a minimap view shows a map_w x map_h map.
MapArea fit_map_area(f32 x, f32 y, f32 w, f32 h, f32 map_w, f32 map_h);

struct MinimapWorld {
    f32 x0 = 0, z0 = 0, x1 = 0, z1 = 0;
};

MinimapWorld whole_map_world(f32 w, f32 h, f32 map_w, f32 map_h);

/// CameraImpl::UpdateCoords.
MinimapWorld camera_world(const Camera& camera);

MapArea map_area(f32 x, f32 y, f32 w, f32 h, const MinimapWorld& world, f32 map_w, f32 map_h);

/// A minimap view drawing the cartographic frame: `rect`, in the UI's
/// points, spans the whole pixels the UI renderer clips the view to at
/// `scale` (its Left, Top, Width and Height each truncated; at least a point
/// each way), so the frame, drawn at `frame`'s size in those pixels, is
/// copied pixel for pixel. Its world rect fills that rect with the map where
/// fit_map_area fits it (as Moho's SetMaxZoomMult(1.0) camera frames it);
/// past the map is the frame's black. Nothing for a map with no size.
struct CartographicMinimap {
    MapArea rect;
    CartographicRenderer::View frame;
};
std::optional<CartographicMinimap> cartographic_minimap(f32 x, f32 y, f32 w, f32 h, f32 map_w,
                                                        f32 map_h, f32 scale = 1.0f);

/// The world point under screen point (mx, my) on a minimap view `view`
/// showing the map at `area`: false outside the view. A point in the
/// view's letterbox margin is still the minimap's (it must not click
/// through to the world); it maps to the nearest map edge.
bool minimap_to_world(const MapArea& view, const MapArea& area, f32 mx, f32 my,
                      f32 map_w, f32 map_h, f32& out_wx, f32& out_wz);

/// The camera's ground corners on a minimap view, drawn as Moho's
/// WRenViewport::RenderCameraOutline draws them (TYellow), clipped to the view.
std::vector<UIInstance> camera_outline(const std::array<std::array<f32, 2>, 4>& corners,
                                       const MapArea& view);

std::vector<ResourceIcon> minimap_resource_icons(std::span<const sim::ResourceDeposit> deposits,
                                                 const MapArea& area, f32 map_w, f32 map_h,
                                                 const PlayableRect& playable);

/// Renders the minimap: terrain, units' strategic icons and the camera's
/// view. The C++ HUD shows it in the bottom-left corner (update + render); FA's game UI
/// shows it in its minimap WorldView, drawn with the UI (paint). Clicks
/// land on it where it was drawn last (hit_test).
class MinimapRenderer {
public:
    void init(VkDevice device, VmaAllocator allocator);

    /// Forget the map: no terrain texture and no size, so nothing is drawn
    /// until build_terrain_texture makes the next map's (the scene is being
    /// cleared, and its texture evicted).
    void forget_terrain() {
        terrain_ds_ = VK_NULL_HANDLE;
        map_w_ = 0;
        map_h_ = 0;
        icon_cache_valid_ = false;
        cached_icon_quads_.clear();
    }

    /// Generate the terrain background texture from heightmap.
    /// Call once from build_scene.
    void build_terrain_texture(const map::Terrain& terrain,
                               TextureCache& tex_cache);

    /// Start a frame: until it is drawn again the minimap is off screen, so
    /// no click lands on it.
    void begin_frame() {
        view_ = {};
        area_ = {};
        quads_.clear();
        draw_groups_.clear();
        quad_count_ = 0;
    }

    /// Build the C++ HUD's corner minimap and upload it for render().
    void update(const sim::FrameView& view, const Camera& camera, TextureCache& tex_cache,
                const std::unordered_set<sim::EntityId>* selected_ids, u32 viewport_w,
                u32 viewport_h, lua_State* L);

    /// Draw the minimap into the view rect (x, y, w, h): its quads are
    /// appended to `out`, for the UI renderer to draw at the view's depth.
    /// `cartographic`: the cartographic frame drawn for this rect (see
    /// cartographic_minimap), which then fills the whole view in place of the
    /// terrain texture.
    void paint(const sim::FrameView& view, const Camera& camera, TextureCache& tex_cache, f32 x,
               f32 y, f32 w, f32 h, u32 viewport_w, u32 viewport_h,
               const std::unordered_set<sim::EntityId>* selected_ids, lua_State* L,
               std::vector<UIQuad>& out,
               const std::optional<PlayableRect>& resources = std::nullopt,
               VkDescriptorSet cartographic = VK_NULL_HANDLE,
               const std::optional<MapArea>& map = std::nullopt);

    /// Direct atlased minimap build + GPU instance upload for view rect (x, y, w, h)
    /// without copying thousands of icon UIQuads into UIRenderer::quads_.
    /// Call render(cmd, ui_layout, viewport_w, viewport_h, ui_scale) to draw.
    void paint_direct(const sim::FrameView& view, const Camera& camera, TextureCache& tex_cache,
                      f32 x, f32 y, f32 w, f32 h, u32 viewport_w, u32 viewport_h,
                      const std::unordered_set<sim::EntityId>* selected_ids, lua_State* L,
                      const std::optional<PlayableRect>& resources = std::nullopt,
                      VkDescriptorSet cartographic = VK_NULL_HANDLE);

    /// Issue draw calls. Caller must have the UI pipeline bound.
    void render(VkCommandBuffer cmd, VkPipelineLayout layout, u32 viewport_w, u32 viewport_h,
                f32 scale = 1.0f);

    void destroy(VkDevice device, VmaAllocator allocator);

    void set_frame_index(u32 fi) { fi_ = fi; }

    void set_icons(StrategicIconRenderer* icons) { icons_ = icons; }
    /// FAF's ui_DepositIconScale, for the deposits' icons on the map (1 as
    /// retail).
    void set_deposit_icon_scale(f32 s) { deposit_icon_scale_ = s; }

    /// This frame's quads from update() (the legacy HUD's minimap).
    const std::vector<UIQuad>& quads() const { return quads_; }

    u32 quad_count() const { return quad_count_; }
    u32 draw_group_count() const { return static_cast<u32>(draw_groups_.size()); }
    u32 instance_capacity(u32 fi) const { return fi < FRAMES_IN_FLIGHT ? instance_cap_[fi] : 0; }
    u64 icon_cache_hits() const { return icon_cache_hits_; }
    u64 icon_cache_misses() const { return icon_cache_misses_; }

    /// Test if screen-space point (mx, my) is on the minimap drawn this
    /// frame. If true, writes world coordinates to out_wx, out_wz.
    bool hit_test(f32 mx, f32 my, u32 viewport_w, u32 viewport_h,
                  f32 map_w, f32 map_h,
                  f32& out_wx, f32& out_wz) const;
    bool world_at(f32 mx, f32 my, f32& out_wx, f32& out_wz) const;

    static constexpr u32 MINIMAP_SIZE = 200; // pixels
    static constexpr u32 MINIMAP_MARGIN = 10; // from bottom-left corner
    static constexpr u32 MINIMAP_TEX_SIZE = 256; // terrain texture resolution
    static constexpr u32 INITIAL_MINIMAP_QUADS = 2048;
    static constexpr u32 MAX_MINIMAP_QUADS = INITIAL_MINIMAP_QUADS; // legacy alias
    static constexpr u32 HARD_MAX_MINIMAP_QUADS = 262144;
    static constexpr u32 FRAMES_IN_FLIGHT = 2;

private:
    bool ensure_instance_capacity(u32 fi, u32 needed);
    void upload_quads();

    /// Build the map's quads into quads_ for the map drawn at area_.
    void build(const sim::FrameView& view, const Camera& camera, TextureCache& tex_cache,
               u32 viewport_w, u32 viewport_h, bool framed,
               const std::unordered_set<sim::EntityId>* selected_ids, lua_State* L,
               const std::optional<PlayableRect>& resources = std::nullopt,
               VkDescriptorSet cartographic = VK_NULL_HANDLE);

    void emit_quad(f32 x, f32 y, f32 w, f32 h,
                   f32 r, f32 g, f32 b, f32 a,
                   VkDescriptorSet ds = VK_NULL_HANDLE);

    VmaAllocator allocator_ = VK_NULL_HANDLE;
    AllocatedBuffer instance_buf_[FRAMES_IN_FLIGHT] = {};
    void* instance_mapped_[FRAMES_IN_FLIGHT] = {};
    u32 instance_cap_[FRAMES_IN_FLIGHT] = {};
    u32 fi_ = 0;
    StrategicIconRenderer* icons_ = nullptr;
    f32 deposit_icon_scale_ = 1.0f;

    std::vector<UIQuad> quads_;
    u32 quad_count_ = 0; // quads uploaded for render()

    // Terrain background texture descriptor
    VkDescriptorSet terrain_ds_ = VK_NULL_HANDLE;
    VkDescriptorSet white_ds_ = VK_NULL_HANDLE;

    // Cached map dimensions
    f32 map_w_ = 0;
    f32 map_h_ = 0;

    MapArea view_; // the minimap's screen rect this frame (empty: not drawn)
    MapArea area_; // where in view_ the map was drawn

    struct DrawGroup {
        VkDescriptorSet ds = VK_NULL_HANDLE;
        u32 offset = 0;
        u32 count = 0;
    };
    std::vector<DrawGroup> draw_groups_;

    // Cached minimap unit+projectile icon quads keyed by snapshot serial,
    // minimap rect, focus army, selection digest, and icon settings.
    // The 4-line camera frustum outline is emitted live every frame on top.
    struct IconCacheKey {
        u64 snapshot_serial = 0;
        f32 area_x = 0, area_y = 0, area_w = 0, area_h = 0;
        f32 map_w = 0, map_h = 0;
        i32 focus_army = -1;
        i32 recon_focus = -2;
        size_t recon_ghosts = 0;
        size_t recon_fakes = 0;
        size_t sel_count = 0;
        u64 sel_xor = 0;
        u64 sel_sum = 0;
        bool icon_pass = false;
        bool nis_icons = false;
        bool weapons_yellow = false;
        bool team_color_mode = false;
        bool projectile_icons_on = false;
        f32 icon_scale = 1.0f;
        f32 projectile_icon_scale = 1.0f;
        u32 packed_atlas_icons = 0;
        u64 tex_epoch = 0;
        const StrategicIconRenderer* icons_ptr = nullptr;
        const TextureCache* tex_cache_ptr = nullptr;

        bool operator==(const IconCacheKey&) const = default;
    };
    IconCacheKey icon_cache_key_{};
    bool icon_cache_valid_ = false;
    std::vector<UIQuad> cached_icon_quads_;
    u64 icon_cache_hits_ = 0;
    u64 icon_cache_misses_ = 0;
};

} // namespace osc::renderer
