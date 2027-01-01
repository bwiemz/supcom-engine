#include "ui/world_view.hpp"

#include "map/terrain.hpp"
#include "renderer/camera.hpp"

namespace osc::ui {

namespace {
/// cam_DefaultMiniLOD, a global convar as Moho's is.
f32 g_default_mini_lod = WorldView::kDefaultMiniLod;
} // namespace

WorldView::WorldView() = default;

f32 WorldView::default_mini_lod() {
    return g_default_mini_lod;
}

void WorldView::set_default_mini_lod(f32 scale) {
    g_default_mini_lod = scale;
}

bool WorldView::icons_visible() const {
    if (!camera_) return true;
    // (a minimap's camera() is the WorldCamera it tracks: its spin is the
    // main view's, its cam_Free everyone's)
    if (is_minimap_) return !camera_->free();
    return camera_->icons_visible();
}

bool WorldView::take_icons_visible_change() {
    const bool visible = icons_visible();
    if (visible == icons_shown_) return false;
    icons_shown_ = visible;
    return true;
}

void WorldView::register_camera(const std::string& name,
                                renderer::Camera* cam) {
    camera_name_ = name;
    camera_ = cam;
}

bool WorldView::project(f32 wx, f32 wy, f32 wz, f32& sx, f32& sy) const {
    const renderer::Camera* camera = is_minimap_ ? own_camera_ : camera_;
    if (!camera || viewport_w_ == 0 || viewport_h_ == 0) {
        return false;
    }

    f32 aspect = static_cast<f32>(viewport_w_) / static_cast<f32>(viewport_h_);
    auto vp = camera->view_proj(aspect);

    // Transform world position by view-projection matrix (column-major)
    f32 cx = vp[0] * wx + vp[4] * wy + vp[8] * wz + vp[12];
    f32 cy = vp[1] * wx + vp[5] * wy + vp[9] * wz + vp[13];
    f32 cw = vp[3] * wx + vp[7] * wy + vp[11] * wz + vp[15];

    // Behind camera check
    if (cw <= 0.0f) return false;

    // Perspective divide -> NDC
    f32 ndcx = cx / cw;
    f32 ndcy = cy / cw;

    // NDC to screen (Vulkan: Y is flipped in projection, so ndcy is already
    // in conventional screen orientation after the Y-flip in perspective())
    sx = (ndcx * 0.5f + 0.5f) * static_cast<f32>(viewport_w_);
    sy = (ndcy * 0.5f + 0.5f) * static_cast<f32>(viewport_h_);

    return true;
}

bool WorldView::get_mouse_world_pos(f32 sx, f32 sy,
                                     f32& wx, f32& wy, f32& wz) const {
    const renderer::Camera* camera = is_minimap_ ? own_camera_ : camera_;
    if (!camera || viewport_w_ == 0 || viewport_h_ == 0) {
        return false;
    }

    f32 w = static_cast<f32>(viewport_w_);
    f32 h = static_cast<f32>(viewport_h_);

    // Where the cursor's ray meets the ground (or the water over it).
    return camera->pick_ground(sx, sy, w, h, terrain_, wx, wy, wz);
}

void WorldView::zoom_scale(const ControlRect& rect, f32 x, f32 y, f32 rotation, f32 delta) {
    if (!own_camera_ || delta == 0.0f) {
        return;
    }
    if (rect.w > 0.0f && rect.h > 0.0f) {
        own_camera_->set_pivot((x - rect.x) / rect.w * own_camera_->viewport_width(),
                               (y - rect.y) / rect.h * own_camera_->viewport_height());
    }
    own_camera_->zoom(rotation / delta);
}

} // namespace osc::ui
