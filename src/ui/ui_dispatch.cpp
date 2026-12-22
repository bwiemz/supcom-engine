#include "ui/ui_dispatch.hpp"
#include "ui/keyboard_focus.hpp"
#include "ui/ui_control.hpp"
#include "core/game_state.hpp"
#include "ui/console.hpp"
#include "ui/edit_text.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <functional>
#include "ui/key_codes.hpp"
#include "ui/keymap.hpp"
#include "ui/lazyvar.hpp"
#include "ui/scroll.hpp"
#include "ui/ui_layout.hpp"
#include "ui/world_view.hpp"
#include "core/test_status.hpp"
#include "lua/lua_state.hpp"
#include "vfs/virtual_file_system.hpp"

#include <GLFW/glfw3.h>
#include <spdlog/spdlog.h>

#include <utility>

extern "C" {
#include <lua.h>
#include <lauxlib.h>
}

namespace {

/// A UI script callback raised an error. In test modes that fails the run,
/// as a dying script thread does (see ThreadManager); in play it is logged.
void report_ui_callback_error(const std::string& what) {
    spdlog::warn("{}", what);
    if (osc::test_status::count_lua_failures())
        osc::test_status::record_failure("Lua UI callback error: " + what);
}

} // namespace


namespace osc::ui {

void UIDispatch::on_key(i32 key, i32 action, i32 mods) {
    UIEvent e;
    e.type = (action == GLFW_RELEASE) ? UIEventType::KEY_UP
                                       : UIEventType::KEY_DOWN;
    e.key_code = key;
    e.mouse_x = mouse_x_;
    e.mouse_y = mouse_y_;
    e.modifiers = mods;
    e.is_repeat = (action == GLFW_REPEAT);
    pending_events_.push_back(e);
}

void UIDispatch::on_mouse_button(i32 button, i32 action, i32 mods, f64 now) {
    // A side button is a key, as FAF's patched game makes it (dropped in
    // dispatch_events unless the key names name it)
    if (const i32 key = side_button_key(button)) {
        on_key(key, action, mods);
        return;
    }
    u8 bit = 0;
    switch (button) {
    case GLFW_MOUSE_BUTTON_LEFT: bit = kMouseLeft; break;
    case GLFW_MOUSE_BUTTON_MIDDLE: bit = kMouseMiddle; break;
    case GLFW_MOUSE_BUTTON_RIGHT: bit = kMouseRight; break;
    default: break;
    }
    if (action == GLFW_RELEASE) buttons_down_ &= static_cast<u8>(~bit);
    else buttons_down_ |= bit;

    UIEvent e;
    e.type = (action == GLFW_RELEASE) ? UIEventType::BUTTON_RELEASE
                                       : UIEventType::BUTTON_PRESS;
    if (action != GLFW_RELEASE) {
        // The steady clock, not GLFW's (0 when GLFW is down, as in a test)
        if (now < 0.0)
            now = std::chrono::duration<f64>(std::chrono::steady_clock::now().time_since_epoch())
                      .count();
        const bool double_click = !last_press_double_ && button == last_press_button_ &&
                                  last_press_time_ >= 0.0 && now >= last_press_time_ &&
                                  now - last_press_time_ <= kDoubleClickSeconds &&
                                  std::abs(mouse_x_ - last_press_x_) <= kDoubleClickPixels &&
                                  std::abs(mouse_y_ - last_press_y_) <= kDoubleClickPixels;
        if (double_click) e.type = UIEventType::BUTTON_DCLICK;
        last_press_double_ = double_click;
        last_press_time_ = now;
        last_press_x_ = mouse_x_;
        last_press_y_ = mouse_y_;
        last_press_button_ = button;
    }
    e.key_code = button;
    e.mouse_x = mouse_x_;
    e.mouse_y = mouse_y_;
    e.modifiers = mods;
    e.buttons = buttons_down_;
    pending_events_.push_back(e);
}

void UIDispatch::on_cursor_pos(f64 x, f64 y) {
    mouse_x_ = x;
    mouse_y_ = y;
    // Coalesce consecutive mouse moves with identical button state so high-rate
    // mice don't repeat full UI hit-testing multiple times in a single frame.
    if (!pending_events_.empty() && pending_events_.back().type == UIEventType::MOUSE_MOTION &&
        pending_events_.back().buttons == buttons_down_) {
        pending_events_.back().mouse_x = x;
        pending_events_.back().mouse_y = y;
        return;
    }
    UIEvent e;
    e.type = UIEventType::MOUSE_MOTION;
    e.mouse_x = x;
    e.mouse_y = y;
    e.buttons = buttons_down_;
    pending_events_.push_back(e);
}

void UIDispatch::on_scroll(f64 y_offset) {
    UIEvent e;
    e.type = UIEventType::MOUSE_WHEEL;
    e.mouse_x = mouse_x_;
    e.mouse_y = mouse_y_;
    e.wheel_delta = y_offset;
    e.buttons = buttons_down_;
    pending_events_.push_back(e);
}

void UIDispatch::on_char(u32 codepoint) {
    UIEvent e;
    e.type = UIEventType::CHAR;
    e.char_code = codepoint;
    e.mouse_x = mouse_x_;
    e.mouse_y = mouse_y_;
    pending_events_.push_back(e);
}

/// The UI state's key map (CUIKeyHandler), or null if it has none.
static const KeyMapRegistry* keymap_of(lua_State* L) {
    lua_pushstring(L, "__osc_keymap_registry");
    lua_rawget(L, LUA_REGISTRYINDEX);
    const auto* km = static_cast<const KeyMapRegistry*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    return km;
}

/// A key event's, as Moho's are.
static bool is_key_event(const UIEvent& ev) {
    return ev.type == UIEventType::KEY_DOWN || ev.type == UIEventType::KEY_UP;
}

/// The event's KeyCode, as Moho gives it (see key_codes.hpp): a key's wx
/// code, a button's wx number, a character's code, else 0.
static i32 dragger_key(lua_State* L) {
    lua_pushstring(L, "__osc_active_dragger_key");
    lua_rawget(L, LUA_REGISTRYINDEX);
    const auto key = static_cast<i32>(lua_tonumber(L, -1));
    lua_pop(L, 1);
    return key;
}

static i32 moho_event_key_code(const UIEvent& ev) {
    if (is_key_event(ev)) return moho_key_code(ev.key_code);
    if (is_press(ev.type) || ev.type == UIEventType::BUTTON_RELEASE)
        return moho_mouse_button(ev.key_code);
    if (ev.type == UIEventType::CHAR) return static_cast<i32>(ev.char_code);
    return 0;
}

/// Push a Lua event table for the given UIEvent, as Moho builds it:
/// {Type='ButtonPress', KeyCode=N, RawKeyCode=N, MouseX=N, MouseY=N,
/// Modifiers={Shift, Ctrl, Alt, Left, Middle, Right}}.
static void push_event_table(lua_State* L, const UIEvent& ev) {
    lua_newtable(L);

    // Type string
    const char* type_str = "Unknown";
    switch (ev.type) {
    case UIEventType::KEY_DOWN:       type_str = "KeyDown"; break;
    case UIEventType::KEY_UP:         type_str = "KeyUp"; break;
    case UIEventType::MOUSE_MOTION:   type_str = "MouseMotion"; break;
    case UIEventType::BUTTON_PRESS:   type_str = "ButtonPress"; break;
    case UIEventType::BUTTON_RELEASE: type_str = "ButtonRelease"; break;
    case UIEventType::MOUSE_WHEEL:    type_str = "WheelRotation"; break;
    case UIEventType::CHAR:           type_str = "Char"; break;
    case UIEventType::MOUSE_ENTER:    type_str = "MouseEnter"; break;
    case UIEventType::MOUSE_EXIT:     type_str = "MouseExit"; break;
    case UIEventType::BUTTON_DCLICK: type_str = "ButtonDClick"; break;
    }
    lua_pushstring(L, "Type");
    lua_pushstring(L, type_str);
    lua_rawset(L, -3);

    lua_pushstring(L, "KeyCode");
    lua_pushnumber(L, moho_event_key_code(ev));
    lua_rawset(L, -3);

    lua_pushstring(L, "RawKeyCode");
    lua_pushnumber(L, is_key_event(ev) ? windows_key_code(ev.key_code) : 0);
    lua_rawset(L, -3);

    lua_pushstring(L, "MouseX");
    lua_pushnumber(L, ev.mouse_x);
    lua_rawset(L, -3);

    lua_pushstring(L, "MouseY");
    lua_pushnumber(L, ev.mouse_y);
    lua_rawset(L, -3);

    if (ev.type == UIEventType::MOUSE_WHEEL) {
        lua_pushstring(L, "WheelRotation");
        lua_pushnumber(L, ev.wheel_delta);
        lua_rawset(L, -3);
    }

    if (ev.type == UIEventType::CHAR) {
        lua_pushstring(L, "CharCode");
        lua_pushnumber(L, ev.char_code);
        lua_rawset(L, -3);
    }

    // Modifiers table
    lua_pushstring(L, "Modifiers");
    lua_newtable(L);
    if (ev.modifiers & GLFW_MOD_SHIFT) {
        lua_pushstring(L, "Shift");
        lua_pushboolean(L, 1);
        lua_rawset(L, -3);
    }
    if (ev.modifiers & GLFW_MOD_CONTROL) {
        lua_pushstring(L, "Ctrl");
        lua_pushboolean(L, 1);
        lua_rawset(L, -3);
    }
    if (ev.modifiers & GLFW_MOD_ALT) {
        lua_pushstring(L, "Alt");
        lua_pushboolean(L, 1);
        lua_rawset(L, -3);
    }
    // The buttons held (a mouse event's only: Moho builds those modifiers
    // from the mouse's state).
    for (const auto& [bit, name] :
         {std::pair{kMouseLeft, "Left"}, std::pair{kMouseMiddle, "Middle"},
          std::pair{kMouseRight, "Right"}}) {
        if (!(ev.buttons & bit)) continue;
        lua_pushstring(L, name);
        lua_pushboolean(L, 1);
        lua_rawset(L, -3);
    }
    lua_rawset(L, -3);
}

namespace {

/// Walk the tree under `ctrl`, keeping the deepest shown, hit-testable
/// control whose rect contains (x, y). Parents are visited before their
/// children and siblings in the order they were made, and only a deeper
/// control replaces the one kept, so the first one wins a tie, as in
/// Moho's CMauiControl::GetTopmostControl (a depth-first walk, children
/// appended as they are made, `>`). Retail's score screen relies on it:
/// its page group fills the panel at the Continue button's depth, made
/// after it. Each control's own flag decides, as there: a hidden control's
/// children are still walked (a Grid keeps its cells shown).
template <typename Opaque>
void collect_hit(lua_State* L, UIControl* ctrl, f32 x, f32 y,
                 const std::unordered_set<UIControl*>* skip, const Opaque& opaque, UIControl*& best,
                 f32& best_depth) {
    if (!ctrl || ctrl->destroyed()) return;
    if (ctrl->lua_table_ref() < 0) return;

    if (!ctrl->hidden() && !ctrl->hit_test_disabled() && !(skip && skip->count(ctrl))) {
        lua_rawgeti(L, LUA_REGISTRYINDEX, ctrl->lua_table_ref());
        const int tbl = lua_gettop(L);
        const UILayout layout = read_ui_rect_layout(L, tbl);
        const auto rect = control_rect(layout.left, layout.top, layout.right, layout.bottom,
                                       layout.width, layout.height);
        const bool inside =
            x >= rect.x && x < rect.x + rect.w && y >= rect.y && y < rect.y + rect.h &&
            (!ctrl->alpha_hit_test() || opaque(*ctrl, x - layout.left, y - layout.top));
        const f32 depth = inside ? read_lazyvar(L, tbl, "Depth") : 0.0f;
        lua_pop(L, 1);
        if (inside && (!best || depth > best_depth)) {
            best = ctrl;
            best_depth = depth;
        }
    }
    for (auto* child : ctrl->children()) {
        collect_hit(L, child, x, y, skip, opaque, best, best_depth);
    }
}

} // namespace

// Moho hit-tests by depth: of the visible, hit-testable controls under the
// point, the deepest wins -- not the last in the tree. Retail relies on it
// (a panel created early with a raised Depth sits above later siblings).
UIControl* UIDispatch::hit_test(lua_State* L, UIControl* root, f64 x, f64 y,
                                const std::unordered_set<UIControl*>* skip) {
    UIControl* best = nullptr;
    f32 best_depth = 0.0f;
    const auto opaque = [&](const UIControl& ctrl, f32 local_x, f32 local_y) {
        return texel_opaque(L, ctrl, local_x, local_y);
    };
    collect_hit(L, root, static_cast<f32>(x), static_cast<f32>(y), skip, opaque, best, best_depth);
    return best;
}

// Moho's CMauiBitmap::HitTest: the texel under the point, unscaled, inside the texture's border.
bool UIDispatch::texel_opaque(lua_State* L, const UIControl& ctrl, f32 local_x, f32 local_y) {
    const std::string& path = ctrl.frame_texture();
    if (path.empty()) {
        return !ctrl.has_solid_color() || (ctrl.solid_color() >> 24) != 0;
    }
    auto mask = alpha_masks_.find(path);
    if (mask == alpha_masks_.end()) {
        lua_getglobal(L, lua::REG_VFS);
        const auto* files = static_cast<const vfs::VirtualFileSystem*>(lua_touserdata(L, -1));
        lua_pop(L, 1);
        if (!files) {
            return true;
        }
        const auto file = files->read_file(path);
        mask = alpha_masks_.emplace(path, file ? AlphaMask::from_dds(*file) : std::nullopt).first;
    }
    if (!mask->second) {
        return true;
    }
    const i64 border = ctrl.texture_border();
    return mask->second->opaque(static_cast<i64>(local_x) + border,
                                static_cast<i64>(local_y) + border);
}

bool UIDispatch::ui_has_mouse(lua_State* L, UIControlRegistry& registry, f64 x, f64 y) {
    if (auto* capture = registry.input_capture()) {
        auto* hit = hit_test(L, capture, x, y);
        return !dynamic_cast<WorldView*>(hit);
    }
    lua_pushstring(L, "__osc_root_frame");
    lua_rawget(L, LUA_REGISTRYINDEX);
    UIControl* root = nullptr;
    if (lua_istable(L, -1)) {
        lua_pushstring(L, "_c_object");
        lua_rawget(L, -2);
        root = static_cast<UIControl*>(lua_touserdata(L, -1));
        lua_pop(L, 1);
    }
    lua_pop(L, 1);
    if (!root) return false;
    auto* hit = hit_test(L, root, x, y);
    return hit && hit != root && !dynamic_cast<WorldView*>(hit);
}

namespace {

/// The row of an ItemList under a mouse event; -1 off its rows
i32 item_list_row(lua_State* L, const UIControl& list, const UIEvent& ev) {
    i32 row = -1;
    lua_rawgeti(L, LUA_REGISTRYINDEX, list.lua_table_ref());
    const int tbl = lua_gettop(L);
    if (lua_istable(L, tbl)) {
        const UILayout layout = read_ui_rect_layout(L, tbl);
        const auto rect = control_rect(layout.left, layout.top, layout.right, layout.bottom,
                                       layout.width, layout.height);
        if (ev.mouse_x >= rect.x && ev.mouse_x < rect.x + rect.w) {
            row = item_list_row_at(list, rect.h, static_cast<f32>(ev.mouse_y - rect.y));
        }
    }
    lua_settop(L, tbl - 1);
    return row;
}

} // namespace

static bool handle_event_of(lua_State* L, int table_ref, const UIEvent& ev) {
    lua_rawgeti(L, LUA_REGISTRYINDEX, table_ref);
    lua_pushstring(L, "HandleEvent");
    lua_gettable(L, -2);  // gettable for metatable lookup (HandleEvent is on class)
    if (!lua_isfunction(L, -1)) {
        lua_pop(L, 2);
        return false;
    }
    lua_pushvalue(L, -2); // self
    push_event_table(L, ev);
    if (lua_pcall(L, 2, 1, 0) != 0) {
        report_ui_callback_error(fmt::format("HandleEvent error: {}",
                                             lua_tostring(L, -1)));
        lua_pop(L, 2);
        return false;
    }
    bool consumed = lua_toboolean(L, -1) != 0;
    lua_pop(L, 2); // return value + control table
    return consumed;
}

bool UIDispatch::fire_handle_event(lua_State* L, UIControl* ctrl, const UIEvent& ev) {
    if (!ctrl || ctrl->lua_table_ref() < 0) {
        return false;
    }
    return handle_event_of(L, ctrl->lua_table_ref(), ev);
}

void UIDispatch::post_event(lua_State* L, UIControl* ctrl, const UIEvent& ev) {
    while (ctrl) {
        UIControl* const parent = ctrl->parent();
        if (fire_handle_event(L, ctrl, ev)) {
            return;
        }
        ctrl = parent;
    }
}

namespace {

bool call_edit(lua_State* L, UIControl* edit, const char* method, int nargs,
               const std::function<void()>& push) {
    if (edit->lua_table_ref() < 0) {
        return false;
    }
    lua_rawgeti(L, LUA_REGISTRYINDEX, edit->lua_table_ref());
    lua_pushstring(L, method);
    lua_gettable(L, -2);
    if (!lua_isfunction(L, -1)) {
        lua_pop(L, 2);
        return false;
    }
    lua_pushvalue(L, -2);
    push();
    if (lua_pcall(L, 1 + nargs, 1, 0) != 0) {
        report_ui_callback_error(fmt::format("{} error: {}", method, lua_tostring(L, -1)));
        lua_pop(L, 2);
        return false;
    }
    const bool handled = lua_toboolean(L, -1) != 0;
    lua_pop(L, 2);
    return handled;
}

} // namespace

bool UIDispatch::edit_event(lua_State* L, UIControlRegistry& registry, UIControl* edit,
                            const UIEvent& ev) {
    if (edit->control_type() != UIControl::ControlType::Edit || !edit->input_enabled() ||
        ev.type == UIEventType::KEY_UP) {
        return false;
    }
    EditText t{edit->text_content(), edit->caret_position()};
    const std::string old = t.text;
    const auto push_text = [&] { lua_pushstring(L, t.text.c_str()); };
    const auto char_pressed = [&](u32 code) {
        return call_edit(L, edit, "OnCharPressed", 1,
                         [&] { lua_pushnumber(L, static_cast<lua_Number>(code)); });
    };
    if (ev.type == UIEventType::CHAR) {
        if (ev.char_code < 32 || ev.char_code == 127 || char_pressed(ev.char_code)) {
            return true;
        }
        t.insert(ev.char_code, edit->max_chars());
    } else {
        switch (ev.key_code) {
        case GLFW_KEY_BACKSPACE: t.erase_before(); break;
        case GLFW_KEY_DELETE: t.erase_after(); break;
        case GLFW_KEY_LEFT: t.left(); break;
        case GLFW_KEY_RIGHT: t.right(); break;
        case GLFW_KEY_HOME: t.home(); break;
        case GLFW_KEY_END: t.end(); break;
        case GLFW_KEY_TAB: char_pressed('\t'); return true;
        case GLFW_KEY_ENTER:
        case GLFW_KEY_KP_ENTER:
        case GLFW_KEY_ESCAPE: {
            const char* method = ev.key_code == GLFW_KEY_ESCAPE ? "OnEscPressed" : "OnEnterPressed";
            if (call_edit(L, edit, method, 1, push_text) || edit->destroyed()) {
                return true;
            }
            if (t.text.empty()) {
                abandon_keyboard_focus(L, registry, edit);
                return true;
            }
            t.text.clear();
            t.caret = 0;
            break;
        }
        default:
            if (ev.key_code >= GLFW_KEY_SPACE && ev.key_code <= GLFW_KEY_GRAVE_ACCENT &&
                (ev.modifiers & (GLFW_MOD_CONTROL | GLFW_MOD_ALT | GLFW_MOD_SUPER)) == 0) {
                return true;
            }
            call_edit(L, edit, "OnNonTextKeyPressed", 2, [&] {
                lua_pushnumber(L, windows_key_code(ev.key_code));
                push_event_table(L, ev);
            });
            return true;
        }
    }
    edit->set_caret_position(t.caret);
    if (t.text != old) {
        edit->set_text_content(t.text);
        call_edit(L, edit, "OnTextChanged", 2, [&] {
            push_text();
            lua_pushstring(L, old.c_str());
        });
    }
    return true;
}

UIControl* UIDispatch::root_frame(lua_State* L) {
    UIControl* root = nullptr;
    lua_pushstring(L, "__osc_root_frame");
    lua_rawget(L, LUA_REGISTRYINDEX);
    if (lua_istable(L, -1)) {
        lua_pushstring(L, "_c_object");
        lua_rawget(L, -2);
        if (lua_islightuserdata(L, -1))
            root = static_cast<UIControl*>(lua_touserdata(L, -1));
        lua_pop(L, 1);
    }
    lua_pop(L, 1);
    return root;
}

UIControl* UIDispatch::mouse_target(lua_State* L, UIControlRegistry& registry, f64 x, f64 y) {
    UIControl* const capture = registry.input_capture();
    UIControl* const root = capture ? capture : root_frame(L);
    UIControl* target = root ? hit_test(L, root, x, y) : nullptr;
    return target ? target : capture;
}

void UIDispatch::set_hover(lua_State* L, UIControl* target, const UIEvent& at) {
    if (hover_control_ && hover_control_->destroyed()) hover_control_ = nullptr;
    if (target == hover_control_) return;
    if (hover_control_) {
        UIEvent exit_ev = at;
        exit_ev.type = UIEventType::MOUSE_EXIT;
        post_event(L, hover_control_, exit_ev);
    }
    // Re-validate target after exit callback (may have destroyed it)
    if (target && target->destroyed()) target = nullptr;
    if (target) {
        UIEvent enter_ev = at;
        enter_ev.type = UIEventType::MOUSE_ENTER;
        post_event(L, target, enter_ev);
    }
    hover_control_ = target;
}

void UIDispatch::dispatch_events(lua_State* L, UIControlRegistry& registry) {
    if (pending_events_.empty()) return;

    // Swap events into a local copy before processing.  Lua pcall during
    // event handling (e.g. ButtonSkirmish → lobby import) can trigger GLFW
    // callbacks that push_back into pending_events_, invalidating iterators.
    std::vector<UIEvent> events;
    events.swap(pending_events_);

    const u32 flushes = flushes_;
    for (const auto& ev : events) {
        // A handler's FlushEvents drops the batch's rest too, as Moho's empties
        // the window's queue
        if (flushes_ != flushes) break;
        // A side button's key reaches the UI only where the key names name
        // it, as FAF's keyNames.lua does for its patched game: retail's names
        // stop at MiddleMouse (04), and its game never sees the buttons.
        if (is_key_event(ev) && (ev.key_code == kKeyXButton1 || ev.key_code == kKeyXButton2)) {
            const KeyMapRegistry* km = keymap_of(L);
            if (!km || !km->named(static_cast<u32>(ev.key_code))) continue;
        }
        // Clear stale hover pointer if the control was destroyed (e.g. by Lua)
        if (hover_control_ && hover_control_->destroyed())
            hover_control_ = nullptr;

        // Check for active dragger — intercepts mouse events
        lua_pushstring(L, "__osc_active_dragger");
        lua_rawget(L, LUA_REGISTRYINDEX);
        bool has_dragger = lua_istable(L, -1);
        int dragger_idx = lua_gettop(L);

        if (has_dragger) {
            bool handled = false;
            if (ev.type == UIEventType::MOUSE_MOTION) {
                lua_pushstring(L, "OnMove");
                lua_gettable(L, dragger_idx);
                if (lua_isfunction(L, -1)) {
                    lua_pushvalue(L, dragger_idx);
                    lua_pushnumber(L, ev.mouse_x);
                    lua_pushnumber(L, ev.mouse_y);
                    if (lua_pcall(L, 3, 0, 0) != 0) {
                        report_ui_callback_error(
                            fmt::format("Dragger OnMove error: {}", lua_tostring(L, -1)));
                        lua_pop(L, 1);
                    }
                } else {
                    lua_pop(L, 1);
                }
                handled = true;
            } else if (ev.type == UIEventType::BUTTON_RELEASE &&
                       moho_mouse_button(ev.key_code) == dragger_key(L)) {
                lua_pushstring(L, "OnRelease");
                lua_gettable(L, dragger_idx);
                if (lua_isfunction(L, -1)) {
                    lua_pushvalue(L, dragger_idx);
                    lua_pushnumber(L, ev.mouse_x);
                    lua_pushnumber(L, ev.mouse_y);
                    if (lua_pcall(L, 3, 0, 0) != 0) {
                        report_ui_callback_error(
                            fmt::format("Dragger OnRelease error: {}", lua_tostring(L, -1)));
                        lua_pop(L, 1);
                    }
                } else {
                    lua_pop(L, 1);
                }
                // Clear active dragger
                lua_pushstring(L, "__osc_active_dragger");
                lua_pushnil(L);
                lua_rawset(L, LUA_REGISTRYINDEX);
                handled = true;
            } else if (ev.type == UIEventType::KEY_DOWN && ev.key_code == 256) {
                // ESC = GLFW_KEY_ESCAPE = 256
                lua_pushstring(L, "OnCancel");
                lua_gettable(L, dragger_idx);
                if (lua_isfunction(L, -1)) {
                    lua_pushvalue(L, dragger_idx);
                    if (lua_pcall(L, 1, 0, 0) != 0) {
                        report_ui_callback_error(
                            fmt::format("Dragger OnCancel error: {}", lua_tostring(L, -1)));
                        lua_pop(L, 1);
                    }
                } else {
                    lua_pop(L, 1);
                }
                lua_pushstring(L, "__osc_active_dragger");
                lua_pushnil(L);
                lua_rawset(L, LUA_REGISTRYINDEX);
                handled = true;
            }
            lua_pop(L, 1); // pop dragger table
            if (handled) continue;
        }
        if (!has_dragger) lua_pop(L, 1); // pop nil

        // A dragged scrollbar thumb has the mouse until its button is let go
        if (thumb_drag_ && thumb_drag_->destroyed()) thumb_drag_ = nullptr;
        if (thumb_drag_ &&
            (ev.type == UIEventType::MOUSE_MOTION ||
             (ev.type == UIEventType::BUTTON_RELEASE && ev.key_code == GLFW_MOUSE_BUTTON_LEFT))) {
            drag_thumb(L, ev);
            continue;
        }

        // Keys (Moho): the focused control has them, and they go no further;
        // with no focus, the top input capture; with neither, the key map,
        // for a key going down (CUIKeyHandler sits below the controls).
        if (ev.type == UIEventType::KEY_DOWN ||
            ev.type == UIEventType::KEY_UP ||
            ev.type == UIEventType::CHAR) {
            if (ev.type == UIEventType::CHAR) {
                if (swallow_next_char_) {
                    swallow_next_char_ = false;
                    continue;
                }
            } else {
                swallow_next_char_ = false;
            }
            if (auto* focus = registry.keyboard_focus()) {
                if (!edit_event(L, registry, focus, ev) && !fire_handle_event(L, focus, ev) &&
                    !focus->destroyed()) {
                    item_list_key(L, focus, ev);
                }
            } else if (auto* capture = registry.input_capture()) fire_handle_event(L, capture, ev);
            else if (ev.type == UIEventType::KEY_DOWN) {
                handle_key(L, ev);
                if (registry.keyboard_focus() != nullptr) {
                    swallow_next_char_ = true;
                }
            }
            continue;
        }

        // Mouse events: hit-test the control tree -- under the top input
        // capture, if any, whose own control takes a point over none of
        // its children (Moho).
        UIControl* const capture = registry.input_capture();
        UIControl* const hit_root = capture ? capture : root_frame(L);
        UIControl* target = mouse_target(L, registry, ev.mouse_x, ev.mouse_y);

        // Mouse enter/exit tracking -- fire HandleEvent with MouseEnter/MouseExit
        // FA's Button.HandleEvent expects {Type='MouseEnter'} and {Type='MouseExit'}.
        // On a press or release too, not only on motion: a button made under the
        // mouse earlier in this batch is told the mouse is over it before its click.
        set_hover(L, target, ev);
        if (target && target->destroyed()) target = nullptr;

        if (ev.type == UIEventType::MOUSE_MOTION) {
            hover_item_list(L, target, ev);
        }

        // A press on another control than the focused one: the focused one is
        // losing the keyboard (Moho's LosingKeyboardFocus, before the global
        // handler below): an edit gives it up.
        int pressed_table = LUA_NOREF;
        if (is_press(ev.type)) {
            if (target && target->lua_table_ref() >= 0) {
                lua_rawgeti(L, LUA_REGISTRYINDEX, target->lua_table_ref());
                pressed_table = luaL_ref(L, LUA_REGISTRYINDEX);
            }
            UIControl* const focused = registry.keyboard_focus();
            if (focused && focused != target) losing_keyboard_focus(L, registry, focused);
        }

        // Call UIMain.OnMouseButtonPress for global click handlers
        // (e.g. Combo close-on-outside-click via AddOnMouseClickedFunc)
        if (is_press(ev.type)) {
            lua_newtable(L);
            lua_pushstring(L, "Type");
            lua_pushstring(L,
                           ev.type == UIEventType::BUTTON_PRESS ? "ButtonPress" : "ButtonDClick");
            lua_rawset(L, -3);
            lua_pushstring(L, "x");
            lua_pushnumber(L, ev.mouse_x);
            lua_rawset(L, -3);
            lua_pushstring(L, "y");
            lua_pushnumber(L, ev.mouse_y);
            lua_rawset(L, -3);
            core::call_ui_callback(L, core::kUiMainModule, "OnMouseButtonPress", 1);
        }

        // Moho's CMauiWxEventMapper::OnMouseMove: a target destroyed by the
        // two calls above still has the press, its parents not.
        if (is_press(ev.type)) {
            const bool target_gone = target && target->destroyed();
            if (target_gone && pressed_table != LUA_NOREF) {
                handle_event_of(L, pressed_table, ev);
            }
            luaL_unref(L, LUA_REGISTRYINDEX, pressed_table);
            if (target_gone) {
                continue;
            }
        }

        // An Edit takes the focus on a left press its script leaves, the
        // press going no further (Moho's CMauiEdit): retail's edit.lua asks
        // for none, a field clicked into is the one typed into.
        if (is_press(ev.type) && ev.key_code == GLFW_MOUSE_BUTTON_LEFT && target &&
            !target->destroyed() && target->control_type() == UIControl::ControlType::Edit &&
            target->input_enabled()) {
            if (!fire_handle_event(L, target, ev) && !target->destroyed()) {
                run_script(L, target, "AcquireFocus");
            }
            continue;
        }

        // A scrollbar takes a left press its script leaves
        if (is_press(ev.type) && ev.key_code == GLFW_MOUSE_BUTTON_LEFT && target &&
            !target->destroyed() && target->control_type() == UIControl::ControlType::Scrollbar) {
            if (!fire_handle_event(L, target, ev) && !target->destroyed()) {
                press_scrollbar(L, target, ev);
            }
            continue;
        }

        // An ItemList takes a left press on a row its script leaves: its
        // OnClick(row, event), or OnDoubleClick for a double-click's, the
        // press going no further (Moho's CMauiItemList). A Combo's list
        // picks its item so, the Combo under it not toggling its list back.
        if (is_press(ev.type) && ev.key_code == GLFW_MOUSE_BUTTON_LEFT && target &&
            !target->destroyed() && target->control_type() == UIControl::ControlType::ItemList) {
            const i32 row = item_list_row(L, *target, ev);
            if (row >= 0) {
                if (!fire_handle_event(L, target, ev) && !target->destroyed()) {
                    const f64 at = row;
                    run_script(L, target,
                               ev.type == UIEventType::BUTTON_PRESS ? "OnClick" : "OnDoubleClick",
                               &at, &ev);
                }
                continue;
            }
        }

        // Dispatch to hit target, then walk up ancestors.
        // If no one consumes a click, retry hit-test skipping the
        // already-tried leaf — this lets sibling controls (e.g. Combo)
        // receive events when an overlapping non-interactive control
        // is on top in child order.
        bool consumed = false;
        std::unordered_set<UIControl*> skip_set;
        std::unordered_set<UIControl*> told;
        constexpr int kMaxRetries = 16;

        for (int attempt = 0; attempt < kMaxRetries && !consumed; ++attempt) {
            if (!target) break;

            UIControl* c = target;
            while (c) {
                if (told.insert(c).second && fire_handle_event(L, c, ev)) {
                    consumed = true;
                    break;
                }
                c = c->parent();
            }

            // For clicks: retry with the non-consuming leaf skipped
            if (!consumed && (is_press(ev.type) || ev.type == UIEventType::BUTTON_RELEASE)) {
                skip_set.insert(target);
                target =
                    hit_root ? hit_test(L, hit_root, ev.mouse_x, ev.mouse_y, &skip_set) : nullptr;
            } else {
                break;
            }
        }
    }
}

namespace {

/// A mouse event's place along a scrollbar's track, and the track's length
struct TrackPoint {
    f32 at = 0;
    f32 track = 0;
};

TrackPoint track_point(lua_State* L, const UIControl& bar, const UIEvent& ev) {
    TrackPoint point;
    lua_rawgeti(L, LUA_REGISTRYINDEX, bar.lua_table_ref());
    const int tbl = lua_gettop(L);
    if (lua_istable(L, tbl)) {
        const UILayout layout = read_ui_rect_layout(L, tbl);
        const auto rect = control_rect(layout.left, layout.top, layout.right, layout.bottom,
                                       layout.width, layout.height);
        const bool vert = bar.scroll_axis() == "Vert";
        point.at = static_cast<f32>(vert ? ev.mouse_y - rect.y : ev.mouse_x - rect.x);
        point.track = vert ? rect.h : rect.w;
    }
    lua_settop(L, tbl - 1);
    return point;
}

/// The thumb where it was drawn; before its first frame, where it would be
ThumbSpan bar_thumb(lua_State* L, const UIControl& bar, f32 track) {
    if (bar.drawn_thumb_length() > 0) {
        return {bar.drawn_thumb_start(), bar.drawn_thumb_length()};
    }
    return thumb_span(scroll_values(L, bar), track, 16.0f);
}

} // namespace

void UIDispatch::press_scrollbar(lua_State* L, UIControl* bar, const UIEvent& ev) {
    const TrackPoint point = track_point(L, *bar, ev);
    const ThumbSpan thumb = bar_thumb(L, *bar, point.track);
    switch (track_part(thumb, point.at)) {
    case TrackPart::Thumb:
        thumb_drag_ = bar;
        thumb_grab_ = point.at - thumb.start;
        break;
    case TrackPart::Before: scroll_by(L, *bar, -1, true); break;
    case TrackPart::After: scroll_by(L, *bar, 1, true); break;
    }
}

void UIDispatch::drag_thumb(lua_State* L, const UIEvent& ev) {
    UIControl* bar = thumb_drag_;
    if (ev.type == UIEventType::BUTTON_RELEASE) {
        thumb_drag_ = nullptr;
        return;
    }
    const TrackPoint point = track_point(L, *bar, ev);
    const ThumbSpan thumb = bar_thumb(L, *bar, point.track);
    scroll_set_top(
        L, *bar,
        dragged_top(scroll_values(L, *bar), point.track, thumb.length, point.at - thumb_grab_));
}

bool UIDispatch::item_list_key(lua_State* L, UIControl* list, const UIEvent& ev) {
    if (list->control_type() != UIControl::ControlType::ItemList ||
        ev.type != UIEventType::KEY_DOWN || list->lua_table_ref() < 0)
        return false;
    switch (ev.key_code) {
    case GLFW_KEY_PAGE_UP:
    case GLFW_KEY_PAGE_DOWN:
    case GLFW_KEY_HOME:
    case GLFW_KEY_END:
    case GLFW_KEY_UP:
    case GLFW_KEY_DOWN: break;
    default: return false;
    }
    lua_rawgeti(L, LUA_REGISTRYINDEX, list->lua_table_ref());
    const f32 height = read_lazyvar(L, lua_gettop(L), "Height");
    lua_pop(L, 1);
    const i32 count = list->item_count();
    const i32 last = count - 1;
    const i32 selected = list->selection();
    // Moho's selection helper: a row out of [0, count) selects none.
    const auto select = [&](i32 row) { list->set_selection(row >= 0 && row < count ? row : -1); };
    switch (ev.key_code) {
    case GLFW_KEY_PAGE_UP: {
        // The selection keeps its place in the page, unless the page
        // didn't move: then the first row.
        const i32 offset = selected - list->scroll_top();
        const i32 before = list->scroll_top();
        scroll_item_list_pages(*list, height, -1.0f);
        select(before != list->scroll_top() ? list->scroll_top() + offset : 0);
        break;
    }
    case GLFW_KEY_PAGE_DOWN: {
        const i32 offset = selected - list->scroll_top();
        const i32 before = list->scroll_top();
        scroll_item_list_pages(*list, height, 1.0f);
        select(before != list->scroll_top() ? std::min(list->scroll_top() + offset, last) : last);
        break;
    }
    case GLFW_KEY_END:
        scroll_item_list_to_bottom(*list, height);
        select(last);
        break;
    case GLFW_KEY_HOME:
        list->set_scroll_top(0);
        select(0);
        break;
    case GLFW_KEY_UP:
        select(std::max(selected - 1, 0));
        show_item_list_row(*list, height, list->selection());
        break;
    case GLFW_KEY_DOWN:
        select(std::min(selected + 1, last));
        show_item_list_row(*list, height, list->selection());
        break;
    default: break;
    }
    const f64 row = list->selection();
    run_script(L, list, "OnKeySelect", &row);
    return true;
}

void UIDispatch::hover_item_list(lua_State* L, UIControl* target, const UIEvent& ev) {
    UIControl* const list = target && !target->destroyed() &&
                                    target->control_type() == UIControl::ControlType::ItemList &&
                                    target->show_mouseover()
                                ? target
                                : nullptr;
    const i32 row = list ? item_list_row(L, *list, ev) : -1;
    if (list == mouseover_list_ && row == mouseover_row_) {
        return;
    }
    if (mouseover_list_ && mouseover_list_ != list && mouseover_row_ >= 0) {
        mouseover_list_->set_hover_item(-1);
        const f64 none = -1;
        run_script(L, mouseover_list_, "OnMouseoverItem", &none);
    }
    if (list && (list == mouseover_list_ || row >= 0)) {
        list->set_hover_item(row);
        const f64 at = row;
        run_script(L, list, "OnMouseoverItem", &at);
    }
    mouseover_list_ = list;
    mouseover_row_ = row;
}

void UIDispatch::update_controls(lua_State* L, UIControlRegistry& registry,
                                  f64 dt) {
    // Snapshot active-frame control pointers before iterating.  OnFrame
    // callbacks (e.g. menu animation completing -> lobby import) can create
    // or toggle NeedsFrameUpdate on controls, mutating the registry's vectors.
    // unique_ptr elements are stable (the UIControl* doesn't move), so raw
    // pointers remain valid -- we re-check destroyed() and needs_frame_update()
    // after each pcall. Swap our scratch vector into a local so nested calls
    // (if any) stay safe with zero allocations in steady state.
    struct ScratchGuard {
        std::vector<UIControl*>& pool;
        std::vector<UIControl*> local;
        explicit ScratchGuard(std::vector<UIControl*>& p) : pool(p) {
            local.swap(pool);
            local.clear();
        }
        ~ScratchGuard() {
            local.clear();
            if (local.capacity() > pool.capacity()) pool.swap(local);
        }
    } guard(frame_snapshot_);

    const auto& active = registry.active_frame_controls();
    guard.local.reserve(active.size());
    for (UIControl* p : active) {
        if (p && !p->destroyed() && p->needs_frame_update() &&
            p->lua_table_ref() >= 0)
            guard.local.push_back(p);
    }

    if (guard.local.empty()) return;

    // Intern "OnFrame" once for the whole batch instead of hashing a C string per control.
    lua_pushliteral(L, "OnFrame");
    const int on_frame_key = lua_gettop(L);

    for (auto* ctrl : guard.local) {
        if (!ctrl || ctrl->destroyed() || ctrl->lua_table_ref() < 0) continue;
        if (!ctrl->needs_frame_update()) continue;
        if (ctrl->control_type() == UIControl::ControlType::Movie) {
            movie_frame(L, ctrl, dt);
            continue;
        }

        lua_rawgeti(L, LUA_REGISTRYINDEX, ctrl->lua_table_ref());
        lua_pushvalue(L, on_frame_key);
        lua_gettable(L, -2);
        if (lua_isfunction(L, -1)) {
            lua_pushvalue(L, -2); // self
            lua_pushnumber(L, dt);
            if (lua_pcall(L, 2, 0, 0) != 0) {
                report_ui_callback_error(fmt::format(
                    "OnFrame error for control #{}: {}", ctrl->control_id(),
                    lua_tostring(L, -1)));
                lua_pop(L, 1);
            }
        } else {
            lua_pop(L, 1);
        }
        lua_pop(L, 1); // control table
        if (ctrl->destroyed()) continue;
        if (ctrl->control_type() == UIControl::ControlType::Edit) {
            ctrl->advance_caret_cycle(static_cast<f32>(dt));
        } else {
            bitmap_frame(L, ctrl, dt);
        }
    }
    lua_pop(L, 1); // on_frame_key
}

void UIDispatch::bitmap_frame(lua_State* L, UIControl* ctrl, f64 dt) {
    // Moho's CMauiBitmap::Frame, after its OnFrame: a playing animation's
    // frame shows until its time is past the frame's duration, then the
    // next follows. One frame a frame at most: the time over is dropped.
    if (!ctrl->anim_playing()) return;
    const f32 shown = ctrl->anim_accumulator() + static_cast<f32>(dt);
    ctrl->set_anim_accumulator(shown);
    if (shown <= ctrl->frame_duration()) return;
    ctrl->set_anim_accumulator(0.0f);
    next_bitmap_frame(L, ctrl);
}

void UIDispatch::next_bitmap_frame(lua_State* L, UIControl* ctrl) {
    // Moho's CMauiBitmap::OnPatternEnd. A pattern of one frame, or none,
    // has nowhere to go.
    const i32 frames = static_cast<i32>(ctrl->frame_pattern().size());
    if (frames <= 1) return;
    const i32 next = std::max(ctrl->current_frame() + 1, 0);
    if (next < frames) {
        ctrl->set_current_frame(next);
    } else {
        // Its end. Looping, it starts over; else it stays on the last frame
        // and stops, wanting no more frame updates. OnAnimationFinished
        // runs either way.
        if (ctrl->anim_looping()) {
            ctrl->set_current_frame(0);
        } else {
            ctrl->set_current_frame(frames - 1);
            ctrl->set_anim_playing(false);
            ctrl->set_needs_frame_update(false);
        }
        run_script(L, ctrl, "OnAnimationFinished");
    }
    // Then OnAnimationFrame(frame), the frame now shown: 0-based, read
    // after OnAnimationFinished ran (CallbackInt takes mCurrentFrame by
    // reference).
    const f64 frame = ctrl->current_frame();
    run_script(L, ctrl, "OnAnimationFrame", &frame);
}

void UIDispatch::handle_key(lua_State* L, const UIEvent& ev) {
    // Moho's CUIKeyHandler::OnKeyDown.
    const KeyMapRegistry* km = keymap_of(L);
    if (!km) return;
    const u32 chord = KeyMapRegistry::chord(ev.key_code, ev.modifiers);
    // An auto-repeat acts only for a chord that asks for it (keyRepeat).
    if (ev.is_repeat && !km->repeats(chord)) return;
    if (const std::string* action = km->action(chord)) {
        lua_pushstring(L, "__osc_console");
        lua_rawget(L, LUA_REGISTRYINDEX);
        auto* console = static_cast<Console*>(lua_touserdata(L, -1));
        lua_pop(L, 1);
        if (console) console->execute(L, *action);
        return;
    }
    // An unbound Enter opens the chat, in a game (UI_ActivateChat); an unbound
    // ~ the console (MAUI_ToggleConsole, 0x0083D810).
    const i32 code = moho_key_code(ev.key_code);
    if (code == 13) activate_chat(L, ev);
    else if (code == '~') toggle_console(L);
}

void UIDispatch::toggle_console(lua_State* L) {
    const int top = lua_gettop(L);
    lua_pushstring(L, "import");
    lua_rawget(L, LUA_GLOBALSINDEX);
    lua_pushstring(L, "/lua/ui/uimain.lua");
    if (!lua_isfunction(L, -2) || lua_pcall(L, 1, 1, 0) != 0 || !lua_istable(L, -1)) {
        report_ui_callback_error(
            fmt::format("Error running '/lua/ui/uimain.lua:ToggleConsole': {}",
                        lua_isstring(L, -1) ? lua_tostring(L, -1) : "no module"));
        lua_settop(L, top);
        return;
    }
    lua_pushstring(L, "ToggleConsole");
    lua_gettable(L, -2);
    if (lua_pcall(L, 0, 0, 0) != 0)
        report_ui_callback_error(fmt::format("Error running '/lua/ui/uimain.lua:ToggleConsole': {}",
                                             lua_tostring(L, -1)));
    lua_settop(L, top);
}

void UIDispatch::activate_chat(lua_State* L, const UIEvent& ev) {
    lua_pushstring(L, "__osc_game_state_mgr");
    lua_rawget(L, LUA_REGISTRYINDEX);
    const auto* mgr = static_cast<const GameStateManager*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    if (!mgr || mgr->current() != GameState::GAME) return;
    const int top = lua_gettop(L);
    lua_pushstring(L, "import");
    lua_rawget(L, LUA_GLOBALSINDEX);
    lua_pushstring(L, "/lua/ui/game/chat.lua");
    if (!lua_isfunction(L, -2) || lua_pcall(L, 1, 1, 0) != 0 || !lua_istable(L, -1)) {
        report_ui_callback_error(
            fmt::format("Error running '/lua/ui/game/chat.lua:ActivateChat': {}",
                        lua_isstring(L, -1) ? lua_tostring(L, -1) : "no module"));
        lua_settop(L, top);
        return;
    }
    lua_pushstring(L, "ActivateChat");
    lua_gettable(L, -2);
    lua_newtable(L);
    for (const auto& [bit, name] :
         {std::pair{GLFW_MOD_SHIFT, "Shift"}, std::pair{GLFW_MOD_CONTROL, "Ctrl"},
          std::pair{GLFW_MOD_ALT, "Alt"}}) {
        if (!(ev.modifiers & bit)) continue;
        lua_pushstring(L, name);
        lua_pushboolean(L, 1);
        lua_rawset(L, -3);
    }
    if (lua_pcall(L, 1, 0, 0) != 0)
        report_ui_callback_error(fmt::format(
            "Error running '/lua/ui/game/chat.lua:ActivateChat': {}", lua_tostring(L, -1)));
    lua_settop(L, top);
}

bool UIDispatch::run_script(lua_State* L, UIControl* ctrl, const char* name, const f64* arg,
                            const UIEvent* event) {
    if (ctrl->destroyed() || ctrl->lua_table_ref() < 0) return false;
    lua_rawgeti(L, LUA_REGISTRYINDEX, ctrl->lua_table_ref());
    lua_pushstring(L, name);
    lua_gettable(L, -2); // through the class, as Moho's RunScript looks
    if (!lua_isfunction(L, -1)) {
        lua_pop(L, 2);
        return false;
    }
    lua_pushvalue(L, -2); // self
    int args = 1;
    if (arg) {
        lua_pushnumber(L, *arg);
        ++args;
    }
    if (event) {
        push_event_table(L, *event);
        ++args;
    }
    if (lua_pcall(L, args, 0, 0) != 0) {
        report_ui_callback_error(fmt::format("{} error for control #{}: {}", name,
                                             ctrl->control_id(), lua_tostring(L, -1)));
        lua_pop(L, 1);
    }
    lua_pop(L, 1); // control table
    return true;
}

bool UIDispatch::run_script_text(lua_State* L, UIControl* ctrl, const char* name,
                                 const std::string& text) {
    if (ctrl->destroyed() || ctrl->lua_table_ref() < 0) return false;
    lua_rawgeti(L, LUA_REGISTRYINDEX, ctrl->lua_table_ref());
    lua_pushstring(L, name);
    lua_gettable(L, -2); // through the class, as Moho's CallbackStr looks
    if (!lua_isfunction(L, -1)) {
        lua_pop(L, 2);
        return false;
    }
    lua_pushvalue(L, -2); // self
    lua_pushstring(L, text.c_str());
    if (lua_pcall(L, 2, 0, 0) != 0) {
        report_ui_callback_error(fmt::format("{} error for control #{}: {}", name,
                                             ctrl->control_id(), lua_tostring(L, -1)));
        lua_pop(L, 1);
    }
    lua_pop(L, 1); // control table
    return true;
}

void UIDispatch::movie_frame(lua_State* L, UIControl* ctrl, f64 dt) {
    // Moho's CMauiMovie::Frame. A control not playing (its movie ended, or
    // Play found none) finishes.
    if (!ctrl->movie_playing()) {
        ctrl->set_needs_frame_update(false);
        run_script(L, ctrl, "OnFinished");
        return;
    }
    run_script(L, ctrl, "OnFrame", &dt);
    if (ctrl->destroyed()) return;
    if (ctrl->movie_stopped()) {
        ctrl->set_needs_frame_update(false);
        run_script(L, ctrl, "OnStopped");
        return;
    }
    video::MoviePlayer* movie = ctrl->movie_player();
    if (!movie) return;
    // Sofdec's clock runs on its own; here it moves with the frames. A movie
    // off screen decodes nothing: back on screen, update_frame catches up to
    // the frame due, as it does for one that decodes slower than it plays.
    movie->advance(dt);
    if (movie->finished()) {
        if (ctrl->movie_looping()) {
            movie->restart(ctrl->movie_on_screen());
        } else {
            ctrl->set_movie_playing(false);
            ctrl->set_needs_frame_update(false);
            run_script(L, ctrl, "OnFinished");
        }
        return;
    }
    if (ctrl->movie_on_screen()) movie->update_frame();
    // UpdatePlaybackFrame takes the subtitle due too (on screen or off),
    // and when it isn't the one the script was told last, the script is
    // told: OnSubtitle(text), "" once none is due.
    movie->update_subtitle();
    if (movie->subtitle() != ctrl->movie_subtitle()) {
        ctrl->set_movie_subtitle(movie->subtitle());
        run_script_text(L, ctrl, "OnSubtitle", ctrl->movie_subtitle());
    }
}

void UIDispatch::prune_destroyed() {
    if (hover_control_ && hover_control_->destroyed()) hover_control_ = nullptr;
    if (thumb_drag_ && thumb_drag_->destroyed()) thumb_drag_ = nullptr;
    if (mouseover_list_ && mouseover_list_->destroyed()) {
        mouseover_list_ = nullptr;
        mouseover_row_ = -1;
    }
}

} // namespace osc::ui
