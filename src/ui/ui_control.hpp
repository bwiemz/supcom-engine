#pragma once

#include "core/types.hpp"

#include "ui/user_decals.hpp"
#include "video/movie_player.hpp"

#include <array>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace osc::ui {

class UIControlRegistry;
class WorldView;

/// C++ backing object for all MAUI UI controls (Group, Frame, Bitmap, etc.).
/// Lua side holds a lightuserdata pointer to this via _c_object.
/// Layout (Left/Top/Width/Height/Depth) is handled entirely in Lua LazyVars.
class UIControl {
public:
    UIControl() = default;
    virtual ~UIControl();  // defined in ui_control.cpp (unique_ptr needs complete type)

    // --- Identity ---
    u32 control_id() const { return control_id_; }
    void set_control_id(u32 id) { control_id_ = id; }

    const std::string& name() const { return name_; }
    void set_name(const std::string& n) { name_ = n; }

    // --- Lua table reference ---
    int lua_table_ref() const { return lua_table_ref_; }
    void set_lua_table_ref(int ref) { lua_table_ref_ = ref; }

    // --- Parent/children tree ---
    UIControl* parent() const { return parent_; }
    void set_parent(UIControl* p);
    void add_child(UIControl* c);
    void remove_child(UIControl* c);
    void clear_children();
    const std::vector<UIControl*>& children() const { return children_; }

    // --- Visibility ---
    bool hidden() const { return hidden_; }
    void set_hidden(bool h) { hidden_ = h; }

    // --- Alpha ---
    f32 alpha() const { return alpha_; }
    void set_alpha(f32 a) { alpha_ = a; }

    // --- Hit test ---
    bool hit_test_disabled() const { return hit_test_disabled_; }
    void set_hit_test_disabled(bool d) { hit_test_disabled_ = d; }

    // --- Render pass ---
    i32 render_pass() const { return render_pass_; }
    void set_render_pass(i32 p) { render_pass_ = p; }

    // --- A Frame's head (CMauiFrame::mTargetHead): 0 for a frame made by
    // InternalCreateFrame, the head's index for a head's root frame, else
    // what SetTargetHead stored. Moho's world views take their viewport's
    // head from their root frame's; the engine draws one head.
    i32 target_head() const { return target_head_; }
    void set_target_head(i32 h) { target_head_ = h; }

    // --- Frame update ---
    bool needs_frame_update() const { return needs_frame_update_; }
    void set_needs_frame_update(bool n);

    // --- Keyboard focus ---
    bool has_keyboard_focus() const { return has_keyboard_focus_; }
    void set_keyboard_focus(bool f) { has_keyboard_focus_ = f; }

    // --- Destroyed flag ---
    bool destroyed() const { return destroyed_; }
    /// Its Destroy has begun (children and OnDestroy still running): a
    /// Destroy from those scripts must not start it again.
    bool destroying() const { return destroying_; }
    void set_destroying() { destroying_ = true; }
    void mark_destroyed();

    // --- Type flags ---
    virtual bool is_frame() const { return false; }

    enum class ControlType : u8 { Generic, Edit, ItemList, Scrollbar, Movie };
    ControlType control_type() const { return control_type_; }
    void set_control_type(ControlType t);

    // --- Bitmap state ---
    const std::string& texture_path() const { return texture_path_; }
    void set_texture_path(const std::string& p) { texture_path_ = p; }
    i32 texture_border() const { return texture_border_; }
    void set_texture_border(i32 b) { texture_border_ = b; }
    i32 bitmap_width() const { return bitmap_width_; }
    void set_bitmap_width(i32 w) { bitmap_width_ = w; }
    i32 bitmap_height() const { return bitmap_height_; }
    void set_bitmap_height(i32 h) { bitmap_height_ = h; }

    u32 solid_color() const { return solid_color_; }
    void set_solid_color(u32 c) { solid_color_ = c; }
    bool has_solid_color() const { return has_solid_color_; }
    void set_has_solid_color(bool h) { has_solid_color_ = h; }

    u32 color_mask() const { return color_mask_; }
    void set_color_mask(u32 c) { color_mask_ = c; }

