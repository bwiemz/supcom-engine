#pragma once

#include "core/types.hpp"
#include "sim/entity_id.hpp"

#include <functional>
#include <vector>
#include <string>
#include <iosfwd>

struct lua_State;

namespace osc::sim { class FrameView; class SimState; }
namespace osc::lua {
class LuaState;
struct InitConfig;
} // namespace osc::lua
namespace osc::vfs { class VirtualFileSystem; }
namespace osc::blueprints { class BlueprintStore; }

namespace osc::test {

/// Entity id of an army's commander (0-based army; lowest-id registered unit
/// with the COMMAND category, destroyed or not), or none if it has none. Tests
/// used to hardcode entity #1/#2, which only held when the ACUs happened to be
/// created before any prop (FAF); retail creates props and deposits first.
sim::EntityId army_acu_id(sim::SimState& sim, i32 army);

/// Lua helpers for the embedded test scripts, e.g. __osc_test_acu_id(army)
/// (1-based army, mirroring the Lua convention) -> entity id or nil; and
/// __osc_moho_pathing, whether the run paths as Moho's (no --grid-pathing), for the checks
/// whose numbers Moho's pathing changes.
void register_test_helpers(lua_State* L, bool moho_pathing);

/// Dependencies shared across all integration tests.
struct TestContext {
    sim::SimState& sim;
    lua::LuaState& lua_state;
    lua_State* L;
    vfs::VirtualFileSystem& vfs;
    blueprints::BlueprintStore& store;
};

void test_damage(TestContext& ctx);
void test_move(TestContext& ctx);
void test_fire(TestContext& ctx);
void test_economy(TestContext& ctx);
void test_build(TestContext& ctx);
void test_chain(TestContext& ctx);
void test_ai(TestContext& ctx);
void test_reclaim(TestContext& ctx);
void test_threat(TestContext& ctx);
void test_combat(TestContext& ctx);
void test_platoon(TestContext& ctx);
void test_repair(TestContext& ctx);
void test_upgrade(TestContext& ctx);
void test_capture(TestContext& ctx);
void test_capture_team(TestContext& ctx);
void test_path(TestContext& ctx);
void test_toggle(TestContext& ctx);
void test_enhance(TestContext& ctx);
void test_intel(TestContext& ctx);
void test_shield(TestContext& ctx);
void test_transport(TestContext& ctx);
void test_fow(TestContext& ctx);
void test_los(TestContext& ctx);
void test_stall(TestContext& ctx);
void test_jammer(TestContext& ctx);
void test_stub(TestContext& ctx);
void test_audio(TestContext& ctx);
void test_bone(TestContext& ctx);
void test_manip(TestContext& ctx);
void test_canpath(TestContext& ctx);
void test_armor(TestContext& ctx);
void test_vet(TestContext& ctx);
void test_wreck(TestContext& ctx);
void test_map_armies(TestContext& ctx);
void test_adjacency(TestContext& ctx);
void test_stats(TestContext& ctx);
void test_silo(TestContext& ctx);
void test_flags(TestContext& ctx);
void test_layercap(TestContext& ctx);
void test_massstub(TestContext& ctx);
void test_massstub2(TestContext& ctx);
void test_massstub3(TestContext& ctx);
void test_anim(TestContext& ctx);
void test_teamcolor(TestContext& ctx);
void test_normal(TestContext& ctx);
void test_prop(TestContext& ctx);
void test_scale(TestContext& ctx);
void test_specular(TestContext& ctx);
/// --lighting-test (M210a), in lighting_test.cpp.
void test_lighting(TestContext& ctx);
void test_map_parse(TestContext& ctx);
void test_terrain_glow(TestContext& ctx);
void test_campaign(TestContext& ctx);
/// --persist-test (M208c-a), in persist_test.cpp.
void test_persist(TestContext& ctx);
void test_waves(TestContext& ctx);
/// --strata-test (M212a), in strata_test.cpp.
void test_strata(TestContext& ctx);
/// --meshless-test, in meshless_test.cpp.
void test_meshless(TestContext& ctx);
/// --lod-test, in lod_test.cpp.
void test_lod(TestContext& ctx);
/// --mesh-load-test, in mesh_load_test.cpp.
void test_mesh_load(TestContext& ctx);
/// --scroll-render-test, in scroll_render_test.cpp.
void test_scroll_render(TestContext& ctx);
/// --camera-test (M217a), in camera_test.cpp.
void test_camera(TestContext& ctx);
/// --material-test (M211a), in material_test.cpp.
void test_material(TestContext& ctx);
/// --bloom-test (M211e), in bloom_test.cpp.
void test_bloom(TestContext& ctx);
/// --build-shader-test (M211f), in build_shader_test.cpp.
void test_build_shaders(TestContext& ctx);
/// --effect-mesh-test (M211g), in effect_mesh_test.cpp.
void test_effect_meshes(TestContext& ctx);

/// --dispatch-matrix-test: every mesh technique, fidelity and view.
void test_dispatch_matrix(TestContext& ctx, TestContext& ui);
/// --skinning-test (M211h), in skinning_test.cpp.
void test_skinning(TestContext& ctx);
/// --prop-material-test (M211i), in prop_material_test.cpp.
void test_prop_materials(TestContext& ctx);
/// --clipped-shadow-test (M211j), in clipped_shadow_test.cpp.
void test_clipped_shadows(TestContext& ctx);
/// --shadow-map-test (M210c), in shadow_map_test.cpp.
void test_shadow_map(TestContext& ctx);
/// --unit-intel-test (M215a) and --effect-intel-test (M215b), in
/// unit_intel_test.cpp.
void test_unit_intel(TestContext& ctx);
void test_effect_intel(TestContext& ctx);
/// --economy-overlay-test, in economy_overlay_test.cpp.
void test_economy_overlay(TestContext& ctx);
/// --attached-lifebar-test, in attached_lifebar_test.cpp.
void test_attached_lifebars(TestContext& ctx);
/// --strategic-icon-test (M215c), in strategic_icon_test.cpp.
void test_strategic_icons(TestContext& ctx);
/// --resource-icon-render-test, in resource_icon_render_test.cpp.
void test_resource_icon_render(TestContext& ctx);
/// --counter-intel-test (M215d), in counter_intel_test.cpp.
void test_counter_intel(TestContext& ctx);
/// --binding-tail-test (M184's tail), in binding_tail_test.cpp.
void test_binding_tail(TestContext& ctx);
/// --pod-rebuild-test, in pod_rebuild_test.cpp.
void test_pod_rebuild(TestContext& ctx);
/// --jammer-blip-test (M215e), in jammer_blip_test.cpp.
void test_jammer_blips(TestContext& ctx);
/// --intel-field-test (M215g), in intel_field_test.cpp.
void test_intel_fields(TestContext& ctx);
/// --destroyed-handle-test, in destroyed_handle_test.cpp.
void test_destroyed_handle(TestContext& ctx);
/// --patrol-test, in patrol_test.cpp.
void test_patrol(TestContext& ctx);
/// --beam-render-test (M214a), in beam_render_test.cpp.
void test_beam_render(TestContext& ctx);
/// --selection-render-test, in selection_render_test.cpp.
void test_selection_render(TestContext& ctx);
/// --ghost-render-test, in ghost_render_test.cpp.
void test_ghost_render(TestContext& ctx);
/// --mesh-texture-test, in mesh_texture_test.cpp.
void test_mesh_texture(TestContext& ctx);
/// --range-render-test, in range_render_test.cpp.
void test_range_render(TestContext& ctx);
/// --feedback-render-test, in feedback_render_test.cpp.
void test_feedback_render(TestContext& ctx);
/// --hull-facing-test, in hull_facing_test.cpp.
void test_hull_facing(TestContext& ctx);
/// --attack-reach-test, in attack_reach_test.cpp.
void test_attack_reach(TestContext& ctx);
/// --dual-test <dir> and --dual-lint <dir>, in dual_test.cpp.
bool dual_test_init(lua::InitConfig& config, const std::string& dir);
void test_dual(TestContext& ctx, const std::string& dir);
std::vector<std::string> dual_lint(const std::string& dir);
/// --footfall-test, in footfall_test.cpp.
void test_footfall(TestContext& ctx);
/// --trail-render-test (M214b), in trail_render_test.cpp.
void test_trail_render(TestContext& ctx);
/// --particle-render-test (M214c), in particle_render_test.cpp.
void test_particle_render(TestContext& ctx);
/// --water-render-test (M213a), in water_render_test.cpp.
void test_water_render(TestContext& ctx);
/// --sky-test (M210b), in sky_test.cpp.
void test_sky(TestContext& ctx);
/// --cartographic-test, in cartographic_test.cpp.
void test_cartographic(TestContext& ctx);
void test_cartographic_minimap(TestContext& ctx);
void test_world_fog(TestContext& ctx);
void test_fog_edge(TestContext& ctx);
void test_cartographic_main(TestContext& ctx);
void test_playable_boundary(TestContext& ctx);
void test_map_border(TestContext& ctx);
void test_minimap_meshes(TestContext& ctx);
void test_world_shapes(TestContext& ctx);
/// --skirt-render-test, in skirt_render_test.cpp.
void test_skirt_render(TestContext& ctx);
/// --gpu-pass-timing-test, in gpu_pass_timing_test.cpp.
void test_gpu_pass_timing(TestContext& ctx);
/// --shield-render-test (M211k), in shield_render_test.cpp.
void test_shield_render(TestContext& ctx);
/// --viz-render-test, in viz_render_test.cpp.
void test_viz_render(TestContext& ctx);
/// --mesh-capacity-test, in mesh_capacity_test.cpp.
void test_mesh_capacity(TestContext& ctx);
/// --water-reflection-test (M213b), in water_reflection_test.cpp.
void test_water_reflection(TestContext& ctx);
/// --refract-render-test (M214d), in refract_render_test.cpp.
void test_refract_render(TestContext& ctx);
/// --decal-render-test (M212b), in decal_render_test.cpp.
void test_decal_render(TestContext& ctx);
/// --runtime-decal-test (M212c), in runtime_decal_test.cpp.
void test_runtime_decal(TestContext& ctx);
/// --terrain-normal-render-test (M212e), in terrain_normal_render_test.cpp.
void test_terrain_normal_render(TestContext& ctx);
/// --colors-test (UI) and --army-colors-test, in colors_test.cpp.
void test_colors(TestContext& ctx);
void test_army_colors(TestContext& ctx);
void test_terrain_normal(TestContext& ctx);
void test_decal(TestContext& ctx);
void test_projectile(TestContext& ctx);
void test_weapon(TestContext& ctx);
void test_targeting(TestContext& ctx);
void test_aim(TestContext& ctx);
void test_script_orders(TestContext& ctx);
void test_death(TestContext& ctx);
void test_impact(TestContext& ctx);
void test_arc(TestContext& ctx);
void test_collide(TestContext& ctx);
void test_area(TestContext& ctx);
void test_drive(TestContext& ctx);
void test_steer(TestContext& ctx);
void test_crowd(TestContext& ctx);
void test_formation(TestContext& ctx);
void test_missile(TestContext& ctx);
void test_defence(TestContext& ctx);
void test_beam_weapon(TestContext& ctx);
void test_charge(TestContext& ctx);
void test_range(TestContext& ctx);
void test_ferry(TestContext& ctx);
void test_prebuilt(TestContext& ctx);
void test_transport_slots(TestContext& ctx);
void test_transport_pickup(TestContext& ctx);
void test_transport_drop(TestContext& ctx);
void test_assist_move(TestContext& ctx);
void test_assist_move_pickups(TestContext& ctx);
void test_reverse_load(TestContext& ctx);
void test_carrier(TestContext& ctx);
void test_right_click(TestContext& ctx);
void test_carrier_land(TestContext& ctx);
void test_change_army(TestContext& ctx);
void test_unit_cap(TestContext& ctx);
void test_unit_hooks(TestContext& ctx);
void test_notify_upgrade(TestContext& ctx);
void test_upgrade_orders(TestContext& ctx);
void test_issue_checks(TestContext& ctx);
void test_no_rush(TestContext& ctx);
void test_need_unpack(TestContext& ctx);
/// --weapon-retarget-test, in weapon_retarget_test.cpp.
void test_weapon_retarget(TestContext& ctx);
void test_guard_engage(TestContext& ctx);
void test_rebuilder_guard(TestContext& ctx);
void test_guard_abort(TestContext& ctx);
void test_mobile_build_start(TestContext& ctx);
void test_assist_beam(TestContext& ctx);
void test_build_site_join(TestContext& ctx);
void test_build_site_blocked(TestContext& ctx);
void test_drown(TestContext& ctx);
void test_layer_transition(TestContext& ctx);
void test_spawn_layer(TestContext& ctx);
void test_warp(TestContext& ctx);
void test_attack_move(TestContext& ctx);
void test_placement_layers(TestContext& ctx);
void test_yaw_only(TestContext& ctx);
void test_air_attack_run(TestContext& ctx);
void test_air_auto_engage(TestContext& ctx);
void test_air_turn(TestContext& ctx);
void test_air_staging(TestContext& ctx);
void test_factory_assist(TestContext& ctx);
void test_factory_rally(TestContext& ctx);
void test_naval_depth(TestContext& ctx);
void test_stun(TestContext& ctx);
void test_influence(TestContext& ctx);
void test_issue_handles(TestContext& ctx);
void test_terrain_tex(TestContext& ctx);
void test_shadow(TestContext& ctx);
void test_massstub4(TestContext& ctx);
void test_spatial(TestContext& ctx);
void test_unitsound(TestContext& ctx);
void test_medstub(TestContext& ctx);
void test_lowstub(TestContext& ctx);
void test_blend(TestContext& ctx);
void test_ui(TestContext& ctx);
void test_bitmap(TestContext& ctx);
void test_text(TestContext& ctx);
void test_edit(TestContext& ctx);
void test_controls(TestContext& ctx);
void test_uiboot(TestContext& ctx);
void test_uirender(TestContext& ctx);
void test_font(TestContext& ctx);
void test_scissor(TestContext& ctx);
void test_border_render(TestContext& ctx);
void test_edit_render(TestContext& ctx);
void test_itemlist_render(TestContext& ctx);
void test_scrollbar_render(TestContext& ctx);
void test_anim_render(TestContext& ctx);
void test_tiled_render(TestContext& ctx);
void test_input(TestContext& ctx);
void test_onframe(TestContext& ctx);
/// Retail in-game UI (M187): the engine drove uimain.StartGameUI and the
/// provider's StartLoadingDialog -> CreateGameInterface -> StopLoadingDialog.
/// `pump_frames(n)` advances n UI frames (threads, OnFrame); `play(n)` plays
/// n sim ticks as the game loop does (tick, sim beat to the UI, UI frames).
/// `click(x, z, shift)` is a world left-click under FA's command mode (true
/// if it issued a command).
void test_gameui(TestContext& ctx, const std::function<void(int)>& pump_frames,
                 const std::function<void(int)>& play,
                 const std::function<bool(f32, f32, bool)>& click,
                 const std::function<bool(const char*)>& sim_lua,
                 const std::function<int(f32, f32, f32, f32, bool)>& drag);

/// --victory-test: retail's /lua/victory.lua decides a real game. Every
/// other army loses its commander; the script defeats them (OnDefeat ->
/// SetArmyOutOfGame and Sync.GameResult), declares the survivor's victory
/// after its 15 s hold, and ends the session (EndGame); the UI hears each
/// result (DoGameResult) and NoteGameOver, and the sim ticks no more.
void test_victory_flow(TestContext& ctx, const std::function<void(int)>& pump_frames,
                       const std::function<void(int)>& play,
                       const std::function<bool(const char*)>& sim_lua);

/// --interp-test: army 1's ACU walks while the windowed loop runs four
/// frames per sim tick. Drawn between ticks, its position must change on
/// (nearly) every frame -- stepping with the ticks would change it on one
/// frame in four -- and always lie between its positions at the last two
/// ticks.
class InterpProbe {
public:
    /// Once per frame, after the frame's ticks, with the view it draws.
    void on_frame(sim::SimState& sim, const sim::FrameView& view,
                  const std::function<bool(const char*)>& sim_lua);
    bool done() const { return done_; }

private:
    void finish();

