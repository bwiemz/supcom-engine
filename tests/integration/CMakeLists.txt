# Integration tests. The test modes run in osc_integration: the engine's run
# (src/app) with the modes of runner/. The game's own features (AI games,
# replays, captures, binding coverage) run in `opensupcom`.

add_executable(osc_integration
    runner/main.cpp
    runner/test_modes.cpp
    runner/lan_modes.cpp
    runner/integration_tests.cpp
    runner/attack_move_click_test.cpp
    runner/audio_data_test.cpp
    runner/map_parse_test.cpp
    runner/terrain_glow_test.cpp
    runner/campaign_test.cpp
    runner/persist_test.cpp
    runner/wave_test.cpp
    runner/movie_test.cpp
    runner/combo_click_test.cpp
    runner/command_issued_test.cpp
    runner/command_sources_test.cpp
    runner/edit_text_test.cpp
    runner/hidpi_test.cpp
    runner/keymap_test.cpp
    runner/pathing_evidence_test.cpp
    runner/camera_moves_test.cpp
    runner/window_test.cpp
    runner/options_test.cpp
    runner/world_views_test.cpp
    runner/bp_reflect_test.cpp
    runner/unitview_sweep_test.cpp
    runner/lighting_test.cpp
    runner/render_probe.cpp
    runner/tick_until.cpp
    runner/strata_test.cpp
    runner/meshless_test.cpp
    runner/lod_test.cpp
    runner/mesh_load_test.cpp
    runner/scroll_render_test.cpp
    runner/camera_test.cpp
    runner/material_test.cpp
    runner/bloom_test.cpp
    runner/build_shader_test.cpp
    runner/effect_mesh_test.cpp
    runner/dispatch_matrix_test.cpp
    runner/skinning_test.cpp
    runner/prop_material_test.cpp
    runner/clipped_shadow_test.cpp
    runner/shadow_map_test.cpp
    runner/unit_intel_test.cpp
    runner/intel_probe.cpp
    runner/strategic_icon_test.cpp
    runner/economy_overlay_test.cpp
    runner/attached_lifebar_test.cpp
    runner/resource_icon_render_test.cpp
    runner/counter_intel_test.cpp
    runner/binding_tail_test.cpp
    runner/pod_rebuild_test.cpp
    runner/mesh_texture_test.cpp
    runner/destroyed_handle_test.cpp
    runner/jammer_blip_test.cpp
    runner/intel_field_test.cpp
    runner/beam_render_test.cpp
    runner/selection_render_test.cpp
    runner/ghost_render_test.cpp
    runner/range_render_test.cpp
    runner/feedback_render_test.cpp
    runner/hull_facing_test.cpp
    runner/attack_reach_test.cpp
    runner/dual_test.cpp
    runner/footfall_test.cpp
    runner/trail_render_test.cpp
    runner/particle_render_test.cpp
    runner/water_render_test.cpp
    runner/sky_test.cpp
    runner/cartographic_test.cpp
    runner/world_fog_test.cpp
    runner/fog_edge_test.cpp
    runner/cartographic_main_test.cpp
    runner/playable_boundary_test.cpp
    runner/map_border_test.cpp
    runner/minimap_mesh_test.cpp
    runner/world_shapes_test.cpp
    runner/mobile_build_start_test.cpp
    runner/assist_beam_test.cpp
    runner/build_site_join_test.cpp
    runner/build_site_blocked_test.cpp
    runner/drown_test.cpp
    runner/assist_move_test.cpp
    runner/reverse_load_test.cpp
    runner/layer_transition_test.cpp
    runner/spawn_layer_test.cpp
    runner/warp_test.cpp
    runner/skirt_render_test.cpp
    runner/gpu_pass_timing_test.cpp
    runner/shield_render_test.cpp
    runner/viz_render_test.cpp
    runner/mesh_capacity_test.cpp
    runner/water_reflection_test.cpp
    runner/refract_render_test.cpp
    runner/decal_render_test.cpp
    runner/runtime_decal_test.cpp
    runner/terrain_normal_render_test.cpp
    runner/plate_fixtures.cpp
    runner/colors_test.cpp
    runner/script_order_test.cpp
    runner/patrol_test.cpp
    runner/unit_cap_test.cpp
    runner/unit_hooks_test.cpp
    runner/notify_upgrade_test.cpp
    runner/upgrade_orders_test.cpp
    runner/issue_checks_test.cpp
    runner/no_rush_test.cpp
    runner/need_unpack_test.cpp
    runner/weapon_retarget_test.cpp
    runner/guard_engage_test.cpp
    runner/rebuilder_guard_test.cpp
    runner/guard_abort_test.cpp
    runner/capture_team_test.cpp
    runner/attack_move_test.cpp
    runner/placement_layers_test.cpp
    runner/yaw_only_test.cpp
    runner/air_attack_test.cpp
)
target_include_directories(osc_integration PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/runner ${CMAKE_CURRENT_SOURCE_DIR}/..)
target_link_libraries(osc_integration PRIVATE osc::warnings osc::app)
if(OSC_MIMALLOC)
    target_link_libraries(osc_integration PRIVATE mimalloc-static)
endif()
# Beside opensupcom (on Windows with the same DLLs, which the cross-OS
# check's artifact carries); crash backtraces show function names.
set_target_properties(osc_integration PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
    ENABLE_EXPORTS ON)
#
# Labels:
#   mp          two processes over localhost TCP; need no game data (run in CI)
#   data        need Forged Alliance game data, located like `opensupcom
#               --print-install` does (OSC_FA_PATH, FAForever, or a Steam
#               library); a `gate` test sets OSC_RETAIL_ONLY=1 and so runs
#               on retail's files alone. Exit code 77 = no data = skipped.
#   gate        data tests that pass on retail FA 3599 today: the regression
#               gate to run before merging (`ctest -L gate`)
#   golden      render a fixed frame and compare with a recorded golden image
#   retail-gap  data tests that currently fail on retail data because of known
#               gaps (roadmap Phase B, M185/M186). They move to `gate` as the
#               gaps close; `ctest -L data` runs both groups.

find_package(Python3 COMPONENTS Interpreter)