    f32 uv_u0() const { return uv_u0_; }
    f32 uv_v0() const { return uv_v0_; }
    f32 uv_u1() const { return uv_u1_; }
    f32 uv_v1() const { return uv_v1_; }
    void set_uv(f32 u0, f32 v0, f32 u1, f32 v1) {
        uv_u0_ = u0; uv_v0_ = v0; uv_u1_ = u1; uv_v1_ = v1;
    }

    bool tiled() const { return tiled_; }
    void set_tiled(bool t) { tiled_ = t; }
    bool alpha_hit_test() const { return alpha_hit_test_; }
    void set_alpha_hit_test(bool a) { alpha_hit_test_ = a; }

    // Animation (Moho's CMauiBitmap): its frame pattern names a texture
    // for each frame, and the current frame is an index into the pattern
    // (0-based, as GetFrame, SetFrame and OnAnimationFrame give it).
    i32 current_frame() const { return current_frame_; }
    void set_current_frame(i32 f) { current_frame_ = f; }
    i32 num_frames() const { return num_frames_; }
    void set_num_frames(i32 n) { num_frames_ = n; }
    /// How long a frame shows, in seconds (Moho's mFrameDurationSeconds):
    /// 1/12 until SetFrameRate makes it 1/fps.
    f32 frame_duration() const { return frame_duration_; }
    void set_frame_duration(f32 d) { frame_duration_ = d; }
    /// SetFrameRate(fps): 1/fps (0 holds a frame for good).
    void set_frame_rate(f32 fps) {
        frame_duration_ = fps != 0.0f ? 1.0f / fps : std::numeric_limits<f32>::infinity();
    }
    bool anim_playing() const { return anim_playing_; }
    void set_anim_playing(bool p) { anim_playing_ = p; }
    bool anim_looping() const { return anim_looping_; }
    void set_anim_looping(bool l) { anim_looping_ = l; }
    const std::vector<i32>& frame_pattern() const { return frame_pattern_; }
    void set_frame_pattern(std::vector<i32> p) { frame_pattern_ = std::move(p); }
    /// How long the current frame has shown (Moho's mCurrentFrameTimeSeconds).
    f32 anim_accumulator() const { return anim_accumulator_; }
    void set_anim_accumulator(f32 a) { anim_accumulator_ = a; }

    // Multi-texture support (SetNewTexture can take multiple filenames)
    const std::vector<std::string>& textures() const { return textures_; }
    void set_textures(std::vector<std::string> t) {
        textures_ = std::move(t);
        num_frames_ = static_cast<i32>(textures_.size());
    }
    /// The texture drawn: of several, the one its pattern gives at the
    /// current frame (Moho's CMauiBitmap::Draw), else its texture.
    const std::string& frame_texture() const;

    // --- Text state ---
    const std::string& text_content() const { return text_content_; }
    void set_text_content(const std::string& t) { text_content_ = t; }

    const std::string& font_family() const { return font_family_; }
    void set_font_family(const std::string& f) { font_family_ = f; }
    i32 font_pointsize() const { return font_pointsize_; }
    void set_font_pointsize(i32 s) { font_pointsize_ = s; }

    u32 text_color() const { return text_color_; }
    void set_text_color(u32 c) { text_color_ = c; }

    bool drop_shadow() const { return drop_shadow_; }
    void set_drop_shadow(bool s) { drop_shadow_ = s; }
    bool clip_to_width() const { return clip_to_width_; }
    void set_clip_to_width(bool c) { clip_to_width_ = c; }
    bool centered_vertically() const { return centered_vertically_; }
    void set_centered_vertically(bool c) { centered_vertically_ = c; }
    bool centered_horizontally() const { return centered_horizontally_; }
    void set_centered_horizontally(bool c) { centered_horizontally_ = c; }

