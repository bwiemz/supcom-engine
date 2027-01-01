#pragma once

// FA's drawn fog of war (Moho's RenderFogOfWar, faf-re
// render/VisionRenderer.cpp; retail's vision.fx CastVision and frame.fx
// Vision): what no vision circle holds is darkened to 67% (black at alpha
// 0.33, colour only). Two states, no explored ground. Moho skips the pass for
// an observer and with ren_FogOfWar off.
//
// Rather than casting 3D 45-sided stencil-volume cylinders (which emits ~1.4M
// tris/pass at 4k allied units and suffers 8-bit INCREMENT_AND_WRAP wraparound
// blackouts at 256 overlapping allied circles), VisionRenderer renders all
// allied vision circles into a 2D offscreen mask over the whole map, the
// distance to the nearest circle's edge, using instanced 2D circle quads with
// VK_BLEND_OP_MIN (zero wraparound, 2 tris/circle), then applies an O(1)
// single-triangle fullscreen darken pass in both cartographic/orthographic
// views (render) and 3D perspective scenes (render_with_depth).

#include "core/types.hpp"
#include "renderer/range_overlays.hpp"
#include "renderer/vk_types.hpp"

#include <vulkan/vulkan.h>

#include <algorithm>
#include <array>
#include <vector>

namespace osc::sim {
class FrameView;
}

namespace osc::renderer {

/// The focus army's vision circles this frame, as Moho's VisionDB gives them
/// to RenderFogOfWar (UserUnit::Tick's handle): every unit with a vision
/// radius whose army is the focus army or one it calls an ally, at its
/// position interpolated between the ticks, its radius the whole units of
/// its vision. Not one being built, dying or gone; the vision's toggle
/// doesn't matter. Each a ring with no hole (`inner` 0).
/// None for an observer (`focus_army` -1).
std::vector<RangeRing> vision_circles(const sim::FrameView& view, i32 focus_army);

class VisionRenderer {
public:
    /// Initialize GPU pipelines and 2D fog mask resources.
    /// `render_pass` is the pass in which render() draws (e.g. cartographic
    /// frame_pass or main scene_pass). Set `enable_legacy_stencil` to false for
    /// color-only render passes without a depth-stencil attachment.
    void init(VkDevice device, VmaAllocator allocator, VkRenderPass render_pass,
              bool enable_legacy_stencil = true);

    /// The map's height range (used for legacy stencil fallback and optional
    /// ray-plane projection in tilted orthographic views).
    void set_heights(f32 lowest, f32 highest) {
        bottom_ = lowest - 5.0f;
        top_ = highest;
    }

    /// The map's size, which the mask covers.
    void set_extent(f32 width, f32 height) { extent_ = std::max({width, height, 1.0f}); }
    void set_view(f32 x, f32 z, f32 pixel) {
        view_x_ = x;
        view_z_ = z;
        view_pixel_ = pixel;
    }

    /// Reference horizontal plane height for tilted flat-plane projection in
    /// render() (ignored by top-down orthographic cameras like Cartographic).
    void set_plane_height(f32 y) { plane_y_ = y; }

    /// Configure the 3D depth-sampling fog pass for render_with_depth().
    /// `color_format` is the scene color target format (VK_FORMAT_R8G8B8A8_UNORM),
    /// and `depth_only_view` is a VK_IMAGE_ASPECT_DEPTH_BIT view of the scene
    /// depth image (created with VK_IMAGE_USAGE_SAMPLED_BIT). Safe to call again
    /// whenever the swapchain/scene depth target is recreated on resize.
    void set_depth_target(VkFormat color_format, VkImageView depth_only_view);

    /// This frame's circles (none: all of it fogged).
    void update(const std::vector<RangeRing>& circles, u32 fi, u64 serial = 0, i32 army = -2);
    /// No fog this frame (an observer's, or with the fog off).
    void set_off() {
        circles_.clear();
        circle_count_.fill(0);
        mask_recorded_.fill(false);
        mask_all_fogged_.fill(false);
        frame_mask_slot_.fill(0);
        active_mask_slot_ = 0;
        active_serial_ = 0;
        active_army_ = -2;
        active_window_ = {};
        active_valid_ = false;
        shared_source_ = nullptr;
        shared_mask_.fill({});
        drawn_ = false;
    }

    /// Snapshot of a recorded 2D mask slot for sharing across views (e.g.
    /// world VisionRenderer -> cartographic minimap VisionRenderer).
    struct SharedMask {
        VkDescriptorSet ds = VK_NULL_HANDLE;
        std::array<f32, 4> bounds{0.0f, 0.0f, 1.0f, 1.0f};
        bool all_fogged = false;
        bool ready = false;
    };
    SharedMask shared_mask(u32 fi) const;
    /// Bind slot `fi` to read `source`'s already-recorded 2D mask instead of
    /// uploading circles and rasterizing a duplicate mask.
    void use_shared_mask(const VisionRenderer& source, u32 fi);