# ── Two-process multiplayer (data-free) ────────────────────────────────────
if(Python3_Interpreter_FOUND)
    set(_run_pair ${CMAKE_CURRENT_SOURCE_DIR}/run_pair.py)
    # Distinct ports so the tests can run in parallel, below the ephemeral
    # ranges (Linux 32768+, Windows 49152+) an outgoing connection may hold.
    # Each pair hosts a lobby, launches, and plays in lockstep over its
    # connections (the network a lobby's game plays over).
    add_test(NAME mp.lockstep_sync
             COMMAND ${Python3_EXECUTABLE} ${_run_pair} $<TARGET_FILE:osc_integration> 29731)
    add_test(NAME mp.lockstep_desync_detected
             COMMAND ${Python3_EXECUTABLE} ${_run_pair} $<TARGET_FILE:osc_integration> 29732
                     -- --mp-desync)
    # A joiner gone without a goodbye is quiet: the host's player ejects it
    # once retail's disconnect dialog would show it, and plays on
    add_test(NAME mp.lockstep_peer_drop
             COMMAND ${Python3_EXECUTABLE} ${_run_pair} $<TARGET_FILE:osc_integration> 29733
                     --client-may-fail -- --mp-drop-at 20)
    # A joiner taking 200 ms a round (a slow machine) sets the game's pace:
    # the host, twice as fast, waits for it rather than dropping it (M218h)
    add_test(NAME mp.lockstep_slow_peer
             COMMAND ${Python3_EXECUTABLE} ${_run_pair} $<TARGET_FILE:osc_integration> 29734
                     -- --mp-slow 200 --mp-frames 80)
    add_test(NAME mp.no_game_exit
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/no_game_exit.py
                     $<TARGET_FILE:opensupcom>)
    set_tests_properties(mp.lockstep_sync mp.lockstep_desync_detected mp.lockstep_peer_drop
                         mp.lockstep_slow_peer mp.no_game_exit PROPERTIES LABELS mp TIMEOUT 240)
    if(NOT WIN32)
        # The joiner's process stopped for 12 s (SIGSTOP): the host waits for
        # it, as Moho's does, and both play on in sync
        add_test(NAME mp.lockstep_silent_peer
                 COMMAND ${Python3_EXECUTABLE} ${_run_pair} $<TARGET_FILE:osc_integration> 29735
                         --continue-after 12 -- --mp-freeze-at 20)
        set_tests_properties(mp.lockstep_silent_peer PROPERTIES LABELS mp TIMEOUT 240)
    endif()
else()
    message(STATUS "Python3 not found: two-process multiplayer tests not registered")
endif()

add_test(NAME cli.help COMMAND opensupcom --help)
add_test(NAME cli.integration_help COMMAND osc_integration --help)
set_tests_properties(cli.help cli.integration_help PROPERTIES LABELS cli TIMEOUT 60)

if(OSC_MIMALLOC)
    foreach(_bin opensupcom osc_integration)
        add_test(NAME alloc.mimalloc_${_bin}
                 COMMAND ${CMAKE_COMMAND} -E env LD_BIND_NOW=1 LD_DEBUG=bindings
                         $<TARGET_FILE:${_bin}> --version)
        set_tests_properties(alloc.mimalloc_${_bin} PROPERTIES
            LABELS alloc TIMEOUT 60
            PASS_REGULAR_EXPRESSION "/${_bin} \\[0\\]: normal symbol `malloc'"
            FAIL_REGULAR_EXPRESSION "/libc\\.so\\.6 \\[0\\]: normal symbol `malloc'")
    endforeach()
endif()

# ── Data-backed modes (need Forged Alliance) ───────────────────────────────
set(OSC_TEST_MAP "/maps/SCMP_009/SCMP_009_scenario.lua"
    CACHE STRING "Scenario used by data-backed integration tests")

include(${CMAKE_CURRENT_SOURCE_DIR}/data_tests.cmake)

function(osc_add_data_test mode group)
    if(ARGN STREQUAL "NO_MAP")
        add_test(NAME data.${mode} COMMAND osc_integration --${mode})
    else()
        add_test(NAME data.${mode}
                 COMMAND osc_integration --map ${OSC_TEST_MAP} --${mode} ${OSC_DATA_TEST_ARGS_${mode}})
    endif()
    set_tests_properties(data.${mode} PROPERTIES
        LABELS "data;${group}"
        SKIP_RETURN_CODE 77
        TIMEOUT 900)
endfunction()

foreach(mode IN LISTS OSC_DATA_TESTS_GATE)
    osc_add_data_test(${mode} gate)
endforeach()
# The scenes of tests/dual: each check holds on the engine (the same scenes run on Moho)
add_test(NAME data.dual-test
         COMMAND osc_integration --map ${OSC_TEST_MAP} --civilians --moho-random
                 --dual-test ${CMAKE_SOURCE_DIR}/tests/dual)
set_tests_properties(data.dual-test PROPERTIES LABELS "data;gate" SKIP_RETURN_CODE 77 TIMEOUT 900)
add_test(NAME dual.lint COMMAND osc_integration --dual-lint ${CMAKE_SOURCE_DIR}/tests/dual)
set_tests_properties(dual.lint PROPERTIES LABELS "dual" TIMEOUT 60)
# M212f: the one TTerrainGlow map, Varga Pass
add_test(NAME data.terrain-glow-test
         COMMAND osc_integration --map /maps/SCMP_023/SCMP_023_scenario.lua --terrain-glow-test)
set_tests_properties(data.terrain-glow-test PROPERTIES
    LABELS "data;gate"
    SKIP_RETURN_CODE 77
    TIMEOUT 900)
add_test(NAME data.fog-edge-test
         COMMAND osc_integration --map /maps/X1MP_012/X1MP_012_scenario.lua --fog-edge-test)
set_tests_properties(data.fog-edge-test PROPERTIES
    LABELS "data;gate"
    SKIP_RETURN_CODE 77
    TIMEOUT 900)
add_test(NAME data.ship-shore-test
         COMMAND osc_integration --map /maps/X1MP_012/X1MP_012_scenario.lua --ship-shore-test)
set_tests_properties(data.ship-shore-test PROPERTIES
    LABELS "data;gate"
    SKIP_RETURN_CODE 77
    TIMEOUT 900)