    f32 font_ascent() const { return font_ascent_; }
    void set_font_ascent(f32 a) { font_ascent_ = a; }
    f32 font_descent() const { return font_descent_; }
    void set_font_descent(f32 d) { font_descent_ = d; }
    f32 font_external_leading() const { return font_external_leading_; }
    void set_font_external_leading(f32 l) { font_external_leading_ = l; }
    f32 text_advance() const { return text_advance_; }
    void set_text_advance(f32 a) { text_advance_ = a; }

    // --- Edit state ---
    u32 foreground_color() const { return foreground_color_; }
    void set_foreground_color(u32 c) { foreground_color_ = c; }
    u32 background_color() const { return background_color_; }
    void set_background_color(u32 c) { background_color_ = c; }
    u32 caret_color() const { return caret_color_; }
    void set_caret_color(u32 c) { caret_color_ = c; }
    u32 highlight_fg_color() const { return highlight_fg_color_; }
    void set_highlight_fg_color(u32 c) { highlight_fg_color_ = c; }
    u32 highlight_bg_color() const { return highlight_bg_color_; }
    void set_highlight_bg_color(u32 c) { highlight_bg_color_ = c; }
    i32 caret_position() const { return caret_position_; }
    void set_caret_position(i32 p) { caret_position_ = p; }
    bool caret_visible() const { return caret_visible_; }
    void set_caret_visible(bool v) { caret_visible_ = v; }
    bool bg_visible() const { return bg_visible_; }
    void set_bg_visible(bool v) { bg_visible_ = v; }
    bool input_enabled() const { return input_enabled_; }
    void set_input_enabled(bool e) { input_enabled_ = e; }
    i32 max_chars() const { return max_chars_; }
    void set_max_chars(i32 m) { max_chars_ = m; }
    f32 caret_cycle_secs() const { return caret_cycle_secs_; }
    f32 caret_min_alpha() const { return caret_min_alpha_; }
    f32 caret_max_alpha() const { return caret_max_alpha_; }
    void set_caret_cycle(f32 secs, f32 min_a, f32 max_a) {
        caret_cycle_secs_ = secs; caret_min_alpha_ = min_a; caret_max_alpha_ = max_a;
    }
    /// Moho's CMauiEdit::Frame: the caret's alpha goes min -> max -> min each cycle
    void advance_caret_cycle(f32 dt);
    f32 caret_alpha() const;

    // --- ItemList state ---
    const std::vector<std::string>& items() const { return items_; }
    void add_item(const std::string& text) { items_.push_back(text); }
    void delete_item(i32 index) {
        if (index >= 0 && index < static_cast<i32>(items_.size()))
            items_.erase(items_.begin() + index);
    }
    void delete_all_items() { items_.clear(); selection_ = -1; }
    void modify_item(i32 index, const std::string& text) {
        if (index >= 0 && index < static_cast<i32>(items_.size()))
            items_[index] = text;
    }
    const std::string& get_item(i32 index) const {
        static const std::string empty;
        if (index >= 0 && index < static_cast<i32>(items_.size()))
            return items_[index];
        return empty;
    }
    i32 item_count() const { return static_cast<i32>(items_.size()); }
    i32 selection() const { return selection_; }
    void set_selection(i32 s) { selection_ = s; }
    bool show_selection() const { return show_selection_; }
    void set_show_selection(bool s) { show_selection_ = s; }
    bool show_mouseover() const { return show_mouseover_; }
    void set_show_mouseover(bool m) { show_mouseover_ = m; }
    i32 hover_item() const { return hover_item_; }
    void set_hover_item(i32 row) { hover_item_ = row; }
    i32 scroll_top() const { return scroll_top_; }
    void set_scroll_top(i32 t) { scroll_top_ = t; }
    u32 item_fg_color() const { return item_fg_color_; }
    void set_item_fg_color(u32 c) { item_fg_color_ = c; }
    u32 item_bg_color() const { return item_bg_color_; }
    void set_item_bg_color(u32 c) { item_bg_color_ = c; }
    u32 item_sel_fg_color() const { return item_sel_fg_color_; }
    void set_item_sel_fg_color(u32 c) { item_sel_fg_color_ = c; }
    u32 item_sel_bg_color() const { return item_sel_bg_color_; }
    void set_item_sel_bg_color(u32 c) { item_sel_bg_color_ = c; }
    u32 item_mo_fg_color() const { return item_mo_fg_color_; }
    void set_item_mo_fg_color(u32 c) { item_mo_fg_color_ = c; }
    u32 item_mo_bg_color() const { return item_mo_bg_color_; }
    void set_item_mo_bg_color(u32 c) { item_mo_bg_color_ = c; }