    /// Render the 2D offscreen fog-of-war mask for frame slot
    /// `fi`. Must be called OUTSIDE any active render pass before render() or
    /// render_with_depth(). Uses instanced 2D circle quads with VK_BLEND_OP_MAX
    /// (zero 256-overlap wraparound, 2 tris/circle).
    void record_mask(VkCommandBuffer cmd, u32 fi);

    /// Apply fog inside an active render pass (e.g. cartographic minimap or
    /// cartographic main view). When record_mask(cmd, fi) has been called this
    /// frame, samples the 2D mask in an O(1) fullscreen triangle pass;
    /// otherwise falls back to legacy stencil volumes for unmodified callers.
    void render(VkCommandBuffer cmd, const VkRect2D& area, const f32* view_proj, u32 fi) const;

    /// Apply the 2D fog mask over a 3D perspective scene using its depth
    /// buffer. Must be called OUTSIDE any active render pass while:
    ///  - `scene_color_view` is in VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
    ///  - `depth_only_view` (set via set_depth_target) is in
    ///    VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
    /// Darkens RGB to 67% outside every circle (and on sky pixels depth >= 1),
    /// leaving scene alpha untouched.
    void render_with_depth(VkCommandBuffer cmd, VkImageView scene_color_view, u32 target_w,
                           u32 target_h, const VkRect2D& area, const f32* view_proj, u32 fi);

    /// What the last update() drew (tests read it)
    const std::vector<RangeRing>& circles() const {
        return shared_source_ ? shared_source_->circles() : circles_;
    }
    bool drawn() const { return drawn_; }
    bool mask_ready(u32 fi) const {
        return fi < FRAMES_IN_FLIGHT &&
               (mask_recorded_[frame_mask_slot_[fi]] || shared_mask_[fi].ready);
    }
    u64 mask_records_total() const { return mask_records_total_; }
    u64 circle_uploads_total() const { return circle_uploads_total_; }
    bool has_depth_pipeline() const {
        return depth_apply_pipeline_ != VK_NULL_HANDLE && depth_only_view_ != VK_NULL_HANDLE;
    }
    u32 circle_capacity(u32 fi) const { return fi < FRAMES_IN_FLIGHT ? circle_cap_[fi] : 0; }
    VkImageView mask_view(u32 fi) const {
        return fi < FRAMES_IN_FLIGHT ? mask_image_[frame_mask_slot_[fi]].view : VK_NULL_HANDLE;
    }

    void destroy(VkDevice device, VmaAllocator allocator);

    static constexpr u32 FRAMES_IN_FLIGHT = 2;
    /// Initial circle instance buffer capacity; grows dynamically up to MAX_CIRCLES.
    static constexpr u32 INITIAL_CIRCLES = 4096;
    static constexpr u32 MAX_CIRCLES = 65536;
    /// Offscreen 2D fog-of-war mask resolution.
    static constexpr u32 kMaskSize = 1024;
    static constexpr VkFormat kMaskFormat = VK_FORMAT_R16_SFLOAT;
    static constexpr VkFormat kMaskDepthFormat = VK_FORMAT_D16_UNORM;
    /// How far past a circle's edge, in mask texels, its distance is kept.
    static constexpr f32 kBandTexels = 4.0f;
    static constexpr f32 kSmallestVision = 10.0f;
    /// frame.fx's Vision: VisionPS(0.33)
    static constexpr f32 kFogAlpha = 0.33f;

private:
    bool ensure_circle_capacity(u32 fi, u32 needed);
    std::array<f32, 4> fine_window() const;
    void record_pass(VkCommandBuffer cmd, u32 fi, VkFramebuffer fb,
                     const std::array<f32, 4>& bounds, f32 band, bool draw) const;
    void init_mask_resources(VkRenderPass render_pass);
    void init_depth_resources(VkFormat color_format);
    void update_depth_descriptors();
    void destroy_depth_framebuffer();

    VkDevice device_ = VK_NULL_HANDLE;
    VmaAllocator allocator_ = VK_NULL_HANDLE;

    // Legacy 3D stencil fallback (only used if render() is called without record_mask())
    VkPipeline cast_ = VK_NULL_HANDLE;
    VkPipeline fog_ = VK_NULL_HANDLE;
    VkPipelineLayout cast_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout screen_layout_ = VK_NULL_HANDLE;
    AllocatedBuffer volume_ = {};
    AllocatedBuffer indices_ = {};
    u32 index_count_ = 0;

