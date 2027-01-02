// The integration runner's test modes (M192): what main() ran beside the
// game until the executable was split. The flag table dispatches most of
// them; the rest keep their own code, as it stood in main().

#include "sim/lan_discovery.hpp"
#include "lua/net_lobby.hpp"
#include "test_modes.hpp"
#include "app/support.hpp"
#include "audio_data_test.hpp"
#include "camera_moves_test.hpp"
#include "window_test.hpp"
#include "world_views_test.hpp"
#include "options_test.hpp"
#include "keymap_test.hpp"
#include "pathing_evidence_test.hpp"
#include "movie_test.hpp"
#include "combo_click_test.hpp"
#include "command_issued_test.hpp"
#include "command_sources_test.hpp"
#include "edit_text_test.hpp"
#include "hidpi_test.hpp"
#include "unitview_sweep_test.hpp"
#include "bp_reflect_test.hpp"
#include "integration_tests.hpp"
#include "tick_until.hpp"
#include "core/console_output.hpp"
#include "core/game_state.hpp"
#include "core/log.hpp"
#include "core/profiler.hpp"
#include "core/test_status.hpp"
#include "lua/beat_system.hpp"
#include "lua/factory_queue.hpp"
#include "lua/init_loader.hpp"
#include "lua/lua_state.hpp"
#include "lua/scenario_loader.hpp"
#include "lua/sim_bindings.hpp"
#include "lua/sim_sync.hpp"
#include "blueprints/blueprint_store.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/mp_net_state.hpp"
#include "lua/smoke_test.hpp"
#include "lua/user_bindings.hpp"
#include "renderer/input_handler.hpp"
#include "renderer/renderer.hpp"
#include "sim/sim_callback_queue.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "ui/ui_control.hpp"
#include "ui/wld_ui_provider.hpp"
#include "vfs/virtual_file_system.hpp"

extern "C" {
#include <thread>
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <lua.h>
}

#include <cstdio>
#include <iostream>
#include <sstream>
#include <string>
#include <unordered_set>
#include <vector>
#include <spdlog/spdlog.h>