    // --- Scrollbar state ---
    std::string scroll_axis() const { return scroll_axis_; }
    void set_scroll_axis(const std::string& a) { scroll_axis_ = a; }
    const std::string& sb_bg_texture() const { return sb_bg_texture_; }
    void set_sb_bg_texture(const std::string& t) { sb_bg_texture_ = t; }
    const std::string& sb_thumb_mid() const { return sb_thumb_mid_; }
    void set_sb_thumb_mid(const std::string& t) { sb_thumb_mid_ = t; }
    const std::string& sb_thumb_top() const { return sb_thumb_top_; }
    void set_sb_thumb_top(const std::string& t) { sb_thumb_top_ = t; }
    const std::string& sb_thumb_bot() const { return sb_thumb_bot_; }
    void set_sb_thumb_bot(const std::string& t) { sb_thumb_bot_ = t; }
    int scrollable_ref() const { return scrollable_ref_; }
    void set_scrollable_ref(int ref) { scrollable_ref_ = ref; }
    /// The thumb as last drawn, along the track from its start: where the
    /// mouse finds it
    f32 drawn_thumb_start() const { return drawn_thumb_start_; }
    f32 drawn_thumb_length() const { return drawn_thumb_length_; }
    void set_drawn_thumb(f32 start, f32 length) {
        drawn_thumb_start_ = start;
        drawn_thumb_length_ = length;
    }

    // --- Border state ---
    const std::string& border_tex_vert() const { return border_tex_vert_; }
    void set_border_tex_vert(const std::string& t) { border_tex_vert_ = t; }
    const std::string& border_tex_horiz() const { return border_tex_horiz_; }
    void set_border_tex_horiz(const std::string& t) { border_tex_horiz_ = t; }
    const std::string& border_tex_ul() const { return border_tex_ul_; }
    void set_border_tex_ul(const std::string& t) { border_tex_ul_ = t; }
    const std::string& border_tex_ur() const { return border_tex_ur_; }
    void set_border_tex_ur(const std::string& t) { border_tex_ur_ = t; }
    const std::string& border_tex_ll() const { return border_tex_ll_; }
    void set_border_tex_ll(const std::string& t) { border_tex_ll_ = t; }
    const std::string& border_tex_lr() const { return border_tex_lr_; }
    void set_border_tex_lr(const std::string& t) { border_tex_lr_ = t; }
    u32 border_solid_color() const { return border_solid_color_; }
    void set_border_solid_color(u32 c) { border_solid_color_ = c; }
    bool has_border_solid_color() const { return has_border_solid_color_; }
    void set_has_border_solid_color(bool h) { has_border_solid_color_ = h; }

    // --- Cursor state ---
    const std::string& cursor_texture() const { return cursor_texture_; }
    void set_cursor_texture(const std::string& t) { cursor_texture_ = t; }
    f32 cursor_hotspot_x() const { return cursor_hotspot_x_; }
    f32 cursor_hotspot_y() const { return cursor_hotspot_y_; }
    void set_cursor_hotspot(f32 x, f32 y) { cursor_hotspot_x_ = x; cursor_hotspot_y_ = y; }
    const std::string& cursor_default_texture() const { return cursor_default_texture_; }
    void set_cursor_default_texture(const std::string& t) { cursor_default_texture_ = t; }
    f32 cursor_default_hotspot_x() const { return cursor_default_hotspot_x_; }
    f32 cursor_default_hotspot_y() const { return cursor_default_hotspot_y_; }
    void set_cursor_default_hotspot(f32 x, f32 y) { cursor_default_hotspot_x_ = x; cursor_default_hotspot_y_ = y; }
    bool cursor_visible() const { return cursor_visible_; }
    void set_cursor_visible(bool v) { cursor_visible_ = v; }