# M209: FA's campaign, its first operation
add_test(NAME data.campaign-test
         COMMAND osc_integration --map /maps/X1CA_001/X1CA_001_scenario.lua --campaign-test)
set_tests_properties(data.campaign-test PROPERTIES
    LABELS "data;gate"
    SKIP_RETURN_CODE 77
    TIMEOUT 900)
foreach(mode IN LISTS OSC_DATA_TESTS_RETAIL_GAP)
    osc_add_data_test(${mode} retail-gap)
endforeach()
foreach(mode IN LISTS OSC_DATA_TESTS_NO_MAP_GATE)
    osc_add_data_test(${mode} gate NO_MAP)
endforeach()
foreach(mode IN LISTS OSC_DATA_TESTS_NO_MAP_RETAIL_GAP)
    osc_add_data_test(${mode} retail-gap NO_MAP)
endforeach()
# --hidpi-test in FA's game interface, its minimap window shown as the golden's
add_test(NAME data.minimap.hidpi-test
         COMMAND osc_integration --map ${OSC_TEST_MAP} --hidpi-test
                 --prefs ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/minimap.prefs)
set_tests_properties(data.minimap.hidpi-test PROPERTIES
    LABELS "data;gate"
    SKIP_RETURN_CODE 77
    TIMEOUT 900)
# Every unit's build button hovered, the armament detail on (FAF's run is
# data.unitview-sweep_faf)
add_test(NAME data.unitview-sweep-test
         COMMAND osc_integration --map ${OSC_TEST_MAP} --unitview-sweep-test
                 --prefs ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/armament_detail.prefs)
set_tests_properties(data.unitview-sweep-test PROPERTIES
    LABELS "data;gate"
    SKIP_RETURN_CODE 77
    TIMEOUT 900)
# The UI's orders reach OnCommandIssued with their LuaParams (FAF's run is
# data.command-issued_faf)
add_test(NAME data.command-issued-test
         COMMAND osc_integration --map ${OSC_TEST_MAP} --command-issued-test)
set_tests_properties(data.command-issued-test PROPERTIES
    LABELS "data;gate"
    SKIP_RETURN_CODE 77
    TIMEOUT 900)