    sim::EntityId acu_{};
    int frames_ = 0;         // since the move order
    bool have_last_ = false;
    f32 last_[3] = {};
    int moving_frames_ = 0;  // the ACU moved between the last two ticks
    int changed_frames_ = 0; // ...and its drawn position changed this frame
    int off_segment_ = 0;    // drawn outside the two ticks' positions
    bool done_ = false;
};

/// --render-dump <file>: a scripted scene (army 1's tanks, a shield
/// generator and an engineer building, fighting army 2's bots, with army
/// 1's units selected) rendered offscreen at four frames per tick; every
/// 16th frame from tick 100 to 180 is written with Renderer::dump_frame.
/// Two runs give identical files, so a refactor of the render path can be
/// checked frame for frame against a dump taken before it.
class RenderDumpProbe {
public:
    explicit RenderDumpProbe(std::string path) : path_(std::move(path)) {}
    /// Once per frame, after render().
    void on_frame(sim::SimState& sim, const std::function<bool(const char*)>& sim_lua,
                  const std::function<void(const std::vector<sim::EntityId>&)>& select,
                  const std::function<void(std::ostream&)>& dump);
    bool done() const { return done_; }

private:
    std::string path_;
    std::string text_;
    int frames_ = 0;
    bool scene_ = false;
    bool selected_ = false;
    bool done_ = false;
};

void test_cursor_render(TestContext& ctx);
void test_drag_render(TestContext& ctx);
void test_emitter(TestContext& ctx);
void test_collision_beam(TestContext& ctx);
void test_decal_splat(TestContext& ctx);
void test_commands(TestContext& ctx);
void test_deposits(TestContext& ctx);
void test_beams(TestContext& ctx);
void test_vet_adj_render(TestContext& ctx);
void test_intel_overlay(TestContext& ctx);
void test_enhance_wreck_render(TestContext& ctx);
void test_vfx_render(TestContext& ctx);
void test_transport_silo_render(TestContext& ctx);
void test_profile(TestContext& ctx);

} // namespace osc::test