    // --- Movie state (Moho's CMauiMovie) ---
    /// The file last given to InternalSet.
    const std::string& movie_filename() const { return movie_filename_; }
    void set_movie_filename(const std::string& f) { movie_filename_ = f; }
    /// Its movie, or null (none set, or it failed to open).
    video::MoviePlayer* movie_player() { return movie_player_.get(); }
    const video::MoviePlayer* movie_player() const { return movie_player_.get(); }
    void set_movie_player(std::unique_ptr<video::MoviePlayer> m);
    /// Play was called, and the movie has not finished.
    bool movie_playing() const { return movie_playing_; }
    void set_movie_playing(bool p) { movie_playing_ = p; }
    bool movie_looping() const { return movie_looping_; }
    void set_movie_looping(bool l) { movie_looping_ = l; }
    /// Stop was called (and Play not since).
    bool movie_stopped() const { return movie_stopped_; }
    void set_movie_stopped(bool s) { movie_stopped_ = s; }
    /// Whether its frame reached the screen in the last frame the UI drew
    /// (the UI renderer's to say; true until it does). A movie off screen
    /// runs its clock without decoding: retail's loading movie plays on,
    /// hidden under the world view, for the whole game.
    bool movie_on_screen() const { return movie_on_screen_; }
    void set_movie_on_screen(bool v) { movie_on_screen_ = v; }
    /// The subtitle its script was told last (Moho's mSubtitleCache): kept
    /// for the control's life, through new movies and Play.
    const std::string& movie_subtitle() const { return movie_subtitle_; }
    void set_movie_subtitle(const std::string& s) { movie_subtitle_ = s; }

    // --- WorldMesh state (Moho's CUIWorldMesh and its MeshInstance) ---
    struct WorldMesh {
        std::string mesh_name;
        std::string blueprint_id;
        std::string texture_name;
        std::string shader_name;
        f32 uniform_scale = 1.0f;
        f32 lod_cutoff = 1000.0f;
        f32 created_tick = 0.0f;
        f32 lifetime = 0.0f;
        std::array<f32, 3> position{};
        bool hidden = true;
        /// SetScale's, its mesh instance's scale (Moho's SetMesh makes it the
        /// UniformScale on each axis); none: that uniform scale
        std::optional<std::array<f32, 3>> scale;
        /// Packed ARGB: SetMesh's Color, or SetColor's (white without one)
        u32 color = 0xFFFFFFFFu;
        /// Its mesh instance's parameters, as Mesh.cpp makes them: a
        /// technique's `parameter` annotation picks which of them, or the
        /// lifetime, its shader reads as material.y
        f32 fraction_complete = 1.0f;
        f32 fraction_health = 1.0f;
        f32 auxiliary = 0.0f;
    };
    WorldMesh* world_mesh() { return world_mesh_ ? &*world_mesh_ : nullptr; }
    const WorldMesh* world_mesh() const { return world_mesh_ ? &*world_mesh_ : nullptr; }
    void set_world_mesh(WorldMesh mesh);
    void clear_world_mesh();

private:
    friend class UIControlRegistry;

    UIControlRegistry* registry_ = nullptr;
    u32 control_id_ = 0;
    std::string name_;
    int lua_table_ref_ = -2; // LUA_NOREF
    UIControl* parent_ = nullptr;
    std::vector<UIControl*> children_;
    bool destroying_ = false;
    bool hidden_ = false;
    f32 alpha_ = 1.0f;
    bool hit_test_disabled_ = false;
    i32 render_pass_ = 0;
    i32 target_head_ = 0;
    bool needs_frame_update_ = false;
    bool has_keyboard_focus_ = false;
    bool destroyed_ = false;
    ControlType control_type_ = ControlType::Generic;