# M196: the same game, played twice as two processes (every address
# different), stays identical tick for tick -- nothing depends on hash
# order, a shared or unseeded random stream, or object addresses.
if(Python3_Interpreter_FOUND)
    add_test(NAME data.determinism
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/determinism.py
                     $<TARGET_FILE:opensupcom> ${CMAKE_SOURCE_DIR}/tools/checksum_diff.py
                     -- --map ${OSC_TEST_MAP} --ai-skirmish --ai-armies 4 --ticks 1500
                     --seed 4242)
    set_tests_properties(data.determinism PROPERTIES
        LABELS "data;gate"
        SKIP_RETURN_CODE 77
        TIMEOUT 900)

    # M199: a recorded game -- AI armies, and a player's orders and unit
    # settings -- plays back identically from the replay file alone.
    add_test(NAME data.replay_roundtrip
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/replay_roundtrip.py
                     $<TARGET_FILE:opensupcom> ${CMAKE_SOURCE_DIR}/tools/checksum_diff.py
                     -- --map ${OSC_TEST_MAP} --ai-skirmish --ai-armies 4 --ticks 1200
                     --seed 4242 --scripted-orders)
    set_tests_properties(data.replay_roundtrip PROPERTIES
        LABELS "data;gate"
        SKIP_RETURN_CODE 77
        TIMEOUT 900)
    # The same two with Moho's random stream (--moho-random); the replay
    # plays back without the flag, from its setup.
    add_test(NAME data.determinism_moho_random
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/determinism.py
                     $<TARGET_FILE:opensupcom> ${CMAKE_SOURCE_DIR}/tools/checksum_diff.py
                     -- --map ${OSC_TEST_MAP} --ai-skirmish --ai-armies 4 --ticks 1500
                     --seed 4242 --moho-random)
    set_tests_properties(data.determinism_moho_random PROPERTIES
        LABELS "data;gate"
        SKIP_RETURN_CODE 77
        TIMEOUT 900)
    add_test(NAME data.replay_roundtrip_moho_random
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/replay_roundtrip.py
                     $<TARGET_FILE:opensupcom> ${CMAKE_SOURCE_DIR}/tools/checksum_diff.py
                     -- --map ${OSC_TEST_MAP} --ai-skirmish --ai-armies 4 --ticks 1200
                     --seed 4242 --scripted-orders --moho-random)
    set_tests_properties(data.replay_roundtrip_moho_random PROPERTIES
        LABELS "data;gate"
        SKIP_RETURN_CODE 77
        TIMEOUT 900)
    # And with the grid's pathing (--grid-pathing), which the replay's setup
    # records too (format 16): it plays back without the flag.
    add_test(NAME data.replay_roundtrip_grid_pathing
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/replay_roundtrip.py
                     $<TARGET_FILE:opensupcom> ${CMAKE_SOURCE_DIR}/tools/checksum_diff.py
                     -- --map ${OSC_TEST_MAP} --ai-skirmish --ai-armies 4 --ticks 1200
                     --seed 4242 --scripted-orders --grid-pathing)
    set_tests_properties(data.replay_roundtrip_grid_pathing PROPERTIES
        LABELS "data;gate"
        SKIP_RETURN_CODE 77
        TIMEOUT 900)

    # M208a: a saved game loads and plays on as the game did, and a game
    # saved after it was loaded loads too -- each save holding an order the
    # player gave just before saving.
    add_test(NAME data.save_load
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/save_load.py
                     $<TARGET_FILE:opensupcom> ${CMAKE_SOURCE_DIR}/tools/checksum_diff.py
                     -- --map ${OSC_TEST_MAP} --ai-skirmish --ai-armies 4 --ticks 1200
                     --seed 4242 --scripted-orders)
    set_tests_properties(data.save_load PROPERTIES
        LABELS "data;gate"
        SKIP_RETURN_CODE 77
        TIMEOUT 1200)
    # The same, each load catching up from the save's history (M208a): the
    # path a save without a snapshot takes, and the oracle a restore
    # matches.
    add_test(NAME data.save_load_replay
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/save_load.py --by-replay
                     $<TARGET_FILE:opensupcom> ${CMAKE_SOURCE_DIR}/tools/checksum_diff.py
                     -- --map ${OSC_TEST_MAP} --ai-skirmish --ai-armies 4 --ticks 1200
                     --seed 4242 --scripted-orders)
    set_tests_properties(data.save_load_replay PROPERTIES
        LABELS "data;gate"
        SKIP_RETURN_CODE 77
        TIMEOUT 1200)
    # The same with the grid's pathing (--grid-pathing). Each load takes the
    # switch from the save, not the command line: from its snapshot, or,
    # catching up from its history, from the setup that history records.
    add_test(NAME data.save_load_grid_pathing
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/save_load.py
                     $<TARGET_FILE:opensupcom> ${CMAKE_SOURCE_DIR}/tools/checksum_diff.py
                     -- --map ${OSC_TEST_MAP} --ai-skirmish --ai-armies 4 --ticks 1200
                     --seed 4242 --scripted-orders --grid-pathing)
    set_tests_properties(data.save_load_grid_pathing PROPERTIES
        LABELS "data;gate"
        SKIP_RETURN_CODE 77
        TIMEOUT 1200)
    add_test(NAME data.save_load_replay_grid_pathing
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/save_load.py --by-replay
                     $<TARGET_FILE:opensupcom> ${CMAKE_SOURCE_DIR}/tools/checksum_diff.py
                     -- --map ${OSC_TEST_MAP} --ai-skirmish --ai-armies 4 --ticks 1200
                     --seed 4242 --scripted-orders --grid-pathing)
    set_tests_properties(data.save_load_replay_grid_pathing PROPERTIES
        LABELS "data;gate"
        SKIP_RETURN_CODE 77
        TIMEOUT 1200)
    # With Moho's random stream (--moho-random), which each load takes from
    # the save, not the command line.
    add_test(NAME data.save_load_moho_random
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/save_load.py
                     $<TARGET_FILE:opensupcom> ${CMAKE_SOURCE_DIR}/tools/checksum_diff.py
                     -- --map ${OSC_TEST_MAP} --ai-skirmish --ai-armies 4 --ticks 1200
                     --seed 4242 --scripted-orders --moho-random)
    set_tests_properties(data.save_load_moho_random PROPERTIES
        LABELS "data;gate"
        SKIP_RETURN_CODE 77
        TIMEOUT 1200)
    # A campaign operation's (M209): blips, the playable area, its platoons
    # and objectives, restored with the rest.
    add_test(NAME data.save_load_campaign
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/save_load.py
                     $<TARGET_FILE:opensupcom> ${CMAKE_SOURCE_DIR}/tools/checksum_diff.py
                     -- --map /maps/X1CA_001/X1CA_001_scenario.lua --ticks 1200)
    set_tests_properties(data.save_load_campaign PROPERTIES
        LABELS "data;gate"
        SKIP_RETURN_CODE 77
        TIMEOUT 1200)
    # Under FAF's Lua: each load runs on the game's own data folder too,
    # restored from its snapshot and caught up from its history. Left
    # empty, the folder is FAF's client's own (~/.faforever) where it is
    # installed; without one, both skip.
    set(OSC_FAF_DATA "" CACHE PATH
        "A FAF data folder (bin/init_faf.lua) for data.save_load_faf and data.save_load_replay_faf")
    set(_osc_faf_data "${OSC_FAF_DATA}")
    if(NOT _osc_faf_data AND EXISTS "$ENV{HOME}/.faforever/bin/init_faf.lua")
        set(_osc_faf_data "$ENV{HOME}/.faforever")
    endif()
    # FAForever/fa#7433: FAF's CommanderInitialBOAI reads location[3] of a {x, z} template entry.
    set(_osc_faf_known_error
        "/lua/ai/aiutilities.lua:3526: attempt to perform arithmetic on field `?' (a nil value)")
    add_test(NAME data.save_load_faf
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/save_load.py
                     $<TARGET_FILE:opensupcom> ${CMAKE_SOURCE_DIR}/tools/checksum_diff.py
                     -- --faf-data "${_osc_faf_data}" --map ${OSC_TEST_MAP} --ai-skirmish
                     --ai-armies 4 --ticks 1200 --seed 4242 --scripted-orders
                     --allow-lua-error "${_osc_faf_known_error}")
    set_tests_properties(data.save_load_faf PROPERTIES
        LABELS "data;gate"
        SKIP_RETURN_CODE 77
        TIMEOUT 1200)
    add_test(NAME data.save_load_replay_faf
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/save_load.py --by-replay
                     $<TARGET_FILE:opensupcom> ${CMAKE_SOURCE_DIR}/tools/checksum_diff.py
                     -- --faf-data "${_osc_faf_data}" --map ${OSC_TEST_MAP} --ai-skirmish
                     --ai-armies 4 --ticks 1200 --seed 4242 --scripted-orders
                     --allow-lua-error "${_osc_faf_known_error}")
    set_tests_properties(data.save_load_replay_faf PROPERTIES
        LABELS "data;gate"
        SKIP_RETURN_CODE 77
        TIMEOUT 1200)
    # FAF's union and common armies on FAF's own scripts: SetCommandSource,
    # MergeArmyPair and AbandonedByPlayer (the retail run is a gate mode).
    # Without FAF data it skips, as the saves' do: registered either way,
    # so every machine counts the same gate.
    if(_osc_faf_data)
        add_test(NAME data.command_sources_faf
                 COMMAND osc_integration --faf-data "${_osc_faf_data}" --map ${OSC_TEST_MAP}
                         --command-sources-test)
    else()
        add_test(NAME data.command_sources_faf
                 COMMAND ${Python3_EXECUTABLE} -c
                         "print('no FAF data (OSC_FAF_DATA): skipped'); raise SystemExit(77)")
    endif()
    set_tests_properties(data.command_sources_faf PROPERTIES
        LABELS "data;gate"
        SKIP_RETURN_CODE 77
        TIMEOUT 600)
    # Every unit's build button hovered under FAF's scripts, the armament
    # detail on: the unit view reads the blueprint fields Moho's write-back
    # fills (the retail run is data.unitview-sweep-test).
    if(_osc_faf_data)
        add_test(NAME data.unitview-sweep_faf
                 COMMAND osc_integration --faf-data "${_osc_faf_data}" --map ${OSC_TEST_MAP}
                         --unitview-sweep-test
                         --prefs ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/armament_detail.prefs)
    else()
        add_test(NAME data.unitview-sweep_faf
                 COMMAND ${Python3_EXECUTABLE} -c
                         "print('no FAF data (OSC_FAF_DATA): skipped'); raise SystemExit(77)")
    endif()
    set_tests_properties(data.unitview-sweep_faf PROPERTIES
        LABELS "data;gate"
        SKIP_RETURN_CODE 77
        TIMEOUT 600)
    # FAF's enhancement queue and attack-move read an order's LuaParams
    if(_osc_faf_data)
        add_test(NAME data.command-issued_faf
                 COMMAND osc_integration --faf-data "${_osc_faf_data}" --map ${OSC_TEST_MAP}
                         --command-issued-test)
    else()
        add_test(NAME data.command-issued_faf
                 COMMAND ${Python3_EXECUTABLE} -c
                         "print('no FAF data (OSC_FAF_DATA): skipped'); raise SystemExit(77)")
    endif()
    set_tests_properties(data.command-issued_faf PROPERTIES
        LABELS "data;gate"
        SKIP_RETURN_CODE 77
        TIMEOUT 600)
    # An attack-move click in the window's own frames, through a tick's: FAF's
    # AttackMove SimCallback after the click's Script order
    if(_osc_faf_data)
        add_test(NAME data.attack-move-click_faf
                 COMMAND osc_integration --faf-data "${_osc_faf_data}" --map ${OSC_TEST_MAP}
                         --camera 672,346,60 --attack-move-click-test)
    else()
        add_test(NAME data.attack-move-click_faf
                 COMMAND ${Python3_EXECUTABLE} -c
                         "print('no FAF data (OSC_FAF_DATA): skipped'); raise SystemExit(77)")
    endif()
    set_tests_properties(data.attack-move-click_faf PROPERTIES
        LABELS "data;gate"
        SKIP_RETURN_CODE 77
        TIMEOUT 600)
    if(_osc_faf_data)
        add_test(NAME data.guard-abort_faf
                 COMMAND osc_integration --faf-data "${_osc_faf_data}" --map ${OSC_TEST_MAP}
                         --guard-abort-test)
    else()
        add_test(NAME data.guard-abort_faf
                 COMMAND ${Python3_EXECUTABLE} -c
                         "print('no FAF data (OSC_FAF_DATA): skipped'); raise SystemExit(77)")
    endif()
    set_tests_properties(data.guard-abort_faf PROPERTIES
        LABELS "data;gate"
        SKIP_RETURN_CODE 77
        TIMEOUT 600)

    # A blueprint's flag enums and footprint under FAF's scripts: its unit view
    # and formations (the retail run is data.bp-reflect-test).
    if(_osc_faf_data)
        add_test(NAME data.bp-reflect_faf
                 COMMAND osc_integration --faf-data "${_osc_faf_data}" --map ${OSC_TEST_MAP}
                         --bp-reflect-test)
    else()
        add_test(NAME data.bp-reflect_faf
                 COMMAND ${Python3_EXECUTABLE} -c
                         "print('no FAF data (OSC_FAF_DATA): skipped'); raise SystemExit(77)")
    endif()
    set_tests_properties(data.bp-reflect_faf PROPERTIES
        LABELS "data;gate"
        SKIP_RETURN_CODE 77
        TIMEOUT 600)
    # FAF's factories link their tiers by UpgradesFromBase (the retail run is
    # data.upgrade-orders-test).
    if(_osc_faf_data)
        add_test(NAME data.upgrade-orders_faf
                 COMMAND osc_integration --faf-data "${_osc_faf_data}" --map ${OSC_TEST_MAP}
                         --upgrade-orders-test)
    else()
        add_test(NAME data.upgrade-orders_faf
                 COMMAND ${Python3_EXECUTABLE} -c
                         "print('no FAF data (OSC_FAF_DATA): skipped'); raise SystemExit(77)")
    endif()
    set_tests_properties(data.upgrade-orders_faf PROPERTIES
        LABELS "data;gate"
        SKIP_RETURN_CODE 77
        TIMEOUT 600)
    if(_osc_faf_data)
        add_test(NAME data.issue-checks_faf
                 COMMAND osc_integration --faf-data "${_osc_faf_data}" --map ${OSC_TEST_MAP}
                         --issue-checks-test)
    else()
        add_test(NAME data.issue-checks_faf
                 COMMAND ${Python3_EXECUTABLE} -c
                         "print('no FAF data (OSC_FAF_DATA): skipped'); raise SystemExit(77)")
    endif()
    set_tests_properties(data.issue-checks_faf PROPERTIES
        LABELS "data;gate"
        SKIP_RETURN_CODE 77
        TIMEOUT 600)
    if(_osc_faf_data)
        add_test(NAME data.no-rush_faf
                 COMMAND osc_integration --faf-data "${_osc_faf_data}" --map ${OSC_TEST_MAP}
                         --no-rush-test)
    else()
        add_test(NAME data.no-rush_faf
                 COMMAND ${Python3_EXECUTABLE} -c
                         "print('no FAF data (OSC_FAF_DATA): skipped'); raise SystemExit(77)")
    endif()
    set_tests_properties(data.no-rush_faf PROPERTIES
        LABELS "data;gate"
        SKIP_RETURN_CODE 77
        TIMEOUT 600)

    # M199b: retail's replay dialog path -- GetSpecialFiles lists the
    # recording, LaunchReplaySession opens it -- and the game plays it to
    # its end, offscreen, matching the recording at every tick.
    add_test(NAME data.replay_flow
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/replay_flow.py
                     $<TARGET_FILE:opensupcom>
                     -- --map ${OSC_TEST_MAP} --ai-skirmish --ai-armies 2 --ticks 300
                     --seed 9 --scripted-orders)
    set_tests_properties(data.replay_flow PROPERTIES
        LABELS "data;gate"
        SKIP_RETURN_CODE 77
        TIMEOUT 900)

    # A windowed game whose player is ARMY_2, self-destructing their
    # commander, replays headless: nothing the UI alone decides (the army it
    # focuses) reaches the sim's checksum.
    add_test(NAME data.self_destruct_flow
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/self_destruct_flow.py
                     $<TARGET_FILE:opensupcom> ${CMAKE_SOURCE_DIR}/tools/checksum_diff.py)
    set_tests_properties(data.self_destruct_flow PROPERTIES
        LABELS "data;gate"
        SKIP_RETURN_CODE 77
        TIMEOUT 900)

    # #811: a skirmish launched from the front end and restarted as retail's
    # game menu restarts it (RestartSession) starts again from its launch --
    # a new sim from tick 0, with its scenario, armies and seed -- and plays
    # on, offscreen.
    add_test(NAME data.restart_flow COMMAND opensupcom --restart-flow-test)
    set_tests_properties(data.restart_flow PROPERTIES
        LABELS "data;gate"
        SKIP_RETURN_CODE 77
        TIMEOUT 900)

    # The user side's game time in the game's own frames: a skirmish paused
    # and stepped, and its recording paused and played out, on the sim's
    # thread and on the loop's.
    add_test(NAME data.game_clock_flow
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/game_clock_flow.py
                     $<TARGET_FILE:opensupcom>)
    set_tests_properties(data.game_clock_flow PROPERTIES
        LABELS "data;gate"
        SKIP_RETURN_CODE 77
        TIMEOUT 900)

    # M208a, M191 step 4: retail's Load dialog path -- GetSpecialFiles lists
    # the save, LoadSavedGame loads it -- then the game catches up (never a
    # replay meanwhile), plays on, and InternalSaveGame saves it again. Then
    # that save loads from inside the game, the game returns to the lobby,
    # and the first loads again: each in a fresh UI state, offscreen.
    add_test(NAME data.load_flow
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/load_flow.py
                     $<TARGET_FILE:opensupcom>
                     -- --map ${OSC_TEST_MAP} --ai-skirmish --ai-armies 2 --ticks 250
                     --seed 9 --scripted-orders)
    set_tests_properties(data.load_flow PROPERTIES
        LABELS "data;gate"
        SKIP_RETURN_CODE 77
        TIMEOUT 900)
    # The same loads given --load-by-replay: the flow's, and a --load the
    # game opens, each catch up from the save's history, as a headless
    # load does, and never restore its snapshot.
    add_test(NAME data.load_flow_by_replay
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/load_flow.py --by-replay
                     $<TARGET_FILE:opensupcom>
                     -- --map ${OSC_TEST_MAP} --ai-skirmish --ai-armies 2 --ticks 250
                     --seed 9 --scripted-orders)
    set_tests_properties(data.load_flow_by_replay PROPERTIES
        LABELS "data;gate"
        SKIP_RETURN_CODE 77
        TIMEOUT 900)
    # A game's load draws the loading screen as it loads, as Moho's frames go
    # on through WLD_DoLoading (#808): a skirmish launched from the front
    # end, then its saved game, each drawing frames with its loading movie
    # as its world loads (the save's as its snapshot restores), offscreen.
    add_test(NAME data.loading_screen COMMAND opensupcom --loading-screen-test)
    set_tests_properties(data.loading_screen PROPERTIES
        LABELS "data;gate"
        SKIP_RETURN_CODE 77
        TIMEOUT 900)

    # The campaign through retail's own screens (M209b): the main menu, the
    # timeline movie skipped, operation select, the briefing, X1CA_001 to its
    # end, the score screen, and the next operation's briefing
    add_test(NAME data.campaign_flow COMMAND opensupcom --campaign-flow-test)
    set_tests_properties(data.campaign_flow PROPERTIES
        LABELS "data;gate"
        SKIP_RETURN_CODE 77
        TIMEOUT 900)
    # The tutorial from operation select (roadmap item 5): its opening, with no
    # army given a commander (Moho spawns none for an operation), then its
    # zoom, move and attack missions, played as a player would.
    add_test(NAME data.tutorial_flow COMMAND opensupcom --tutorial-flow-test)
    set_tests_properties(data.tutorial_flow PROPERTIES
        LABELS "data;gate"
        SKIP_RETURN_CODE 77
        TIMEOUT 900)
    # The campaign's end (roadmap item 5): X1CA_006 won, retail's outro,
    # credits and post-credits movies played in turn, then the credits again
    # from operation select.
    add_test(NAME data.outro_flow COMMAND opensupcom --outro-flow-test)
    set_tests_properties(data.outro_flow PROPERTIES
        LABELS "data;gate"
        SKIP_RETURN_CODE 77
        TIMEOUT 900)

    # M221b: a skirmish with the player's mods -- two test mods in a
    # temporary Documents folder's mods folder and retail's Resource Rich,
    # selected in its preferences -- launched from the front end as retail's
    # lobby launches one. The sim and the game's UI must have their mods
    # (hooks, blueprints, ModBlueprints), and its recording replay with them.
    add_test(NAME data.mods_flow
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/mods_flow.py
                     $<TARGET_FILE:opensupcom>)
    set_tests_properties(data.mods_flow PROPERTIES
        LABELS "data;gate"
        SKIP_RETURN_CODE 77
        TIMEOUT 900)
    # A mod's sounds folder mounted at /sounds by the init file, as FAF's
    # init_faf.lua mounts each mod's: its bank loads with FA's, and its cue
    # resolves (Moho lists /sounds through the VFS).
    add_test(NAME data.mod_sounds
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/mod_sounds.py
                     $<TARGET_FILE:osc_integration>)
    set_tests_properties(data.mod_sounds PROPERTIES
        LABELS "data;gate"
        SKIP_RETURN_CODE 77
        TIMEOUT 900)

    # M218c: retail's LAN lobby (lobby.lua) from hosting to a game, by two
    # processes: one hosts, one joins, both ready, the host presses Launch,
    # and the game each launches plays in lockstep over the lobby's
    # connections, offscreen, each as its own slot's army. (Its ports are
    # below the OSes' ephemeral ranges, where another test's socket could
    # hold them.)
    add_test(NAME data.lan_game
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/lan_game.py
                     $<TARGET_FILE:opensupcom> 29741)
    set_tests_properties(data.lan_game PROPERTIES
        LABELS "data;gate"
        RESOURCE_LOCK lan_game
        SKIP_RETURN_CODE 77
        TIMEOUT 900)
    # M218e: the joiner's process ends at tick 120 without a goodbye; the
    # host's player ejects it from retail's disconnect dialog, the lockstep
    # drops it, its army is defeated, the dialog closes, and the host plays
    # on alone.
    add_test(NAME data.lan_game_quit
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/lan_game.py
                     $<TARGET_FILE:opensupcom> 29742 -- --lan-game-quit-at 120)
    set_tests_properties(data.lan_game_quit PROPERTIES
        LABELS "data;gate"
        RESOURCE_LOCK lan_game
        SKIP_RETURN_CODE 77
        TIMEOUT 900)
    # Each side focuses its own army; the joiner self-destructs its commander
    # at tick 10, which forks a focus-gated script thread on its side alone
    # (a commander's under-attack voice-over). The two must not desync.
    add_test(NAME data.lan_game_self_destruct
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/lan_game.py
                     $<TARGET_FILE:opensupcom> 29743 -- --lan-game-self-destruct-at 10)
    set_tests_properties(data.lan_game_self_destruct PROPERTIES
        LABELS "data;gate"
        RESOURCE_LOCK lan_game
        SKIP_RETURN_CODE 77
        TIMEOUT 900)
    # One side slow from its lobby on (stopped and continued in turn): the
    # other draws many frames a tick, waits on it in the lobby and in the
    # game, and both play the game through.
    if(NOT WIN32)
        add_test(NAME data.lan_game_slow_host
                 COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/lan_game.py
                         $<TARGET_FILE:opensupcom> 29744 --slow host)
        add_test(NAME data.lan_game_slow_joiner
                 COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/lan_game.py
                         $<TARGET_FILE:opensupcom> 29745 --slow joiner)
        set_tests_properties(data.lan_game_slow_host data.lan_game_slow_joiner PROPERTIES
            LABELS "data;gate"
            RESOURCE_LOCK lan_game
            SKIP_RETURN_CODE 77
            TIMEOUT 900)
    endif()
    # OE-128: a network game saved and resumed together. A first lobby game
    # in which the host saves (every player writes their own copy), then a
    # second whose lobby resumes the save from each player's copy: both play
    # in step from the saved tick and reach the first game's checksum.
    add_test(NAME data.lan_game_resume
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/lan_game_resume.py
                     $<TARGET_FILE:opensupcom> 29763)
    set_tests_properties(data.lan_game_resume PROPERTIES
        LABELS "data;gate"
        RESOURCE_LOCK lan_game
        SKIP_RETURN_CODE 77
        TIMEOUT 1200)

    # M220a: a matchmaking client (this script, standing in for FAF's)
    # launches the game over GPGNet: Idle, CreateLobby to a lobby, HostGame
    # hosting it on the next port, and the game ending with the link.
    add_test(NAME data.gpgnet_lobby
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/gpgnet_lobby.py
                     $<TARGET_FILE:opensupcom> 29751)
    set_tests_properties(data.gpgnet_lobby PROPERTIES
        LABELS "data;gate"
        SKIP_RETURN_CODE 77
        TIMEOUT 300)
    # M220b: the client drives two games through retail's auto-lobby, as
    # FAF's matchmaker does (uids, /players, /team, a faction), to a launch;
    # both play to tick 100 in lockstep. Ports 29753-29756.
    add_test(NAME data.gpgnet_game
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/gpgnet_game.py
                     $<TARGET_FILE:opensupcom> 29753)
    set_tests_properties(data.gpgnet_game PROPERTIES
        LABELS "data;gate"
        SKIP_RETURN_CODE 77
        TIMEOUT 600)
    # M220c: the same, each game reaching the other as through FAF's ICE
    # adapter: a UDP relay standing for each player, losing 5% of what it
    # carries. Ports 29771-29776.
    add_test(NAME data.gpgnet_game_relayed
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/gpgnet_game.py
                     $<TARGET_FILE:opensupcom> 29771 --relay-loss 0.05)
    set_tests_properties(data.gpgnet_game_relayed PROPERTIES
        LABELS "data;gate"
        SKIP_RETURN_CODE 77
        TIMEOUT 600)

    # M223: the sim benchmark. A pinned four-AI game on Seton's Clutch, timed
    # tick by tick (--bench) and held to this machine's baseline in
    # the goldens' folder, bench/ (recorded on the first run): sim time, the mean
    # and p99 tick and peak memory within 15%, the same game (checksum).
    # Label `bench` alone (not `data`): timing wants a quiet machine, so they
    # run one at a time, and a Release build (`ctest -L bench`).
    # (late runs the grid's pathing for now, late-moho the same game with Moho's.)
    foreach(_scenario early late late-moho)
        add_test(NAME bench.${_scenario}
                 COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/bench.py
                         check $<TARGET_FILE:opensupcom> --scenario ${_scenario})
        set_tests_properties(bench.${_scenario} PROPERTIES
            LABELS "bench"
            SKIP_RETURN_CODE 77
            RUN_SERIAL TRUE
            TIMEOUT 3600)
    endforeach()