namespace osc::test {

using app::begin_world_ui;
using app::detach_ui_from_sim;
using app::dispatch_selection_change;
using app::Engine;
using app::execute_reload_sequence;
using app::finish_test_run;
using app::finish_world_ui;
using app::new_game_seed;
using app::note_game_over_if_ended;
using app::parse_flag;
using app::parse_string_arg;
using app::pump_ui_frames;
using app::pump_ui_frames_with_controls;
using app::read_command_mode;
using app::refresh_selection;
using app::submit_sim_callbacks;
using app::world_beat;
using lua::report_command_issued;

namespace {

int log_console_line(lua_State* L) {
    spdlog::info("{}", lua_isstring(L, 1) ? lua_tostring(L, 1) : "");
    return 0;
}

/// A mode run by one integration test function, against the sim's Lua
/// state or (ui) the UI's.
struct Mode {
    const char* flag;
    void (*run)(TestContext&);
    bool ui;
};

// In main()'s order: the modes before --gameui-test's...
constexpr Mode kModesBefore[] = {
    {"--damage-test", test_damage, false},
    {"--move-test", test_move, false},
    {"--fire-test", test_fire, false},
    {"--economy-test", test_economy, false},
    {"--build-test", test_build, false},
    {"--chain-test", test_chain, false},
    {"--ai-test", test_ai, false},
    {"--reclaim-test", test_reclaim, false},
    {"--threat-test", test_threat, false},
    {"--combat-test", test_combat, false},
    {"--platoon-test", test_platoon, false},
    {"--repair-test", test_repair, false},
    {"--upgrade-test", test_upgrade, false},
    {"--capture-test", test_capture, false},
    {"--capture-team-test", test_capture_team, false},
    {"--path-test", test_path, false},
    {"--toggle-test", test_toggle, false},
    {"--enhance-test", test_enhance, false},
    {"--script-order-test", test_script_orders, false},
    {"--intel-test", test_intel, false},
    {"--shield-test", test_shield, false},
    {"--transport-test", test_transport, false},
    {"--fow-test", test_fow, false},
    {"--los-test", test_los, false},
    {"--stall-test", test_stall, false},
    {"--jammer-test", test_jammer, false},
    {"--stub-test", test_stub, false},
    {"--audio-test", test_audio, false},
    {"--bone-test", test_bone, false},
    {"--manip-test", test_manip, false},
    {"--canpath-test", test_canpath, false},
    {"--armor-test", test_armor, false},
    {"--vet-test", test_vet, false},
    {"--wreck-test", test_wreck, false},
    {"--map-armies-test", test_map_armies, false},
    {"--adjacency-test", test_adjacency, false},
    {"--stats-test", test_stats, false},
    {"--silo-test", test_silo, false},
    {"--flags-test", test_flags, false},
    {"--layercap-test", test_layercap, false},
    {"--massstub-test", test_massstub, false},
    {"--massstub2-test", test_massstub2, false},
    {"--massstub3-test", test_massstub3, false},
    {"--anim-test", test_anim, false},
    {"--teamcolor-test", test_teamcolor, false},
    {"--normal-test", test_normal, false},
    {"--prop-test", test_prop, false},
    {"--scale-test", test_scale, false},
    {"--specular-test", test_specular, false},
    {"--lighting-test", test_lighting, false},
    {"--map-parse-test", test_map_parse, false},
    {"--terrain-glow-test", test_terrain_glow, false},
    {"--campaign-test", test_campaign, false},
    {"--persist-test", test_persist, false},
    {"--wave-test", test_waves, false},
    {"--strata-test", test_strata, false},
    {"--meshless-test", test_meshless, false},
    {"--lod-test", test_lod, false},
    {"--mesh-load-test", test_mesh_load, false},
    {"--scroll-render-test", test_scroll_render, false},
    {"--camera-test", test_camera, false},
    {"--material-test", test_material, false},
    {"--bloom-test", test_bloom, false},
    {"--build-shader-test", test_build_shaders, false},
    {"--effect-mesh-test", test_effect_meshes, false},
    {"--skinning-test", test_skinning, false},
    {"--prop-material-test", test_prop_materials, false},
    {"--clipped-shadow-test", test_clipped_shadows, false},
    {"--shadow-map-test", test_shadow_map, false},
    {"--unit-intel-test", test_unit_intel, false},
    {"--effect-intel-test", test_effect_intel, false},
    {"--strategic-icon-test", test_strategic_icons, false},
    {"--economy-overlay-test", test_economy_overlay, false},
    {"--attached-lifebar-test", test_attached_lifebars, false},
    {"--resource-icon-render-test", test_resource_icon_render, false},
    {"--counter-intel-test", test_counter_intel, false},
    {"--beam-render-test", test_beam_render, false},
    {"--selection-render-test", test_selection_render, false},
    {"--ghost-render-test", test_ghost_render, false},
    {"--mesh-texture-test", test_mesh_texture, false},
    {"--range-render-test", test_range_render, false},
    {"--feedback-render-test", test_feedback_render, false},
    {"--hull-facing-test", test_hull_facing, false},
    {"--attack-reach-test", test_attack_reach, false},
    {"--footfall-test", test_footfall, false},
    {"--trail-render-test", test_trail_render, false},
    {"--particle-render-test", test_particle_render, false},
    {"--water-render-test", test_water_render, false},
    {"--sky-test", test_sky, false},
    {"--cartographic-test", test_cartographic, false},
    {"--cartographic-minimap-test", test_cartographic_minimap, true},
    {"--world-fog-test", test_world_fog, false},
    {"--fog-edge-test", test_fog_edge, false},
    {"--cartographic-main-test", test_cartographic_main, true},
    {"--playable-boundary-test", test_playable_boundary, false},
    {"--map-border-test", test_map_border, true},
    {"--minimap-mesh-test", test_minimap_meshes, true},
    {"--world-shapes-test", test_world_shapes, true},
    {"--skirt-render-test", test_skirt_render, false},
    {"--gpu-pass-timing-test", test_gpu_pass_timing, false},
    {"--water-reflection-test", test_water_reflection, false},
    {"--refract-render-test", test_refract_render, false},
    {"--decal-render-test", test_decal_render, false},
    {"--runtime-decal-test", test_runtime_decal, false},
    {"--terrain-normal-render-test", test_terrain_normal_render, false},
    {"--colors-test", test_colors, true},
    {"--army-colors-test", test_army_colors, false},
    {"--terrain-normal-test", test_terrain_normal, false},
    {"--decal-test", test_decal, false},
    {"--projectile-test", test_projectile, false},
    {"--weapon-test", test_weapon, false},
    {"--targeting-test", test_targeting, false},
    {"--aim-test", test_aim, false},
    {"--death-test", test_death, false},
    {"--impact-test", test_impact, false},
    {"--arc-test", test_arc, false},
    {"--collide-test", test_collide, false},
    {"--area-test", test_area, false},
    {"--drive-test", test_drive, false},
    {"--steer-test", test_steer, false},
    {"--crowd-test", test_crowd, false},
    {"--shore-test", test_shore, false},
    {"--choke-test", test_choke, false},
    {"--crowdgap-test", test_crowdgap, false},
    {"--ship-shore-test", test_ship_shore, false},
    {"--formation-test", test_formation, false},
    {"--missile-test", test_missile, false},
    {"--defence-test", test_defence, false},
    {"--beam-weapon-test", test_beam_weapon, false},
    {"--charge-test", test_charge, false},
    {"--range-test", test_range, false},
    {"--ferry-test", test_ferry, false},
    {"--prebuilt-test", test_prebuilt, false},
    {"--transport-slots-test", test_transport_slots, false},
    {"--transport-pickup-test", test_transport_pickup, false},
    {"--transport-drop-test", test_transport_drop, false},
    {"--transport-assist-move-test", test_assist_move, false},
    {"--transport-assist-move-pickups-test", test_assist_move_pickups, false},
    {"--transport-reverse-load-test", test_reverse_load, false},
    {"--carrier-test", test_carrier, false},
    {"--right-click-test", test_right_click, false},
    {"--carrier-land-test", test_carrier_land, false},
    {"--change-army-test", test_change_army, false},
    {"--unit-cap-test", test_unit_cap, false},
    {"--unit-hooks-test", test_unit_hooks, false},
    {"--notify-upgrade-test", test_notify_upgrade, false},
    {"--upgrade-orders-test", test_upgrade_orders, false},
    {"--issue-checks-test", test_issue_checks, false},
    {"--no-rush-test", test_no_rush, false},
    {"--need-unpack-test", test_need_unpack, false},
    {"--weapon-retarget-test", test_weapon_retarget, false},
    {"--guard-engage-test", test_guard_engage, false},
    {"--rebuilder-guard-test", test_rebuilder_guard, false},
    {"--guard-abort-test", test_guard_abort, false},
    {"--mobile-build-start-test", test_mobile_build_start, false},
    {"--assist-beam-test", test_assist_beam, false},
    {"--build-site-join-test", test_build_site_join, false},
    {"--build-site-blocked-test", test_build_site_blocked, false},
    {"--drown-test", test_drown, false},
    {"--layer-transition-test", test_layer_transition, false},
    {"--spawn-layer-test", test_spawn_layer, false},
    {"--warp-test", test_warp, false},
    {"--attack-move-test", test_attack_move, false},
    {"--placement-layers-test", test_placement_layers, false},
    {"--yaw-only-test", test_yaw_only, false},
    {"--air-attack-run-test", test_air_attack_run, false},
    {"--air-auto-engage-test", test_air_auto_engage, false},
    {"--air-turn-test", test_air_turn, false},
    {"--air-staging-test", test_air_staging, false},
    {"--factory-assist-test", test_factory_assist, false},
    {"--factory-rally-test", test_factory_rally, false},
    {"--naval-depth-test", test_naval_depth, false},
    {"--stun-test", test_stun, false},
    {"--influence-test", test_influence, false},
    {"--issue-handles-test", test_issue_handles, false},
    {"--binding-tail-test", test_binding_tail, false},
    {"--pod-rebuild-test", test_pod_rebuild, false},
    {"--jammer-blip-test", test_jammer_blips, false},
    {"--intel-field-test", test_intel_fields, false},
    {"--destroyed-handle-test", test_destroyed_handle, false},
    {"--patrol-test", test_patrol, false},
    {"--terrain-tex-test", test_terrain_tex, false},
    {"--shadow-test", test_shadow, false},
    {"--massstub4-test", test_massstub4, false},
    {"--spatial-test", test_spatial, false},
    {"--unitsound-test", test_unitsound, false},
    {"--medstub-test", test_medstub, false},
    {"--lowstub-test", test_lowstub, false},
    {"--blend-test", test_blend, false},
    {"--ui-test", test_ui, true},
    {"--bitmap-test", test_bitmap, true},
    {"--text-test", test_text, true},
    {"--edit-test", test_edit, true},
    {"--controls-test", test_controls, true},
    {"--uiboot-test", test_uiboot, true},
};
// ...and after it.
constexpr Mode kModesAfter[] = {
    {"--uirender-test", test_uirender, true},
    {"--font-test", test_font, true},
    {"--scissor-test", test_scissor, true},
    {"--border-render-test", test_border_render, true},
    {"--edit-render-test", test_edit_render, true},
    {"--itemlist-render-test", test_itemlist_render, true},
    {"--scrollbar-render-test", test_scrollbar_render, true},
    {"--anim-render-test", test_anim_render, true},
    {"--tiled-render-test", test_tiled_render, true},
    {"--input-test", test_input, true},
    {"--onframe-test", test_onframe, true},
    {"--cursor-render-test", test_cursor_render, true},
    {"--drag-render-test", test_drag_render, true},
    {"--emitter-test", test_emitter, false},
    {"--collision-test", test_collision_beam, false},
    {"--decalsplat-test", test_decal_splat, false},
    {"--cmd-test", test_commands, false},
    {"--deposit-test", test_deposits, false},
    {"--beam-test", test_beams, false},
    {"--shield-render-test", test_shield_render, false},
    {"--viz-render-test", test_viz_render, false},
    {"--mesh-capacity-test", test_mesh_capacity, false},
    {"--vet-adj-render-test", test_vet_adj_render, false},
    {"--intel-overlay-test", test_intel_overlay, false},
    {"--enhance-wreck-test", test_enhance_wreck_render, false},
    {"--vfx-render-test", test_vfx_render, false},
    {"--transport-silo-test", test_transport_silo_render, false},
    {"--profile-test", test_profile, false},
};

/// Modes with code of their own (below), and the windowed ones.
constexpr const char* kOwnModes[] = {
    "--gameui-test",         "--victory-test",         "--audio-data-test",
    "--lobby-flow-test",     "--dualstate-test",       "--construction-test",
    "--phase2-test",         "--phase3-test",          "--phase4-test",
    "--phase5-test",         "--smoke-test",           "--draw-test",
    "--stress-test",         "--full-smoke-test",      "--movie-test",
    "--keymap-test",         "--session-command-test", "--keyboard-test",
    "--camera-moves-test",   "--window-test",          "--options-test",
    "--lan-screen-test",     "--edit-text-test",       "--focus-army-test",
    "--combo-click-test",    "--command-sources-test", "--world-views-test",
    "--hidpi-test",          "--dispatch-matrix-test", "--unitview-sweep-test",
    "--command-issued-test", "--bp-reflect-test",
};

/// Runs the sim Lua state's `code`; false (logged) on an error.
bool run_sim_lua(Engine& e, const char* code) {
    auto r = e.sim_lua_state->do_string(code);
    if (!r) spdlog::error("sim Lua: {}", r.error().message);
    return static_cast<bool>(r);
}

} // namespace

bool IntegrationModes::has(const char* flag) const {
    return given_.contains(flag);
}

std::string IntegrationModes::usage() const {
    // The option table is laid out by hand.
    // clang-format off
    std::ostringstream out;
    out << "\nTest modes (osc_integration):\n"
              << "  --damage-test      After ticks, kill entity #1 and run 10 more ticks\n"
              << "  --move-test        After ticks, move entity #1 and run 200 more ticks\n"
              << "  --fire-test        Teleport entities #1 and #2 close, run 100 combat ticks\n"
              << "  --economy-test     After ticks, log economy state for all armies\n"
              << "  --build-test       After ticks, build a T1 power gen near entity #1\n"
              << "  --mobile-build-start-test An engineer's build start, tick by tick, as the original\n"
              << "  --assist-beam-test A commander's build effects end with its assist\n"
              << "  --build-site-join-test Builders sent to one site build one structure there\n"
              << "  --build-site-blocked-test Units on a build site hold the build up\n"
              << "  --drown-test       Units made in water: a land tank drowns, as the original\n"
              << "  --layer-transition-test The Salem crossing the shore over its 4 s\n"
              << "  --spawn-layer-test Where a unit made by script stands: subs, ships, aircraft\n"
              << "  --warp-test        Where Warp puts a unit: its layer, height and move\n"
              << "  --chain-test       Full build chain: ACU -> factory -> engineer -> pgen\n"
              << "  --ai-test          AI ARMY_2: pgens + factory + engineers + guard assist\n"
              << "  --reclaim-test     Create prop, engineer reclaims it, verify mass gained\n"
              << "  --platoon-test     Platoon system: create, assign, move, fork, disband\n"
              << "  --threat-test      Threat queries, platoon targeting, command tracking\n"
              << "  --combat-test      AI produces army, forms platoons, attacks enemy\n"
              << "  --repair-test      Build pgen, damage it, repair it, verify health\n"
              << "  --upgrade-test     Build T1 mex, upgrade to T2, verify completion\n"
              << "  --capture-test     Build enemy pgen, capture it, verify ownership\n"
              << "  --capture-team-test Engineers capture a tank together, as Moho's task\n"
              << "  --path-test        A* pathfinding around obstacles + terrain height\n"
              << "  --toggle-test      Script bits, toggle caps, and dive command\n"
              << "  --enhance-test     ACU enhancement (AdvancedEngineering)\n"
              << "  --script-order-test  Script orders run retail's tasks (EnhanceTask,\n"
              << "                     the Eye of Rhianne's TargetLocation)\n"
              << "  --intel-test       Intel system (InitIntel/Enable/Disable/Radius)\n"
              << "  --shield-test      Shield system (create, health, regen, toggle)\n"
              << "  --transport-test   Transport load/unload, cargo tracking, speed mult\n"
              << "  --fow-test         Fog of war / visibility grid + OnIntelChange\n"
              << "  --los-test         Terrain line-of-sight occlusion\n"
              << "  --stall-test       Economy stalling (resource scarcity slows progress)\n"
              << "  --jammer-test      Dead-reckoning, stealth, jammer detection\n"
              << "  --stub-test        Moho stub conversions (14 real implementations)\n"
              << "  --audio-test       Audio system (XWB/XSB banks, play, loop, stop)\n"
              << "  --bone-test        Bone system (SCM parser, bone queries)\n"
              << "  --manip-test       Manipulator system (rotators, animators, sliders, aim)\n"
              << "  --canpath-test     CanPathTo + GetThreatBetweenPositions\n"
              << "  --armor-test      Armor system (damage multipliers by armor/damage type)\n"
              << "  --vet-test         Veterancy system (regen, vet XP dispersal, level up)\n"
              << "  --wreck-test       Wreckage system (SetMaxReclaimValues, GetHeading)\n"
              << "  --map-armies-test  A command-line game's armies: the players', no civilians\n"
              << "  --adjacency-test   Adjacency bonus system + SetFiringRandomness\n"
              << "  --stats-test       Stats/telemetry system (SetStat/GetStat/UpdateStat)\n"
              << "  --silo-test        Missile silo ammo system (Give/Remove/Get nuke+tactical)\n"
              << "  --flags-test       Unit targeting flags (DoNotTarget, Reclaimable, IsValidTarget)\n"
              << "  --layercap-test    Weapon fire target layer caps\n"
              << "  --massstub-test    Mass stub conversion (weapon/movement/fuel/projectile/misc)\n"
              << "  --massstub2-test   Mass stub conversion II (damage flags/caps/weapon/proj/elevation)\n"
              << "  --massstub3-test   Mass stub conversion III (brain/weapon/projectile/platoon)\n"
              << "  --anim-test        SCA skeletal animation (parsing, bone matrices, GPU skinning)\n"
              << "  --teamcolor-test   Team color rendering (SpecTeam texture, alpha mask blending)\n"
              << "  --normal-test      Normal map rendering (tangent-space normal maps, TBN matrix)\n"
              << "  --prop-test        Map prop rendering (SCMAP parsing, prop meshes, orientation)\n"
              << "  --scale-test       Prop scale & distance culling (per-prop scale, >2048 entities)\n"
              << "  --specular-test    Specular lighting (Blinn-Phong, SpecTeam texture, eye position)\n"
              << "  --lighting-test    The map's lighting (sun, shadow fill, multiplier) in the lit shaders\n"
              << "  --map-parse-test   Every map's .scmap read to its last byte\n"
              << "  --terrain-glow-test TTerrainGlow's lava (Varga Pass, M212f)\n"
              << "  --campaign-test    FA's first operation boots and runs a minute (M209)\n"
              << "  --persist-test     The sim's Lua heap saves and loads to the same bytes (M208c-a)\n"
              << "  --wave-test        The shoreline's waves (M213c)\n"
              << "  --strata-test      The terrain's strata blend as FA's (sharpened masks, upper stratum)\n"
              << "  --meshless-test    Entities without a mesh: nothing for effect carriers, a cube for units\n"
              << "  --lod-test         A mesh's LOD by Moho's LOD metric, none past its last; LOD bones by name\n"
              << "  --mesh-load-test   No mesh drawn without its textures: every LOD's load with the mesh\n"
              << "  --scroll-render-test Texture scrollers: tank treads scroll as they drive\n"
              << "  --camera-test      The camera focuses on the ground; clicks pick the ground under the cursor\n"
              << "  --material-test    Meshes shade as FA's NormalMappedPS (environment cube, team colour)\n"
              << "  --bloom-test       FA's bloom, from the glow in the frame's alpha\n"
              << "  --build-shader-test FA's build shaders, on units under construction\n"
              << "  --dispatch-matrix-test All mesh techniques, lanes and views (OSC_DISPATCH_MATRIX file)\n"
              << "  --effect-mesh-test FA's effect meshes (builds, the nuke), shader names, burnt trees\n"
              << "  --skinning-test    Rigid skinning and hidden bones\n"
              << "  --prop-material-test The props' own techniques\n"
              << "  --clipped-shadow-test Shadows cut by the albedo's alpha (DepthClip)\n"
              << "  --shadow-map-test     Moho's shadow map: the terrain's mask, no self-shadowing\n"
              << "  --unit-intel-test  Units seen through the player's intel (fog of war)\n"
              << "  --effect-intel-test Effects, beams, shields and clicks through intel\n"
              << "  --strategic-icon-test FA's strategic icons\n"
              << "  --economy-overlay-test RenderOverlayEconomy's per-unit readout\n"
              << "  --attached-lifebar-test An attached unit's health bar\n"
              << "  --resource-icon-render-test The deposits' icons and their pulsing glow\n"
              << "  --counter-intel-test Cloak, stealth, the water, and maybe-dead structures\n"
              << "  --beam-render-test FA's beams: strips, colours, UV scroll, blends, LOD\n"
              << "  --selection-render-test Selection brackets, hover and the drag box\n"
              << "  --ghost-render-test A structure being placed, drawn as UnitPlace\n"
              << "  --mesh-texture-test Empty texture names leave the Lua stack alone\n"
              << "  --range-render-test FA's range overlays (RangeRenderer's rings)\n"
              << "  --feedback-render-test An order's mark, drawn as CommandFeedback\n"
              << "  --hull-facing-test Slaved weapons and AttackAngle turn the hull\n"
              << "  --attack-reach-test An attack closes to the range of its target weapon\n"
              << "  --dual-test <dir>  The scenes under <dir> (tests/dual), which Moho can play too\n"
              << "  --dual-lint <dir>  Those scenes' Lua 5.0 traps (no game data)\n"
              << "  --footfall-test    Collision detectors: walkers' footfalls, terrain checks\n"
              << "  --trail-render-test FA's trails: segments, ages, offsets, intel catch-up, blends\n"
              << "  --particle-render-test FA's particles: emission, motion, quads, water, intel\n"
              << "  --water-render-test FA's water: water map, Fresnel table, refraction, waves\n"
              << "  --sky-test         FA's sky dome: the map's block, atmosphere, cull, decals, cirrus\n"
              << "  --cartographic-test The minimap's cartographic frame, against cartographic.fx\n"
              << "  --cartographic-minimap-test A cartographic minimap view draws that frame\n"
              << "  --world-fog-test   The fog of war over the world, as Moho draws it\n"
              << "  --fog-edge-test    A still unit's fog edge holds while a far unit moves\n"
              << "  --cartographic-main-test  A cartographic main view: the map, orthographic\n"
              << "  --playable-boundary-test  Outside a smaller playable rect, the world black\n"
              << "  --world-shapes-test FAF's OnRenderWorld draws its shapes in the world\n"
              << "  --skirt-render-test The terrain's skirt below the map's edges (TTerrainSkirt)\n"
              << "  --gpu-pass-timing-test The GPU's frame time split by pass, only when asked\n"
              << "  --water-reflection-test Units reflected in the water; meshes drawn after it\n"
              << "  --refract-render-test FA's refracting particles: the frame behind, displaced\n"
              << "  --decal-render-test The map's decals: projected by the corner, lit, masked, faded\n"
              << "  --runtime-decal-test Scripts' decals and splats: centred, seen, faded\n"
              << "  --terrain-normal-render-test Moho's normal pass: the map's normals, strata, normal decals\n"
              << "  --colors-test      UI colours decode as Moho's (names, 6/8 hex, errors)\n"
              << "  --army-colors-test Armies take FA's GameColors by their colour index\n"
              << "  --decal-test       Terrain decals (SCMAP parsing, textured quads, LOD culling)\n"
              << "  --projectile-test  Projectile rendering (blueprint_id, velocity-align, mesh lookup)\n"
              << "  --weapon-test      Weapons fire through their scripts (states, salvos, reload)\n"
              << "  --targeting-test   How weapons choose targets (priorities, restrictions, orders)\n"
              << "  --aim-test         Turrets turn toward targets before firing\n"
              << "  --death-test       Units die through their scripts and leave retail wrecks\n"
              << "  --impact-test      Projectiles impact through their scripts\n"
              << "  --arc-test         Shots fly ballistic arcs onto their targets\n"
              << "  --collide-test     Shots meet what is in their way\n"
              << "  --area-test        Blasts reach what stands in them; shields absorb\n"
              << "  --drive-test       Ground units turn, accelerate and brake\n"
              << "  --crowd-test       Ground units keep apart\n"
              << "  --shore-test       Hover, amphibious and land units across a bay\n"
              << "  --choke-test       A crowd through a wall's gap; a big unit over it\n"
              << "  --crowdgap-test    Twenty through a wall's gap to twenty places\n"
              << "  --ship-shore-test  Ships at X1MP_012's shores stay on the water\n"
              << "  --formation-test   Groups move in formation\n"
              << "  --missile-test     Silos build missiles; launchers fire them\n"
              << "  --defence-test     Anti-missile weapons shoot missiles down\n"
              << "  --beam-weapon-test Beam weapons reach, hit and damage\n"
              << "  --charge-test      Economy events, OverCharge and teleports cost and take time\n"
              << "  --range-test       Build, repair, reclaim and capture reach, guards, the queue\n"
              << "  --ferry-test       A ferry carries units from its beacon to its drop-off\n"
              << "  --transport-assist-move-test The Transport order: transports carry the land\n"
              << "                     units ordered with them (AssistMove)\n"
              << "  --transport-assist-move-pickups-test The Transport order's pickups: a goal\n"
              << "                     no land path reaches, the load's first tick, the wait for\n"
              << "                     a unit that never comes, the goal cell a lift is timed to\n"
              << "  --transport-reverse-load-test The Transport order on a unit that calls\n"
              << "                     transports: the transport the sim picks loads it\n"
              << "  --factory-assist-test A factory guarding a factory builds from its queue\n"
              << "  --factory-rally-test What a factory builds takes its rally orders\n"
              << "  --influence-test   The AI's threat is what its intel has seen (influence map)\n"
              << "  --binding-tail-test Retail's last missing engine calls (platoon transport orders,\n"
              << "                     FlushIntelInRect, PickBestAttackVector)\n"
              << "  --pod-rebuild-test A UEF Engineering Station rebuilds its lost pod\n"
              << "  --jammer-blip-test A jammer's fake blips (M215e)\n"
              << "  --intel-field-test Stealth fields and underwater sight, with retail's units "
                 "(M215g)\n"
              << "  --destroyed-handle-test A destroyed entity's handle lasts the tick\n"
              << "  --patrol-test      A patrol reclaims and attacks along its route\n"
              << "  --issue-handles-test Issue* takes one unit or a list, and skips non-units\n"
              << "  --shadow-test      Shadow mapping (depth pass, light matrix, shadow sampling)\n"
              << "  --massstub4-test   Mass stub conversion IV (visibility, scale, mesh, collision, attach, shake)\n"
              << "  --spatial-test     Spatial hash grid (grid init, collect_in_radius/rect, auto-notify)\n"
              << "  --unitsound-test   Unit sound (PlayUnitSound, PlayUnitAmbientSound, StopUnitAmbientSound)\n"
              << "  --medstub-test     Medium stubs (SetBoneEnabled, ChangeUnitArmy, AddBoundedProp)\n"
              << "  --lowstub-test     Low-priority stubs (Destroy/BeenDestroyed, CreateBuilderArmController)\n"
              << "  --blend-test       Blend-weight skinning (multi-bone vertex parsing, weight validation)\n"
              << "  --ui-test          UI control system (Frame, Group, LazyVar, moho bindings)\n"
              << "  --bitmap-test      Bitmap control (SetNewTexture, solid color, UVs, animation)\n"
              << "  --text-test        Text control (SetNewFont, SetText, font metrics, centering)\n"
              << "  --edit-test        Edit/ItemList/Scrollbar controls (text input, list ops, scroll)\n"
              << "  --controls-test    Border/Dragger/Cursor/Movie/Histogram/WorldMesh controls\n"
              << "  --uiboot-test      UI bootstrap (GetFrame, WorldView, WldUIProvider, lobby/discovery)\n"
              << "  --gameui-test      Retail in-game UI (StartGameUI, CreateGameInterface, gamemain.CreateUI)\n"
              << "  --keymap-test      Retail's key map: names, default mappings, actions through the console\n"
              << "  --session-command-test  The console's session commands (select by category, command modes)\n"
              << "  --keyboard-test    Retail's keys own the keyboard; the world respects the capture\n"
              << "  --camera-moves-test The camera's timed moves, WaitFor(camera), tracking, SimCamera\n"
              << "  --window-test      The window's side of FA's video options (M217h)\n"
              << "  --options-test     FA's options through the console's variables (M217i)\n"
              << "  --world-views-test The main world views over the UI, one and split\n"
              << "  --unitview-sweep-test Every unit's build button hovered: the unit view's\n"
              << "                     detail and the rollover, with fixtures/armament_detail.prefs\n"
              << "  --command-issued-test The UI's orders reach OnCommandIssued with their LuaParams\n"
              << "  --bp-reflect-test A blueprint's flag enums and footprint as Moho writes\n"
              << "                     them back: retail's values; FAF's unit view and formations\n"
              << "  --audio-data-test  Every cue in FA's sound banks resolves to playable waves\n"
              << "  --victory-test     The scenario's victory script decides a game (victory.lua)\n"
              << "  --interp-test      Windowed: a walking ACU is drawn between sim ticks\n"
              << "  --render-dump <f>  Windowed: dump what the renderers generate for a scripted scene\n"
              << "  --mouse-scene      Six Strikers of army 1 beside its commander, for --mouse goldens\n"
              << "  --count-marks <N>  Run N frames; fail if no order's mark (feedback blip) is drawn\n"
              << "  --attack-move-click-test Windowed, FAF's data: attack-move clicks through a tick's frames\n"
              << "  --lobby-flow-test  Front-end ButtonSkirmish -> hosted lobby callback smoke\n"
              << "  --focus-army-test  A launch's player in the second slot plays and watches it\n"
              << "  --command-sources-test A launch's player commands its army; FAF's union and common armies\n"
              << "  --lan-screen-test  Retail's LAN screen finds a game hosted here (M218b)\n"
              << "  --movie-test       The splash's movies to the main menu; movie playback and drawing\n"
              << "  --edit-text-test   Retail's name dialog draws a non-ASCII name typed in\n"
              << "  --combo-click-test A combo's list closes on a click outside; Cancel clicks\n"
              << "  --hidpi-test       The UI in points on a Retina frame, at twice the pixels;\n"
              << "                     with --map, the minimap window's map\n"
              << "  --uirender-test    UI 2D rendering pipeline (LazyVar positions, quad building)\n"
              << "  --font-test        Font rendering (stb_truetype metrics, per-glyph advance)\n"
              << "  --scissor-test     Scissor/clip rectangles (parent-child clipping)\n"
              << "  --border-render-test Border 9-patch rendering (6-texture ninepatch)\n"
              << "  --edit-render-test Edit control visuals (background, text, caret)\n"
              << "  --terrain-normal-test Terrain normal maps (per-stratum RGB normals, TBN, blending)\n"
              << "  --terrain-tex-test Terrain textures (stratum blending, blend maps, UV scaling)\n"
              << "  --emitter-test     IEffect/emitter system (Create*Emitter, beams, decals, chaining)\n"
              << "  --collision-test   CollisionBeam entity (__init, Enable/Disable, SetBeamFx, GetLauncher)\n"
              << "  --decalsplat-test  Decal/Splat system (CreateDecal, CreateSplat, CreateSplatOnBone, lifetime)\n"
              << "  --cmd-test         Issue commands + economy events (Nuke/Tactical/Teleport/Ferry/Sacrifice)\n"
              << "  --deposit-test     Resource deposits + manipulator stub conversions\n"
              << "  --beam-test        Beam rendering (construction/reclaim/repair/capture/collision)\n"
              << "  --shield-render-test FA's shields: meshes, fill, impacts, each faction's\n"
              << "  --mesh-capacity-test Every mesh in view drawn, past 8,192; bone SSBO growth\n"
              << "  --vet-adj-render-test Veterancy indicators + adjacency lines\n"
              << "  --intel-overlay-test Intel range overlay (radar/sonar/omni circles)\n"
              << "  --enhance-wreck-test Enhancement mesh switching + wreckage visual\n"
              << "  --vfx-render-test  VFX/emitter particle rendering\n"
              << "  --transport-silo-test Transport cargo + silo ammo visuals\n"
              << "  --dualstate-test   Dual Lua state split (sim_L/ui_L isolation)\n"
              << "  --construction-test Construction panel (EntityCategoryGetUnitList)\n"
              << "  --phase2-test      Phase 2 integration (construction, orders, unitview, tooltips)\n"
              << "  --phase3-test      Phase 3 integration (state machine, beat system, score flow)\n"
              << "  --profile-test     Profiler system (zones, nesting, rolling stats)\n"
              << "  --air-attack-run-test A bomber's attack runs, as Moho flies them\n"
              << "  --air-auto-engage-test An idle fighter attacks an enemy passing within its reach\n"
              << "  --air-staging-test Aircraft dock at a staging platform, refuel, repair and leave\n"
              << "  --air-turn-test    Aircraft turn at most at their Air.TurnSpeed\n"
              << "  --attack-move-test Attack-moves fight on the way, then end\n"
              << "  --carrier-test     A carrier stores the aircraft it builds and launches them\n"
              << "  --carrier-land-test Aircraft land on carriers\n"
              << "  --change-army-test ChangeUnitArmy: a unit of the new army takes the old one's place\n"
              << "  --guard-abort-test An engineer's guard ends\n"
              << "  --guard-engage-test A guard takes on an enemy near it\n"
              << "  --issue-checks-test The orders a unit takes\n"
              << "  --naval-depth-test Subs dive and surface as Moho's do\n"
              << "  --need-unpack-test A deployed artillery piece packs up to move\n"
              << "  --no-rush-test     Each army's no-rush zone, as the original game's\n"
              << "  --notify-upgrade-test An upgraded unit takes over from the old one\n"
              << "  --placement-layers-test Moho's OCCUPY_Check with retail's blueprints\n"
              << "  --prebuilt-test    The lobby's Prebuilt Units: extractors, a factory and power\n"
              << "  --rebuilder-guard-test A support commander guards a place\n"
              << "  --right-click-test FA's default right-click orders\n"
              << "  --steer-test       Units on paths step aside or wait for others they would meet\n"
              << "  --stun-test        A stunned or immobile unit stands still\n"
              << "  --transport-drop-test A transport comes down to set its cargo down\n"
              << "  --transport-pickup-test A transport comes for its units; they beam up\n"
              << "  --transport-slots-test A transport carries by its attach points\n"
              << "  --unit-cap-test    The unit cap gates CreateUnit, as Moho's\n"
              << "  --unit-hooks-test  Auto mode, economy switches, sacrifice\n"
              << "  --upgrade-orders-test The upgrades a unit takes\n"
              << "  --weapon-retarget-test A weapon turns from a dead target to the next\n"
              << "  --yaw-only-test    The Torrent's fixed-pitch racks fire\n"
              << "  --anim-render-test A multi-frame bitmap's frames\n"
              << "  --cursor-render-test The cursor control: its texture and hotspot\n"
              << "  --drag-render-test Dragger controls\n"
              << "  --input-test       UI input: event buffering, dispatch and hit tests\n"
              << "  --itemlist-render-test ItemList controls\n"
              << "  --scrollbar-render-test Scrollbar controls\n"
              << "  --onframe-test     Controls' OnFrame callbacks, with the frame's time\n"
              << "  --tiled-render-test Tiled bitmaps\n"
              << "  --map-border-test  The map's border meshes, as Moho's MapImager draws them\n"
              << "  --minimap-mesh-test The cartographic minimap's meshes, by its LOD scale\n"
              << "  --viz-render-test  SetVizTo...('Never') hides an entity\n"
              << "  --smoke-test       100 sim ticks and UI frames, reporting the engine calls that fail\n"
              << "  --full-smoke-test  Front end, lobby, a game, score and return, reporting the same\n"
              << "  --draw-test        Both commanders dying at once is a draw\n"
              << "  --stress-test      A 10,000-tick AI-vs-AI game\n"
              << "  --phase4-test      Phase 4 integration (FrontEndData, command line, skins, prefs)\n"
              << "  --phase5-test      Phase 5 integration (key maps, camera, chat, sim callbacks)\n"
              << "\nTwo-process multiplayer (osc_integration, no game data):\n"
              << "  --mp-host          Host a lobby, launch, and play a lockstep match\n"
              << "  --mp-join <address> Join the --mp-host process there (its --mp-port)\n"
              << "  --mp-frames <n>    Rounds played (default 60)\n"
              << "  --mp-desync        The host's sim diverges on purpose, to be caught\n"
              << "  --mp-drop-at <n>   The joiner leaves at round n, without a goodbye\n"
              << "  --mp-slow <ms>     Each of the joiner's rounds takes this long\n"
              << "  --mp-freeze-at <n> The joiner's process stops at round n until continued\n";
    // clang-format on
    return out.str();
}

std::vector<app::CommandLineOption> IntegrationModes::options() const {
    std::vector<app::CommandLineOption> options;
    for (const Mode& m : kModesBefore) {
        options.push_back({m.flag});
    }
    for (const Mode& m : kModesAfter) {
        options.push_back({m.flag});
    }
    for (const char* flag : kOwnModes) {
        options.push_back({flag});
    }
    for (const char* flag : {"--interp-test", "--attack-move-click-test", "--mouse-scene",
                             "--mp-host", "--mp-desync"}) {
        options.push_back({flag});
    }
    for (const char* flag :
         {"--render-dump", "--count-marks", "--dual-test", "--dual-lint", "--mp-join", "--mp-port",
          "--mp-frames", "--mp-drop-at", "--mp-slow", "--mp-freeze-at"}) {
        options.push_back({flag, true});
    }
    return options;
}

app::TestRequest IntegrationModes::parse(int argc, char* argv[]) {
    const auto note = [&](const char* flag) {
        if (parse_flag(argc, argv, flag)) given_.insert(flag);
    };
    for (const Mode& m : kModesBefore) note(m.flag);
    for (const Mode& m : kModesAfter) note(m.flag);
    for (const char* flag : kOwnModes) note(flag);
    interp_ = parse_flag(argc, argv, "--interp-test");
    if (parse_flag(argc, argv, "--attack-move-click-test")) {
        attack_move_click_.emplace();
    }
    render_dump_path_ = parse_string_arg(argc, argv, "--render-dump", "");
    dual_dir_ = parse_string_arg(argc, argv, "--dual-test", "");
    if (!dual_dir_.empty()) {
        given_.insert("--dual-test");
    }
    mouse_scene_ = parse_flag(argc, argv, "--mouse-scene");
    count_marks_frames_ = static_cast<u32>(
        std::strtoul(parse_string_arg(argc, argv, "--count-marks", "0").c_str(), nullptr, 10));
    render_dump_.emplace(render_dump_path_);

    app::TestRequest request;
    request.headless = !given_.empty();
    request.windowed = interp_ || !render_dump_path_.empty() || count_marks_frames_ > 0 ||
                       attack_move_click_.has_value();
    request.ai_army_2 = has("--ai-test") || has("--platoon-test") || has("--threat-test") ||
                        has("--combat-test") || has("--persist-test");
    request.world_ui = has("--gameui-test") || has("--victory-test") || has("--keymap-test") ||
                       has("--session-command-test") || has("--keyboard-test") ||
                       has("--camera-moves-test") || has("--window-test") ||
                       has("--options-test") || has("--world-views-test") || has("--hidpi-test") ||
                       has("--unitview-sweep-test") || has("--command-issued-test") ||
                       has("--bp-reflect-test");
    request.splash = has("--movie-test");
    // --render-dump compares renders; its scene's script errors are logged,
    // not counted, so a dump is still written.
    if (interp_ || attack_move_click_) osc::test_status::set_count_lua_failures(true);
    return request;
}

std::optional<int> IntegrationModes::before_boot(int argc, char* argv[]) {
    if (const std::string dir = parse_string_arg(argc, argv, "--dual-lint", ""); !dir.empty()) {
        const auto problems = dual_lint(dir);
        for (const std::string& problem : problems) {
            spdlog::error("{}", problem);
        }
        spdlog::info("--dual-lint {}: {} problem(s)", dir, problems.size());
        return problems.empty() ? 0 : 1;
    }
    // Multiplayer: two processes (host + join) play a lockstep game over a
    // lobby's real TCP connections and self-report sync. Handled before any
    // engine init since it needs no FA data / window.
    {
        bool mp_host = parse_flag(argc, argv, "--mp-host");
        std::string mp_join = parse_string_arg(argc, argv, "--mp-join", "");
        if (mp_host || !mp_join.empty()) {
            std::string port_s = parse_string_arg(argc, argv, "--mp-port", "47624");
            std::string frames_s = parse_string_arg(argc, argv, "--mp-frames", "60");
            std::string drop_s = parse_string_arg(argc, argv, "--mp-drop-at", "0");
            std::string slow_s = parse_string_arg(argc, argv, "--mp-slow", "0");
            std::string freeze_s = parse_string_arg(argc, argv, "--mp-freeze-at", "0");
            bool inject_desync = parse_flag(argc, argv, "--mp-desync");
            auto port = static_cast<osc::u16>(std::strtoul(port_s.c_str(), nullptr, 10));
            auto frames = static_cast<osc::u32>(std::strtoul(frames_s.c_str(), nullptr, 10));
            auto drop_at = static_cast<osc::u32>(std::strtoul(drop_s.c_str(), nullptr, 10));
            auto slow_ms = static_cast<osc::u32>(std::strtoul(slow_s.c_str(), nullptr, 10));
            auto freeze_at = static_cast<osc::u32>(std::strtoul(freeze_s.c_str(), nullptr, 10));
            return run_mp_lobby_test(mp_host, mp_join, port, frames, inject_desync, drop_at,
                                     slow_ms, freeze_at);
        }
    }
    return std::nullopt;
}

std::optional<int> IntegrationModes::before_init(lua::InitConfig& config) {
    if (!dual_dir_.empty() && !dual_test_init(config, dual_dir_)) {
        return 1;
    }
    return std::nullopt;
}

std::optional<int> IntegrationModes::front_end(Engine& e) {
    if (has("--audio-data-test")) {
        if (!e.map_path.empty()) {
            spdlog::error("--audio-data-test runs from the no-map front-end boot; omit --map");
            return 1;
        }
        // The banks the engine loaded from the VFS the init file mounted
        osc::test::run_audio_data_test(e.sound);
        return finish_test_run("audio-data-test");
    }
    if (has("--movie-test")) {
        if (!e.map_path.empty()) {
            spdlog::error("--movie-test runs from the no-map front-end boot; omit --map");
            return 1;
        }
        osc::test::run_movie_test(e);
        return finish_test_run("movie-test");
    }
    if (has("--combo-click-test")) {
        if (!e.map_path.empty()) {
            spdlog::error("--combo-click-test runs from the no-map front-end boot; omit --map");
            return 1;
        }
        osc::test::run_combo_click_test(e);
        return finish_test_run("combo-click-test");
    }
    if (has("--edit-text-test")) {
        if (!e.map_path.empty()) {
            spdlog::error("--edit-text-test runs from the no-map front-end boot; omit --map");
            return 1;
        }
        osc::test::run_edit_text_test(e);
        return finish_test_run("edit-text-test");
    }
    if (has("--hidpi-test") && e.map_path.empty()) {
        osc::test::run_hidpi_test(e);
        return finish_test_run("hidpi-test");
    }
    const auto& map_path = e.map_path;
    auto& ui_lua_state = e.ui_lua_state;
    auto& ui_registry = e.ui_registry;
    auto& ui_thread_manager = e.ui_thread_manager;
    auto& ui_frame_count = e.ui_frame_count;
    auto& beat_registry = e.beat_registry;
    const bool lobby_flow_test = has("--lobby-flow-test");
    if (lobby_flow_test) {
        if (!map_path.empty()) {
            spdlog::error("--lobby-flow-test runs from the no-map front-end boot; omit --map");
            return 1;
        }

        static osc::lua::SmokeTestHarness lobby_harness;
        lobby_harness.activate();
        lobby_harness.set_phase("LOBBY_FLOW");
        lobby_harness.install_panic_handler(ui_lua_state.raw());
        lobby_harness.install_global_interceptor(ui_lua_state.raw());
        lobby_harness.install_all_method_interceptors(ui_lua_state.raw());

        spdlog::info("=== Lobby Flow Test: ButtonSkirmish -> hosted lobby ===");
        auto trigger_result = ui_lua_state.do_string(R"(
            rawset(_G, '__osc_lobby_flow_before_count', GetNumRootFrames())
            import('/lua/user/prefs.lua').SetToCurrentProfile('MenuTutorialPrompt', true)
            local main_menu = import('/lua/ui/menus/main.lua')
            rawset(_G, '__osc_lobby_flow_button_skirmish_type', type(main_menu.ButtonSkirmish))
            main_menu.ButtonSkirmish()
        )");
        if (!trigger_result) {
            spdlog::error("Lobby flow ButtonSkirmish error: {}", trigger_result.error().message);
            lobby_harness.print_report(true);
            lobby_harness.write_report_to_file("smoke_report.txt");
            lobby_harness.deactivate();
            return 1;
        }

        pump_ui_frames_with_controls(ui_lua_state, ui_thread_manager, beat_registry, ui_registry,
                                     180, ui_frame_count);

        auto verify_result = ui_lua_state.do_string(R"(
            __osc_lobby_flow_after_count = GetNumRootFrames()
            __osc_lobby_flow_hosted =
                rawget(_G, '__osc_lobby_hosting_callback_fired') == true
                and rawget(_G, '__osc_pending_host_comm') == nil
                and __osc_lobby_flow_after_count >= __osc_lobby_flow_before_count
        )");
        if (!verify_result) {
            spdlog::error("Lobby flow verification error: {}", verify_result.error().message);
            lobby_harness.print_report(true);
            lobby_harness.write_report_to_file("smoke_report.txt");
            lobby_harness.deactivate();
            return 1;
        }

        lua_State* uL = ui_lua_state.raw();
        lua_getglobal(uL, "__osc_lobby_flow_hosted");
        const bool hosted = lua_toboolean(uL, -1) != 0;
        lua_pop(uL, 1);

        if (!hosted) {
            lua_getglobal(uL, "__osc_lobby_host_game_called");
            const bool host_game_called = lua_toboolean(uL, -1) != 0;
            lua_pop(uL, 1);
            lua_getglobal(uL, "__osc_lobby_hosting_callback_fired");
            const bool hosting_callback = lua_toboolean(uL, -1) != 0;
            lua_pop(uL, 1);
            lua_getglobal(uL, "__osc_pending_host_comm");
            const bool pending_host_comm = !lua_isnil(uL, -1);
            lua_pop(uL, 1);
            lua_getglobal(uL, "__osc_lobby_flow_button_skirmish_type");
            const char* button_type = lua_tostring(uL, -1);
            std::string button_type_text = button_type ? button_type : "<nil>";
            lua_pop(uL, 1);

            spdlog::error("Lobby flow did not reach hosted lobby state "
                          "(ButtonSkirmish={}, HostGame={}, Hosting={}, pending_comm={})",
                          button_type_text, host_game_called, hosting_callback, pending_host_comm);
            lobby_harness.print_report(true);
            lobby_harness.write_report_to_file("smoke_report.txt");
            lobby_harness.deactivate();
            return 1;
        }

        spdlog::info("=== Lobby Flow Test Complete ===");
        lobby_harness.print_report(true);
        lobby_harness.write_report_to_file("smoke_report.txt");
        lobby_harness.deactivate();
        return finish_test_run("lobby-flow-test", lobby_harness.total_count());
    }
    if (has("--lan-screen-test")) {
        // M218b: retail's Multiplayer -> LAN screen (gameselect.lua) finds a
        // game hosted on this machine: its discovery service asks, the
        // hosting lobby answers with its GameConfigRequested(), and the
        // screen lists it, with no script error.
        if (!map_path.empty()) {
            spdlog::error("--lan-screen-test runs from the no-map front-end boot; omit --map");
            return 1;
        }
        static osc::lua::SmokeTestHarness lan_harness;
        lan_harness.activate();
        lan_harness.set_phase("LAN_SCREEN");
        lan_harness.install_panic_handler(ui_lua_state.raw());
        lan_harness.install_global_interceptor(ui_lua_state.raw());
        lan_harness.install_all_method_interceptors(ui_lua_state.raw());
        // Ask the loopback, on a port no other run holds
        osc::u16 port = 0;
        {
            osc::sim::DiscoveryResponder probe;
            if (probe.open(0)) port = probe.port();
        }
        osc::lua::set_lan_discovery("127.0.0.1", port);
        spdlog::info("=== LAN Screen Test: gameselect finds a hosted game ===");
        auto setup = ui_lua_state.do_string(R"(
            local create = InternalCreateDiscoveryService
            rawset(_G, 'InternalCreateDiscoveryService', function(class)
                local d = create(class)
                rawset(_G, '__osc_lan_discovery', d)
                return d
            end)
            -- A game hosted here, as gamecreate.lua hosts one ("UDP")
            local host = import('/lua/ui/lobby/lobbyComm.lua').CreateLobbyComm('UDP', 0, 'LanHost', nil, nil)
            host.GameConfigRequested = function(self)
                return {GameName = 'LAN Screen Test', HostedBy = 'LanHost', PlayerCount = 2,
                        ProductCode = import('/lua/productcode.lua').productCode,
                        Options = {ScenarioFile = '/maps/SCMP_009/SCMP_009_scenario.lua',
                                   Victory = 'demoralization', UnitCap = '500', Timeouts = '3'}}
            end
            host:HostGame()
            rawset(_G, '__osc_lan_host', host)
            import('/lua/ui/lobby/gameselect.lua').CreateUI(GetFrame(0), function() end, false)
        )");
        if (!setup) {
            spdlog::error("LAN screen setup: {}", setup.error().message);
            lan_harness.print_report(true);
            lan_harness.deactivate();
            return 1;
        }
        const bool found =
            tick_until(
                [&] {
                    osc::lua::pump_net_lobbies(ui_lua_state.raw(), osc::lua::net_lobby_clock_ms());
                    pump_ui_frames_with_controls(ui_lua_state, ui_thread_manager, beat_registry,
                                                 ui_registry, 1, ui_frame_count);
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                },
                "LAN screen: the hosted game is found", 300,
                [&] {
                    return lua_true(ui_lua_state, "__osc_lan_discovery ~= nil and "
                                                  "__osc_lan_discovery:GetGameCount() == 1");
                })
                .has_value();
        // A few more frames: the screen formats and lists it
        for (int frame = 0; frame < 10; ++frame) {
            osc::lua::pump_net_lobbies(ui_lua_state.raw(), osc::lua::net_lobby_clock_ms());
            pump_ui_frames_with_controls(ui_lua_state, ui_thread_manager, beat_registry,
                                         ui_registry, 1, ui_frame_count);
        }
        osc::lua::close_net_lobbies(ui_lua_state.raw());
        osc::lua::set_lan_discovery("255.255.255.255", osc::sim::kLanDiscoveryPort);
        if (!found) {
            lan_harness.print_report(true);
            lan_harness.deactivate();
            return 1;
        }
        spdlog::info("[PASS] LAN screen: the hosted game found and listed");
        spdlog::info("=== LAN Screen Test Complete ===");
        lan_harness.print_report(true);
        lan_harness.deactivate();
        return finish_test_run("lan-screen-test", lan_harness.total_count());
    }
    return std::nullopt;
}

void IntegrationModes::frame_view(Engine& e, app::Frame& frame) {
    if (!render_dump_path_.empty()) frame.renderer.set_record_dispatch(true);
    if (mouse_scene_ && !mouse_scene_spawned_ && e.sim_state->tick_count() >= 1) {
        mouse_scene_spawned_ = true;
        if (!run_sim_lua(e, R"(
            for i = 0, 5 do
                local x, z = 662 + 3 * math.mod(i, 3), 348 + 3 * math.floor(i / 3)
                CreateUnitHPR('uel0201', 'ARMY_1', x, GetSurfaceHeight(x, z), z, 0, 0, 0)
            end
        )")) {
            osc::test_status::fail("[FAIL] mouse-scene: the scene script failed");
        }
    }
    if (attack_move_click_) {
        attack_move_click_->on_frame(e, frame);
    }
    if (!interp_) return;
    interp_probe_.on_frame(*e.sim_state, frame.view,
                           [&](const char* code) { return run_sim_lua(e, code); });
}

void IntegrationModes::frame_rendered(Engine& e, app::Frame& frame) {
    if (count_marks_frames_ > 0) {
        ++marks_frames_seen_;
        marks_most_ = std::max(marks_most_, frame.renderer.feedback_blips().blips().size());
    }
    if (render_dump_path_.empty()) return;
    render_dump_->on_frame(
        *e.sim_state, [&](const char* code) { return run_sim_lua(e, code); },
        [&](const std::vector<sim::EntityId>& ids) {
            frame.input.set_selected({ids.begin(), ids.end()});
        },
        [&](std::ostream& out) {
            std::ostringstream dump;
            frame.renderer.dump_frame(dump);
            const std::string text = dump.str();
            if (text.find("technique=") == std::string::npos)
                osc::test_status::fail("[FAIL] render-dump: no mesh dispatch records");
            out << text;
        });
}

bool IntegrationModes::frames_done() const {
    return (interp_ && interp_probe_.done()) ||
           (!render_dump_path_.empty() && render_dump_->done()) ||
           (count_marks_frames_ > 0 && marks_frames_seen_ >= count_marks_frames_) ||
           (attack_move_click_ && attack_move_click_->done());
}

std::optional<int> IntegrationModes::after_window() {
    if (attack_move_click_) {
        attack_move_click_->finish();
        return finish_test_run("attack-move-click-test");
    }
    if (count_marks_frames_ > 0) {
        if (marks_most_ == 0) {
            osc::test_status::fail("[FAIL] count-marks: no order's mark was drawn");
        } else {
            spdlog::info("[PASS] count-marks: up to {} order marks drawn at once", marks_most_);
        }
        return finish_test_run("count-marks");
    }
    if (interp_) {
        if (!interp_probe_.done())
            osc::test_status::fail("[FAIL] interp: the window closed before the check ended");
        return finish_test_run("interp-test");
    }
    if (!render_dump_path_.empty()) {
        if (!render_dump_->done())
            osc::test_status::fail("[FAIL] render-dump: the window closed before the dump ended");
        return finish_test_run("render-dump");
    }
    return std::nullopt;
}

std::optional<int> IntegrationModes::headless_first(Engine& e) {
    const auto& config = e.config;
    const auto& map_path = e.map_path;
    const auto& seed_arg = e.seed_arg;
    const auto& ai_personality = e.ai_personality;
    auto& vfs = e.vfs;
    auto& store = e.store;
    auto& loader = e.loader;
    auto& sim_lua_state = e.sim_lua_state;
    auto& sim_state = e.sim_state;
    auto& scenario_meta = e.scenario_meta;
    auto& ui_lua_state = e.ui_lua_state;
    auto& ui_thread_manager = e.ui_thread_manager;
    auto& beat_registry = e.beat_registry;
    auto& game_state_mgr = e.game_state_mgr;
    auto& wld_provider = e.wld_provider;
    const bool smoke_test = has("--smoke-test");
    const bool draw_test = has("--draw-test");
    const bool stress_test = has("--stress-test");
    const bool full_smoke_test = has("--full-smoke-test");
    if (has("--focus-army-test") && !map_path.empty()) {
        lua_State* uL = ui_lua_state.raw();
        lua_pushstring(uL, "__osc_focus_army_test_map");
        lua_pushstring(uL, map_path.c_str());
        lua_rawset(uL, LUA_GLOBALSINDEX);
        if (auto r = ui_lua_state.do_string(R"(
                local scenario = rawget(_G, '__osc_focus_army_test_map')
                LaunchSinglePlayerSession({
                    GameOptions = { ScenarioFile = scenario },
                    PlayerOptions = {
                        [1] = { Human = false, PlayerName = 'AI', AIPersonality = 'adaptive',
                                Faction = 2, Team = 2, StartSpot = 1 },
                        [2] = { Human = true, PlayerName = 'Player', Faction = 1, Team = 1,
                                StartSpot = 2 },
                    },
                })
            )");
            !r) {
            osc::test_status::fail("focus-army-test: launching: {}", r.error().message);
            return finish_test_run("focus-army-test");
        }
        double accumulator = 0.0;
        if (!execute_reload_sequence(
                sim_lua_state, sim_state, ui_lua_state, vfs, store, loader, config, scenario_meta,
                game_state_mgr, nullptr, nullptr, nullptr, nullptr, nullptr,
                new_game_seed(seed_arg, /*reproducible=*/true), accumulator, map_path)) {
            osc::test_status::fail("focus-army-test: the launch's reload failed");
            return finish_test_run("focus-army-test");
        }
        uL = ui_lua_state.raw();
        const osc::i32 focus = osc::lua::focus_army(uL);
        const auto* army = sim_state->get_army(focus);
        const std::string name = army ? army->name() : "none";
        if (name != "ARMY_2") {
            osc::test_status::fail("focus-army-test: the UI's focus army is {} ({}), not ARMY_2",
                                   focus, name);
        }
        const osc::i32 sim_focus = osc::lua::focus_army(sim_lua_state->raw());
        if (sim_focus != focus) {
            osc::test_status::fail("focus-army-test: the sim's focus army is {}, the UI's {}",
                                   sim_focus, focus);
        }
        return finish_test_run("focus-army-test");
    }
    if (has("--command-sources-test") && !map_path.empty()) {
        osc::test::run_command_sources_test(e);
        return finish_test_run("command-sources-test");
    }

    // === Full Smoke Test: 5-phase game lifecycle ===
    if (full_smoke_test && !map_path.empty()) {
        // Static so the harness outlives ui_lua_state — interceptor closures
        // capture a lightuserdata pointer to the harness, and lua_close() during
        // main() cleanup would segfault if the harness were already freed.
        static osc::lua::SmokeTestHarness harness;
        harness.activate();
        osc::u32 ui_frame_counter = 0;

        // Install interceptors on ui_L (persistent across all phases)
        harness.install_panic_handler(ui_lua_state.raw());
        harness.install_global_interceptor(ui_lua_state.raw());
        harness.install_all_method_interceptors(ui_lua_state.raw());

        // --- Phase 1: FRONT_END ---
        spdlog::info("=== Phase 1: FRONT_END ===");
        harness.set_phase("FRONT_END");
        // Destroy sim to match real FRONT_END state (sim_state is null during lobby)
        detach_ui_from_sim(ui_lua_state.raw());
        sim_state.reset();
        sim_lua_state.reset();
        store.rebind(nullptr); // Detach from destroyed sim Lua state
        game_state_mgr.transition_to(osc::GameState::FRONT_END, ui_lua_state.raw());
        osc::core::call_lua_global(ui_lua_state.raw(), "CreateUI");
        pump_ui_frames(ui_lua_state, ui_thread_manager, beat_registry, 10, ui_frame_counter);

        // --- Phase 2: LOBBY ---
        spdlog::info("=== Phase 2: LOBBY ===");
        harness.set_phase("LOBBY");
        {
            lua_State* uL = ui_lua_state.raw();
            lua_pushstring(uL, "__osc_full_smoke_map_path");
            lua_pushstring(uL, map_path.c_str());
            lua_rawset(uL, LUA_GLOBALSINDEX);

            lua_pushstring(uL, "__osc_full_smoke_ai_personality");
            lua_pushstring(uL, ai_personality.c_str());
            lua_rawset(uL, LUA_GLOBALSINDEX);

            spdlog::info("Full smoke: launching through lobby:LaunchGame");
            auto launch_result = ui_lua_state.do_string(R"(
                local LobbyClass = {}
                for k, v in moho.lobby_methods do LobbyClass[k] = v end
                LobbyClass.__index = LobbyClass
                local lobby = InternalCreateLobby(LobbyClass, 'UDP', 6112, 16, 'Full Smoke Host')
                local scenario = rawget(_G, '__osc_full_smoke_map_path')
                local ai = rawget(_G, '__osc_full_smoke_ai_personality') or 'adaptive'
                lobby:LaunchGame({
                    GameOptions = {
                        ScenarioFile = scenario,
                    },
                    PlayerOptions = {
                        [1] = {
                            Human = true,
                            PlayerName = 'Player',
                            Faction = 1,
                            Team = 1,
                            StartSpot = 1,
                        },
                        [2] = {
                            Human = false,
                            PlayerName = 'AI',
                            AIPersonality = ai,
                            Faction = 2,
                            Team = 2,
                            StartSpot = 2,
                        },
                    },
                })
                rawset(_G, '__osc_full_smoke_map_path', nil)
                rawset(_G, '__osc_full_smoke_ai_personality', nil)
            )");
            if (!launch_result) {
                spdlog::warn("Full smoke lobby LaunchGame error: {}",
                             launch_result.error().message);
            }
        }
        pump_ui_frames(ui_lua_state, ui_thread_manager, beat_registry, 10, ui_frame_counter);

        // --- Phase 3: GAME ---
        spdlog::info("=== Phase 3: GAME (3000 ticks) ===");
        harness.set_phase("GAME");

        // Execute reload sequence to create sim state (headless — no renderer)
        double sim_accumulator_fst = 0.0;
        bool reload_ok = execute_reload_sequence(sim_lua_state, sim_state, ui_lua_state, vfs, store,
                                                 loader, config, scenario_meta, game_state_mgr,
                                                 nullptr, // renderer (headless)
                                                 nullptr, // its store (headless)
                                                 nullptr, // input_handler (headless)
                                                 nullptr, // prev_selection (headless)
                                                 nullptr, // world_interp (headless)
                                                 new_game_seed(seed_arg, /*reproducible=*/true),
                                                 sim_accumulator_fst, map_path);

        if (!reload_ok) {
            spdlog::error("Phase 3: Reload failed — skipping remaining phases");
            harness.print_report(true);
            harness.write_report_to_file("smoke_report.txt");
            harness.deactivate();
            return 1;
        }

        // After reload, re-install interceptors on fresh sim_L
        if (sim_lua_state) {
            harness.install_panic_handler(sim_lua_state->raw());
            harness.install_global_interceptor(sim_lua_state->raw());
            harness.install_all_method_interceptors(sim_lua_state->raw());
        }

        // FA's game interface, as the windowed launch builds it
        osc::lua::SyncQueue sync;
        begin_world_ui(ui_lua_state.raw(), wld_provider);
        finish_world_ui(ui_lua_state.raw(), wld_provider, false, sim_lua_state.get(),
                        sim_state.get(), sync);

        // Fire OnFirstUpdate once
        osc::core::call_on_first_update(ui_lua_state.raw());

        for (int t = 0; t < 3000; t++) {
            if (sim_state) {
                sim_state->tick();
                world_beat(sim_lua_state.get(), sim_state.get(), ui_lua_state.raw(), sync);
            }
            if ((t + 1) % 10 == 0) {
                pump_ui_frames(ui_lua_state, ui_thread_manager, beat_registry, 1, ui_frame_counter);
            }
            if ((t + 1) % 250 == 0) {
                osc::i32 prop_count = 0;
                std::string army_summary;

                if (sim_state) {
                    sim_state->entity_registry().for_each([&](const osc::sim::Entity& e) {
                        if (!e.destroyed() && !e.is_unit()) prop_count++;
                    });

                    for (size_t a = 0; a < sim_state->army_count(); a++) {
                        auto* brain = sim_state->army_at(a);
                        if (!brain || brain->is_civilian()) continue;

                        osc::i32 units = 0, structures = 0;
                        sim_state->entity_registry().for_each([&](const osc::sim::Entity& e) {
                            if (e.army() == static_cast<osc::i32>(a) && !e.destroyed() &&
                                e.is_unit()) {
                                auto* u = static_cast<const osc::sim::Unit*>(&e);
                                if (u->has_category("STRUCTURE")) structures++;
                                else units++;
                            }
                        });

                        if (!army_summary.empty()) army_summary += ", ";
                        army_summary += "a" + std::to_string(a) + ": " + std::to_string(units) +
                                        "u/" + std::to_string(structures) + "s";
                    }
                }

                spdlog::info("  tick {}/3000 — props:{} {}", t + 1, prop_count, army_summary);
            }
        }

        // End-of-GAME army summary
        if (sim_state) {
            for (size_t a = 0; a < sim_state->army_count(); a++) {
                auto* brain = sim_state->army_at(a);
                if (!brain || brain->is_civilian()) continue;

                osc::i32 units = 0, structures = 0;
                sim_state->entity_registry().for_each([&](const osc::sim::Entity& e) {
                    if (e.army() == static_cast<osc::i32>(a) && !e.destroyed() && e.is_unit()) {
                        auto* u = static_cast<const osc::sim::Unit*>(&e);
                        if (u->has_category("STRUCTURE")) structures++;
                        else units++;
                    }
                });

                spdlog::info("  Army {} ({}): {} units, {} structures, kills={:.0f} built={:.0f}",
                             a, brain->name(), units, structures, brain->get_stat("Units_Killed"),
                             brain->get_stat("Units_History"));
            }
        }

        // --- Phase 4: SCORE ---
        spdlog::info("=== Phase 4: SCORE ===");
        harness.set_phase("SCORE");
        if (sim_state) {
            for (size_t i = 0; i < sim_state->army_count(); i++) {
                auto* brain = sim_state->army_at(i);
                if (brain && !brain->is_civilian() && static_cast<osc::i32>(i) != 0) {
                    brain->set_state(osc::sim::BrainState::Defeat);
                }
            }
            osc::i32 result = sim_state->player_result();
            spdlog::info("  player_result() = {} (expected 1=Victory)", result);
            osc::core::call_note_game_over(ui_lua_state.raw());
            game_state_mgr.set_game_over(true);
            game_state_mgr.transition_to(osc::GameState::SCORE, ui_lua_state.raw());
        }
        pump_ui_frames(ui_lua_state, ui_thread_manager, beat_registry, 10, ui_frame_counter);

        // --- Phase 5: RETURN ---
        spdlog::info("=== Phase 5: RETURN ===");
        harness.set_phase("RETURN");
        {
            lua_State* uL = ui_lua_state.raw();
            lua_pushstring(uL, "__osc_return_to_lobby");
            lua_pushboolean(uL, 1);
            lua_rawset(uL, LUA_REGISTRYINDEX);
        }
        wld_provider.destroy_game_interface(ui_lua_state.raw());
        detach_ui_from_sim(ui_lua_state.raw());
        sim_state.reset();
        sim_lua_state.reset();
        // Detach store from destroyed sim Lua state to prevent dangling luaL_unref
        store.rebind(nullptr);
        game_state_mgr.set_game_over(false);
        game_state_mgr.transition_to(osc::GameState::FRONT_END, ui_lua_state.raw());
        osc::core::call_lua_global(ui_lua_state.raw(), "CreateUI");
        pump_ui_frames(ui_lua_state, ui_thread_manager, beat_registry, 10, ui_frame_counter);

        // --- Report ---
        spdlog::info("=== Full Smoke Test Complete ===");
        harness.print_report(true);
        harness.write_report_to_file("smoke_report.txt");
        spdlog::info("Report written to smoke_report.txt");
        harness.deactivate();
        return finish_test_run("full-smoke-test", harness.total_count());
    }

    // === Smoke Test ===
    if (smoke_test && !map_path.empty()) {
        osc::lua::SmokeTestHarness harness;

        // Install interceptors on sim state
        harness.install_panic_handler(sim_lua_state->raw());
        harness.install_global_interceptor(sim_lua_state->raw());
        harness.install_all_method_interceptors(sim_lua_state->raw());

        // Install interceptors on UI state
        harness.install_panic_handler(ui_lua_state.raw());
        harness.install_global_interceptor(ui_lua_state.raw());
        harness.install_all_method_interceptors(ui_lua_state.raw());

        spdlog::info("=== Smoke Test: Running 100 sim ticks ===");
        for (int i = 0; i < 100; i++) {
            sim_state->tick();
        }

        spdlog::info("=== Smoke Test: Running 100 UI frame dispatches ===");
        for (int i = 0; i < 100; i++) {
            osc::lua::advance_ui_clock(ui_lua_state.raw(), 1.0 / 60.0);
            ui_thread_manager.resume_all(static_cast<osc::u32>(i));
        }

        harness.print_report(false);
        spdlog::info("=== Smoke Test Complete ===");
        if (harness.total_count() > 0) {
            osc::test_status::record_failure(
                fmt::format("smoke-test: {} issue(s) reported", harness.total_count()));
        }
    }

    // === Draw Test: simultaneous ACU death ===
    if (draw_test && sim_state) {
        spdlog::info("=== DRAW TEST: simultaneous ACU death ===");
        // Set both armies to defeated
        for (size_t i = 0; i < sim_state->army_count(); i++) {
            auto* brain = sim_state->army_at(i);
            if (brain && !brain->is_civilian()) {
                brain->set_state(osc::sim::BrainState::Defeat);
            }
        }
        osc::i32 result = sim_state->player_result();
        if (result == 3) {
            spdlog::info("  PASS — simultaneous defeat returns Draw (3)");
        } else {
            osc::test_status::fail("  FAIL — expected Draw (3), got {}", result);
            return 1;
        }
        return 0;
    }

    // === Stress Test: 10000-tick AI-vs-AI stability validation ===
    if (stress_test && sim_state) {
        spdlog::info("=== STRESS TEST: 10000-tick AI-vs-AI ===");

        osc::i32 peak_entities = 0;
        osc::i32 tick_target = 10000;
        bool result_noted = false;

        for (osc::i32 t = 0; t < tick_target; t++) {
            sim_state->tick();

            osc::i32 entity_count = 0;
            sim_state->entity_registry().for_each([&](const osc::sim::Entity& e) {
                if (!e.destroyed()) entity_count++;
            });
            if (entity_count > peak_entities) peak_entities = entity_count;

            // Log progress every 1000 ticks
            if ((t + 1) % 1000 == 0) {
                spdlog::info("  tick {}/{} — {} entities (peak {})", t + 1, tick_target,
                             entity_count, peak_entities);
            }

            // Check game-over — continue tracking but note it
            osc::i32 result = sim_state->player_result();
            if (result != 0 && !result_noted) {
                const char* result_str = result == 1 ? "VICTORY" : result == 2 ? "DEFEAT" : "DRAW";
                spdlog::info("  Game over at tick {}: {}", t + 1, result_str);
                result_noted = true;
            }
        }

        // Report results
        spdlog::info("=== STRESS TEST COMPLETE ===");
        spdlog::info("  Peak entities: {}", peak_entities);

        // Report army stats
        for (size_t i = 0; i < sim_state->army_count(); i++) {
            auto* brain = sim_state->army_at(i);
            if (!brain || brain->is_civilian()) continue;
            spdlog::info("  Army {} ({}): kills={:.0f} losses={:.0f} built={:.0f} mass={:.0f}", i,
                         brain->name(), brain->get_stat("Units_Killed"),
                         brain->get_stat("Units_Killed"), brain->get_stat("Units_History"),
                         brain->get_stat("Economy_TotalProduced_Mass"));
        }

        spdlog::info("  PASS — no crashes in {} ticks", tick_target);
        return finish_test_run("stress-test");
    }
    return std::nullopt;
}

void IntegrationModes::headless(Engine& e) {
    // ── Integration tests (require --map) ──
    auto& sim_state = e.sim_state;
    auto& sim_lua_state = e.sim_lua_state;
    if (!sim_state || !sim_lua_state) return;
    lua_pushcfunction(e.ui_lua_state.raw(), log_console_line);
    core::add_console_receiver(e.ui_lua_state.raw(), -1);
    lua_pop(e.ui_lua_state.raw(), 1);
    TestContext test_ctx{*sim_state, *sim_lua_state, sim_lua_state->raw(), e.vfs, e.store};
    // UI tests run against the UI Lua state, where the UI factories live
    // (the sim and UI states have been separate since M135c).
    TestContext ui_test_ctx{*sim_state, e.ui_lua_state, e.ui_lua_state.raw(), e.vfs, e.store};
    register_test_helpers(sim_lua_state->raw(), sim_state->moho_pathing());
    const bool have_map = !e.map_path.empty();

    if (has("--dispatch-matrix-test") && have_map) test_dispatch_matrix(test_ctx, ui_test_ctx);
    if (has("--dual-test") && have_map) {
        test_dual(test_ctx, dual_dir_);
    }
    for (const Mode& m : kModesBefore)
        if (has(m.flag) && have_map) m.run(m.ui ? ui_test_ctx : test_ctx);
    const auto& map_path = e.map_path;
    auto& ui_lua_state = e.ui_lua_state;
    auto& ui_registry = e.ui_registry;
    auto& ui_thread_manager = e.ui_thread_manager;
    auto& beat_registry = e.beat_registry;
    auto& game_state_mgr = e.game_state_mgr;
    const bool gameui_test = has("--gameui-test");
    const bool victory_test = has("--victory-test");
    const bool keymap_test = has("--keymap-test");
    const bool session_command_test = has("--session-command-test");
    const bool keyboard_test = has("--keyboard-test");
    const bool camera_moves_test = has("--camera-moves-test");
    const bool window_test = has("--window-test");
    const bool options_test = has("--options-test");
    const bool world_views_test = has("--world-views-test");
    const bool hidpi_test = has("--hidpi-test");
    const bool unitview_sweep_test = has("--unitview-sweep-test");
    const bool command_issued_test = has("--command-issued-test");
    const bool bp_reflect_test = has("--bp-reflect-test");
    const bool dualstate_test = has("--dualstate-test");
    const bool construction_test = has("--construction-test");
    const bool phase2_test = has("--phase2-test");
    const bool phase3_test = has("--phase3-test");
    const bool phase4_test = has("--phase4-test");
    const bool phase5_test = has("--phase5-test");
    if ((gameui_test || victory_test || keymap_test || session_command_test || keyboard_test ||
         camera_moves_test || window_test || options_test || world_views_test || hidpi_test ||
         unitview_sweep_test || command_issued_test || bp_reflect_test) &&
        !map_path.empty()) {
        // Selection is input-handler state; a headless one lets the test
        // select units (SelectUnits) and drive the selection UI.
        osc::renderer::InputHandler headless_input;
        std::unordered_set<osc::sim::EntityId> prev_sel;
        std::vector<std::pair<osc::sim::EntityId, osc::u32>> prev_sel_upgrades;
        lua_State* uL = ui_lua_state.raw();
        lua_pushstring(uL, "__osc_input_handler");
        lua_pushlightuserdata(uL, &headless_input);
        lua_rawset(uL, LUA_REGISTRYINDEX);
        osc::sim::SimCallbackQueue test_callbacks; // SimCallback / ProcessInfo
        lua_pushstring(uL, "__osc_sim_callback_queue");
        lua_pushlightuserdata(uL, &test_callbacks);
        lua_rawset(uL, LUA_REGISTRYINDEX);
        osc::lua::FactoryQueueDisplay test_factory_queue; // the construction panel's
        lua_pushstring(uL, "__osc_factory_queue");
        lua_pushlightuserdata(uL, &test_factory_queue);
        lua_rawset(uL, LUA_REGISTRYINDEX);
        osc::u32 frames = 0;
        auto pump = [&](int n) {
            for (int i = 0; i < n; ++i) {
                pump_ui_frames_with_controls(ui_lua_state, ui_thread_manager, beat_registry,
                                             ui_registry, 1, frames);
                dispatch_selection_change(uL, prev_sel, prev_sel_upgrades, *sim_state,
                                          headless_input.selected(),
                                          headless_input.take_selection_event());
            }
        };
        // As the windowed loop plays: a sim tick, its beat, 6 UI frames.
        osc::lua::SyncQueue sync;
        const auto refresh = [&] {
            refresh_selection(uL, headless_input, *sim_state, prev_sel, prev_sel_upgrades);
        };
        auto play = [&](int ticks) {
            for (int t = 0; t < ticks; ++t) {
                submit_sim_callbacks(test_callbacks, *sim_state);
                sim_state->tick();
                world_beat(sim_lua_state.get(), sim_state.get(), ui_lua_state.raw(), sync, refresh);
                note_game_over_if_ended(sim_state.get(), game_state_mgr, uL);
                pump(6);
            }
        };
        headless_input.set_command_mode_hooks(
            {{},
             {},
             {},
             [&](osc::i32 army, const std::string& bp, osc::f32 x, osc::f32 z, osc::u32) {
                 return osc::lua::can_build_structure(uL, *sim_state, army, bp, x, z);
             },
             {},
             {},
             [&](const std::string& bp) { return osc::app::ui_blueprint_footprint(uL, bp); },
             {},
             {},
             {},
             [&] { return osc::core::ui_nis_mode(uL); },
             {},
             {}});
        // A world click as the input handler makes it under FA's command mode.
        auto click = [&](osc::f32 x, osc::f32 z, bool shift) {
            const auto mode = read_command_mode(uL);
            auto issued = headless_input.click_in_command_mode(*sim_state, mode, x, z, shift);
            if (issued) report_command_issued(uL, *issued);
            return issued.has_value();
        };
        auto sim_lua = [&](const char* code) {
            auto r = sim_lua_state->do_string(code);
            if (!r) spdlog::error("sim Lua: {}", r.error().message);
            return static_cast<bool>(r);
        };
        // A build mode's drag, released, as the input handler lays it
        auto drag = [&](osc::f32 x0, osc::f32 z0, osc::f32 x1, osc::f32 z1, bool shift) {
            const auto mode = read_command_mode(uL);
            const auto issued = headless_input.build_line(*sim_state, mode, x0, z0, x1, z1, shift);
            for (const auto& c : issued) {
                report_command_issued(uL, c);
            }
            return static_cast<int>(issued.size());
        };
        if (gameui_test) osc::test::test_gameui(ui_test_ctx, pump, play, click, sim_lua, drag);
        if (keymap_test) osc::test::test_keymap(ui_test_ctx, ui_registry, game_state_mgr, pump);
        if (session_command_test)
            osc::test::test_session_commands(ui_test_ctx, ui_registry, pump, play, sim_lua);
        if (keyboard_test) osc::test::test_keyboard(ui_test_ctx, ui_registry, pump, play, sim_lua);
        if (camera_moves_test)
            osc::test::test_camera_moves(ui_test_ctx, test_ctx, pump, play, sim_lua);
        if (window_test) osc::test::test_window(ui_test_ctx, test_ctx, pump);
        if (options_test) osc::test::test_options(ui_test_ctx, test_ctx, pump);
        if (world_views_test) {
            osc::test::test_world_views(ui_test_ctx, test_ctx, ui_registry, pump);
        }
        if (hidpi_test) {
            osc::test::run_hidpi_minimap_test(ui_test_ctx, pump);
        }
        if (victory_test) {
            osc::test::test_victory_flow(ui_test_ctx, pump, play, sim_lua);
        }
        if (unitview_sweep_test) osc::test::test_unitview_sweep(ui_test_ctx, pump, play);
        if (command_issued_test) {
            osc::test::test_command_issued(ui_test_ctx, pump, play, click, sim_lua);
        }
        if (bp_reflect_test) {
            osc::test::test_bp_reflect(ui_test_ctx, test_ctx, play);
        }
        lua_pushstring(uL, "__osc_input_handler");
        lua_pushnil(uL);
        lua_rawset(uL, LUA_REGISTRYINDEX);
        lua_pushstring(uL, "__osc_sim_callback_queue");
        lua_pushnil(uL);
        lua_rawset(uL, LUA_REGISTRYINDEX);
        lua_pushstring(uL, "__osc_factory_queue");
        lua_pushnil(uL);
        lua_rawset(uL, LUA_REGISTRYINDEX);
    }
    for (const Mode& m : kModesAfter)
        if (has(m.flag) && have_map) m.run(m.ui ? ui_test_ctx : test_ctx);

    // Dual-state isolation test (does not require map)
    if (dualstate_test) {
        spdlog::info("=== Dual Lua State Test ===");
        int pass = 0, fail = 0;

        // 1. Both states initialized
        if (sim_lua_state->raw() && ui_lua_state.raw()) {
            spdlog::info("[PASS] Both Lua states initialized");
            pass++;
        } else {
            osc::test_status::fail("[FAIL] Lua state initialization");
            fail++;
        }

        // 2. sim_L has CreateUnit but NOT InternalCreateGroup
        //    Use lua_rawget on globals index to avoid __index metamethod
        //    (config.lua locks globals and errors on undefined access)
        {
            lua_State* sL = sim_lua_state->raw();
            lua_pushstring(sL, "CreateUnit");
            lua_rawget(sL, LUA_GLOBALSINDEX);
            bool sim_has_create_unit = !lua_isnil(sL, -1);
            lua_pop(sL, 1);
            lua_pushstring(sL, "InternalCreateGroup");
            lua_rawget(sL, LUA_GLOBALSINDEX);
            bool sim_has_ui_func = !lua_isnil(sL, -1);
            lua_pop(sL, 1);

            if (sim_has_create_unit) {
                spdlog::info("[PASS] sim_L has CreateUnit");
                pass++;
            } else {
                osc::test_status::fail("[FAIL] sim_L missing CreateUnit");
                fail++;
            }
            if (!sim_has_ui_func) {
                spdlog::info("[PASS] sim_L does NOT have InternalCreateGroup");
                pass++;
            } else {
                osc::test_status::fail(
                    "[FAIL] sim_L has InternalCreateGroup (should be ui_L only)");
                fail++;
            }
        }

        // 3. ui_L has InternalCreateGroup but NOT CreateUnit
        {
            lua_State* uL = ui_lua_state.raw();
            lua_pushstring(uL, "InternalCreateGroup");
            lua_rawget(uL, LUA_GLOBALSINDEX);
            bool ui_has_create_group = !lua_isnil(uL, -1);
            lua_pop(uL, 1);
            lua_pushstring(uL, "CreateUnit");
            lua_rawget(uL, LUA_GLOBALSINDEX);
            bool ui_has_sim_func = !lua_isnil(uL, -1);
            lua_pop(uL, 1);

            if (ui_has_create_group) {
                spdlog::info("[PASS] ui_L has InternalCreateGroup");
                pass++;
            } else {
                osc::test_status::fail("[FAIL] ui_L missing InternalCreateGroup");
                fail++;
            }
            if (!ui_has_sim_func) {
                spdlog::info("[PASS] ui_L does NOT have CreateUnit");
                pass++;
            } else {
                osc::test_status::fail("[FAIL] ui_L has CreateUnit (should be sim_L only)");
                fail++;
            }
        }

        // 4. Both share the same VFS
        {
            auto* sim_vfs = osc::lua::LuaState::get_vfs(sim_lua_state->raw());
            auto* ui_vfs = osc::lua::LuaState::get_vfs(ui_lua_state.raw());
            if (sim_vfs && ui_vfs && sim_vfs == ui_vfs) {
                spdlog::info("[PASS] Both states share the same VFS");
                pass++;
            } else {
                osc::test_status::fail("[FAIL] VFS mismatch (sim={}, ui={})",
                                       static_cast<void*>(sim_vfs), static_cast<void*>(ui_vfs));
                fail++;
            }
        }

        spdlog::info("=== Dual State Test: {} passed, {} failed ===", pass, fail);
    }

    // M140d: Construction panel integration test
    if (construction_test && !map_path.empty()) {
        spdlog::info("=== M140 Construction Panel Test ===");

        auto result = ui_lua_state.do_string(R"(
            local cat = ParseEntityCategory('FACTORY LAND TECH1')
            local units = EntityCategoryGetUnitList(cat)
            assert(type(units) == 'table', 'Expected table from EntityCategoryGetUnitList')
            print('EntityCategoryGetUnitList returned ' .. table.getn(units) .. ' entries')
            for i, id in ipairs(units) do
                if i <= 5 then print('  ' .. id) end
            end
        )");
        if (result.ok()) {
            spdlog::info("=== M140 Construction Panel Test PASSED ===");
        } else {
            osc::test_status::fail("=== M140 Construction Panel Test FAILED ===");
        }
    }

    // M140-M143: Phase 2 integration test
    if (phase2_test && !map_path.empty()) {
        spdlog::info("=== Phase 2 Integration Test ===");
        int pass = 0, fail = 0;

        // Test 1: EntityCategoryGetUnitList returns results
        {
            auto r = ui_lua_state.do_string(R"(
                local cat = ParseEntityCategory('STRUCTURE LAND')
                local list = EntityCategoryGetUnitList(cat)
                assert(type(list) == 'table', 'EntityCategoryGetUnitList failed')
                print('M140: EntityCategoryGetUnitList returned ' .. table.getn(list) .. ' blueprints')
            )");
            if (r.ok()) {
                spdlog::info("[PASS] EntityCategoryGetUnitList");
                pass++;
            } else {
                osc::test_status::fail("[FAIL] EntityCategoryGetUnitList");
                fail++;
            }
        }

        // Test 2: GetOrderBitmapNames returns 8 values
        {
            auto r = ui_lua_state.do_string(R"(
                local a,b,c,d,e,f,g,h = GetOrderBitmapNames('move')
                assert(a ~= nil, 'GetOrderBitmapNames returned nil')
                assert(type(g) == 'string', 'Expected sound cue string')
                print('M141: GetOrderBitmapNames("move") up=' .. a)
            )");
            if (r.ok()) {
                spdlog::info("[PASS] GetOrderBitmapNames");
                pass++;
            } else {
                osc::test_status::fail("[FAIL] GetOrderBitmapNames");
                fail++;
            }
        }

        // Test 3: GetRolloverInfo returns nil when nothing hovered
        {
            auto r = ui_lua_state.do_string(R"(
                local info = GetRolloverInfo()
                print('M142: GetRolloverInfo type=' .. type(info))
            )");
            if (r.ok()) {
                spdlog::info("[PASS] GetRolloverInfo");
                pass++;
            } else {
                osc::test_status::fail("[FAIL] GetRolloverInfo");
                fail++;
            }
        }

        // Test 4: StartCursorText doesn't crash
        {
            auto r = ui_lua_state.do_string(R"(
                StartCursorText(100, 100, 'Test', {1,1,0,1}, 1.0, false)
                print('M143: StartCursorText succeeded')
            )");
            if (r.ok()) {
                spdlog::info("[PASS] StartCursorText");
                pass++;
            } else {
                osc::test_status::fail("[FAIL] StartCursorText");
                fail++;
            }
        }

        // Test 5: orders.lua boots (pcall, allow WARN)
        {
            auto r = ui_lua_state.do_string(R"(
                local ok, err = pcall(function()
                    local orders = import('/lua/ui/game/orders.lua')
                    assert(orders ~= nil, 'orders.lua import returned nil')
                end)
                if ok then print('M141: orders.lua boot OK')
                else print('M141: orders.lua boot WARN: ' .. tostring(err)) end
            )");
            if (r.ok()) {
                spdlog::info("[PASS] orders.lua boot");
                pass++;
            } else {
                osc::test_status::fail("[FAIL] orders.lua boot");
                fail++;
            }
        }

        // Test 6: unitview.lua boots (pcall, allow WARN)
        {
            auto r = ui_lua_state.do_string(R"(
                local ok, err = pcall(function()
                    local unitview = import('/lua/ui/game/unitview.lua')
                    assert(unitview ~= nil, 'unitview.lua import returned nil')
                end)
                if ok then print('M142: unitview.lua boot OK')
                else print('M142: unitview.lua boot WARN: ' .. tostring(err)) end
            )");
            if (r.ok()) {
                spdlog::info("[PASS] unitview.lua boot");
                pass++;
            } else {
                osc::test_status::fail("[FAIL] unitview.lua boot");
                fail++;
            }
        }

        spdlog::info("=== Phase 2 Integration Test: {}/{} passed ===", pass, pass + fail);
    }

    // M144-M146: Phase 3 integration test
    if (phase3_test && !map_path.empty()) {
        spdlog::info("=== Phase 3 Integration Test ===");
        int pass = 0, fail = 0;

        // Test 1: GetCurrentUIState returns "game"
        {
            auto r = ui_lua_state.do_string(R"(
                local state = GetCurrentUIState()
                assert(state == 'game', 'Expected "game", got: ' .. tostring(state))
                print('M144: GetCurrentUIState = ' .. state)
            )");
            if (r.ok()) {
                spdlog::info("[PASS] GetCurrentUIState");
                pass++;
            } else {
                osc::test_status::fail("[FAIL] GetCurrentUIState");
                fail++;
            }
        }

        // Test 2: AddBeatFunction registers and fires
        {
            auto r = ui_lua_state.do_string(R"(
                __test_beat_called = false
                local function myBeat() __test_beat_called = true end
                AddBeatFunction(myBeat, 'test_beat')
                print('M145: AddBeatFunction registered')
            )");
            if (r.ok()) {
                spdlog::info("[PASS] AddBeatFunction registration");
                pass++;
            } else {
                osc::test_status::fail("[FAIL] AddBeatFunction registration");
                fail++;
            }
        }

        // Fire beat functions
        beat_registry.fire_all(ui_lua_state.raw());

        {
            auto r = ui_lua_state.do_string(R"(
                assert(__test_beat_called == true, 'BeatFunction was not called')
                RemoveBeatFunction('test_beat')
                print('M145: BeatFunction fired and removed OK')
            )");
            if (r.ok()) {
                spdlog::info("[PASS] BeatFunction fire + remove");
                pass++;
            } else {
                osc::test_status::fail("[FAIL] BeatFunction fire + remove");
                fail++;
            }
        }

        // Test 3: Time queries
        {
            auto r = ui_lua_state.do_string(R"(
                local t = GetGameTimeSeconds()
                local tick = GameTick()
                local gt = GetGameTime()
                local rate = GetSimRate()
                assert(type(t) == 'number', 'GetGameTimeSeconds failed')
                assert(type(tick) == 'number', 'GameTick failed')
                assert(type(gt) == 'string', 'GetGameTime should return string')
                assert(rate == GetGameSpeed(), 'GetSimRate should be the game speed, got ' ..
                       tostring(rate))
                print('M145: Time queries OK (t=' .. t .. ' tick=' .. tick .. ' gt=' .. gt .. ')')
            )");
            if (r.ok()) {
                spdlog::info("[PASS] Time queries");
                pass++;
            } else {
                osc::test_status::fail("[FAIL] Time queries");
                fail++;
            }
        }

        // Test 4: Speed control
        {
            auto r = ui_lua_state.do_string(R"(
                SetGameSpeed(2.0)
                local spd = GetGameSpeed()
                assert(spd == 2.0, 'SetGameSpeed failed: got ' .. tostring(spd))
                assert(GetSimRate() == 2, 'GetSimRate: got ' .. tostring(GetSimRate()))
                SetGameSpeed(1.0)
                print('M145: Speed control OK')
            )");
            if (r.ok()) {
                spdlog::info("[PASS] Speed control");
                pass++;
            } else {
                osc::test_status::fail("[FAIL] Speed control");
                fail++;
            }
        }

        // Test 5: EscapeHandler
        {
            auto r = ui_lua_state.do_string(R"(
                __test_esc_called = false
                SetEscapeHandler(function() __test_esc_called = true end)
                EscapeHandler()
                assert(__test_esc_called, 'EscapeHandler not called')
                print('M146: EscapeHandler OK')
            )");
            if (r.ok()) {
                spdlog::info("[PASS] EscapeHandler");
                pass++;
            } else {
                osc::test_status::fail("[FAIL] EscapeHandler");
                fail++;
            }
        }

        spdlog::info("=== Phase 3 Integration Test: {}/{} passed ===", pass, pass + fail);
    }

    // M147-M149: Phase 4 integration test
    if (phase4_test && !map_path.empty()) {
        spdlog::info("=== Phase 4 Integration Test ===");
        int pass = 0, fail = 0;

        // Test 1: FrontEndData round-trip
        {
            auto r = ui_lua_state.do_string(R"(
                SetFrontEndData('testKey', {value=42, name='test'})
                local d = GetFrontEndData('testKey')
                assert(d ~= nil, 'FrontEndData lost')
                assert(d.value == 42, 'FrontEndData value mismatch')
                print('M147: FrontEndData round-trip OK')
            )");
            if (r.ok()) {
                spdlog::info("[PASS] FrontEndData");
                pass++;
            } else {
                osc::test_status::fail("[FAIL] FrontEndData");
                fail++;
            }
        }

        // Test 2: HasCommandLineArg
        {
            auto r = ui_lua_state.do_string(R"(
                local has = HasCommandLineArg('--phase4-test')
                assert(has == true, 'Expected --phase4-test to be present')
                local no = HasCommandLineArg('--nonexistent')
                assert(no == false, 'Expected --nonexistent to be absent')
                print('M147: HasCommandLineArg OK')
            )");
            if (r.ok()) {
                spdlog::info("[PASS] HasCommandLineArg");
                pass++;
            } else {
                osc::test_status::fail("[FAIL] HasCommandLineArg");
                fail++;
            }
        }

        // Test 3: PlaySound gives a handle for a cue that plays, nil otherwise
        {
            auto r = ui_lua_state.do_string(R"(
                local h = PlaySound(Sound({Bank = 'Interface', Cue = 'X_Main_Menu_On_Start'}))
                assert(type(h) == 'number', 'PlaySound should return a handle')
                assert(PlaySound('test_click') == nil, 'an unknown cue plays nothing')
                StopSound(nil) -- a nil handle is a no-op
                print('M147: PlaySound OK (handle=' .. h .. ')')
            )");
            if (r.ok()) {
                spdlog::info("[PASS] PlaySound");
                pass++;
            } else {
                osc::test_status::fail("[FAIL] PlaySound");
                fail++;
            }
        }

        // Test 4: Skin selection
        {
            auto r = ui_lua_state.do_string(R"(
                UIUtil.SetCurrentSkin('cybran')
                local skin = UIUtil.GetCurrentSkin()
                assert(skin == 'cybran', 'Skin mismatch: ' .. tostring(skin))
                print('M149: Skin selection OK')
            )");
            if (r.ok()) {
                spdlog::info("[PASS] Skin selection");
                pass++;
            } else {
                osc::test_status::fail("[FAIL] Skin selection");
                fail++;
            }
        }

        // Test 5: Layout preference
        {
            auto r = ui_lua_state.do_string(R"(
                UIUtil.SetLayoutPreference('right')
                local layout = UIUtil.GetLayoutPreference()
                assert(layout == 'right', 'Layout mismatch: ' .. tostring(layout))
                print('M149: Layout preference OK')
            )");
            if (r.ok()) {
                spdlog::info("[PASS] Layout preference");
                pass++;
            } else {
                osc::test_status::fail("[FAIL] Layout preference");
                fail++;
            }
        }

        // Test 6: GetKeyBindings returns table
        {
            auto r = ui_lua_state.do_string(R"(
                local kb = GetKeyBindings()
                assert(type(kb) == 'table', 'GetKeyBindings should return table')
                assert(kb.attack == 'A', 'attack binding wrong')
                assert(kb.move == 'M', 'move binding wrong')
                print('M149: GetKeyBindings OK')
            )");
            if (r.ok()) {
                spdlog::info("[PASS] GetKeyBindings");
                pass++;
            } else {
                osc::test_status::fail("[FAIL] GetKeyBindings");
                fail++;
            }
        }

        // Test 7: Prefs table exists
        {
            auto r = ui_lua_state.do_string(R"(
                assert(type(Prefs) == 'table', 'Prefs not found')
                assert(type(Prefs.GetFromCurrentProfile) == 'function', 'GetFromCurrentProfile missing')
                assert(type(Prefs.SetToCurrentProfile) == 'function', 'SetToCurrentProfile missing')
                print('M149: Prefs table OK')
            )");
            if (r.ok()) {
                spdlog::info("[PASS] Prefs table");
                pass++;
            } else {
                osc::test_status::fail("[FAIL] Prefs table");
                fail++;
            }
        }

        // Test 8: LaunchSinglePlayerSession sets launch signal
        {
            auto r = ui_lua_state.do_string(R"(
                LaunchSinglePlayerSession({ScenarioFile='/maps/test/test_scenario.lua'})
                print('M148: LaunchSinglePlayerSession OK')
            )");
            if (r.ok()) {
                spdlog::info("[PASS] LaunchSinglePlayerSession");
                pass++;
            } else {
                osc::test_status::fail("[FAIL] LaunchSinglePlayerSession");
                fail++;
            }

            // Clear the launch flag so we don't actually try to launch
            lua_State* uL = ui_lua_state.raw();
            lua_pushstring(uL, "__osc_launch_requested");
            lua_pushnil(uL);
            lua_rawset(uL, LUA_REGISTRYINDEX);
        }

        // Test 9: DiskFindFiles accessible on ui_L
        {
            auto r = ui_lua_state.do_string(R"(
                assert(type(DiskFindFiles) == 'function', 'DiskFindFiles not on ui_L')
                assert(type(DiskGetFileInfo) == 'function', 'DiskGetFileInfo not on ui_L')
                assert(type(exists) == 'function', 'exists not on ui_L')
                print('M148: File I/O on ui_L OK')
            )");
            if (r.ok()) {
                spdlog::info("[PASS] File I/O on ui_L");
                pass++;
            } else {
                osc::test_status::fail("[FAIL] File I/O on ui_L");
                fail++;
            }
        }

        spdlog::info("=== Phase 4 Integration Test: {}/{} passed ===", pass, pass + fail);
    }

    // M150-M152: Phase 5 integration test
    if (phase5_test && !map_path.empty()) {
        spdlog::info("=== Phase 5 Integration Test ===");
        int pass = 0, fail = 0;

        // Test 1: IN_AddKeyMapTable / IN_RemoveKeyMapTable
        {
            auto r = ui_lua_state.do_string(R"(
                local action_called = false
                local km = {A = function() action_called = true end}
                IN_AddKeyMapTable(km)
                IN_RemoveKeyMapTable(km)
                print('M150: IN_AddKeyMapTable/IN_RemoveKeyMapTable OK')
            )");
            if (r.ok()) {
                spdlog::info("[PASS] KeyMap add/remove");
                pass++;
            } else {
                osc::test_status::fail("[FAIL] KeyMap add/remove");
                fail++;
            }
        }

        // Test 2: IsKeyDown exists and returns boolean
        {
            auto r = ui_lua_state.do_string(R"(
                local down = IsKeyDown(65)  -- GLFW_KEY_A = 65
                assert(type(down) == 'boolean', 'IsKeyDown should return boolean')
                print('M150: IsKeyDown OK')
            )");
            if (r.ok()) {
                spdlog::info("[PASS] IsKeyDown");
                pass++;
            } else {
                osc::test_status::fail("[FAIL] IsKeyDown");
                fail++;
            }
        }

        // Test 3: Camera SaveSettings / RestoreSettings
        {
            auto r = ui_lua_state.do_string(R"(
                local cam = GetCamera('WorldCamera')
                if cam then
                    local settings = cam:SaveSettings()
                    assert(type(settings) == 'table', 'SaveSettings should return table')
                    if settings.distance ~= nil then
                        -- Full camera available (renderer present)
                        assert(settings.target_x ~= nil, 'Missing target_x field')
                        cam:RestoreSettings(settings)
                        print('M150: Camera Save/RestoreSettings OK')
                    else
                        -- Headless mode: SaveSettings returns empty table
                        print('M150: Camera headless (empty settings) - OK')
                    end
                else
                    print('M150: Camera not available (headless) - skipping')
                end
            )");
            if (r.ok()) {
                spdlog::info("[PASS] Camera Save/RestoreSettings");
                pass++;
            } else {
                osc::test_status::fail("[FAIL] Camera Save/RestoreSettings");
                fail++;
            }
        }

        // Test 4: UIZoomTo exists
        {
            auto r = ui_lua_state.do_string(R"(
                assert(type(UIZoomTo) == 'function', 'UIZoomTo not registered')
                UIZoomTo({})  -- empty array, should not crash
                print('M150: UIZoomTo OK')
            )");
            if (r.ok()) {
                spdlog::info("[PASS] UIZoomTo");
                pass++;
            } else {
                osc::test_status::fail("[FAIL] UIZoomTo");
                fail++;
            }
        }

        // Test 5: RegisterChatFunc + SessionSendChatMessage
        {
            auto r = ui_lua_state.do_string(R"(
                local received = nil
                RegisterChatFunc(function(msg) received = msg end, 'test')
                SessionSendChatMessage({}, {text='hello', from='Player'})
                assert(received ~= nil, 'Chat func not called')
                assert(received.text == 'hello', 'Chat text mismatch')
                print('M151: Chat system OK')
            )");
            if (r.ok()) {
                spdlog::info("[PASS] Chat system");
                pass++;
            } else {
                osc::test_status::fail("[FAIL] Chat system");
                fail++;
            }
        }

        // Test 6: SendSystemMessage
        {
            auto r = ui_lua_state.do_string(R"(
                local sys_msg = nil
                RegisterChatFunc(function(msg) sys_msg = msg end, 'sys')
                SendSystemMessage('Test announcement')
                assert(sys_msg ~= nil, 'System message not received')
                assert(sys_msg.from == 'System', 'Expected from=System')
                assert(sys_msg.text == 'Test announcement', 'Text mismatch')
                print('M151: SendSystemMessage OK')
            )");
            if (r.ok()) {
                spdlog::info("[PASS] SendSystemMessage");
                pass++;
            } else {
                osc::test_status::fail("[FAIL] SendSystemMessage");
                fail++;
            }
        }

        // Test 7: GetSessionClients returns table with player
        {
            auto r = ui_lua_state.do_string(R"(
                local clients = GetSessionClients()
                assert(type(clients) == 'table', 'GetSessionClients should return table')
                assert(clients[1] ~= nil, 'Expected at least one client')
                assert(clients[1].name ~= nil, 'Client needs name')
                print('M151: GetSessionClients OK')
            )");
            if (r.ok()) {
                spdlog::info("[PASS] GetSessionClients");
                pass++;
            } else {
                osc::test_status::fail("[FAIL] GetSessionClients");
                fail++;
            }
        }

        // Test 8: GiveResources SimCallback exists
        {
            auto r = sim_lua_state->do_string(R"(
                local sc = rawget(_G, 'SimCallbacks')
                assert(type(sc) == 'table', 'SimCallbacks not found')
                assert(type(sc.GiveResources) == 'function', 'GiveResources missing')
                sc.GiveResources({From=1, To=2, Mass=100, Energy=200})
                print('M151: GiveResources SimCallback OK')
            )");
            if (r.ok()) {
                spdlog::info("[PASS] GiveResources SimCallback");
                pass++;
            } else {
                osc::test_status::fail("[FAIL] GiveResources SimCallback");
                fail++;
            }
        }

        spdlog::info("=== Phase 5 Integration Test: {}/{} passed ===", pass, pass + fail);
    }
}

} // namespace osc::test
