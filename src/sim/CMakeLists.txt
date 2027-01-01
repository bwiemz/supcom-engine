add_library(osc_sim STATIC
    anim_cache.cpp
    armor_definition.cpp
    blueprint_categories.cpp
    category_expr.cpp
    build_placement.cpp
    influence_map.cpp
    army_brain.cpp
    game_colors.cpp
    bone_cache.cpp
    bone_data.cpp
    bounded_props.cpp
    collision.cpp
    debug_canvas.cpp
    collision_beam.cpp
    collision_cells.cpp
    shield_index.cpp
    line_collider_grid.cpp
    emitter_params.cpp
    entity.cpp
    formation.cpp
    formation_places.cpp
    manipulator.cpp
    platoon.cpp
    sca_parser.cpp
    scm_parser.cpp
    unit.cpp
    unit_script_task.cpp
    lua_bytes.cpp
    unit_orders.cpp
    unit_facing.cpp
    unit_patrol.cpp
    unit_assist_move.cpp
    unit_pod.cpp
    unit_staging.cpp
    unit_storage.cpp
    unit_fall.cpp
    weapon.cpp
    projectile.cpp
    flight_math.cpp
    attach_transform.cpp
    shield.cpp
    navigator.cpp
    path_spline.cpp
    occupancy.cpp
    path_clusters.cpp
    path_tables.cpp
    path_search.cpp
    path_finder.cpp
    path_walk.cpp
    path_navigator.cpp
    prepare_move.cpp
    air_combat.cpp
    steering.cpp
    unit_blocking.cpp
    entity_registry.cpp
    entity_table.cpp
    id_pool.cpp
    thread_manager.cpp
    lua_profile.cpp
    transport_slots.cpp
    replay.cpp
    category_set.cpp
    saved_game.cpp
    lockstep_session.cpp
    net_transport.cpp
    gpgnet.cpp
    reliable_udp.cpp
    lobby_net.cpp
    lan_discovery.cpp
    sim_state.cpp
    terrain_types.cpp
    sim_snapshot.cpp
    state_io.cpp
    state_io_entities.cpp
    state_io_world.cpp
    state_io_paths.cpp
    work_range.cpp
    build_site_props.cpp
    build_site_units.cpp
    decal.cpp
    world_snapshot.cpp
    command_codec.cpp
    game_setup.cpp
    script_class.cpp
    projectile_script.cpp
    prop.cpp
    prop_collision.cpp
    prop_script.cpp
    build_info.cpp
    sim_callbacks.cpp
    sim_checksum.cpp
    sim_console.cpp
)
add_library(osc::sim ALIAS osc_sim)

target_include_directories(osc_sim PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..)
target_link_libraries(osc_sim
    PUBLIC osc::core osc::map osc::blueprints lua50
    PRIVATE spdlog::spdlog osc::audio osc::vfs ZLIB::ZLIB
)

# Winsock for the TCP transport (POSIX sockets need no extra link).
if(WIN32)
    target_link_libraries(osc_sim PRIVATE ws2_32)
endif()

target_link_libraries(osc_sim PRIVATE osc::warnings)