endif()

# ── Golden images (need Forged Alliance + a Vulkan display) ────────────────
# The golden PNGs contain game art, so they live outside the repository, in
# $OSC_GOLDEN_DIR (else the user state dir). A missing golden is "skipped";
# record one with: opensupcom <same args> --golden <name> --golden-update
# Frame 600 is after retail's loading fade: the capture holds the 3D scene
# and FA's game interface (economy, score, avatars, unit view). The camera is
# retail's own opening zoom to the commander. Run-to-run noise is ~0.015% of
# pixels; 0.1% still catches a UI text change (a word-spacing fix: 0.12%).
# --civilians: the frames were recorded with the map's civilian armies playing.
add_test(NAME data.golden.scmp009_game_ui
         COMMAND opensupcom --map ${OSC_TEST_MAP} --civilians --golden scmp009_game_ui
                 --screenshot-frame 600 --camera 672,346,60 --golden-tolerance 0.001)
set_tests_properties(data.golden.scmp009_game_ui PROPERTIES
    LABELS "data;gate;golden"
    SKIP_RETURN_CODE 77
    TIMEOUT 300)
# The same scene for a player whose profile shows the minimap window
# (retail's `stratview`): preferences load from Game.prefs, retail opens the
# window, and the engine draws the map into it.
add_test(NAME data.golden.scmp009_game_ui_minimap
         COMMAND opensupcom --map ${OSC_TEST_MAP} --civilians --golden scmp009_game_ui_minimap
                 --prefs ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/minimap.prefs
                 --screenshot-frame 600 --camera 672,346,60 --golden-tolerance 0.001)