    // Bitmap state
    std::string texture_path_;
    i32 texture_border_ = 1;
    i32 bitmap_width_ = 0;
    i32 bitmap_height_ = 0;
    u32 solid_color_ = 0;
    bool has_solid_color_ = false;
    u32 color_mask_ = 0xFFFFFFFF;
    f32 uv_u0_ = 0.0f, uv_v0_ = 0.0f, uv_u1_ = 1.0f, uv_v1_ = 1.0f;
    bool tiled_ = false;
    bool alpha_hit_test_ = false;
    i32 current_frame_ = 0;
    i32 num_frames_ = 0;
    f32 frame_duration_ = 1.0f / 12.0f;
    bool anim_playing_ = false;
    bool anim_looping_ = false;
    f32 anim_accumulator_ = 0.0f;
    std::vector<i32> frame_pattern_;
    std::vector<std::string> textures_;

    // Text state
    std::string text_content_;
    std::string font_family_ = "Arial";
    i32 font_pointsize_ = 14;
    u32 text_color_ = 0xFFFFFFFF;
    bool drop_shadow_ = false;
    bool clip_to_width_ = false;
    bool centered_vertically_ = false;
    bool centered_horizontally_ = false;
    f32 font_ascent_ = 0.0f;
    f32 font_descent_ = 0.0f;
    f32 font_external_leading_ = 0.0f;
    f32 text_advance_ = 0.0f;

    // Edit state
    u32 foreground_color_ = 0xFFFFFFFF;
    u32 background_color_ = 0xFF000000;
    u32 caret_color_ = 0xFFFFFFFF;
    u32 highlight_fg_color_ = 0xFFFFFFFF;
    u32 highlight_bg_color_ = 0xFF0000FF;
    i32 caret_position_ = 0;
    bool caret_visible_ = true;
    bool bg_visible_ = true;
    bool input_enabled_ = true;
    i32 max_chars_ = 0; // 0 = unlimited
    f32 caret_cycle_secs_ = 1.5f;
    f32 caret_min_alpha_ = 62.0f / 255.0f;
    f32 caret_max_alpha_ = 1.0f;
    f32 caret_time_ = 0.0f;

    // ItemList state
    std::vector<std::string> items_;
    i32 selection_ = -1;
    bool show_selection_ = true;
    bool show_mouseover_ = false;
    i32 hover_item_ = -1;
    i32 scroll_top_ = 0;
    u32 item_fg_color_ = 0xFFFFFFFF;
    u32 item_bg_color_ = 0xFF000000;
    u32 item_sel_fg_color_ = 0xFFFFFFFF;
    u32 item_sel_bg_color_ = 0xFF0000FF;
    u32 item_mo_fg_color_ = 0xFFFFFFFF;
    u32 item_mo_bg_color_ = 0xFF333333;

    // Scrollbar state
    std::string scroll_axis_ = "Vert";
    std::string sb_bg_texture_;
    std::string sb_thumb_mid_;
    std::string sb_thumb_top_;
    std::string sb_thumb_bot_;
    int scrollable_ref_ = -2; // LUA_NOREF
    f32 drawn_thumb_start_ = 0;
    f32 drawn_thumb_length_ = 0;

    // Border state
    std::string border_tex_vert_;
    std::string border_tex_horiz_;
    std::string border_tex_ul_;
    std::string border_tex_ur_;
    std::string border_tex_ll_;
    std::string border_tex_lr_;
    u32 border_solid_color_ = 0;
    bool has_border_solid_color_ = false;

    // Cursor state
    std::string cursor_texture_;
    f32 cursor_hotspot_x_ = 0.0f;
    f32 cursor_hotspot_y_ = 0.0f;
    std::string cursor_default_texture_;
    f32 cursor_default_hotspot_x_ = 0.0f;
    f32 cursor_default_hotspot_y_ = 0.0f;
    bool cursor_visible_ = true;

    // Movie state
    std::string movie_filename_;
    std::unique_ptr<video::MoviePlayer> movie_player_;
    bool movie_playing_ = false;
    bool movie_looping_ = false;
    bool movie_stopped_ = false;
    bool movie_on_screen_ = true;
    std::string movie_subtitle_;

    std::optional<WorldMesh> world_mesh_;
};

/// Registry of all live UI controls, analogous to EntityRegistry.
class UIControlRegistry {
public:
    /// Create a new control, return its ID.
    u32 create();

