#include "renderer/input_handler.hpp"
#include "renderer/command_graph_renderer.hpp"
#include "renderer/frustum.hpp"
#include "sim/build_placement.hpp"
#include "renderer/recon_view.hpp"
#include "renderer/renderer.hpp"

#include "blueprints/blueprint_store.hpp"
#include "sim/army_brain.hpp"
#include "sim/bone_data.hpp"
#include "sim/sim_state.hpp"
#include "sim/entity.hpp"
#include "sim/prop.hpp"
#include "sim/unit.hpp"
#include "sim/unit_command.hpp"
#include "sim/weapon.hpp"
#include "map/pathfinding_grid.hpp"
#include "map/terrain.hpp"

#include <GLFW/glfw3.h>
#include <spdlog/spdlog.h>

extern "C" {
#include "lua.h"
}

#include <algorithm>
#include <cctype>
#include <cmath>
#include <limits>
#include <vector>

namespace osc::renderer {

namespace {

bool targetable_prop(const sim::Entity& e) {
    return e.is_prop() && !static_cast<const sim::Prop&>(e).untargetable;
}

std::string upgrades_from(const sim::SimState& sim, const std::string& blueprint_id) {
    const auto* store = sim.blueprint_store();
    lua_State* L = sim.lua_state();
    const auto* entry = store && L ? store->find(blueprint_id) : nullptr;
    if (!entry) {
        return {};
    }
    std::string out;
    store->push_lua_table(*entry, L);
    if (lua_istable(L, -1)) {
        lua_pushstring(L, "General");
        lua_rawget(L, -2);
        if (lua_istable(L, -1)) {
            lua_pushstring(L, "UpgradesFrom");
            lua_rawget(L, -2);
            if (lua_type(L, -1) == LUA_TSTRING) {
                out = lua_tostring(L, -1);
            }
            lua_pop(L, 1);
        }
        lua_pop(L, 1);
    }
    lua_pop(L, 1);
    return out;
}

bool same_id(const std::string& a, const std::string& b) {
    return std::equal(a.begin(), a.end(), b.begin(), b.end(), [](char x, char y) {
        return std::tolower(static_cast<unsigned char>(x)) ==
               std::tolower(static_cast<unsigned char>(y));
    });
}

// Moho's world view hover: an unfinished unit whose creator is what it
// upgrades from is that creator.
const sim::Entity* hover_entity(const sim::SimState& sim, const sim::Entity* e) {
    if (!e->is_unit() || e->parent_entity_id()) {
        return e;
    }
    const auto& unit = static_cast<const sim::Unit&>(*e);
    if (!unit.is_being_built() || !unit.creator_id()) {
        return e;
    }
    const sim::Entity* creator = sim.entity_registry().find(unit.creator_id());
    if (!creator || creator->destroyed() || !creator->is_unit() ||
        static_cast<const sim::Unit*>(creator)->is_dying()) {
        return e;
    }
    return same_id(creator->blueprint_id(), upgrades_from(sim, unit.blueprint_id())) ? creator : e;
}

// func_GetRightMouseButtonAction.
bool capture_target(const sim::Unit& u) {
    return u.capturable() && !u.is_being_built() && !u.attached();
}

sim::MeshBounds mesh_box(const sim::Unit& unit) {
    const sim::Vector3 hi{std::max(unit.size_x(), 0.5f) * 0.5f, std::max(unit.size_y(), 0.5f),
                          std::max(unit.size_z(), 0.5f) * 0.5f};
    const sim::BoneData* model = unit.bone_data();
    if (!model || !model->mesh_bounds) {
        return {{-hi.x, 0.0f, -hi.z}, hi};
    }
    const sim::Vector3 s{model->model_scale * unit.scale_x(), model->model_scale * unit.scale_y(),
                         model->model_scale * unit.scale_z()};
    const sim::MeshBounds& m = *model->mesh_bounds;
    return {{s.x * m.lo.x, s.y * m.lo.y, s.z * m.lo.z}, {s.x * m.hi.x, s.y * m.hi.y, s.z * m.hi.z}};
}

std::optional<sim::CommandType> friendly_mode(sim::SimState& sim,
                                              const std::unordered_set<sim::EntityId>& selected,
                                              i32 player_army, const sim::Unit& target) {
    std::vector<const sim::Unit*> units;
    for (const sim::EntityId id : selected) {
        const sim::Entity* e = sim.entity_registry().find(id);
        if (e && !e->destroyed() && e->is_unit()) {
            units.push_back(static_cast<const sim::Unit*>(e));
        }
    }
    const auto any = [&](const auto& pred) {
        return std::any_of(units.begin(), units.end(), pred);
    };
    const auto has = [&](const char* cap) {
        return any([&](const sim::Unit* u) { return u->has_command_cap(cap); });
    };
    if (target.has_category("RECLAIMFRIENDLY") && !target.attached() &&
        sim::reclaim_target_valid(target) && has("RULEUCC_Reclaim")) {
        return sim::CommandType::Reclaim;
    }
    if (target.army() == player_army && has("RULEUCC_CallTransport") && !target.is_being_built() &&
        target.layer() != "Seabed") {
        const bool takes_commander =
            target.has_category("CANTRANSPORTCOMMANDER") || target.has_category("FERRYBEACON");
        const bool lifts = target.has_category("TRANSPORTATION") ||
                           target.has_category("TELEPORTATION") ||
                           target.has_category("FERRYBEACON");
        const bool stages = target.has_category("AIRSTAGINGPLATFORM");
        const bool boards = any([&](const sim::Unit* u) {
            if (u->is_being_built() || (!takes_commander && u->has_category("COMMAND"))) {
                return false;
            }
            if (lifts) {
                return !u->can_fly();
            }
            return stages && u->can_fly() && !u->has_category("CANNOTUSEAIRSTAGING");
        });
        if (boards) {
            return target.has_category("FERRYBEACON") ? sim::CommandType::WaitForFerry
                                                      : sim::CommandType::TransportLoad;
        }
    }
    // Moho's func_RightClickTransport
    if (target.army() == player_army && target.has_command_cap("RULEUCC_CallTransport") &&
        !target.is_dying() && !target.is_being_built() && !target.has_category("EXPERIMENTAL")) {
        const bool commander = target.has_category("COMMAND");
        const bool carries = any([&](const sim::Unit* u) {
            if (u->has_category("TELEPORTATION") || u->layer() == "Seabed" ||
                !u->has_category("TRANSPORTFOCUS") ||
                (commander && !u->has_category("CANTRANSPORTCOMMANDER"))) {
                return false;
            }
            if (u->has_category("TRANSPORTATION") || u->has_category("FERRYBEACON")) {
                return !target.can_fly();
            }
            return u->has_category("AIRSTAGINGPLATFORM") && target.can_fly();
        });
        if (carries) {
            return sim::CommandType::TransportReverseLoad;
        }
    }
    if (target.is_being_built() && has("RULEUCC_Repair") &&
        (target.is_mobile() || (!target.has_category("FACTORY") && !target.has_category("SILO")))) {
        return sim::CommandType::Repair;
    }
    const bool only_target =
        std::all_of(units.begin(), units.end(), [&](const sim::Unit* u) { return u == &target; });
    if (has("RULEUCC_Guard") && !target.has_category("CAMPAIGNGATE") && !only_target) {
        return sim::CommandType::Guard;
    }
    if (has("RULEUCC_Repair") &&
        (target.health() < target.max_health() || target.has_unit_state("Upgrading"))) {
        return sim::CommandType::Repair;
    }
    return std::nullopt;
}

} // namespace

bool aboard(const sim::Unit& unit) {
    return (unit.transport_id() || unit.parent_entity_id()) && unit.is_mobile() &&
           !unit.has_category("POD");
}

bool selectable(const sim::Entity& e) {
    if (!e.is_unit() || e.destroyed() || e.unselectable()) {
        return false;
    }
    const auto& unit = static_cast<const sim::Unit&>(e);
    return !aboard(unit) && (!unit.is_being_built() || unit.takes_orders_unfinished()) &&
           !unit.is_dying() && !unit.has_category("INSIGNIFICANTUNIT") &&
           unit.has_category("SELECTABLE");
}

WorldBox mesh_world_box(const sim::BoneData& model, const sim::Vector3& position,
                        const sim::Quaternion& orientation, const sim::Vector3& scale) {
    const sim::MeshBounds& m = *model.mesh_bounds;
    const sim::Vector3 s{model.model_scale * scale.x, model.model_scale * scale.y,
                         model.model_scale * scale.z};
    constexpr f32 kFar = std::numeric_limits<f32>::max();
    WorldBox box{{kFar, kFar, kFar}, {-kFar, -kFar, -kFar}};
    for (int corner = 0; corner < 8; ++corner) {
        const sim::Vector3 local{((corner & 1) != 0 ? m.hi.x : m.lo.x) * s.x,
                                 ((corner & 2) != 0 ? m.hi.y : m.lo.y) * s.y,
                                 ((corner & 4) != 0 ? m.hi.z : m.lo.z) * s.z};
        const sim::Vector3 turned = sim::quat_rotate(orientation, local);
        const std::array<f32, 3> at{position.x + turned.x, position.y + turned.y,
                                    position.z + turned.z};
        for (size_t i = 0; i < 3; ++i) {
            box.lo[i] = std::min(box.lo[i], at[i]);
            box.hi[i] = std::max(box.hi[i], at[i]);
        }
    }
    return box;
}

bool in_view(const Frustum& view, const sim::Entity& e) {
    const sim::Vector3& p = e.position();
    const sim::BoneData* model = e.bone_data();
    if (!model || !model->mesh_bounds) {
        return view.is_sphere_visible(p.x, p.y, p.z, 0.0f);
    }
    const WorldBox box =
        mesh_world_box(*model, p, e.orientation(), {e.scale_x(), e.scale_y(), e.scale_z()});
    return view.is_box_visible(box.lo, box.hi);
}

sim::EntityId carrier_of(const sim::Entity& e) {
    if (e.parent_entity_id()) {
        return e.parent_entity_id();
    }
    return e.is_unit() ? static_cast<const sim::Unit&>(e).transport_id() : sim::EntityId();
}

bool inside_ground_quad(const std::array<sim::Vector3, 4>& q, f32 x, f32 z) {
    bool positive = false;
    bool negative = false;
    for (size_t i = 0; i < 4; ++i) {
        const sim::Vector3& a = q[i];
        const sim::Vector3& b = q[(i + 1) % 4];
        const f32 cross = (b.x - a.x) * (z - a.z) - (b.z - a.z) * (x - a.x);
        positive = positive || cross > 0;
        negative = negative || cross < 0;
    }
    return !(positive && negative);
}

std::optional<f32> ray_box_distance(const PickRay& ray, const sim::Vector3& centre,
                                    const sim::Quaternion& orient, const sim::Vector3& half) {
    // Into the box's own frame: turned back by its orientation.
    const sim::Quaternion back{-orient.x, -orient.y, -orient.z, orient.w};
    const sim::Vector3 o = sim::quat_rotate(
        back, {ray.origin.x - centre.x, ray.origin.y - centre.y, ray.origin.z - centre.z});
    const sim::Vector3 d = sim::quat_rotate(back, ray.dir);
    // The slabs: where the ray is inside each pair of faces.
    f32 t_in = -std::numeric_limits<f32>::max();
    f32 t_out = std::numeric_limits<f32>::max();
    const f32 os[3] = {o.x, o.y, o.z};
    const f32 ds[3] = {d.x, d.y, d.z};
    const f32 hs[3] = {half.x, half.y, half.z};
    for (int i = 0; i < 3; ++i) {
        if (std::abs(ds[i]) < 1e-8f) {
            if (std::abs(os[i]) > hs[i]) return std::nullopt; // parallel, outside
            continue;
        }
        f32 a = (-hs[i] - os[i]) / ds[i];
        f32 b = (hs[i] - os[i]) / ds[i];
        if (a > b) std::swap(a, b);
        t_in = std::max(t_in, a);
        t_out = std::min(t_out, b);
        if (t_in > t_out) return std::nullopt;
    }
    if (t_out < 0) return std::nullopt; // behind it
    return std::max(t_in, 0.0f);
}

bool solid_meets_box(const PickSolid& solid, const sim::Vector3& lo, const sim::Vector3& hi) {
    for (const sim::Vector3& n : solid.inward) {
        const f32 x = n.x >= 0 ? hi.x : lo.x;
        const f32 y = n.y >= 0 ? hi.y : lo.y;
        const f32 z = n.z >= 0 ? hi.z : lo.z;
        if (n.x * (x - solid.eye.x) + n.y * (y - solid.eye.y) + n.z * (z - solid.eye.z) < 0) {
            return false;
        }
    }
    return true;
}

std::optional<std::array<f32, 2>> screen_point(const std::array<f32, 16>& view_proj,
                                               const sim::Vector3& p, f32 width, f32 height) {
    // As the overlays project: clip = VP * p, and our projection's y runs
    // down the screen.
    const f32 cx = view_proj[0] * p.x + view_proj[4] * p.y + view_proj[8] * p.z + view_proj[12];
    const f32 cy = view_proj[1] * p.x + view_proj[5] * p.y + view_proj[9] * p.z + view_proj[13];
    const f32 cw = view_proj[3] * p.x + view_proj[7] * p.y + view_proj[11] * p.z + view_proj[15];
    if (cw <= 0.001f) return std::nullopt;
    return std::array<f32, 2>{(cx / cw + 1.0f) * 0.5f * width, (cy / cw + 1.0f) * 0.5f * height};
}

int drag_selection_priority(const sim::Unit& unit, bool faf_exe) {
    if (faf_exe && unit.is_being_built() && unit.has_category("LOWSELECTPRIO")) {
        return 6;
    }
    return unit.selection_priority();
}

std::vector<sim::EntityId>
highest_selection_priority(const std::vector<std::pair<sim::EntityId, int>>& units) {
    int best = std::numeric_limits<int>::max();
    for (const auto& unit : units) {
        best = std::min(best, unit.second);
    }
    std::vector<sim::EntityId> kept;
    for (const auto& [id, priority] : units) {
        if (priority == best) {
            kept.push_back(id);
        }
    }
    return kept;
}

void InputHandler::update(Renderer& renderer, sim::SimState& sim, f64 dt,
                          const std::function<bool()>& mouse_over_ui) {
    clock_ += dt;
    prune_selection(sim.entity_registry());
    f64 mx_d, my_d;
    renderer.ui_mouse_position(mx_d, my_d);
    f32 mx = static_cast<f32>(mx_d);
    f32 my = static_cast<f32>(my_d);
    measure_snap_radius(renderer, sim, mx, my);

    const bool lmb_raw = renderer.is_mouse_pressed(GLFW_MOUSE_BUTTON_LEFT);
    const bool rmb_raw = renderer.is_mouse_pressed(GLFW_MOUSE_BUTTON_RIGHT);

    // A press belongs to whatever was under the cursor when it began. One
    // that began over FA's panels is theirs until released: the world sees
    // the button as up throughout, so neither the press nor its release.
    const bool lmb_down = lmb_raw && !lmb_raw_prev_;
    const bool rmb_down = rmb_raw && !rmb_raw_prev_;
    const bool mouse_event = lmb_raw != lmb_raw_prev_ || rmb_raw != rmb_raw_prev_ ||
                             mx != mouse_at_[0] || my != mouse_at_[1];
    mouse_at_ = {mx, my};
    if (lmb_down || rmb_down) {
        const bool over_ui = mouse_over_ui && mouse_over_ui();
        if (lmb_down) lmb_on_ui_ = over_ui;
        if (rmb_down) rmb_on_ui_ = over_ui;
    }
    if (lmb_down && formation_) {
        cycle_formation();
        lmb_on_ui_ = true;
    }
    lmb_raw_prev_ = lmb_raw;
    rmb_raw_prev_ = rmb_raw;
    bool lmb = lmb_raw && !lmb_on_ui_;
    bool rmb = rmb_raw && !rmb_on_ui_;

    // --- Check if mouse is over minimap ---
    f32 map_w = 0, map_h = 0;
    if (sim.terrain()) {
        map_w = static_cast<f32>(sim.terrain()->map_width());
        map_h = static_cast<f32>(sim.terrain()->map_height());
    }

    // The minimap takes clicks where it was drawn: the C++ HUD's corner, or
    // FA's minimap window while that is shown.
    f32 mm_wx = 0, mm_wz = 0;
    bool on_minimap = renderer.minimap().hit_test(mx, my, renderer.ui_width(), renderer.ui_height(),
                                                  map_w, map_h, mm_wx, mm_wz);

    // FA's command mode (a build icon or order button picked in the UI)
    // turns a world click into that command.
    const CommandMode mode = mode_hooks_.current ? mode_hooks_.current() : CommandMode{};
    const bool mode_active = mode.mode == "build" || mode.mode == "order";
    // While the pointer is pinned (a spin's or a middle drag's scrub), what
    // is under it stays as it was (CUIWorldView skips UpdateSelection)
    const bool scrubbing = renderer.mouse_scrubbing();
    if (!scrubbing) {
        cursor_world_.reset();
        cursor_ray_.reset();
        hovered_ = {};
        hovered_command_ = 0;
    }
    camera_zoom_ = renderer.camera().zoom();
    const bool in_view = !(mouse_over_ui && mouse_over_ui());
    if (!scrubbing && !on_minimap && in_view) {
        f32 wx = 0;
        f32 wz = 0;
        if (world_at(renderer, sim, mx, my, wx, wz)) {
            cursor_world_ = std::array<f32, 2>{wx, wz};
            // The ray the cursor is on, for picking units where they are
            // drawn (an aircraft where it flies).
            const SceneView v = renderer.ui_view_at(mx, my);
            set_cursor_view(*v.camera, v.w, v.h, mx - v.x, my - v.y, wx, wz);
            if (!dragging_) {
                hovered_ = unit_under(sim, wx, wz);
            }
        }
        // Shown as the renderer draws it: not while the UI holds the keys
        const bool graph_shown =
            !renderer.ui_keys_blocked() && (renderer.is_key_pressed(GLFW_KEY_LEFT_SHIFT) ||
                                            renderer.is_key_pressed(GLFW_KEY_RIGHT_SHIFT));
        if (graph_shown && !dragging_ && !order_drag_) {
            const SceneView v = renderer.ui_view_at(mx, my);
            hovered_command_ = waypoint_under_cursor(
                waypoints_on_screen(command_graph_nodes(), *v.camera, v.w, v.h), mx - v.x,
                my - v.y);
        }
    }

    if (order_drag_) {
        hovered_command_ = order_drag_->command_id;
    }
    if (mouse_event && (in_view || in_view_)) {
        world_mouse_event(sim, mode, mx, my);
    }
    in_view_ = in_view;
    if (dropped_) {
        dropped_for_ += dt;
        const auto node = graph_node(dropped_->command_id);
        if (!node || dropped_for_ > 1.0 || std::abs(node->position.x - dropped_from_.x) > 0.01f ||
            std::abs(node->position.z - dropped_from_.z) > 0.01f) {
            dropped_.reset();
        }
    }

    // --- Left mouse: selection, or the minimap ---
    // A press that begins on the minimap is the minimap's until released: it
    // moves the camera while over the map and never selects or drags a box.
    if (lmb && !lmb_was_pressed_) {
        lmb_on_minimap_ = on_minimap && map_w > 0;
        drag_start_x_ = mx;
        drag_start_y_ = my;
        dragging_ = false;
        // In build mode a press starts a line, a click being one of no length
        f32 wx = 0;
        f32 wz = 0;
        build_line_ = std::nullopt;
        if (mode.mode == "build" && !lmb_on_minimap_ && world_at(renderer, sim, mx, my, wx, wz)) {
            build_line_ = std::array<f32, 4>{wx, wz, wx, wz};
            line_drag_build_ = mode.drag_build;
            line_spacing_ = mode.drag_spacing;
        }
        if (mode.mode.empty() && !lmb_on_minimap_ && begin_order_drag(hovered_command_) &&
            mode_hooks_.drag_begin) {
            mode_hooks_.drag_begin();
        }
    }

    if (lmb && order_drag_) {
        const f32 dx = mx - drag_start_x_;
        const f32 dy = my - drag_start_y_;
        if ((order_drag_moved_ || dx * dx + dy * dy > DRAG_THRESHOLD * DRAG_THRESHOLD) &&
            cursor_world_) {
            drag_order_to(sim, (*cursor_world_)[0], (*cursor_world_)[1]);
        }
    } else if (lmb && build_line_) {
        f32 wx = 0;
        f32 wz = 0;
        if (mode.drag_build && world_at(renderer, sim, mx, my, wx, wz)) {
            (*build_line_)[2] = wx;
            (*build_line_)[3] = wz;
        }
    } else if (lmb && lmb_on_minimap_) {
        if (on_minimap) renderer.camera().set_target(mm_wx, mm_wz);
    } else if (lmb && lmb_was_pressed_) {
        // Held down — check for drag
        f32 dx = mx - drag_start_x_;
        f32 dy = my - drag_start_y_;
        if (!dragging_ && (dx * dx + dy * dy) > DRAG_THRESHOLD * DRAG_THRESHOLD) {
            dragging_ = true;
        }
        if (dragging_) {
            drag_end_x_ = mx;
            drag_end_y_ = my;

            // Update world-space drag rect
            world_at(renderer, sim, drag_start_x_, drag_start_y_, drag_world_x0_, drag_world_z0_);
            world_at(renderer, sim, drag_end_x_, drag_end_y_, drag_world_x1_, drag_world_z1_);
            const std::array<std::array<f32, 2>, 4> screen = {{{drag_start_x_, drag_start_y_},
                                                               {drag_end_x_, drag_start_y_},
                                                               {drag_end_x_, drag_end_y_},
                                                               {drag_start_x_, drag_end_y_}}};
            for (size_t i = 0; i < 4; ++i) {
                f32 wx = 0;
                f32 wz = 0;
                world_at(renderer, sim, screen[i][0], screen[i][1], wx, wz);
                const f32 wy = sim.terrain() ? sim.terrain()->get_surface_height(wx, wz) : 0.0f;
                drag_quad_[i] = {wx, wy, wz};
            }
        }
    }

    if (!lmb && lmb_was_pressed_) {
        // Left button just released
        if (order_drag_) {
            const u32 command = order_drag_->command_id;
            f32 wx = 0;
            f32 wz = 0;
            if (world_at(renderer, sim, mx, my, wx, wz)) {
                release_order_drag(sim, wx, wz);
            }
            order_drag_.reset();
            if (mode_hooks_.drag_end) {
                mode_hooks_.drag_end(command, mx, my);
            }
        } else if (build_line_) {
            const bool shift = renderer.is_key_pressed(GLFW_KEY_LEFT_SHIFT) ||
                               renderer.is_key_pressed(GLFW_KEY_RIGHT_SHIFT);
            const auto line = *build_line_;
            build_line_ = std::nullopt;
            if (mode.mode == "build") {
                for (const auto& issued :
                     build_line(sim, mode, line[0], line[1], line[2], line[3], shift)) {
                    if (mode_hooks_.issued) {
                        mode_hooks_.issued(issued);
                    }
                }
            }
        } else if (lmb_on_minimap_) {
            lmb_on_minimap_ = false; // the minimap's press: nothing more to do
        } else if (dragging_) {
            handle_drag_select(renderer, sim);
            dragging_ = false;
        } else if (!on_minimap && mode_active) {
            f32 wx, wz;
            const bool shift = renderer.is_key_pressed(GLFW_KEY_LEFT_SHIFT) ||
                               renderer.is_key_pressed(GLFW_KEY_RIGHT_SHIFT);
            const bool ctrl = renderer.is_key_pressed(GLFW_KEY_LEFT_CONTROL) ||
                              renderer.is_key_pressed(GLFW_KEY_RIGHT_CONTROL);
            if (world_at(renderer, sim, mx, my, wx, wz)) {
                if (auto issued = click_in_command_mode(sim, mode, wx, wz, shift, ctrl);
                    issued && mode_hooks_.issued) {
                    mode_hooks_.issued(*issued);
                }
            }
        } else if (!on_minimap) {
            // A second click soon after and close by is a double-click, not a
            // third (Windows' rule: the click after a double-click is single).
            const bool double_click = !last_click_double_ && last_click_time_ >= 0.0 &&
                                      clock_ - last_click_time_ <= kDoubleClickSeconds &&
                                      std::abs(mx - last_click_x_) <= kDoubleClickPixels &&
                                      std::abs(my - last_click_y_) <= kDoubleClickPixels;
            f32 wx = 0;
            f32 wz = 0;
            if (world_at(renderer, sim, mx, my, wx, wz)) {
                const bool shift = renderer.is_key_pressed(GLFW_KEY_LEFT_SHIFT) ||
                                   renderer.is_key_pressed(GLFW_KEY_RIGHT_SHIFT);
                const bool ctrl = renderer.is_key_pressed(GLFW_KEY_LEFT_CONTROL) ||
                                  renderer.is_key_pressed(GLFW_KEY_RIGHT_CONTROL);
                const SceneView v = renderer.ui_view_at(mx, my);
                world_click(sim, wx, wz, shift, ctrl, double_click,
                            v.camera->view_proj(v.h > 0 ? v.w / v.h : 1.0f));
            }
            last_click_double_ = double_click;
            last_click_time_ = clock_;
            last_click_x_ = mx;
            last_click_y_ = my;
        }
    }

    lmb_was_pressed_ = lmb;

    // --- Right mouse: commands (also works on minimap) ---
    const bool shift_held = renderer.is_key_pressed(GLFW_KEY_LEFT_SHIFT) ||
                            renderer.is_key_pressed(GLFW_KEY_RIGHT_SHIFT);
    const bool ctrl_held = renderer.is_key_pressed(GLFW_KEY_LEFT_CONTROL) ||
                           renderer.is_key_pressed(GLFW_KEY_RIGHT_CONTROL);
    if (!rmb && rmb_was_pressed_) {
        if (rmb_removes_) {
            rmb_removes_ = false;
            if (removes_order(hovered_command_, shift_held, ctrl_held)) {
                remove_order(sim, hovered_command_);
            }
        } else {
            // A plain right-click's orders, as a command mode's: reported to
            // commandmode.OnCommandIssued, which draws the move marker.
            for (const auto& issued : right_release(sim)) {
                if (mode_hooks_.issued) mode_hooks_.issued(issued);
            }
        }
    }
    if (rmb && rmb_was_pressed_) {
        right_drag(cursor_world_, dt);
    }
    if (rmb && !rmb_was_pressed_) {
        if (!mode_active && removes_order(hovered_command_, shift_held, ctrl_held)) {
            rmb_removes_ = true;
        } else if (on_minimap && map_w > 0 && !selected_.empty()) {
            // Right-click on minimap: issue move to minimap position
            f32 wy = 0;
            if (sim.terrain())
                wy = sim.terrain()->get_surface_height(mm_wx, mm_wz);

            bool shift = renderer.is_key_pressed(GLFW_KEY_LEFT_SHIFT) ||
                         renderer.is_key_pressed(GLFW_KEY_RIGHT_SHIFT);
            sim::UnitCommand cmd;
            cmd.type = sim::CommandType::Move;
            cmd.target_pos = {mm_wx, wy, mm_wz};
            std::vector<sim::EntityId> ids;
            for (sim::EntityId uid : selected_) {
                auto* e = sim.entity_registry().find(uid);
                if (!e || !e->is_unit() || e->destroyed()) continue;
                ids.push_back(uid);
            }
            // Player-issued order: routed so it applies in a beat (and a
            // networked match broadcasts it).
            sim.set_human_input_active(true);
            sim.route_player_command(ids, cmd, !shift); // shift-click queues, no clear
            sim.set_human_input_active(false);
            spdlog::debug("Minimap move: {} units to ({:.0f},{:.0f})",
                          selected_.size(), mm_wx, mm_wz);
        } else if (mode_active) {
            // Right-click leaves the command mode, as in FA.
            if (mode_hooks_.cancel) mode_hooks_.cancel();
        } else if (!selected_.empty() && cursor_world_) {
            right_press(sim, (*cursor_world_)[0], (*cursor_world_)[1], shift_held, ctrl_held);
        }
    }
    rmb_was_pressed_ = rmb;
}

std::vector<CommandGraphNode> InputHandler::command_graph_nodes() const {
    static const CommandGraphStyle kStyle;
    return renderer::command_graph_nodes(command_graph_paths(
        view_, selected_.empty() ? nullptr : &selected_, player_army_,
        [](sim::CommandType type) { return command_graph_key(type).empty() ? nullptr : &kStyle; }));
}

std::optional<CommandGraphNode> InputHandler::graph_node(u32 command_id) const {
    if (command_id == 0) {
        return std::nullopt;
    }
    for (CommandGraphNode& node : command_graph_nodes()) {
        if (node.order.command_id == command_id) {
            return std::move(node);
        }
    }
    return std::nullopt;
}

std::vector<sim::EntityId> InputHandler::own_units(sim::SimState& sim,
                                                   const std::vector<sim::EntityId>& ids) const {
    std::vector<sim::EntityId> own;
    for (sim::EntityId id : ids) {
        const sim::Entity* e = sim.entity_registry().find(id);
        if (e && !e->destroyed() && e->army() == player_army_) {
            own.push_back(id);
        }
    }
    return own;
}

// CWldSession::ProcessCommandDrag
OrderDrag InputHandler::order_drop(sim::SimState& sim, const CommandGraphNode& node, f32 wx, f32 wz,
                                   bool released, sim::EntityId& target) const {
    OrderDrag drop;
    drop.command_id = node.order.command_id;
    drop.at = {wx, sim.terrain() ? sim.terrain()->get_surface_height(wx, wz) : 0.0f, wz};
    target = {};
    if (node.order.target_id) {
        if (!released) {
            return drop;
        }
        const sim::Entity* old = sim.entity_registry().find(node.order.target_id);
        f32 best = std::numeric_limits<f32>::max();
        sim.entity_registry().for_each([&](const sim::Entity& e) {
            if (!old || e.destroyed() || e.is_unit() != old->is_unit() || e.army() != old->army() ||
                (!e.is_unit() && !targetable_prop(e)) || !shown(e) ||
                std::find(node.units.begin(), node.units.end(), e.entity_id()) !=
                    node.units.end()) {
                return;
            }
            const f32 d = std::hypot(e.position().x - wx, e.position().z - wz);
            if (d < best || (d == best && e.entity_id() < target)) {
                best = d;
                target = e.entity_id();
            }
        });
        drop.valid = static_cast<bool>(target);
        return drop;
    }
    if (node.order.type == sim::CommandType::BuildMobile && mode_hooks_.can_place) {
        const std::string& bp = node.order.blueprint_id;
        mode_hooks_.can_place(player_army_, bp, wx, wz, drop.command_id);
        const auto& rules = sim.placement_rules(bp, [] { return sim::PlacementRules{}; });
        sim::snap_structure_center(drop.at.x, drop.at.z, rules.size_x, rules.size_z);
        drop.valid = mode_hooks_.can_place(player_army_, bp, drop.at.x, drop.at.z, drop.command_id);
    }
    return drop;
}

bool InputHandler::may_move_order_to(const sim::SimState& sim, sim::CommandType type,
                                     sim::EntityId target, const sim::Vector3& at) const {
    const sim::Entity* e = target ? sim.entity_registry().find(target) : nullptr;
    if (sim.outside_no_rush(player_army_, e ? e->position() : at)) {
        return false;
    }
    if (type != sim::CommandType::TransportLoad && type != sim::CommandType::WaitForFerry) {
        return true;
    }
    return e && e->is_unit() &&
           (static_cast<const sim::Unit*>(e)->has_category("FERRYBEACON") ||
            static_cast<const sim::Unit*>(e)->has_category("TRANSPORTATION") ||
            static_cast<const sim::Unit*>(e)->has_category("AIRSTAGINGPLATFORM"));
}

bool InputHandler::begin_order_drag(u32 command_id) {
    if (command_id == 0 || player_army_ < 0) {
        return false;
    }
    order_drag_ = OrderDrag{command_id, {}, true, true};
    order_drag_moved_ = false;
    dropped_.reset();
    return true;
}

void InputHandler::drag_order_to(sim::SimState& sim, f32 wx, f32 wz) {
    if (!order_drag_) {
        return;
    }
    const auto node = graph_node(order_drag_->command_id);
    if (!node) {
        order_drag_.reset();
        return;
    }
    sim::EntityId target{};
    order_drag_ = order_drop(sim, *node, wx, wz, false, target);
    order_drag_moved_ = true;
}

std::optional<sim::SimCallbackEntry> InputHandler::release_order_drag(sim::SimState& sim, f32 wx,
                                                                      f32 wz) {
    if (!order_drag_) {
        return std::nullopt;
    }
    const u32 command = order_drag_->command_id;
    const bool moved = order_drag_moved_;
    order_drag_.reset();
    const auto node = graph_node(command);
    if (!moved || !node) {
        return std::nullopt;
    }
    sim::EntityId target{};
    OrderDrag drop = order_drop(sim, *node, wx, wz, true, target);
    if (!drop.valid || !may_move_order_to(sim, node->order.type, target, drop.at)) {
        return std::nullopt;
    }
    sim::SimCallbackEntry cb;
    cb.unit_ids = own_units(sim, node->units);
    if (cb.unit_ids.empty()) {
        return std::nullopt;
    }
    cb.func_name = sim::kSetCommandTargetCallback;
    cb.args["Command"] = static_cast<f64>(command);
    if (target) {
        cb.args["Target"] = static_cast<f64>(session_id(sim, target).key());
        drop.at = sim.entity_registry().find(target)->position();
    } else {
        cb.args["X"] = static_cast<f64>(drop.at.x);
        cb.args["Y"] = static_cast<f64>(drop.at.y);
        cb.args["Z"] = static_cast<f64>(drop.at.z);
    }
    sim.submit_callback(cb);
    drop.held = false;
    dropped_ = drop;
    dropped_from_ = node->position;
    dropped_for_ = 0;
    return cb;
}

std::optional<OrderDrag> InputHandler::order_drag() const {
    if (order_drag_ && order_drag_moved_) {
        return order_drag_;
    }
    return dropped_;
}

std::optional<sim::SimCallbackEntry> InputHandler::remove_order(sim::SimState& sim,
                                                                u32 command_id) {
    const auto node = graph_node(command_id);
    if (!node || player_army_ < 0) {
        return std::nullopt;
    }
    sim::SimCallbackEntry cb;
    cb.unit_ids = own_units(sim, node->units);
    if (cb.unit_ids.empty()) {
        return std::nullopt;
    }
    cb.func_name = sim::kRemoveCommandCallback;
    cb.args["Command"] = static_cast<f64>(command_id);
    sim.submit_callback(cb);
    return cb;
}

std::vector<u32> InputHandler::moves_to_patrol(sim::SimState& sim, u32 hovered) const {
    const sim::WorldSnapshot* cur = view_.cur();
    if (hovered == 0 || player_army_ < 0 || !cur) {
        return {};
    }
    std::vector<sim::EntityId> ids(selected_.begin(), selected_.end());
    std::sort(ids.begin(), ids.end());
    std::vector<u32> moves;
    for (const sim::EntityId id : ids) {
        const sim::Entity* e = sim.entity_registry().find(id);
        const sim::EntityRecord* record = cur->find(id);
        if (!e || e->destroyed() || !e->is_unit() || !record) {
            continue;
        }
        if (static_cast<const sim::Unit*>(e)->has_category("POD")) {
            return {};
        }
        const auto orders = cur->orders_of(*record);
        const auto at = std::find_if(orders.begin(), orders.end(),
                                     [&](const auto& c) { return c.command_id == hovered; });
        if (orders.size() <= 1 || orders.back().command_id == hovered || at == orders.end()) {
            return {};
        }
        if (std::any_of(orders.begin(), orders.end(),
                        [](const auto& c) { return c.type != sim::CommandType::Move; })) {
            return {};
        }
        for (auto it = at; it != orders.end(); ++it) {
            if (it->command_id != 0 &&
                std::find(moves.begin(), moves.end(), it->command_id) == moves.end()) {
                moves.push_back(it->command_id);
            }
        }
    }
    return moves;
}

std::vector<sim::SimCallbackEntry> InputHandler::restart_as_patrol(sim::SimState& sim,
                                                                   u32 hovered) {
    std::vector<sim::SimCallbackEntry> sent;
    for (const u32 command : moves_to_patrol(sim, hovered)) {
        const auto node = graph_node(command);
        if (!node) {
            continue;
        }
        sim::SimCallbackEntry cb;
        cb.unit_ids = own_units(sim, node->units);
        if (cb.unit_ids.empty()) {
            continue;
        }
        cb.func_name = sim::kSetCommandTypeCallback;
        cb.args["Command"] = static_cast<f64>(command);
        cb.args["Type"] = static_cast<f64>(sim::CommandType::Patrol);
        sim.submit_callback(cb);
        sent.push_back(std::move(cb));
    }
    return sent;
}

void InputHandler::world_mouse_event(sim::SimState& sim, const CommandMode& mode, f32 mx, f32 my) {
    mouse_at_ = {mx, my};
    converts_to_patrol_ = !moves_to_patrol(sim, hovered_command_).empty();
    if (converts_to_patrol_) {
        if (mode_hooks_.start_cursor_text) {
            mode_hooks_.start_cursor_text(
                mx, my,
                mode.mode == "order" ? "<LOC Engine0009>Left-click to convert moves into patrol"
                                     : "<LOC Engine0010>Right-click to convert moves into patrol",
                "ffffffff", -1.0f, false);
        }
    } else if (mode_hooks_.stop_cursor_text) {
        mode_hooks_.stop_cursor_text();
    }
}

bool InputHandler::patrol_click(sim::SimState& sim) {
    if (!converts_to_patrol_) {
        return false;
    }
    initiate_patrol(sim, hovered_command_, mouse_at_);
    return true;
}

void InputHandler::initiate_patrol(sim::SimState& sim, u32 command,
                                   const std::array<f32, 2>& text_at) {
    restart_as_patrol(sim, command);
    if (mode_hooks_.start_cursor_text) {
        mode_hooks_.start_cursor_text(text_at[0], text_at[1],
                                      "<LOC Engine0012>Patrol Initiated to location!", "ff00ff00",
                                      3.0f, true);
    }
}

bool InputHandler::world_at(const Renderer& renderer, const sim::SimState& sim, f32 mx, f32 my,
                            f32& wx, f32& wz) {
    // Where the cursor's ray meets the ground, or the water over it (M217a):
    // clicks had met the plane y = 0, short of the cursor on high ground.
    f32 wy = 0.0f;
    return pick_ground_in(renderer.ui_views(), mx, my, sim.terrain(), wx, wy, wz);
}

void InputHandler::snap_to_deposit(const sim::SimState& sim, const CommandMode& mode, f32& x,
                                   f32& z) const {
    if (mode.mode != "build") {
        return;
    }
    if (const auto at = sim::deposit_snap(sim.resource_deposits(), mode.deposit, x, z,
                                          mode.footprint_x, mode.footprint_z, snap_radius_)) {
        x = at->first;
        z = at->second;
    }
}

bool InputHandler::snaps_to_deposit(const sim::SimState& sim, const CommandMode& mode) const {
    // FAF's patched exe drops Moho's no-snap rule for a template whose lead
    // goes on a mass deposit; a hydrocarbon's still doesn't snap
    // (FA-Binary-Patches hooks/BuildTemplateSnap.cpp)
    return !placing_template(mode) ||
           (sim.faf_exe() && mode.deposit == sim::PlacementRules::Deposit::Mass);
}

void InputHandler::measure_snap_radius(const Renderer& renderer, const sim::SimState& sim, f32 mx,
                                       f32 my) {
    f32 wx = 0;
    f32 wz = 0;
    const SceneView v = renderer.ui_view_at(mx, my);
    const f32 width = v.w;
    if (width <= 0 || !world_at(renderer, sim, mx, my, wx, wz)) {
        return;
    }
    const Camera& camera = *v.camera;
    f32 ex = 0;
    f32 ey = 0;
    f32 ez = 0;
    camera.eye_position(ex, ey, ez);
    const f32 wy = sim.terrain() ? sim.terrain()->get_terrain_height(wx, wz) : 0.0f;
    const f32 dist =
        std::sqrt((wx - ex) * (wx - ex) + (wy - ey) * (wy - ey) + (wz - ez) * (wz - ez));
    snap_radius_ = sim::extract_snap_radius(2.0f * dist * std::tan(camera.fov() * 0.5f) / width);
}

void InputHandler::left_click_at(sim::SimState& sim, f32 wx, f32 wz, bool shift, bool ctrl) {
    const sim::EntityId picked = unit_under(sim, wx, wz, true);

    if (picked && ctrl) {
        select_blueprint_of(sim, picked, shift);
        return;
    }

    if (!shift && !ctrl) {
        selected_.clear();
    }

    if (picked) {
        if (shift && selected_.count(picked))
            selected_.erase(picked);
        else
            selected_.insert(picked);
    }

    selection_event_ = true;
    spdlog::debug("Selection: {} units (click at world {:.0f},{:.0f})",
                  selected_.size(), wx, wz);
}

void InputHandler::select_blueprint_of(sim::SimState& sim, sim::EntityId picked, bool shift) {
    const sim::Entity* hovered = sim.entity_registry().find(picked);
    if (!hovered || !hovered->is_unit()) {
        return;
    }
    const std::string blueprint = static_cast<const sim::Unit&>(*hovered).blueprint_id();
    const auto of_blueprint = [&](sim::EntityId id) {
        const sim::Entity* e = sim.entity_registry().find(id);
        return e && e->is_unit() && static_cast<const sim::Unit&>(*e).blueprint_id() == blueprint;
    };
    selection_event_ = true;
    if (shift && selected_.count(picked)) {
        std::erase_if(selected_, of_blueprint);
        return;
    }
    if (!shift) {
        selected_.clear();
    }
    sim.entity_registry().for_each_unit([&](const sim::Entity& e) {
        if (e.destroyed() || e.army() != player_army_ || !selectable(e)) {
            return;
        }
        const auto& unit = static_cast<const sim::Unit&>(e);
        if (unit.blueprint_id() == blueprint && !unit.is_being_built()) {
            selected_.insert(e.entity_id());
        }
    });
}

void InputHandler::prune_selection(const sim::EntityRegistry& registry) {
    std::erase_if(selected_, [&](sim::EntityId id) {
        const sim::Entity* e = registry.find(id);
        if (!e || e->destroyed()) {
            return true;
        }
        if (!e->is_unit()) {
            return false;
        }
        const auto& unit = static_cast<const sim::Unit&>(*e);
        return aboard(unit) || unit.is_dying();
    });
    std::unordered_map<sim::EntityId, u32> requests;
    for (const sim::EntityId id : selected_) {
        const sim::Entity* e = registry.find(id);
        if (!e) {
            continue;
        }
        const u32 count = e->ui_refresh_requests();
        if (const auto seen = refresh_requests_.find(id);
            seen != refresh_requests_.end() && seen->second != count) {
            selection_event_ = true;
        }
        requests.emplace(id, count);
    }
    refresh_requests_ = std::move(requests);
}

void InputHandler::world_click(sim::SimState& sim, f32 wx, f32 wz, bool shift, bool ctrl,
                               bool double_click, const std::array<f32, 16>& view_proj) {
    // A double-click's second press is no click of its own: Moho's world view
    // gets a ButtonDClick in its place, and it only adds the clicked unit's
    // like in view (with Shift held too: the first click's toggle stands).
    if (double_click) select_similar_in_view(sim, wx, wz, view_proj);
    else left_click_at(sim, wx, wz, shift, ctrl);
}

void InputHandler::select_similar_in_view(sim::SimState& sim, f32 wx, f32 wz,
                                          const std::array<f32, 16>& view_proj) {
    const sim::EntityId picked = unit_under(sim, wx, wz, true);
    const sim::Entity* hovered = picked ? sim.entity_registry().find(picked) : nullptr;
    if (!hovered || !hovered->is_unit() || hovered->army() != player_army_) return;
    const auto& unit = static_cast<const sim::Unit&>(*hovered);
    // Not a wall's, but on FAF's data: its patched exe drops the check
    // (FA-Binary-Patches hooks/WallSelection.cpp), selecting the walls of
    // the type in view
    if (unit.has_category("WALL") && !sim.faf_exe()) return;
    const std::string& blueprint = unit.blueprint_id();
    const auto in_view = [&](const sim::Vector3& p) {
        // Column-major: clip = view_proj * (p, 1); in the frustum with
        // |x|, |y| <= w and 0 <= z <= w (Vulkan's depth).
        const auto& m = view_proj;
        const f32 x = m[0] * p.x + m[4] * p.y + m[8] * p.z + m[12];
        const f32 y = m[1] * p.x + m[5] * p.y + m[9] * p.z + m[13];
        const f32 z = m[2] * p.x + m[6] * p.y + m[10] * p.z + m[14];
        const f32 w = m[3] * p.x + m[7] * p.y + m[11] * p.z + m[15];
        return w > 0.0f && std::abs(x) <= w && std::abs(y) <= w && z >= 0.0f && z <= w;
    };
    sim.entity_registry().for_each_unit([&](const sim::Entity& e) {
        if (e.entity_id() == picked || e.army() != player_army_ || !selectable(e)) return;
        const auto& other = static_cast<const sim::Unit&>(e);
        if (other.blueprint_id() != blueprint || other.has_unit_state("BeingUpgraded")) return;
        if (!in_view(view_.position(e))) return;
        selected_.insert(e.entity_id());
    });
    selection_event_ = true;
}

void InputHandler::handle_drag_select(Renderer& renderer,
                                      sim::SimState& sim) {
    const bool shift = renderer.is_key_pressed(GLFW_KEY_LEFT_SHIFT) ||
                       renderer.is_key_pressed(GLFW_KEY_RIGHT_SHIFT);
    const SceneView v = renderer.ui_view_at(drag_start_x_, drag_start_y_);
    select_in_box(sim, v.camera->view_proj(v.h > 0 ? v.w / v.h : 1.0f), v.w, v.h,
                  drag_start_x_ - v.x, drag_start_y_ - v.y, drag_end_x_ - v.x, drag_end_y_ - v.y,
                  shift);
}

void InputHandler::select_in_box(sim::SimState& sim, const std::array<f32, 16>& view_proj,
                                 f32 width, f32 height, f32 x0, f32 y0, f32 x1, f32 y1,
                                 bool shift) {
    if (!shift) {
        selected_.clear();
    }
    const f32 sx0 = std::min(x0, x1);
    const f32 sx1 = std::max(x0, x1);
    const f32 sy0 = std::min(y0, y1);
    const f32 sy1 = std::max(y0, y1);
    using Plane = std::array<f32, 4>;
    const auto row = [&](int i) {
        return Plane{view_proj[i], view_proj[4 + i], view_proj[8 + i], view_proj[12 + i]};
    };
    const auto mix = [](f32 a, const Plane& p, f32 b, const Plane& q) {
        return Plane{a * p[0] + b * q[0], a * p[1] + b * q[1], a * p[2] + b * q[2],
                     a * p[3] + b * q[3]};
    };
    const Plane cx = row(0);
    const Plane cy = row(1);
    const Plane cz = row(2);
    const Plane cw = row(3);
    const std::array<Plane, 6> inward = {mix(1.0f, cx, 1.0f - 2.0f * sx0 / width, cw),
                                         mix(-1.0f, cx, 2.0f * sx1 / width - 1.0f, cw),
                                         mix(1.0f, cy, 1.0f - 2.0f * sy0 / height, cw),
                                         mix(-1.0f, cy, 2.0f * sy1 / height - 1.0f, cw),
                                         mix(1.0f, cz, 0.0f, cw),
                                         mix(-1.0f, cz, 1.0f, cw)};
    const auto meets = [&](const sim::Vector3& centre, const std::array<sim::Vector3, 3>& half) {
        for (const Plane& p : inward) {
            f32 reach = p[0] * centre.x + p[1] * centre.y + p[2] * centre.z + p[3];
            for (const sim::Vector3& h : half) {
                reach += std::abs(p[0] * h.x + p[1] * h.y + p[2] * h.z);
            }
            if (reach < 0.0f) {
                return false;
            }
        }
        return true;
    };
    std::vector<std::pair<sim::EntityId, int>> boxed;
    sim.entity_registry().for_each_unit([&](const sim::Entity& e) {
        if (e.army() != player_army_ || !selectable(e)) {
            return;
        }
        const auto& unit = static_cast<const sim::Unit&>(e);
        if (!shift && !unit.is_mobile() && unit.has_unit_state("BeingUpgraded")) {
            return;
        }
        const auto [lo, hi] = mesh_box(unit);
        const sim::Vector3 pos = view_.position(e);
        const sim::Quaternion orient = view_.orientation(e);
        const sim::Vector3 mid = sim::quat_rotate(
            orient, {(lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f, (lo.z + hi.z) * 0.5f});
        const sim::Vector3 centre{pos.x + mid.x, pos.y + mid.y, pos.z + mid.z};
        std::array<sim::Vector3, 3> half = {
            sim::quat_rotate(orient, {(hi.x - lo.x) * 0.5f, 0.0f, 0.0f}),
            sim::quat_rotate(orient, {0.0f, (hi.y - lo.y) * 0.5f, 0.0f}),
            sim::quat_rotate(orient, {0.0f, 0.0f, (hi.z - lo.z) * 0.5f})};
        const sim::Vector3 aabb{std::abs(half[0].x) + std::abs(half[1].x) + std::abs(half[2].x),
                                std::abs(half[0].y) + std::abs(half[1].y) + std::abs(half[2].y),
                                std::abs(half[0].z) + std::abs(half[1].z) + std::abs(half[2].z)};
        if (!meets(centre, {{{aabb.x, 0.0f, 0.0f}, {0.0f, aabb.y, 0.0f}, {0.0f, 0.0f, aabb.z}}})) {
            return;
        }
        if (!shift) {
            const PickBlueprint pick = mode_hooks_.pick_blueprint
                                           ? mode_hooks_.pick_blueprint(unit.blueprint_id())
                                           : PickBlueprint{};
            const std::array<f32, 3> scale = {pick.mesh_scale_x, pick.mesh_scale_y,
                                              pick.mesh_scale_z};
            for (size_t i = 0; i < 3; ++i) {
                half[i] = {half[i].x * scale[i], half[i].y * scale[i], half[i].z * scale[i]};
            }
            if (!meets(centre, half)) {
                return;
            }
        }
        boxed.emplace_back(e.entity_id(), drag_selection_priority(unit, sim.faf_exe()));
    });
    if (shift) {
        const bool all_selected = std::all_of(boxed.begin(), boxed.end(), [&](const auto& unit) {
            return selected_.count(unit.first) > 0;
        });
        for (const auto& unit : boxed) {
            if (all_selected) {
                selected_.erase(unit.first);
            } else {
                selected_.insert(unit.first);
            }
        }
    } else {
        for (sim::EntityId id : highest_selection_priority(boxed)) {
            selected_.insert(id);
        }
    }

    selection_event_ = true;
    spdlog::debug("Drag select: {} units in ({:.0f},{:.0f})-({:.0f},{:.0f})", selected_.size(), sx0,
                  sy0, sx1, sy1);
}

std::vector<std::pair<sim::UnitCommand, std::vector<sim::EntityId>>>
InputHandler::right_click_orders(sim::SimState& sim, f32 wx, f32 wz, bool* invalid) const {
    auto& registry = sim.entity_registry();
    const sim::ArmyBrain* me = sim.get_army(player_army_);
    const auto allied = [&](i32 army) {
        return army == player_army_ || (me && army >= 0 && me->is_ally(army));
    };
    const auto live = [&](sim::EntityId id) -> sim::Entity* {
        sim::Entity* e = registry.find(id);
        return e && !e->destroyed() ? e : nullptr;
    };
    enum class On : u8 { Ground, Enemy, Ally, Wreck };
    On on = On::Ground;
    sim::EntityId target{};
    const sim::EntityId under = unit_under(sim, wx, wz);
    const sim::ReconBlip* fake = under && !live(under) ? sim.find_blip(under) : nullptr;
    const sim::Entity* t = live(fake ? fake->source : under);
    if (t && t->army() >= 0) {
        target = under;
        on = allied(t->army()) ? On::Ally : On::Enemy;
    } else {
        target = prop_under(sim, wx, wz);
        t = target ? live(target) : nullptr;
        if (target) {
            on = On::Wreck;
        }
    }

    const f32 wy = sim.terrain() ? sim.terrain()->get_surface_height(wx, wz) : 0.0f;
    const auto* tu = t && t->is_unit() ? static_cast<const sim::Unit*>(t) : nullptr;
    const bool hits =
        on == On::Enemy && tu &&
        std::any_of(selected_.begin(), selected_.end(), [&](sim::EntityId id) {
            const sim::Entity* e = live(id);
            return e && e->is_unit() &&
                   sim::can_attack_target(static_cast<const sim::Unit&>(*e), *tu, true);
        });
    const auto selection_has = [&](const char* cap) {
        return std::any_of(selected_.begin(), selected_.end(), [&](sim::EntityId id) {
            const sim::Entity* e = live(id);
            return e && e->is_unit() && static_cast<const sim::Unit&>(*e).has_command_cap(cap);
        });
    };
    std::optional<sim::CommandType> mode;
    if (on == On::Enemy) {
        if (hits && selection_has("RULEUCC_Attack")) {
            mode = sim::CommandType::Attack;
        } else if (tu && capture_target(*tu) && selection_has("RULEUCC_Capture")) {
            mode = sim::CommandType::Capture;
        } else if (tu && !tu->attached() && sim::reclaim_target_valid(*tu) &&
                   selection_has("RULEUCC_Reclaim")) {
            mode = sim::CommandType::Reclaim;
        } else if (selection_has("RULEUCC_Attack")) {
            if (invalid) {
                *invalid = true;
            }
            return {};
        }
    } else if (on == On::Wreck && t && selection_has("RULEUCC_Reclaim")) {
        mode = sim::CommandType::Reclaim;
    } else if (on == On::Ally && tu) {
        mode = friendly_mode(sim, selected_, player_army_, *tu);
    }

    std::vector<sim::EntityId> ids;
    for (const sim::EntityId id : selected_) {
        if (const sim::Entity* e = live(id); e && e->is_unit() && (!mode || id != target)) {
            ids.push_back(id);
        }
    }
    if (ids.empty()) {
        return {};
    }
    std::sort(ids.begin(), ids.end());
    sim::UnitCommand cmd;
    cmd.type = sim::CommandType::Move;
    cmd.target_pos = {wx, wy, wz};
    if (mode) {
        cmd.type = *mode;
        cmd.target_id = session_id(sim, target);
        cmd.target_pos = fake ? fake->position : view_.position(*t);
    }
    return {{cmd, std::move(ids)}};
}

bool InputHandler::right_click_invalid(sim::SimState& sim, f32 wx, f32 wz) const {
    bool invalid = false;
    right_click_orders(sim, wx, wz, &invalid);
    return invalid;
}

std::optional<sim::CommandType> InputHandler::right_button_order(sim::SimState& sim, f32 wx,
                                                                 f32 wz) const {
    const auto groups = right_click_orders(sim, wx, wz);
    if (groups.empty()) {
        return std::nullopt;
    }
    for (const auto& group : groups) {
        if (group.first.type != sim::CommandType::Move) {
            return group.first.type;
        }
    }
    return sim::CommandType::Move;
}

std::vector<IssuedCommand> InputHandler::right_click_at(sim::SimState& sim, f32 wx, f32 wz,
                                                        bool shift) {
    return issue_right_orders(sim, right_click_orders(sim, wx, wz), shift, false, nullptr);
}

namespace {

/// Moho's ApplyFormationLanes, for an order to `units` units
void give_formation(sim::UnitCommand& cmd, const FormationDrag& formation, size_t units,
                    bool form_move) {
    if (units < 2) {
        return;
    }
    cmd.formation = formation.script;
    cmd.has_facing = true;
    cmd.facing = formation.facing;
    cmd.form_move = form_move;
}

/// Whether a move goes as Moho's FormMove. FAF's patched exe skips the Ctrl test.
bool forms_move(const sim::SimState& sim, const FormationDrag& formation, bool ctrl) {
    return formation.settled() || (ctrl && !sim.faf_exe());
}

} // namespace

std::vector<IssuedCommand> InputHandler::issue_right_orders(
    sim::SimState& sim,
    const std::vector<std::pair<sim::UnitCommand, std::vector<sim::EntityId>>>& orders, bool shift,
    bool ctrl, const FormationDrag* formation) {
    std::vector<IssuedCommand> issued;
    for (const auto& [order, units] : orders) {
        sim::UnitCommand cmd = order;
        if (formation && cmd.type == sim::CommandType::Move) {
            give_formation(cmd, *formation, formation->units.size(),
                           forms_move(sim, *formation, ctrl));
        } else if (formation && cmd.type == sim::CommandType::Attack) {
            give_formation(cmd, *formation, units.size(), false);
        }
        // Player-issued: routed so it applies in a beat (and a networked
        // match broadcasts it); a move goes to factories as their rally point.
        sim.set_human_input_active(true);
        sim.route_player_command(units, cmd, !shift);
        sim.set_human_input_active(false);
        IssuedCommand out;
        out.position = cmd.target_pos;
        out.target_id = cmd.target_id;
        out.clear = !shift;
        out.units = units;
        switch (cmd.type) {
        case sim::CommandType::Attack: out.type = "Attack"; break;
        case sim::CommandType::Capture: out.type = "Capture"; break;
        case sim::CommandType::Guard: out.type = "Guard"; break;
        case sim::CommandType::Repair: out.type = "Repair"; break;
        case sim::CommandType::TransportLoad:
        case sim::CommandType::WaitForFerry: out.type = "TransportLoadUnits"; break;
        case sim::CommandType::TransportReverseLoad: out.type = "TransportReverseLoadUnits"; break;
        case sim::CommandType::Dock: out.type = "Dock"; break;
        case sim::CommandType::Reclaim: out.type = "Reclaim"; break;
        default: out.type = "Move"; break;
        }
        issued.push_back(out);
    }
    return issued;
}

std::vector<sim::EntityId> InputHandler::selected_units(const sim::SimState& sim) const {
    std::vector<sim::EntityId> ids;
    for (const sim::EntityId id : selected_) {
        const sim::Entity* e = sim.entity_registry().find(id);
        if (e && !e->destroyed() && e->is_unit()) {
            ids.push_back(id);
        }
    }
    std::sort(ids.begin(), ids.end());
    return ids;
}

std::optional<FormationDrag> InputHandler::choose_formation(const sim::SimState& sim,
                                                            const sim::Vector3& at, bool shift) {
    FormationDrag drag;
    drag.at = at;
    drag.mouse = drag.at;
    bool flies = false;
    bool walks = false;
    f32 sx = 0;
    f32 sz = 0;
    for (const sim::EntityId id : selected_units(sim)) {
        const auto& u = static_cast<const sim::Unit&>(*sim.entity_registry().find(id));
        if (u.has_category("RALLYPOINT")) {
            continue;
        }
        drag.units.push_back(id);
        (u.can_fly() ? flies : walks) = true;
        sim::Vector3 from = view_.position(u);
        if (shift && !u.command_queue().empty()) {
            from = u.command_queue().back().target_pos;
        }
        sx += from.x;
        sz += from.z;
    }
    if (drag.units.empty()) {
        return std::nullopt;
    }
    // Moho's mixed formations are its surface ones (FORMATION_GetScriptName)
    const bool air = flies && !walks;
    formation_scripts_ = mode_hooks_.formation_scripts ? mode_hooks_.formation_scripts(air)
                                                       : std::vector<std::string>{};
    if (formation_scripts_.empty()) {
        return std::nullopt;
    }
    if (formation_index_ >= formation_scripts_.size()) {
        formation_index_ = 0;
    }
    drag.script = formation_scripts_[formation_index_];
    const f32 n = static_cast<f32>(drag.units.size());
    const f32 dx = drag.at.x - sx / n;
    const f32 dz = drag.at.z - sz / n;
    if (dx * dx + dz * dz > 0) {
        drag.facing = std::atan2(dx, dz);
    }
    return drag;
}

void InputHandler::right_press(sim::SimState& sim, f32 wx, f32 wz, bool shift, bool ctrl) {
    const f32 wy = sim.terrain() ? sim.terrain()->get_surface_height(wx, wz) : 0.0f;
    pending_right_ = PendingRight{
        right_click_orders(sim, wx, wz), {wx, wy, wz}, shift, ctrl, hovered_command_, mouse_at_};
    formation_ = choose_formation(sim, {wx, wy, wz}, shift);
}

void InputHandler::right_drag(std::optional<std::array<f32, 2>> cursor, f64 dt) {
    if (!formation_) {
        return;
    }
    FormationDrag& drag = *formation_;
    drag.wait = std::max(0.0f, drag.wait - static_cast<f32>(dt));
    if (!drag.settled() || !cursor) {
        return;
    }
    const f32 x = (*cursor)[0];
    const f32 z = (*cursor)[1];
    const auto far = [&](const sim::Vector3& p) {
        return (p.x - x) * (p.x - x) + (p.z - z) * (p.z - z) >= 0.0025f;
    };
    if (!far(drag.mouse) || !far(drag.at)) {
        return;
    }
    // In a cinematic the formation goes (CFormation::UpdateOrientation resets it)
    if (mode_hooks_.nis_mode && mode_hooks_.nis_mode()) {
        formation_.reset();
        return;
    }
    drag.mouse = {x, drag.mouse.y, z};
    drag.facing = std::atan2(x - drag.at.x, z - drag.at.z);
}

std::vector<IssuedCommand> InputHandler::right_release(sim::SimState& sim) {
    auto press = std::exchange(pending_right_, std::nullopt);
    const auto formation = std::exchange(formation_, std::nullopt);
    if (!press) {
        return {};
    }
    // Moho's Guard arm: a settled formation moves instead (DispatchOrderCommandMode)
    if (formation && formation->settled() && !press->orders.empty() &&
        press->orders.front().first.type == sim::CommandType::Guard) {
        sim::UnitCommand move;
        move.type = sim::CommandType::Move;
        move.target_pos = press->at;
        press->orders = {{move, selected_units(sim)}};
    }
    const bool moves =
        std::any_of(press->orders.begin(), press->orders.end(),
                    [](const auto& order) { return order.first.type == sim::CommandType::Move; });
    if (moves && !moves_to_patrol(sim, press->hovered_command).empty()) {
        initiate_patrol(sim, press->hovered_command, press->mouse_at);
        return {};
    }
    return issue_right_orders(sim, press->orders, press->shift, press->ctrl,
                              formation ? &*formation : nullptr);
}

const std::vector<FormationGhost>& InputHandler::formation_ghosts(const sim::SimState& sim) {
    if (!formation_ || !formation_->settled() || !mode_hooks_.formation_slots) {
        formation_ghosts_.clear();
        formation_ghosts_for_.reset();
        return formation_ghosts_;
    }
    const std::pair<std::string, f32> key{formation_->script, formation_->facing};
    if (formation_ghosts_for_ == key) {
        return formation_ghosts_;
    }
    formation_ghosts_for_ = key;
    formation_ghosts_.clear();
    std::vector<sim::FormationMember> members;
    for (const sim::EntityId id : formation_->units) {
        const sim::Entity* e = sim.entity_registry().find(id);
        if (!e || e->destroyed() || !e->is_unit() || e->parent_entity_id() ||
            static_cast<const sim::Unit*>(e)->is_being_built()) {
            continue;
        }
        const auto& u = static_cast<const sim::Unit&>(*e);
        members.push_back({id, u.army(), view_.position(u), view_.orientation(u),
                           sim::formation_size(u.footprint(), u.can_fly()), u.can_fly(),
                           u.blueprint_id()});
    }
    std::sort(members.begin(), members.end(),
              [](const auto& a, const auto& b) { return a.id < b.id; });
    for (const sim::FormationSlot& slot :
         mode_hooks_.formation_slots(members, formation_->script, formation_->facing)) {
        const sim::Entity* e = sim.entity_registry().find(slot.unit_id);
        if (e) {
            const f32 x = formation_->at.x + slot.x;
            const f32 z = formation_->at.z + slot.z;
            const f32 y =
                sim.terrain() ? sim.terrain()->get_surface_height(x, z) : formation_->at.y;
            formation_ghosts_.push_back({e->blueprint_id(), {x, y, z}, formation_->facing});
        }
    }
    return formation_ghosts_;
}

bool InputHandler::cycle_formation() {
    if (!formation_ || formation_scripts_.size() < 2) {
        return false;
    }
    formation_index_ = (formation_index_ + 1) % formation_scripts_.size();
    formation_->script = formation_scripts_[formation_index_];
    formation_->wait = 0;
    return true;
}

namespace {

/// An FA order cap and the sim command it issues. `targets_unit`: the order
/// needs a unit (or, for reclaim, any entity) under the click.
struct OrderSpec {
    const char* cap;
    sim::CommandType type;
    const char* fa_type; // CommandType as FA's OnCommandIssued sees it
    bool targets_unit;
};

constexpr OrderSpec kOrders[] = {
    {"RULEUCC_Move", sim::CommandType::Move, "Move", false},
    {"RULEUCC_Attack", sim::CommandType::Attack, "Attack", false},
    {"RULEUCC_Patrol", sim::CommandType::Patrol, "Patrol", false},
    // On the ground, for the mobile units (Moho's IssueGuardOrderForDrag)
    {"RULEUCC_Guard", sim::CommandType::Guard, "Guard", false},
    {"RULEUCC_Reclaim", sim::CommandType::Reclaim, "Reclaim", true},
    {"RULEUCC_Repair", sim::CommandType::Repair, "Repair", true},
    {"RULEUCC_Capture", sim::CommandType::Capture, "Capture", true},
    {"RULEUCC_Transport", sim::CommandType::TransportUnload, "TransportUnloadUnits", false},
    {"RULEUCC_Ferry", sim::CommandType::Ferry, "Ferry", false},
    {"RULEUCC_Teleport", sim::CommandType::Teleport, "Teleport", false},
    {"RULEUCC_Nuke", sim::CommandType::Nuke, "Nuke", false},
    {"RULEUCC_Tactical", sim::CommandType::Tactical, "Tactical", false},
    {"RULEUCC_Overcharge", sim::CommandType::Overcharge, "Overcharge", true},
    {"RULEUCC_Sacrifice", sim::CommandType::Sacrifice, "Sacrifice", true},
    // At the unit under the cursor, else the ground (Moho's
    // DispatchOrderCommandMode, its Nuke/Tactical/SpecialAction arm)
    {"RULEUCC_SpecialAction", sim::CommandType::SpecialAction, "SpecialAction", false},
};

/// A unit a ferry order goes to: a mobile air transport (Moho's
/// SplitSelectionForFerryCommand)
bool ferries(const sim::Unit& u) {
    return u.is_mobile() && u.has_category("TRANSPORTATION") && u.has_category("AIR") &&
           !u.has_category("AIRSTAGINGPLATFORM");
}

/// Where a ferry route given to `ids` starts (Moho's
/// ResolveGroupFerryAnchorOrDetectFerry): the mean of where each one's last
/// order is, those not yet applied too (the unit it targets, else its point),
/// or of where the unit is when it has none. None when every last order is a
/// Ferry: the click joins the routes they run. There is no Shift test.
std::optional<std::pair<f32, f32>> ferry_anchor(const sim::SimState& sim,
                                                const std::vector<sim::EntityId>& ids) {
    const auto queues = sim.queues_with_pending();
    bool ferrying = true;
    f32 x = 0;
    f32 z = 0;
    for (const sim::EntityId id : ids) {
        const auto& u = static_cast<const sim::Unit&>(*sim.entity_registry().find(id));
        const sim::UnitCommand* last = nullptr;
        if (const auto it = queues.find(id); it != queues.end()) {
            last = it->second.orders.empty() ? nullptr : &it->second.orders.back();
        } else if (!u.command_queue().empty()) {
            last = &u.command_queue().back();
        }
        sim::Vector3 at = u.position();
        if (last) {
            const sim::Entity* target =
                last->target_id ? sim.entity_registry().find(last->target_id) : nullptr;
            at = target && !target->destroyed() ? target->position() : last->target_pos;
        }
        ferrying = ferrying && last && last->type == sim::CommandType::Ferry;
        x += at.x;
        z += at.z;
    }
    if (ferrying) {
        return std::nullopt;
    }
    const f32 inv = 1.0f / static_cast<f32>(ids.size());
    return std::pair{x * inv, z * inv};
}

} // namespace

std::optional<IssuedCommand> InputHandler::click_in_command_mode(sim::SimState& sim,
                                                                 const CommandMode& mode, f32 wx,
                                                                 f32 wz, bool shift, bool ctrl) {
    if (placing_template(mode)) {
        // A click is a drag of no length: every structure it orders, all but
        // the last reported here, the last (which ends the mode without
        // Shift) returned.
        auto issued = build_line(sim, mode, wx, wz, wx, wz, shift);
        if (issued.empty()) return std::nullopt;
        for (size_t i = 0; i + 1 < issued.size(); ++i)
            if (mode_hooks_.issued) mode_hooks_.issued(issued[i]);
        return issued.back();
    }
    snap_to_deposit(sim, mode, wx, wz);
    IssuedCommand out;
    out.clear = !shift;
    sim::UnitCommand cmd;
    std::vector<sim::EntityId> ids;
    sim::EntityId formation_at;

    auto live_selected = [&](auto keep) {
        for (sim::EntityId uid : selected_) {
            auto* e = sim.entity_registry().find(uid);
            if (!e || !e->is_unit() || e->destroyed()) continue;
            if (keep(static_cast<const sim::Unit&>(*e))) ids.push_back(uid);
        }
        std::sort(ids.begin(), ids.end());
    };
    auto surface_y = [&](f32 x, f32 z) {
        return sim.terrain() ? sim.terrain()->get_surface_height(x, z) : 0.0f;
    };

    if (mode.mode == "build") {
        if (mode.name.empty()) return std::nullopt;
        sim::snap_structure_center(wx, wz, mode.footprint_x, mode.footprint_z);
        if (mode_hooks_.can_place && !mode_hooks_.can_place(player_army_, mode.name, wx, wz, 0)) {
            return std::nullopt;
        }
        // Mobile builders take the order; factories build through their queue.
        live_selected([](const sim::Unit& u) {
            return u.build_rate() > 0 && !u.has_category("STRUCTURE");
        });
        cmd.type = sim::CommandType::BuildMobile;
        cmd.blueprint_id = mode.name;
        out.type = "BuildMobile";
        out.blueprint = mode.name;
    } else if (mode.mode == "order" && mode.name == "RULEUCC_Script") {
        // An ability (M206w), as Moho's command mode issues one
        // (IssueScriptCommandForDrag): the unit under the cursor, else the
        // ground, its target. UserScriptCommand.lua's VerifyScriptCommand,
        // given the selection, says whether it goes, to which units (its
        // AuthorizedUnits) and with what for the task (UI_VerifyScriptCommand).
        if (!mode.verify_script) return std::nullopt;
        cmd.type = sim::CommandType::Script;
        cmd.target_id = target_under(sim, wx, wz, cmd.type);
        const sim::Entity* target =
            cmd.target_id ? sim.entity_registry().find(cmd.target_id) : nullptr;
        const sim::Vector3 at =
            target ? target->position() : sim::Vector3{wx, surface_y(wx, wz), wz};
        std::vector<sim::EntityId> selection(selected_.begin(), selected_.end());
        std::sort(selection.begin(), selection.end());
        const auto verdict =
            mode.verify_script(selection, session_id(sim, cmd.target_id), at, !shift);
        if (!verdict) return std::nullopt;
        cmd.script_args = verdict->args;
        out.type = "Script";
        out.lua_params = verdict->args;
        for (sim::EntityId uid : verdict->units) {
            const auto* e = sim.entity_registry().find(uid);
            if (e && e->is_unit() && !e->destroyed()) ids.push_back(uid);
        }
        std::sort(ids.begin(), ids.end());
        ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    } else if (mode.mode == "order") {
        const OrderSpec* spec = nullptr;
        for (const auto& o : kOrders)
            if (mode.name == o.cap) { spec = &o; break; }
        if (!spec) return std::nullopt;
        if (spec->type == sim::CommandType::Move && patrol_click(sim)) {
            return std::nullopt;
        }
        cmd.type = spec->type;
        out.type = spec->fa_type;
        // A ferry and a patrol are ground orders, whatever is under the click (Moho's
        // IssueFerryOrderForDrag, IssuePatrolOrderForDrag)
        const bool ferry = spec->type == sim::CommandType::Ferry;
        cmd.target_id = ferry ? sim::EntityId() : target_under(sim, wx, wz, spec->type);
        if (spec->type == sim::CommandType::Patrol) {
            formation_at = cmd.target_id;
            cmd.target_id = {};
        }
        if (spec->targets_unit && !cmd.target_id) {
            return std::nullopt;
        }
        if (spec->type == sim::CommandType::TransportUnload) {
            transport_order(sim, cmd, out, ids);
        } else {
            live_selected([&](const sim::Unit& u) {
                if (ferry) {
                    return ferries(u);
                }
                if (spec->type == sim::CommandType::Guard && !cmd.target_id && !u.is_mobile()) {
                    return false;
                }
                return u.has_command_cap(spec->cap) && u.entity_id() != cmd.target_id;
            });
        }
    } else {
        return std::nullopt; // no mode, or one without a world click (ping)
    }
    // An Attack on bare ground: a mobile unit on ReturnFire attack-moves
    // there, and only the others get the ground attack (Moho's
    // SplitSelectionForAggressiveMove).
    std::vector<sim::EntityId> attack_movers;
    if (cmd.type == sim::CommandType::Attack && !cmd.target_id) {
        std::vector<sim::EntityId> rest;
        for (sim::EntityId id : ids) {
            const auto& u = static_cast<const sim::Unit&>(*sim.entity_registry().find(id));
            (u.is_mobile() && u.fire_state() == 0 ? attack_movers : rest).push_back(id);
        }
        ids = std::move(rest);
        if (ids.empty()) out.type = "AggressiveMove";
    }
    cmd.target_pos = {wx, surface_y(wx, wz), wz};
    cmd.target_id = session_id(sim, cmd.target_id);
    out.position = cmd.target_pos;
    out.target_id = cmd.target_id;
    if (ids.empty() && attack_movers.empty()) {
        // Moho's IssueScriptCommandForDrag reports a validated order even with no units
        return cmd.type == sim::CommandType::Script ? std::optional(out) : std::nullopt;
    }
    const bool moves = mode.name == "RULEUCC_Move";
    const bool attacks = cmd.type == sim::CommandType::Attack;
    // Moho's Patrol and ground Guard arms issue nothing to a group no formation fits
    const bool needs_formation =
        (cmd.type == sim::CommandType::Patrol ||
         (cmd.type == sim::CommandType::Guard && !cmd.target_id)) &&
        std::count_if(ids.begin(), ids.end(), [&](sim::EntityId id) {
            return !static_cast<const sim::Unit&>(*sim.entity_registry().find(id))
                        .has_category("RALLYPOINT");
        }) > 1;
    std::optional<FormationDrag> formation;
    if (moves || attacks || needs_formation) {
        const sim::Entity* hovered =
            formation_at ? sim.entity_registry().find(formation_at) : nullptr;
        formation =
            choose_formation(sim, hovered ? view_.position(*hovered) : cmd.target_pos, shift);
    }
    if (needs_formation && !formation && mode_hooks_.formation_scripts) {
        return std::nullopt;
    }
    if (formation && (needs_formation || (attacks && cmd.target_id))) {
        give_formation(cmd, *formation, ids.size(), false);
    } else if (formation && moves) {
        give_formation(cmd, *formation, formation->units.size(), forms_move(sim, *formation, ctrl));
    }
    // Player-issued order: routed so a networked match broadcasts it.
    sim.set_human_input_active(true);
    if (cmd.type == sim::CommandType::Ferry) {
        // Moho's ferry arm (IssueFerryOrderForDrag): unless the transports
        // all run a route already, a Ferry where they are, on the surface,
        // starts one (where they load), and the click's is added behind it
        // (where they unload). Each order tells OnCommandIssued, as
        // ISSUE_Command does.
        std::optional<IssuedCommand> start;
        if (const auto anchor = ferry_anchor(sim, ids)) {
            const auto [ax, az] = *anchor;
            sim::UnitCommand from = cmd;
            from.target_pos = {ax, surface_y(ax, az), az};
            sim.route_player_command(ids, from, out.clear);
            start = out;
            start->position = from.target_pos;
            start->units = ids;
            out.clear = false;
        }
        sim.route_player_command(ids, cmd, out.clear);
        sim.set_human_input_active(false);
        out.units = std::move(ids);
        if (start && mode_hooks_.issued) {
            mode_hooks_.issued(*start);
        }
        return out;
    }
    // Moho's patrol starts where the group stands, or where the last unit's queue ends with the
    // orders not yet run, unless one is patrolling (ResolveGroupMoveAnchorOrDetectPatrol). The
    // queue is the one the patrol joins: a factory's rally orders (its factory command queue),
    // else its own.
    bool patrolling = false;
    const sim::UnitCommand* queue_end = nullptr;
    f32 ax = 0;
    f32 az = 0;
    const auto pending =
        shift ? sim.command_scheduler().pending() : std::vector<sim::ScheduledCommand>();
    for (sim::EntityId id : ids) {
        const auto& u = static_cast<const sim::Unit&>(*sim.entity_registry().find(id));
        ax += u.position().x;
        az += u.position().z;
        if (!shift) {
            continue;
        }
        const bool rally = sim::SimState::joins_rally_orders(u, cmd.type);
        const sim::UnitCommand* last = nullptr;
        if (rally && !u.rally_orders().empty()) {
            last = &u.rally_orders().back();
        } else if (!rally && !u.command_queue().empty()) {
            last = &u.command_queue().back();
        }
        for (const auto& scheduled : pending) {
            const sim::UnitCommand& order = scheduled.command;
            if (scheduled.callback || order.factory != rally ||
                std::find(scheduled.unit_ids.begin(), scheduled.unit_ids.end(), id) ==
                    scheduled.unit_ids.end()) {
                continue;
            }
            if (rally) {
                // apply_factory_command appends each to the rally orders
                if (u.keeps_rally_orders()) {
                    last = &order;
                }
            } else if (order.type == sim::CommandType::Stop) {
                last = nullptr;
            } else if (order.type != sim::CommandType::SiloBuildNuke &&
                       order.type != sim::CommandType::SiloBuildTactical &&
                       sim.takes_command(u, order, scheduled.clear_existing, last)) {
                last = &order;
            }
        }
        if (last) {
            patrolling |= last->type == sim::CommandType::Patrol;
            queue_end = last;
        }
    }
    std::optional<IssuedCommand> start;
    if (cmd.type == sim::CommandType::Patrol && !patrolling) {
        // An order with no place (a factory's build) leaves the group's mean,
        // as Moho keeps it for a zero anchor
        const auto placed = [](const sim::Vector3& p) {
            return p.x != 0.0f || p.y != 0.0f || p.z != 0.0f;
        };
        if (queue_end && placed(queue_end->target_pos)) {
            ax = queue_end->target_pos.x;
            az = queue_end->target_pos.z;
        } else {
            ax /= static_cast<f32>(ids.size());
            az /= static_cast<f32>(ids.size());
        }
        sim::UnitCommand anchor = cmd;
        anchor.target_pos = {ax, surface_y(ax, az), az};
        sim.route_player_command(ids, anchor, !shift);
        sim.route_player_command(ids, cmd, false);
        start = out;
        start->position = anchor.target_pos;
        start->units = ids;
        out.clear = false;
    } else if (!ids.empty()) {
        sim.route_player_command(ids, cmd, !shift);
    }
    if (!attack_movers.empty()) {
        sim::UnitCommand move = cmd;
        move.type = sim::CommandType::AggressiveMove;
        if (formation) {
            give_formation(move, *formation, attack_movers.size(), ctrl);
        }
        sim.route_player_command(attack_movers, move, !shift);
    }
    sim.set_human_input_active(false);
    if (start && mode_hooks_.issued) {
        mode_hooks_.issued(*start);
    }
    out.units = std::move(ids);
    out.units.insert(out.units.end(), attack_movers.begin(), attack_movers.end());
    std::sort(out.units.begin(), out.units.end());
    return out;
}

std::vector<IssuedCommand> InputHandler::build_line(sim::SimState& sim, const CommandMode& mode,
                                                    f32 x0, f32 z0, f32 x1, f32 z1, bool shift) {
    std::vector<IssuedCommand> issued;
    if (mode.mode != "build" || mode.name.empty()) {
        return issued;
    }
    if (snaps_to_deposit(sim, mode)) {
        snap_to_deposit(sim, mode, x0, z0);
        snap_to_deposit(sim, mode, x1, z1);
    }
    // Mobile builders take the orders; factories build through their queue.
    std::vector<sim::EntityId> ids;
    for (sim::EntityId uid : selected_) {
        const auto* e = sim.entity_registry().find(uid);
        if (!e || !e->is_unit() || e->destroyed()) {
            continue;
        }
        const auto& u = static_cast<const sim::Unit&>(*e);
        if (u.build_rate() > 0 && !u.has_category("STRUCTURE")) {
            ids.push_back(uid);
        }
    }
    std::sort(ids.begin(), ids.end());
    if (ids.empty()) {
        return issued;
    }
    const auto order = [&](const std::string& bp, f32 x, f32 z) {
        const bool clear = issued.empty() && !shift;
        sim::UnitCommand cmd;
        cmd.type = sim::CommandType::BuildMobile;
        cmd.blueprint_id = bp;
        cmd.target_pos = {x, sim.terrain() ? sim.terrain()->get_surface_height(x, z) : 0.0f, z};
        // Player-issued order: routed so a networked match broadcasts it.
        sim.set_human_input_active(true);
        sim.route_player_command(ids, cmd, clear);
        sim.set_human_input_active(false);
        IssuedCommand out;
        out.type = "BuildMobile";
        out.blueprint = bp;
        out.position = cmd.target_pos;
        out.clear = false;
        out.units = ids;
        issued.push_back(out);
    };
    if (placing_template(mode)) {
        // Each structure of each copy that may stand where it falls; one
        // ordered before counts against the next (can_place sees it queued).
        for (const TemplateSite& site : template_sites_for(mode, x0, z0, x1, z1)) {
            if (mode_hooks_.can_place &&
                !mode_hooks_.can_place(player_army_, site.blueprint_id, site.x, site.z, 0))
                continue;
            order(site.blueprint_id, site.x, site.z);
        }
        if (!issued.empty()) issued.back().clear = !shift;
        return issued;
    }
    if (!mode.drag_build) {
        x1 = x0;
        z1 = z0;
    }
    for (const auto& [x, z] : sim::structure_line_sites(x0, z0, x1, z1, mode.footprint_x,
                                                        mode.footprint_z, mode.drag_spacing)) {
        if (mode_hooks_.can_place && !mode_hooks_.can_place(player_army_, mode.name, x, z, 0)) {
            continue;
        }
        order(mode.name, x, z);
    }
    // The last one tells commandmode.lua the line is done, ending the mode
    // without Shift
    if (!issued.empty()) {
        issued.back().clear = !shift;
    }
    return issued;
}

void InputHandler::set_cursor_view(const Camera& camera, f32 width, f32 height, f32 mx, f32 my,
                                   f32 wx, f32 wz) {
    cursor_ray_.reset();
    cursor_solid_.reset();
    const auto ray_at = [&](f32 x, f32 y) -> std::optional<PickRay> {
        f32 o[3];
        f32 d[3];
        if (!camera.screen_ray(x, y, width, height, o, d)) {
            return std::nullopt;
        }
        return PickRay{{o[0], o[1], o[2]}, {d[0], d[1], d[2]}};
    };
    cursor_ray_ = ray_at(mx, my);
    if (!cursor_ray_) {
        return;
    }
    cursor_ray_ground_ = {wx, wz};
    constexpr f32 t = kSelectTolerance;
    const std::array<std::optional<PickRay>, 4> corners = {
        ray_at(mx - t, my - t), ray_at(mx + t, my - t), ray_at(mx + t, my + t),
        ray_at(mx - t, my + t)};
    PickSolid solid{cursor_ray_->origin, {}};
    const sim::Vector3& c = cursor_ray_->dir;
    f32 spread = 0.0f;
    for (size_t i = 0; i < 4; ++i) {
        if (!corners[i] || !corners[(i + 1) % 4]) {
            return;
        }
        const sim::Vector3& a = corners[i]->dir;
        const sim::Vector3& b = corners[(i + 1) % 4]->dir;
        sim::Vector3 n{a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
        if (n.x * c.x + n.y * c.y + n.z * c.z < 0) {
            n = {-n.x, -n.y, -n.z};
        }
        solid.inward[i] = n;
        const sim::Vector3 off{a.x - c.x, a.y - c.y, a.z - c.z};
        spread = std::max(spread, std::sqrt(off.x * off.x + off.y * off.y + off.z * off.z));
    }
    cursor_solid_ = solid;
    const sim::Vector3& eye = cursor_ray_->origin;
    const f32 dx = wx - eye.x;
    const f32 dz = wz - eye.z;
    cursor_reach_ = spread * std::sqrt(dx * dx + eye.y * eye.y + dz * dz);
    cursor_view_proj_ = camera.view_proj(width / height);
    cursor_screen_ = {mx, my};
    screen_size_ = {width, height};
}

sim::EntityId InputHandler::unit_under(sim::SimState& sim, f32 wx, f32 wz, bool own_only) const {
    // The cursor's ray if (wx, wz) is what it is on; else straight down.
    const bool on_cursor = cursor_ray_ && std::abs(cursor_ray_ground_[0] - wx) < 1e-3f &&
                           std::abs(cursor_ray_ground_[1] - wz) < 1e-3f;
    const PickRay ray = on_cursor ? *cursor_ray_ : PickRay{{wx, 10000.0f, wz}, {0.0f, -1.0f, 0.0f}};
    // What the ray passes over, from 150 above the ground down to it: an
    // aircraft at height is drawn over ground short of (wx, wz).
    f32 x0 = wx;
    f32 x1 = wx;
    f32 z0 = wz;
    f32 z1 = wz;
    if (on_cursor && ray.dir.y < -1e-4f) {
        const f32 back = 150.0f / -ray.dir.y;
        const f32 hx = wx - ray.dir.x * back;
        const f32 hz = wz - ray.dir.z * back;
        x0 = std::min(x0, hx);
        x1 = std::max(x1, hx);
        z0 = std::min(z0, hz);
        z1 = std::max(z1, hz);
    }
    const bool tolerant = on_cursor && cursor_solid_;
    constexpr f32 kReach = 16.0f; // the widest unit's half size
    const f32 reach = kReach + (tolerant ? cursor_reach_ : 0.0f);
    sim::EntityId best_id{};
    f32 best_t = std::numeric_limits<f32>::max();
    const auto consider = [&](const sim::Unit& unit, const sim::Vector3& pos,
                              const sim::Quaternion& orient, sim::EntityId name) {
        const auto [lo, hi] = mesh_box(unit);
        const sim::Vector3 half{(hi.x - lo.x) * 0.5f, (hi.y - lo.y) * 0.5f, (hi.z - lo.z) * 0.5f};
        const sim::Vector3 mid = sim::quat_rotate(
            orient, {(lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f, (lo.z + hi.z) * 0.5f});
        const sim::Vector3 centre{pos.x + mid.x, pos.y + mid.y, pos.z + mid.z};
        const PickBlueprint pick = tolerant && mode_hooks_.pick_blueprint
                                       ? mode_hooks_.pick_blueprint(unit.blueprint_id())
                                       : PickBlueprint{};
        const bool by_ray = !tolerant || (unit.is_mobile() && pick.oob_test_zoom > camera_zoom_);
        std::optional<f32> t;
        if (by_ray) {
            t = ray_box_distance(ray, centre, orient, half);
        } else {
            const sim::Vector3 ax = sim::quat_rotate(orient, {half.x, 0.0f, 0.0f});
            const sim::Vector3 ay = sim::quat_rotate(orient, {0.0f, half.y, 0.0f});
            const sim::Vector3 az = sim::quat_rotate(orient, {0.0f, 0.0f, half.z});
            const sim::Vector3 ext{
                (std::abs(ax.x) + std::abs(ay.x) + std::abs(az.x)) * pick.mesh_scale_x,
                std::abs(ax.y) + std::abs(ay.y) + std::abs(az.y),
                (std::abs(ax.z) + std::abs(ay.z) + std::abs(az.z)) * pick.mesh_scale_z};
            sim::Vector3 box_lo{centre.x - ext.x, centre.y - ext.y, centre.z - ext.z};
            sim::Vector3 box_hi{centre.x + ext.x, centre.y + ext.y, centre.z + ext.z};
            const f32 height = box_hi.y - box_lo.y;
            if (pick.use_top_amount <= 0.0f) {
                box_hi.y -= height * pick.y_offset;
            } else {
                box_lo.y += (1.0f - pick.use_top_amount) * height;
            }
            if (solid_meets_box(*cursor_solid_, box_lo, box_hi)) {
                t = 0.0f;
            }
        }
        if (!t) {
            return;
        }
        if (tolerant) {
            const auto at = screen_point(cursor_view_proj_, pos, screen_size_[0], screen_size_[1]);
            if (!at) {
                return;
            }
            t = std::hypot((*at)[0] - cursor_screen_[0], (*at)[1] - cursor_screen_[1]);
        }
        if (*t < best_t) {
            best_t = *t;
            best_id = name;
        }
    };
    for (sim::EntityId id :
         sim.entity_registry().collect_in_rect(x0 - reach, z0 - reach, x1 + reach, z1 + reach)) {
        const auto* e = sim.entity_registry().find(id);
        if (!e || e->destroyed() || !e->is_unit() || !shown(*e) ||
            static_cast<const sim::Unit&>(*e).is_dying()) {
            continue;
        }
        const sim::Entity& hovered = *hover_entity(sim, e);
        if (own_only && (hovered.army() != player_army_ || !selectable(hovered))) {
            continue;
        }
        const auto& unit = static_cast<const sim::Unit&>(*e);
        if (unit.has_category("UNTARGETABLE") && !unit.has_category("SELECTABLE") &&
            !unit.has_category("FERRYBEACON")) {
            continue;
        }
        if (!cursor_picks(sim, unit, unit.position())) {
            continue;
        }
        consider(unit, view_.position(*e), view_.orientation(*e), hovered.entity_id());
    }
    if (own_only || player_army_ < 0) {
        return best_id;
    }
    for (const sim::SimState::HeldFake& fake : sim.held_fakes(player_army_)) {
        const sim::Entity* jammer = sim.entity_registry().find(fake.jammer);
        if (fake.sensed && !fake.known_fake && jammer && jammer->is_unit() &&
            fake.position.x >= x0 - reach && fake.position.x <= x1 + reach &&
            fake.position.z >= z0 - reach && fake.position.z <= z1 + reach &&
            cursor_picks(sim, static_cast<const sim::Unit&>(*jammer), fake.position)) {
            consider(static_cast<const sim::Unit&>(*jammer), fake.position, jammer->orientation(),
                     fake.blip);
        }
    }
    return best_id;
}

sim::EntityId InputHandler::session_id(const sim::SimState& sim, sim::EntityId id) const {
    const sim::Entity* e = id ? sim.entity_registry().find(id) : nullptr;
    if (!e || !e->is_unit() || player_army_ < 0 || e->army() == player_army_) {
        return id;
    }
    const sim::ReconBlip* blip =
        sim.blip_of(static_cast<const sim::Unit&>(*e), static_cast<u32>(player_army_));
    return blip ? blip->id : id;
}

void InputHandler::transport_order(sim::SimState& sim, sim::UnitCommand& cmd, IssuedCommand& out,
                                   std::vector<sim::EntityId>& ids) {
    std::vector<const sim::Unit*> units;
    for (const sim::EntityId id : selected_) {
        const sim::Entity* e = sim.entity_registry().find(id);
        if (e && e->is_unit() && !e->destroyed()) {
            units.push_back(static_cast<const sim::Unit*>(e));
        }
    }
    const auto take_selection = [&] {
        for (const sim::Unit* u : units) {
            ids.push_back(u->entity_id());
        }
        std::sort(ids.begin(), ids.end());
    };
    const sim::Entity* hovered =
        cmd.target_id ? sim.entity_registry().find(cmd.target_id) : nullptr;
    const auto* target =
        hovered && hovered->is_unit() ? static_cast<const sim::Unit*>(hovered) : nullptr;
    const bool teleports = std::any_of(units.begin(), units.end(), [](const sim::Unit* u) {
        return u->has_category("TELEPORTATION");
    });
    if (target && target->has_category("TELEPORTBEACON") && teleports) {
        out.type = "TransportUnloadUnits";
        take_selection();
        return;
    }
    // Its own, as a right click's: the sim takes no other (dispatch_due_commands)
    if (target && target->army() == player_army_ &&
        target->has_command_cap("RULEUCC_CallTransport")) {
        cmd.type = sim::CommandType::TransportReverseLoad;
        out.type = "TransportReverseLoadUnits";
        take_selection();
        return;
    }
    cmd.target_id = {};
    selection_event_ = true;
    const auto live = [&](sim::EntityId id) {
        const sim::Entity* e = sim.entity_registry().find(id);
        return e && !e->destroyed() ? e : nullptr;
    };
    if (std::any_of(extra_select_.begin(), extra_select_.end(), live)) {
        take_selection();
        bool pods = true;
        for (const sim::EntityId id : extra_select_) {
            const sim::Entity* e = live(id);
            if (!e || !e->is_unit() || static_cast<const sim::Unit*>(e)->is_dying()) {
                continue;
            }
            ids.push_back(id);
            cmd.unload_ids.push_back(id);
            pods = pods && static_cast<const sim::Unit*>(e)->has_category("POD");
        }
        std::sort(ids.begin(), ids.end());
        ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
        if (pods) {
            cmd.type = sim::CommandType::Move;
            cmd.unload_ids.clear();
            out.type = "Move";
        } else {
            out.type = "TransportUnloadSpecificUnits";
        }
        return;
    }
    std::vector<sim::EntityId> transports;
    std::vector<sim::EntityId> land;
    for (const sim::Unit* u : units) {
        if (ferries(*u)) {
            transports.push_back(u->entity_id());
        } else if (u->is_mobile() && u->has_category("LAND")) {
            land.push_back(u->entity_id());
        }
    }
    if (transports.empty() || land.empty()) {
        out.type = "TransportUnloadUnits";
        for (const sim::Unit* u : units) {
            if (u->has_command_cap("RULEUCC_Transport")) {
                ids.push_back(u->entity_id());
            }
        }
        std::sort(ids.begin(), ids.end());
        return;
    }
    cmd.type = sim::CommandType::AssistMove;
    out.type = "AssistMove";
    ids = std::move(land);
    ids.insert(ids.end(), transports.begin(), transports.end());
    std::sort(ids.begin(), ids.end());
}

sim::EntityId InputHandler::target_under(sim::SimState& sim, f32 wx, f32 wz,
                                         sim::CommandType type) const {
    const bool reclaim = type == sim::CommandType::Reclaim;
    const sim::EntityId unit = unit_under(sim, wx, wz);
    const auto* u =
        unit ? static_cast<const sim::Unit*>(sim.entity_registry().find(unit)) : nullptr;
    if (u && (!reclaim || sim::reclaim_target_valid(*u)) &&
        (type != sim::CommandType::Capture || capture_target(*u))) {
        return unit;
    }
    if (!u && unit && !reclaim && type != sim::CommandType::Capture) {
        return unit;
    }
    return reclaim ? prop_under(sim, wx, wz) : sim::EntityId();
}

sim::EntityId InputHandler::prop_under(sim::SimState& sim, f32 wx, f32 wz) const {
    if (camera_zoom_ > 150.0f) {
        return {};
    }
    sim::EntityId best_id{};
    f32 best = std::numeric_limits<f32>::max();
    for (sim::EntityId id : sim.entity_registry().collect_in_radius(wx, wz, 16.0f)) {
        const sim::Entity* e = sim.entity_registry().find(id);
        if (!e || e->destroyed() || !shown(*e) || !targetable_prop(*e) ||
            !sim::reclaim_target_valid(*e)) {
            continue;
        }
        const sim::Vector3 pos = view_.position(*e);
        const f32 d2 = (pos.x - wx) * (pos.x - wx) + (pos.z - wz) * (pos.z - wz);
        const f32 reach =
            std::max(1.0f, 0.5f * std::max(e->footprint_size_x(), e->footprint_size_z()) + 0.5f);
        if (d2 > reach * reach || d2 >= best) {
            continue;
        }
        best = d2;
        best_id = id;
    }
    return best_id;
}

Sight InputHandler::sight(const sim::Entity& e) const {
    const sim::EntityRecord* record = recon_ ? view_.find(e.entity_id()) : nullptr;
    return record ? recon_->sight(*record) : Sight::Seen;
}

bool InputHandler::shown(const sim::Entity& e) const {
    return shows_icon(sight(e));
}

bool InputHandler::cursor_picks(const sim::SimState& sim, const sim::Unit& unit,
                                const sim::Vector3& at) const {
    static const sim::CategoryName kCarrier{"CARRIER"};
    const sim::Entity* holder = sim.entity_registry().find(carrier_of(unit));
    if (holder && holder->is_unit() &&
        static_cast<const sim::Unit*>(holder)->has_category(kCarrier)) {
        return false;
    }
    if (unit.army() == player_army_) {
        return true;
    }
    if (sim.has_playable_rect()) {
        const auto x = static_cast<i32>(at.x);
        const auto z = static_cast<i32>(at.z);
        if (x < static_cast<i32>(sim.playable_x0()) || x >= static_cast<i32>(sim.playable_x1()) ||
            z < static_cast<i32>(sim.playable_z0()) || z >= static_cast<i32>(sim.playable_z1())) {
            return false;
        }
    }
    return !unit.attached();
}

std::array<f32, 2> InputHandler::footprint_of(const std::string& bp) const {
    // (Not the sim's placement-rules cache: a lookup there would store a
    // default for a blueprint it hasn't read, which can_place would then use.)
    if (mode_hooks_.footprint) return mode_hooks_.footprint(bp);
    return {1.0f, 1.0f};
}

std::vector<TemplateSite> InputHandler::template_sites_for(const CommandMode& mode, f32 x0, f32 z0,
                                                           f32 x1, f32 z1) const {
    // A drag lays copies only when its lead (the mode's structure) is
    // DRAGBUILD, as Moho's ReleaseDrag allows.
    return template_sites(build_template_, x0, z0, x1, z1, mode.drag_build,
                          [&](const std::string& bp) { return footprint_of(bp); });
}

BuildGhost InputHandler::ghost_at(const sim::SimState& sim, f32 wx, f32 wz) const {
    return ghost_at(sim, sim.build_ghost_bp(), sim.build_ghost_foot_x(), sim.build_ghost_foot_z(),
                    wx, wz);
}

BuildGhost InputHandler::ghost_at(const sim::SimState& sim, const std::string& bp, f32 size_x,
                                  f32 size_z, f32 wx, f32 wz) const {
    BuildGhost ghost;
    ghost.blueprint_id = bp;
    ghost.x = wx;
    ghost.y = sim.terrain() ? sim.terrain()->get_terrain_height(wx, wz) : 0.0f;
    ghost.z = wz;
    ghost.cursor_x = wx;
    ghost.cursor_z = wz;
    sim::StructureSite pad = sim::StructureSite::of(wx, wz, size_x, size_z);
    if (mode_hooks_.can_place) {
        ghost.valid = mode_hooks_.can_place(player_army_, bp, wx, wz, 0);
        // can_place has read the blueprint's rules
        const auto& rules = sim.placement_rules(bp, [] { return sim::PlacementRules{}; });
        pad = sim::StructureSite::of(rules, wx, wz);
        ghost.y = sim::structure_elevation(sim, rules, wx, wz);
    } else if (const auto* grid = sim.pathfinding_grid()) {
        // Buildable unless the footprint covers impassable ground
        u32 gx0, gz0, gx1, gz1;
        grid->world_to_grid(wx - size_x * 0.5f, wz - size_z * 0.5f, gx0, gz0);
        grid->world_to_grid(wx + size_x * 0.5f, wz + size_z * 0.5f, gx1, gz1);
        for (u32 gz = gz0; gz <= gz1 && ghost.valid; ++gz) {
            for (u32 gx = gx0; gx <= gx1 && ghost.valid; ++gx) {
                ghost.valid = grid->get(gx, gz) != map::CellPassability::Impassable;
            }
        }
    }
    ghost.pad_x0 = pad.x0;
    ghost.pad_z0 = pad.z0;
    ghost.pad_x1 = pad.x1;
    ghost.pad_z1 = pad.z1;
    return ghost;
}

std::optional<BuildGhost> InputHandler::template_ghost(const sim::SimState& sim,
                                                       const CommandMode& mode, f32 x0, f32 z0,
                                                       f32 x1, f32 z1) const {
    if (snaps_to_deposit(sim, mode)) {
        snap_to_deposit(sim, mode, x0, z0);
        snap_to_deposit(sim, mode, x1, z1);
    }
    std::optional<BuildGhost> ghost;
    for (const TemplateSite& site : template_sites_for(mode, x0, z0, x1, z1)) {
        if (sim.has_playable_rect() && (site.x < sim.playable_x0() || site.x > sim.playable_x1() ||
                                        site.z < sim.playable_z0() || site.z > sim.playable_z1()))
            continue;
        const auto f = footprint_of(site.blueprint_id);
        BuildGhost g = ghost_at(sim, site.blueprint_id, f[0], f[1], site.x, site.z);
        if (ghost) ghost->line.push_back(std::move(g));
        else ghost = std::move(g);
    }
    return ghost;
}

std::optional<BuildGhost> InputHandler::build_ghost(const Renderer& renderer,
                                                    const sim::SimState& sim) const {
    if (sim.build_ghost_bp().empty() || !sim.terrain()) return std::nullopt;
    const f32 size_x = sim.build_ghost_foot_x();
    const f32 size_z = sim.build_ghost_foot_z();

    // The cursor on the ground, where the range overlays are drawn
    f64 mx = 0, my = 0;
    renderer.ui_mouse_position(mx, my);
    f32 wx = 0, wz = 0;
    const bool on_ground =
        world_at(renderer, sim, static_cast<f32>(mx), static_cast<f32>(my), wx, wz);
    // A build template: a ghost of each of its structures, each green or red
    // on its own, none for one off the playable area (Moho's
    // CBuildDragPreview), and no deposit snap but on FAF's data
    // (snaps_to_deposit).
    const CommandMode mode = mode_hooks_.current ? mode_hooks_.current() : CommandMode{};
    if (placing_template(mode) && (build_line_ || on_ground)) {
        const auto line = build_line_ ? *build_line_ : std::array<f32, 4>{wx, wz, wx, wz};
        auto ghost = template_ghost(sim, mode, line[0], line[1], line[2], line[3]);
        if (ghost) {
            ghost->cursor_x = on_ground ? wx : ghost->x;
            ghost->cursor_z = on_ground ? wz : ghost->z;
        }
        return ghost;
    }
    if (build_line_ && line_drag_build_) {
        const auto& l = *build_line_;
        const auto sites =
            sim::structure_line_sites(l[0], l[1], l[2], l[3], size_x, size_z, line_spacing_);
        BuildGhost ghost = ghost_at(sim, sites.front().first, sites.front().second);
        for (size_t i = 1; i < sites.size(); ++i) {
            ghost.line.push_back(ghost_at(sim, sites[i].first, sites[i].second));
        }
        ghost.cursor_x = on_ground ? wx : ghost.x;
        ghost.cursor_z = on_ground ? wz : ghost.z;
        return ghost;
    }
    if (!on_ground) return std::nullopt;
    const f32 cursor_x = wx;
    const f32 cursor_z = wz;
    snap_to_deposit(sim, mode_hooks_.current ? mode_hooks_.current() : CommandMode{}, wx, wz);
    // Where a build order at the cursor would place it
    sim::snap_structure_center(wx, wz, size_x, size_z);
    BuildGhost ghost = ghost_at(sim, wx, wz);
    ghost.cursor_x = cursor_x;
    ghost.cursor_z = cursor_z;
    return ghost;
}

} // namespace osc::renderer