set_tests_properties(data.golden.scmp009_game_ui_minimap PROPERTIES
    LABELS "data;gate;golden"
    SKIP_RETURN_CODE 77
    TIMEOUT 300)
# Retail's skirmish lobby, opened from the main menu (a capture's profile has
# already seen the tutorial prompt)
add_test(NAME data.golden.skirmish_lobby
         COMMAND opensupcom --click Skirmish --golden skirmish_lobby
                 --screenshot-frame 600 --golden-tolerance 0.001)
set_tests_properties(data.golden.skirmish_lobby PROPERTIES
    LABELS "data;gate;golden"
    SKIP_RETURN_CODE 77
    TIMEOUT 300)

# The lobby's Game Options dialog: its maps and map info are ItemLists, rows
# spaced as retail's
add_test(NAME data.golden.map_select
         COMMAND opensupcom --click Skirmish --click "Game Options" --golden map_select
                 --screenshot-frame 600 --golden-tolerance 0.001)
set_tests_properties(data.golden.map_select PROPERTIES
    LABELS "data;gate;golden"
    SKIP_RETURN_CODE 77
    TIMEOUT 300)

# The map list paged by a click on its scrollbar's track, below the thumb:
# a page, as far as its last rows
add_test(NAME data.golden.map_select_paged
         COMMAND opensupcom --click Skirmish --click "Game Options" --click-at 945,600
                 --golden map_select_paged --screenshot-frame 600 --golden-tolerance 0.001)
