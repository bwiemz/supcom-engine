#pragma once

#include "renderer/vk_types.hpp"
#include "renderer/texture_cache.hpp"
#include "renderer/font_cache.hpp"
#include "renderer/movie_textures.hpp"
#include "renderer/scene_views.hpp"
#include "core/types.hpp"
#include "ui/ui_control.hpp"
#include "ui/ui_layout.hpp"

#include <vulkan/vulkan.h>

#include <array>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

struct lua_State;

namespace osc::ui {
class WorldView;
} // namespace osc::ui

namespace osc::renderer {

/// Axis-aligned clip rectangle in pixel coordinates.
struct ClipRect {
    i32 x = 0;
    i32 y = 0;
    i32 w = 0;
    i32 h = 0;

    bool operator==(const ClipRect& o) const {
        return x == o.x && y == o.y && w == o.w && h == o.h;
    }
    bool operator!=(const ClipRect& o) const { return !(*this == o); }

    /// Intersect two clip rects. Returns a rect with w=0,h=0 if no overlap.
    static ClipRect intersect(const ClipRect& a, const ClipRect& b);
};

/// Per-instance GPU data for a UI quad.
struct UIInstance {
    f32 rect[4];   // x, y, w, h in pixels
    f32 uv[4];     // u0, v0, u1, v1
    f32 color[4];  // r, g, b, a
};

/// A UI quad's instance as the GPU gets it: its rect scaled to the window's
/// pixels by `scale`, and, for a control's own quad, its alpha scaled by the
/// UI controls' alpha (SetUIControlsAlpha).
UIInstance ui_upload_instance(UIInstance inst, bool control, f32 scale, f32 controls_alpha);

/// A UI quad with its texture: what a world view draws into the UI.
struct UIQuad {
    UIInstance inst{};
    VkDescriptorSet texture_ds = VK_NULL_HANDLE;
};

/// Draws a world view's content into its rect, appending quads.
using WorldViewPainter =
    std::function<void(const ui::WorldView&, const ui::ControlRect&, std::vector<UIQuad>&)>;

/// A batch of UI quads sharing the same texture descriptor and clip rect.
struct UIDrawGroup {
    VkDescriptorSet texture_ds = VK_NULL_HANDLE;
    ClipRect clip{};
    u32 instance_offset = 0;
    u32 instance_count = 0;
};

/// Walks the UI control tree, builds textured 2D quads, and renders them.
class UIRenderer {
public:
    /// Whether it draws the cursor (not while the window shows it as its own).
    void set_draw_cursor(bool on) { draw_cursor_ = on; }
    void set_scale(f32 scale) { scale_ = scale; }
    void init(VkDevice device, VmaAllocator allocator);

    /// Walk all controls, read LazyVar positions from Lua, build quad list,
    /// and upload into the active frame slot.
    /// A shown minimap WorldView is filled by `minimap` (if given).
    void update(lua_State* L, const ui::UIControlRegistry& registry,
                TextureCache& tex_cache, FontCache& font_cache,
                u32 viewport_w, u32 viewport_h,
                f32 mouse_x = 0, f32 mouse_y = 0,
                const WorldViewPainter& minimap = {});

    /// Phase A (CPU-only, before GPU fence / before SimThread starts):
    /// walk the UI control tree, evaluate LazyVars from Lua, collect control quads,
    /// cursor quad, main world views, and pending minimap placements without touching
    /// any per-frame GPU slot buffer or overwriting the last finalized frame's quads.
    void collect_ui(lua_State* L, const ui::UIControlRegistry& registry, TextureCache& tex_cache,
                    FontCache& font_cache, u32 viewport_w, u32 viewport_h, f32 mouse_x = 0,
                    f32 mouse_y = 0);

    /// Phase B (post-fence, after `set_frame_index(fi)` and `MovieTextures::prepare`):
    /// paint deferred minimap WorldViews, resolve movie descriptors, apply world-view
    /// occlusion and depth sorting, and upload instances into slot `fi_`.
    void finish_and_upload(const ui::UIControlRegistry& registry,
                           const WorldViewPainter& minimap = {});

    /// Upload the previously prepared quads for this frame slot, without evaluating Lua.
    void reuse_frame();

    /// The UI controls' alpha multiplier (Moho's SetUIControlsAlpha): each
    /// control's quads draw with their alpha scaled by it, as Moho's
    /// primbatcher.fx scales them by the AlphaMultiplier its UI passes set
    /// (CD3DPrimBatcher::SetToViewport). The cursor and a minimap's map are
    /// drawn apart from the controls in Moho, and keep theirs.
    void set_controls_alpha(f32 alpha) { controls_alpha_ = alpha; }
    f32 controls_alpha() const { return controls_alpha_; }

    /// Where Movie controls find their frames' textures.
    void set_movie_textures(const MovieTextures* movies) { movies_ = movies; }

    /// Issue draw calls for all UI quads. Caller must bind the UI pipeline first.
    void render(VkCommandBuffer cmd, VkPipelineLayout layout,
                u32 viewport_w, u32 viewport_h);

    void destroy(VkDevice device, VmaAllocator allocator);

    void set_frame_index(u32 fi) { fi_ = fi; }

    u32 quad_count() const { return quad_count_; }
    u32 instance_capacity() const { return instance_capacity_[fi_]; }
    bool has_staged_ui() const { return has_staged_ui_; }
    size_t staged_quad_count() const { return staged_quads_.size(); }
    size_t pending_minimap_count() const { return pending_minimaps_.size(); }