    // Dynamic per-frame circle instance buffers (shared by 2D mask and legacy fallback)
    AllocatedBuffer circle_buf_[FRAMES_IN_FLIGHT] = {};
    void* circle_mapped_[FRAMES_IN_FLIGHT] = {};
    u32 circle_cap_[FRAMES_IN_FLIGHT] = {};
    std::array<u32, FRAMES_IN_FLIGHT> circle_count_{};

    // 2D fog-of-war mask resources
    std::array<AllocatedImage, FRAMES_IN_FLIGHT> mask_image_{};
    std::array<VkFramebuffer, FRAMES_IN_FLIGHT> mask_fb_{};
    std::array<VkDescriptorSet, FRAMES_IN_FLIGHT> mask_ds_{};
    std::array<std::array<f32, 4>, FRAMES_IN_FLIGHT>
        mask_bounds_{}; ///< origin_x, origin_z, inv_w, inv_h
    std::array<f32, FRAMES_IN_FLIGHT> mask_band_{};
    std::array<AllocatedImage, FRAMES_IN_FLIGHT> fine_image_{};
    std::array<VkFramebuffer, FRAMES_IN_FLIGHT> fine_fb_{};
    std::array<std::array<f32, 4>, FRAMES_IN_FLIGHT> fine_bounds_{};
    std::array<f32, FRAMES_IN_FLIGHT> fine_band_{};
    std::array<bool, FRAMES_IN_FLIGHT> fine_on_{};
    std::array<bool, FRAMES_IN_FLIGHT> mask_recorded_{};
    std::array<bool, FRAMES_IN_FLIGHT> mask_all_fogged_{};
    /// Ping-pong mask slot state: unchanged `(serial, army)` reuses `active_mask_slot_`
    /// across both frames in flight (0 redundant uploads/passes); changes flip to
    /// `active_mask_slot_ ^ 1` (WAR-safe while the prior frame still reads the old slot).
    std::array<u32, FRAMES_IN_FLIGHT> frame_mask_slot_{0, 0};
    u32 active_mask_slot_ = 0;
    u64 active_serial_ = 0;
    i32 active_army_ = -2;
    std::array<f32, 4> active_window_{};
    bool active_valid_ = false;
    std::array<SharedMask, FRAMES_IN_FLIGHT> shared_mask_{};
    const VisionRenderer* shared_source_ = nullptr;
    u64 mask_records_total_ = 0;
    u64 circle_uploads_total_ = 0;

    VkSampler mask_sampler_ = VK_NULL_HANDLE;
    VkSampler depth_sampler_ = VK_NULL_HANDLE;
    VkDescriptorPool ds_pool_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout mask_ds_layout_ = VK_NULL_HANDLE;
    VkRenderPass mask_pass_ = VK_NULL_HANDLE;
    VkPipelineLayout mask_draw_layout_ = VK_NULL_HANDLE;
    VkPipeline mask_draw_pipeline_ = VK_NULL_HANDLE;
    VkPipeline mask_inner_pipeline_ = VK_NULL_HANDLE;
    AllocatedImage mask_depth_{};
    VkPipelineLayout mask_ortho_layout_ = VK_NULL_HANDLE;
    VkPipeline mask_ortho_pipeline_ = VK_NULL_HANDLE;

    // 3D depth-sampled fog apply resources
    VkFormat depth_color_format_ = VK_FORMAT_UNDEFINED;
    VkImageView depth_only_view_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout depth_ds_layout_ = VK_NULL_HANDLE;
    std::array<VkDescriptorSet, FRAMES_IN_FLIGHT> depth_ds_{};
    VkRenderPass depth_apply_pass_ = VK_NULL_HANDLE;
    VkPipelineLayout depth_apply_layout_ = VK_NULL_HANDLE;
    VkPipeline depth_apply_pipeline_ = VK_NULL_HANDLE;
    VkFramebuffer depth_apply_fb_ = VK_NULL_HANDLE;
    VkImageView depth_fb_color_view_ = VK_NULL_HANDLE;
    u32 depth_fb_w_ = 0;
    u32 depth_fb_h_ = 0;

    f32 bottom_ = -5.0f, top_ = 256.0f;
    f32 plane_y_ = 0.0f;
    f32 extent_ = 1.0f;
    f32 view_x_ = 0.0f;
    f32 view_z_ = 0.0f;
    f32 view_pixel_ = 0.0f;
    std::vector<RangeRing> circles_;
    bool drawn_ = false;
    bool warned_full_ = false;
};

} // namespace osc::renderer
