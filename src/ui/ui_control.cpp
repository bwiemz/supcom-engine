#include "ui/ui_control.hpp"
#include "ui/world_view.hpp"
#include "video/movie_player.hpp"

#include <algorithm>
#include <iterator>

namespace osc::ui {

namespace {

template <typename T> void insert_sorted_by_id(std::vector<T*>& vec, T* ctrl) {
    const u32 id = ctrl->control_id();
    auto it = std::lower_bound(vec.begin(), vec.end(), id,
                               [](const T* a, u32 key) { return a->control_id() < key; });
    if (it == vec.end() || *it != ctrl) {
        vec.insert(it, ctrl);
    }
}

template <typename T> void erase_sorted_by_id(std::vector<T*>& vec, T* ctrl) {
    const u32 id = ctrl->control_id();
    auto it = std::lower_bound(vec.begin(), vec.end(), id,
                               [](const T* a, u32 key) { return a->control_id() < key; });
    if (it != vec.end() && *it == ctrl) {
        vec.erase(it);
    }
}

} // namespace

// Destructor defined here so unique_ptr<MoviePlayer> sees complete type
UIControl::~UIControl() = default;

void UIControl::set_needs_frame_update(bool n) {
    if (needs_frame_update_ == n) return;
    needs_frame_update_ = n;
    if (registry_ && !destroyed_) {
        registry_->on_needs_frame_update_changed(this, n);
    }
}

void UIControl::mark_destroyed() {
    if (destroyed_) return;
    destroyed_ = true;
    if (registry_) {
        registry_->on_control_destroyed(this);
    }
}

void UIControl::set_control_type(ControlType t) {
    if (control_type_ == t) return;
    const ControlType old = control_type_;
    control_type_ = t;
    if (registry_ && !destroyed_) {
        registry_->on_control_type_changed(this, old, t);
    }
}

const std::string& UIControl::frame_texture() const {
    if (textures_.size() > 1 && current_frame_ >= 0 &&
        current_frame_ < static_cast<i32>(frame_pattern_.size())) {
        const i32 texture = frame_pattern_[static_cast<size_t>(current_frame_)];
        if (texture >= 0 && texture < static_cast<i32>(textures_.size()))
            return textures_[static_cast<size_t>(texture)];
    }
    return texture_path_;
}

void UIControl::set_movie_player(std::unique_ptr<video::MoviePlayer> m) {
    movie_player_ = std::move(m);
}

void UIControl::set_world_mesh(WorldMesh mesh) {
    const bool had = world_mesh_.has_value();
    world_mesh_ = std::move(mesh);
    if (!had && registry_ && !destroyed_) {
        registry_->on_world_mesh_changed(this, true);
    }
}

void UIControl::clear_world_mesh() {
    if (!world_mesh_.has_value()) return;
    world_mesh_.reset();
    if (registry_ && !destroyed_) {
        registry_->on_world_mesh_changed(this, false);
    }
}

// --- UIControl ---

void UIControl::advance_caret_cycle(f32 dt) {
    caret_time_ += dt;
    if (caret_time_ > caret_cycle_secs_) {
        caret_time_ = 0.0f;
    }
}

f32 UIControl::caret_alpha() const {
    const f32 half = caret_cycle_secs_ * 0.5f;
    const f32 rise = caret_time_ <= half ? caret_time_ : caret_cycle_secs_ - caret_time_;
    const f32 blend = caret_cycle_secs_ > 0.0f ? rise / half : 1.0f;
    return caret_min_alpha_ + (caret_max_alpha_ - caret_min_alpha_) * blend;
}

void UIControl::set_parent(UIControl* p) {
    if (parent_ == p) return;
    if (parent_) parent_->remove_child(this);
    parent_ = p;
    if (parent_) parent_->add_child(this);
}

void UIControl::add_child(UIControl* c) {
    if (std::find(children_.begin(), children_.end(), c) == children_.end())
        children_.push_back(c);
}

void UIControl::remove_child(UIControl* c) {
    children_.erase(
        std::remove(children_.begin(), children_.end(), c),
        children_.end());
}

void UIControl::clear_children() {
    for (auto* c : children_)
        c->parent_ = nullptr;
    children_.clear();
}

// --- UIControlRegistry ---

void UIControlRegistry::on_needs_frame_update_changed(UIControl* ctrl, bool needs) {
    if (needs) {
        insert_sorted_by_id(active_frame_controls_, ctrl);
    } else {
        erase_sorted_by_id(active_frame_controls_, ctrl);
    }
}

void UIControlRegistry::on_control_type_changed(UIControl* ctrl, UIControl::ControlType old_type,
                                                UIControl::ControlType new_type) {
    if (old_type == UIControl::ControlType::Movie) {
        erase_sorted_by_id(movies_, ctrl);
    }
    if (new_type == UIControl::ControlType::Movie) {
        insert_sorted_by_id(movies_, ctrl);
    }
}

void UIControlRegistry::on_world_mesh_changed(UIControl* ctrl, bool has_mesh) {
    if (has_mesh) {
        insert_sorted_by_id(world_meshes_, ctrl);
    } else {
        erase_sorted_by_id(world_meshes_, ctrl);
    }
}

void UIControlRegistry::on_control_destroyed(UIControl* ctrl) {
    if (live_count_ > 0) --live_count_;
    if (keyboard_focus_ == ctrl) {
        keyboard_focus_ = nullptr;
    }
    if (!input_capture_.empty()) {
        std::erase(input_capture_, ctrl);
    }
    if (ctrl->needs_frame_update()) {
        erase_sorted_by_id(active_frame_controls_, ctrl);
    }
    if (ctrl->control_type() == UIControl::ControlType::Movie) {
        erase_sorted_by_id(movies_, ctrl);
    }
    if (ctrl->world_mesh().has_value()) {
        erase_sorted_by_id(world_meshes_, ctrl);
    }
    if (auto* wv = dynamic_cast<WorldView*>(ctrl)) {
        erase_sorted_by_id(world_views_, wv);
    }
    destroyed_ids_.push_back(ctrl->control_id());
}

u32 UIControlRegistry::create() {
    auto ctrl = std::make_unique<UIControl>();
    u32 id = next_id_++;
    ctrl->set_control_id(id);
    ctrl->registry_ = this;
    controls_.push_back(std::move(ctrl));
    ++live_count_;
    return id;
}

u32 UIControlRegistry::add(std::unique_ptr<UIControl> ctrl) {
    u32 id = next_id_++;
    ctrl->set_control_id(id);
    ctrl->registry_ = this;
    UIControl* raw = ctrl.get();
    controls_.push_back(std::move(ctrl));
    if (!raw->destroyed()) {
        ++live_count_;
        if (raw->needs_frame_update()) {
            insert_sorted_by_id(active_frame_controls_, raw);
        }
        if (raw->control_type() == UIControl::ControlType::Movie) {
            insert_sorted_by_id(movies_, raw);
        }
        if (raw->world_mesh().has_value()) {
            insert_sorted_by_id(world_meshes_, raw);
        }
        if (auto* wv = dynamic_cast<WorldView*>(raw)) {
            insert_sorted_by_id(world_views_, wv);
        }
    } else {
        destroyed_ids_.push_back(id);
    }
    return id;
}

UIControl* UIControlRegistry::get(u32 id) {
    if (id >= 1 && id <= controls_.size()) {
        auto& c = controls_[id - 1];
        if (c && c->control_id() == id) {
            return c->destroyed() ? nullptr : c.get();
        }
    }
    for (auto& c : controls_) {
        if (c && c->control_id() == id && !c->destroyed())
            return c.get();
    }
    return nullptr;
}

void UIControlRegistry::destroy(u32 id) {
    if (id >= 1 && id <= controls_.size()) {
        auto& c = controls_[id - 1];
        if (c && c->control_id() == id) {
            c->mark_destroyed();
            return;
        }
    }
    for (auto& c : controls_) {
        if (c && c->control_id() == id) {
            c->mark_destroyed();
            return;
        }
    }
}

void UIControlRegistry::collect_garbage() {
    if (destroyed_ids_.empty()) return;
    for (u32 id : destroyed_ids_) {
        if (id >= 1 && id <= controls_.size()) {
            auto& slot = controls_[id - 1];
            if (slot && slot->control_id() == id && slot->destroyed()) {
                slot.reset();
            }
        }
    }
    destroyed_ids_.clear();
}

void UIControlRegistry::push_input_capture(UIControl* c) {
    if (c) input_capture_.push_back(c);
}

void UIControlRegistry::compact_input_capture() {
    std::erase_if(input_capture_, [](const UIControl* c) { return c->destroyed(); });
}

void UIControlRegistry::remove_input_capture(UIControl* c) {
    compact_input_capture();
    for (auto it = input_capture_.rbegin(); it != input_capture_.rend(); ++it) {
        if (*it == c) {
            input_capture_.erase(std::next(it).base());
            return;
        }
    }
}

UIControl* UIControlRegistry::input_capture() {
    compact_input_capture();
    return input_capture_.empty() ? nullptr : input_capture_.back();
}

u32 UIControlRegistry::count() const {
    return live_count_;
}

} // namespace osc::ui