    /// Initial per-slot quad buffer capacity (grows dynamically when exceeded).
    static constexpr u32 MAX_UI_QUADS = 8192;
    static constexpr u32 FRAMES_IN_FLIGHT = 2;

    /// Convert ARGB u32 color to float RGBA.
    static void argb_to_rgba(u32 argb, f32 out[4]);

    /// Intersect two clip rects (public for testing).
    static ClipRect intersect_clips(const ClipRect& a, const ClipRect& b) {
        return ClipRect::intersect(a, b);
    }

    const std::vector<SceneView>& scene_views() const { return scene_views_; }

private:
    /// Grow the active frame slot's instance buffer to hold at least `needed` quads.
    bool ensure_instance_capacity(u32 needed);

    /// Collect quads and visible main world views by walking a control and its children.
    void collect_control(lua_State* L, ui::UIControl* ctrl,
                         TextureCache& tex_cache, FontCache& font_cache,
                         u32 vp_w, u32 vp_h, const ClipRect& parent_clip);

    /// Emit glyph quads for a text control.
    void emit_text_quads(ui::UIControl* ctrl, FontCache& font_cache,
                         f32 left, f32 top, f32 width, f32 height, f32 depth,
                         const ClipRect& clip);

    /// Emit edit control quads: background, text, caret.
    void emit_edit_quads(ui::UIControl* ctrl, TextureCache& tex_cache,
                         FontCache& font_cache,
                         f32 left, f32 top, f32 width, f32 height, f32 depth,
                         const ClipRect& clip);

    /// Emit itemlist quads: multi-row text with selection highlight.
    void emit_itemlist_quads(ui::UIControl* ctrl, TextureCache& tex_cache,
                             FontCache& font_cache,
                             f32 left, f32 top, f32 width, f32 height,
                             f32 depth, const ClipRect& clip);

    /// Emit scrollbar quads: background + thumb textures.
    void emit_scrollbar_quads(lua_State* L, ui::UIControl* ctrl,
                              TextureCache& tex_cache,
                              f32 left, f32 top, f32 width, f32 height,
                              f32 depth, const ClipRect& clip);

    /// Emit cursor texture quad at mouse position (topmost depth).
    void emit_cursor_quad(lua_State* L, TextureCache& tex_cache,
                          u32 vp_w, u32 vp_h, const ClipRect& viewport_clip);

    /// Epoch-guarded UIControl* -> {path, VkDescriptorSet} lookup inside UIRenderer.
    VkDescriptorSet resolve_control_texture(const ui::UIControl* ctrl, const std::string& path,
                                            TextureCache& tex_cache);

    /// Epoch-guarded UIControl* -> 6-slot 8-piece border descriptor lookup.
    std::array<VkDescriptorSet, 6> resolve_border_textures(const ui::UIControl* ctrl,
                                                           TextureCache& tex_cache);

    VmaAllocator allocator_ = VK_NULL_HANDLE;
    AllocatedBuffer instance_buf_[FRAMES_IN_FLIGHT] = {};
    void* instance_mapped_[FRAMES_IN_FLIGHT] = {};
    u32 instance_capacity_[FRAMES_IN_FLIGHT] = {};
    u32 fi_ = 0;
    bool warned_full_ = false;

    struct QuadEntry {
        UIInstance inst;
        VkDescriptorSet texture_ds = VK_NULL_HANDLE;
        ClipRect clip{};
        f32 depth = 0.0f;
        ui::DrawBand band = ui::DrawBand::Overlay;
        const ui::UIControl* movie = nullptr; ///< the movie whose frame this is
        bool control = true;                  ///< a control's own: SetUIControlsAlpha scales it
    };
    struct PendingMinimap {
        const ui::WorldView* view = nullptr;
        ui::ControlRect rect{};
        ClipRect clip{};
        f32 depth = 0.0f;
        size_t insert_index = 0;
    };
    bool draw_cursor_ = true;
    f32 scale_ = 1.0f;
    f32 controls_alpha_ = 1.0f;
    std::vector<QuadEntry> quads_;
    std::vector<QuadEntry> staged_quads_;
    std::vector<PendingMinimap> pending_minimaps_;
    std::optional<QuadEntry> collected_cursor_;
    bool has_staged_ui_ = false;
    bool has_staged_movies_ = false;
    const WorldViewPainter* minimap_painter_ = nullptr; // during update()
    const MovieTextures* movies_ = nullptr;
    std::vector<UIQuad> painted_; // scratch for world view content
    std::vector<ui::WorldOccluder> world_views_; // this frame's main world views
    std::vector<SceneView> scene_views_;
    std::vector<const ui::UIControl*> drawn_movies_; // scratch for Movie visibility tracking
    std::vector<UIDrawGroup> groups_;
    u32 quad_count_ = 0;
    f32 mouse_x_ = 0;
    f32 mouse_y_ = 0;

    // Epoch-guarded UIControl* -> {frame_texture path, VkDescriptorSet} cache.
    struct CachedControlTex {
        std::string path;
        VkDescriptorSet ds = VK_NULL_HANDLE;
        u32 last_seen_frame = 0;
    };
    struct CachedBorderTex {
        std::array<std::string, 6> paths;
        std::array<VkDescriptorSet, 6> ds{};
        u32 last_seen_frame = 0;
    };
    std::unordered_map<const ui::UIControl*, CachedControlTex> ctrl_tex_cache_;
    std::unordered_map<const ui::UIControl*, CachedBorderTex> border_tex_cache_;
    const TextureCache* ctrl_tex_owner_ = nullptr;
    u64 ctrl_tex_epoch_ = 0;
    u32 ctrl_tex_frame_ = 0;
};

} // namespace osc::renderer