set_tests_properties(data.golden.map_select_paged PROPERTIES
    LABELS "data;gate;golden"
    SKIP_RETURN_CODE 77
    TIMEOUT 300)

# A held mouse, through the window's input (--mouse): the commander picked,
# T1 walls picked from its construction panel, and the left button held in
# a drag east, the wall's line drawn as ghosts. The wall is the panel's 9th
# icon (x 940): it shares BuildIconSortPriority 130 with the torpedo
# launcher beside it, and retail's FormatData sort leaves such a tie in the
# order the engine lists them, as Blueprints.lua registered them, by id --
# at x 890 the drag lays torpedo launchers, red on land.
add_test(NAME data.golden.build_drag
         COMMAND opensupcom --map ${OSC_TEST_MAP} --civilians --camera 672,346,60
                 --mouse "610 move 800,430" --mouse "612 press left" --mouse "614 release left"
                 --mouse "620 move 940,812" --mouse "622 press left" --mouse "624 release left"
                 --mouse "630 move w664,341" --mouse "632 press left"
                 --mouse "636 move w668,341" --mouse "640 move w672,341"
                 --mouse "644 move w676,341"
                 --golden build_drag --screenshot-frame 700 --golden-tolerance 0.001)
set_tests_properties(data.golden.build_drag PROPERTIES
    LABELS "data;gate;golden"
    SKIP_RETURN_CODE 77
    TIMEOUT 300)