    /// Add a pre-created control (for subclasses like WorldView).
    u32 add(std::unique_ptr<UIControl> ctrl);

    /// Get control by ID, nullptr if invalid.
    UIControl* get(u32 id);

    /// Destroy a control by ID (marks destroyed; call collect_garbage() at frame
    /// end to reclaim memory once any active iteration finishes).
    void destroy(u32 id);

    /// Free memory held by destroyed controls (leaving null slots for O(1) ID lookup).
    void collect_garbage();

    /// Get all controls (may contain null slots after collect_garbage()).
    const std::vector<std::unique_ptr<UIControl>>& all() const { return controls_; }

    /// Live controls with needs_frame_update() == true, in ascending control_id() order.
    const std::vector<UIControl*>& active_frame_controls() const { return active_frame_controls_; }

    /// Live WorldView controls, in ascending control_id() order.
    const std::vector<WorldView*>& world_views() const { return world_views_; }

    /// Live Movie controls, in ascending control_id() order.
    const std::vector<UIControl*>& movies() const { return movies_; }

    /// Live controls with an attached WorldMesh, in ascending control_id() order.
    const std::vector<UIControl*>& world_meshes() const { return world_meshes_; }

    /// Per-UI-session cache of VFS DDS texture dimensions (w, h) to avoid
    /// re-reading and decompressing full DDS files on repeated Bitmap lookups.
    std::unordered_map<std::string, std::pair<i32, i32>>& dds_dim_cache() { return dds_dim_cache_; }

    /// Total live control count (O(1)).
    u32 count() const;

    /// The control that currently has keyboard focus.
    UIControl* keyboard_focus() const { return keyboard_focus_; }
    /// Moho's MAUI_KeyIsDown answers false while this holds
    bool key_down_blocked() const { return keyboard_focus_ && focus_blocks_key_down_; }
    /// Gives `c` (or none) the focus: the control it leaves no longer has it
    void set_keyboard_focus(UIControl* c, bool blocks_key_down = true) {
        if (keyboard_focus_ && keyboard_focus_ != c) {
            keyboard_focus_->set_keyboard_focus(false);
        }
        keyboard_focus_ = c;
        focus_blocks_key_down_ = blocks_key_down;
        if (c) {
            c->set_keyboard_focus(true);
        }
    }

    /// Moho's input-capture stack (AddInputCapture). The top control is
    /// where the mouse hit-tests from, in place of the root frame, and it
    /// takes the keys when no control has focus. A destroyed control drops
    /// out of it.
    void push_input_capture(UIControl* c);
    /// Remove `c`'s last entry (RemoveInputCapture).
    void remove_input_capture(UIControl* c);
    /// The top live control on the stack, or null.
    UIControl* input_capture();
    void clear_input_capture() { input_capture_.clear(); }

    UserDecals& user_decals() { return user_decals_; }
    const UserDecals& user_decals() const { return user_decals_; }

private:
    friend class UIControl;

    void on_needs_frame_update_changed(UIControl* ctrl, bool needs);
    void on_control_type_changed(UIControl* ctrl, UIControl::ControlType old_type,
                                 UIControl::ControlType new_type);
    void on_world_mesh_changed(UIControl* ctrl, bool has_mesh);
    void on_control_destroyed(UIControl* ctrl);

    std::vector<std::unique_ptr<UIControl>> controls_;
    std::vector<UIControl*> active_frame_controls_;
    std::vector<WorldView*> world_views_;
    std::vector<UIControl*> movies_;
    std::vector<UIControl*> world_meshes_;
    std::vector<u32> destroyed_ids_;
    std::unordered_map<std::string, std::pair<i32, i32>> dds_dim_cache_;
    UserDecals user_decals_;
    u32 next_id_ = 1;
    u32 live_count_ = 0;
    UIControl* keyboard_focus_ = nullptr;
    bool focus_blocks_key_down_ = true;
    std::vector<UIControl*> input_capture_;
    /// Drop the destroyed controls' entries (Moho's are weak links).
    void compact_input_capture();
};

} // namespace osc::ui