# Six Strikers boxed with the left button, then the right held in a drag
# east past the formation's settling: their ghosts stand in its slots
add_test(NAME data.golden.formation_drag
         COMMAND osc_integration --map ${OSC_TEST_MAP} --civilians --camera 672,346,60 --mouse-scene
                 --mouse "610 move w659,346" --mouse "612 press left"
                 --mouse "614 move w671,353" --mouse "618 release left"
                 --mouse "624 move w682,344" --mouse "626 press right"
                 --mouse "630 move w684,344" --mouse "640 move w686,344"
                 --golden formation_drag --screenshot-frame 700 --golden-tolerance 0.001)
set_tests_properties(data.golden.formation_drag PROPERTIES
    LABELS "data;gate;golden"
    SKIP_RETURN_CODE 77
    TIMEOUT 300)

# The same six Strikers boxed, then a plain right-click on the ground: the
# move is reported to commandmode.OnCommandIssued, which draws its mark
add_test(NAME data.right-click-mark
         COMMAND osc_integration --map ${OSC_TEST_MAP} --camera 672,346,60 --mouse-scene
                 --mouse "610 move w659,346" --mouse "612 press left"
                 --mouse "614 move w671,353" --mouse "618 release left"
                 --mouse "624 move w682,344" --mouse "626 press right"
                 --mouse "628 release right" --count-marks 660)
set_tests_properties(data.right-click-mark PROPERTIES
    LABELS "data;gate"
    SKIP_RETURN_CODE 77
    TIMEOUT 300)

# ── Engine API coverage ratchet (roadmap M184) ─────────────────────────────
# Fails if the game's scripts call an engine function/method that is neither
# bound nor listed in the baseline, or the UI state lacks one of Moho's
# user-state functions (moho_user_globals.txt) the baseline doesn't list.
# Baseline is for retail FA 3599; a machine whose discovered install is
# FAForever will report FAF's own set instead.
add_test(NAME data.binding_coverage
         COMMAND opensupcom --map ${OSC_TEST_MAP}
                 --binding-coverage ${CMAKE_CURRENT_BINARY_DIR}/binding_coverage.txt
                 --binding-baseline ${CMAKE_CURRENT_SOURCE_DIR}/binding_baseline_retail.txt
                 --binding-moho-user ${CMAKE_CURRENT_SOURCE_DIR}/moho_user_globals.txt)
set_tests_properties(data.binding_coverage PROPERTIES
    LABELS "data;gate"
    SKIP_RETURN_CODE 77
    TIMEOUT 300)

osc_gate_tests_retail_only()
