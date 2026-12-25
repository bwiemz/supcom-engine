#include "lua/scenario_loader.hpp"
#include "lua/lua_state.hpp"
#include "map/heightmap.hpp"
#include "map/scmap_parser.hpp"
#include "map/terrain.hpp"
#include "sim/flight_math.hpp"
#include "sim/prop.hpp"
#include "sim/prop_script.hpp"
#include "sim/sim_state.hpp"
#include "vfs/virtual_file_system.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>

extern "C" {
#include <lua.h>
#include <lauxlib.h>
}

namespace osc::lua {

namespace {

/// Read a string field from the table at the given stack index.
/// Returns empty string if field doesn't exist or isn't a string.
std::string read_string_field(lua_State* L, int table_idx, const char* key) {
    lua_pushstring(L, key);
    lua_gettable(L, table_idx);
    std::string result;
    if (lua_isstring(L, -1)) {
        result = lua_tostring(L, -1);
    }
    lua_pop(L, 1);
    return result;
}

/// Extract army names from ScenarioInfo.Configurations.standard.teams[1].armies
std::vector<std::string> extract_armies(lua_State* L, int scenario_idx) {
    std::vector<std::string> armies;

    // ScenarioInfo.Configurations
    lua_pushstring(L, "Configurations");
    lua_gettable(L, scenario_idx);
    if (!lua_istable(L, -1)) { lua_pop(L, 1); return armies; }
    int configs_idx = lua_gettop(L);

    // .standard
    lua_pushstring(L, "standard");
    lua_gettable(L, configs_idx);
    if (!lua_istable(L, -1)) { lua_pop(L, 2); return armies; }
    int standard_idx = lua_gettop(L);

    // .teams
    lua_pushstring(L, "teams");
    lua_gettable(L, standard_idx);
    if (!lua_istable(L, -1)) { lua_pop(L, 3); return armies; }
    int teams_idx = lua_gettop(L);

    // teams[1]
    lua_pushnumber(L, 1);
    lua_gettable(L, teams_idx);
    if (!lua_istable(L, -1)) { lua_pop(L, 4); return armies; }
    int team1_idx = lua_gettop(L);

    // .armies
    lua_pushstring(L, "armies");
    lua_gettable(L, team1_idx);
    if (!lua_istable(L, -1)) { lua_pop(L, 5); return armies; }
    int armies_idx = lua_gettop(L);

    // Iterate array
    for (int i = 1; ; i++) {
        lua_pushnumber(L, i);
        lua_gettable(L, armies_idx);
        if (lua_isnil(L, -1)) {
            lua_pop(L, 1);
            break;
        }
        if (lua_isstring(L, -1)) {
            armies.emplace_back(lua_tostring(L, -1));
        }
        lua_pop(L, 1);
    }

    lua_pop(L, 5); // configs, standard, teams, team1, armies
    return armies;
}

std::vector<std::string> extract_extra_armies(lua_State* L, int scenario_idx) {
    std::vector<std::string> armies;
    const int top = lua_gettop(L);
    lua_pushvalue(L, scenario_idx);
    for (const char* key : {"Configurations", "standard", "customprops", "ExtraArmies"}) {
        if (!lua_istable(L, -1)) {
            lua_settop(L, top);
            return armies;
        }
        lua_pushstring(L, key);
        lua_gettable(L, -2);
    }
    if (lua_type(L, -1) == LUA_TSTRING) {
        const std::string text = lua_tostring(L, -1);
        size_t at = 0;
        while (at < text.size()) {
            const size_t end = std::min(text.find(' ', at), text.size());
            if (end > at) {
                armies.push_back(text.substr(at, end - at));
            }
            at = end + 1;
        }
    }
    lua_settop(L, top);
    return armies;
}

/// /lua/TerrainTypes.lua's Blocking flags by TypeCode (Moho's
/// STIMap::LoadTerrainTypes): retail's Dirt09 and Lava01. None without FA's
/// scripts.
std::array<bool, 256> blocking_terrain_types(lua_State* L) {
    std::array<bool, 256> blocking{};
    const int top = lua_gettop(L);
    lua_pushstring(L, "import");
    lua_rawget(L, LUA_GLOBALSINDEX);
    if (lua_isfunction(L, -1)) {
        lua_pushstring(L, "/lua/terraintypes.lua");
        if (lua_pcall(L, 1, 1, 0) == 0 && lua_istable(L, -1)) {
            lua_pushstring(L, "TerrainTypes");
            lua_rawget(L, -2);
            if (lua_istable(L, -1)) {
                const int list = lua_gettop(L);
                for (int i = 1;; ++i) {
                    lua_rawgeti(L, list, i);
                    if (!lua_istable(L, -1)) break;
                    lua_pushstring(L, "TypeCode");
                    lua_rawget(L, -2);
                    lua_pushstring(L, "Blocking");
                    lua_rawget(L, -3);
                    const lua_Number code = lua_isnumber(L, -2) ? lua_tonumber(L, -2) : -1;
                    if (code >= 0 && code < 256 && lua_toboolean(L, -1))
                        blocking[static_cast<size_t>(code)] = true;
                    lua_settop(L, list);
                }
            }
        }
    }
    lua_settop(L, top);
    return blocking;
}

} // namespace

Result<ScenarioMetadata> ScenarioLoader::load_scenario(LuaState& state,
                                                       const vfs::VirtualFileSystem& vfs,
                                                       const std::string& scenario_path,
                                                       sim::SimState& sim, bool drawn) {
    spdlog::info("Loading scenario: {}", scenario_path);

    lua_State* L = state.raw();

    // Step 0: Register scenario format helper functions.
    // Scenario/save files use STRING(), VECTOR3(), GROUP() etc. constructors.
    // Must use rawset to bypass config.lua strict mode metamethods.
    auto rawset_cfunc = [L](const char* name, lua_CFunction fn) {
        lua_pushstring(L, name);
        lua_pushcclosure(L, fn, 0);
        lua_rawset(L, LUA_GLOBALSINDEX);
    };

    // STRING(s) — identity function
    rawset_cfunc("STRING", [](lua_State* Ls) -> int {
        lua_pushvalue(Ls, 1);
        return 1;
    });

    // VECTOR3(x, y, z) — creates {x, y, z} table
    rawset_cfunc("VECTOR3", [](lua_State* Ls) -> int {
        f64 x = luaL_checknumber(Ls, 1);
        f64 y = luaL_checknumber(Ls, 2);
        f64 z = luaL_checknumber(Ls, 3);
        lua_newtable(Ls);
        lua_pushnumber(Ls, 1); lua_pushnumber(Ls, x); lua_settable(Ls, -3);
        lua_pushnumber(Ls, 2); lua_pushnumber(Ls, y); lua_settable(Ls, -3);
        lua_pushnumber(Ls, 3); lua_pushnumber(Ls, z); lua_settable(Ls, -3);
        return 1;
    });

    // GROUP(t), BOOLEAN(b), FLOAT(f), RECTANGLE(t) — identity functions
    auto identity = [](lua_State* Ls) -> int {
        lua_pushvalue(Ls, 1);
        return 1;
    };
    rawset_cfunc("GROUP", identity);
    rawset_cfunc("BOOLEAN", identity);
    rawset_cfunc("FLOAT", identity);
    rawset_cfunc("RECTANGLE", identity);

    // Step 1: Load and execute the _scenario.lua file.
    // It sets the global ScenarioInfo table.
    auto scenario_data = vfs.read_file(scenario_path);
    if (!scenario_data) {
        return Error("Scenario file not found in VFS: " + scenario_path);
    }

    auto exec_result = state.do_buffer(
        scenario_data->data(), scenario_data->size(),
        ("@" + scenario_path).c_str());
    if (!exec_result) {
        return Error("Failed to execute scenario: " + exec_result.error().message);
    }

    // Step 2: Read ScenarioInfo from the Lua global
    lua_getglobal(L, "ScenarioInfo");
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        return Error("ScenarioInfo global not set by scenario file");
    }
    int si_idx = lua_gettop(L);

    ScenarioMetadata meta;
    meta.name = read_string_field(L, si_idx, "name");
    meta.type = read_string_field(L, si_idx, "type");
    meta.scmap_path = read_string_field(L, si_idx, "map");
    meta.save_path = read_string_field(L, si_idx, "save");
    meta.script_path = read_string_field(L, si_idx, "script");

    // size = {width, height}
    lua_pushstring(L, "size");
    lua_gettable(L, si_idx);
    if (lua_istable(L, -1)) {
        int size_idx = lua_gettop(L);
        lua_pushnumber(L, 1);
        lua_gettable(L, size_idx);
        meta.map_width = static_cast<u32>(lua_tonumber(L, -1));
        lua_pop(L, 1);

        lua_pushnumber(L, 2);
        lua_gettable(L, size_idx);
        meta.map_height = static_cast<u32>(lua_tonumber(L, -1));
        lua_pop(L, 1);
    }
    lua_pop(L, 1); // size table

    // Extract army names
    meta.armies = extract_armies(L, si_idx);
    meta.extra_armies = extract_extra_armies(L, si_idx);

    lua_pop(L, 1); // ScenarioInfo

    spdlog::info("  Map: {} ({}x{}), type: {}", meta.name,
                 meta.map_width, meta.map_height, meta.type);
    if (!meta.armies.empty()) {
        spdlog::info("  Armies: {}", meta.armies.size());
    }

    // Step 3: Load the .scmap file
    if (meta.scmap_path.empty()) {
        return Error("ScenarioInfo.map is empty");
    }

    auto scmap_data = vfs.read_file(meta.scmap_path);
    if (!scmap_data) {
        return Error("SCMAP file not found in VFS: " + meta.scmap_path);
    }

    // Convert string data to u8 vector for parser
    std::vector<u8> scmap_bytes(scmap_data->begin(), scmap_data->end());
    auto parse_result = map::parse_scmap(scmap_bytes);
    if (!parse_result) {
        return Error("Failed to parse SCMAP: " + parse_result.error().message);
    }

    auto& scmap = parse_result.value();
    spdlog::info("  Heightmap: {}x{}, scale: {}, water: {}",
                 scmap.map_width + 1, scmap.map_height + 1,
                 scmap.height_scale,
                 scmap.has_water ? scmap.water_elevation : 0.0f);

    // Step 4: Build Terrain and install into SimState
    map::Heightmap heightmap(scmap.map_width, scmap.map_height,
                              scmap.height_scale,
                              std::move(scmap.heightmap));

    f32 water_elev = scmap.has_water ? scmap.water_elevation : 0.0f;
    auto terrain = std::make_unique<map::Terrain>(
        std::move(heightmap), water_elev, scmap.has_water);
    terrain->set_terrain_types(std::move(scmap.terrain_types));
    terrain->set_blocking_types(blocking_terrain_types(L));
    terrain->set_lighting(scmap.lighting, std::move(scmap.environment));
    if (!drawn) { // the drawing's, which nothing in the sim reads
        scmap.water_masks = {};
        scmap.waves = {};
        scmap.sky = {};
        scmap.normal_maps = {};
        scmap.strata = {};
        scmap.decals = {};
    }
    terrain->set_water(scmap.water, std::move(scmap.water_masks), scmap.water_abyss_elevation);
    terrain->set_waves(std::move(scmap.waves));
    terrain->set_sky(std::move(scmap.sky));
    terrain->set_water_deep_elevation(scmap.water_deep_elevation);
    terrain->set_cartographic(std::move(scmap.cartographic));
    terrain->set_normal_maps(
        {scmap.normal_map_width, scmap.normal_map_height, std::move(scmap.normal_maps)});
    spdlog::info("  Normal maps: {} of {}x{}", terrain->normal_maps().tiles.size(),
                 scmap.normal_map_width, scmap.normal_map_height);
    spdlog::info("  Lighting: {} sun ({:.2f}, {:.2f}, {:.2f}) x{:.2f}",
                 terrain->environment().terrain_shader, scmap.lighting.sun_direction[0],
                 scmap.lighting.sun_direction[1], scmap.lighting.sun_direction[2],
                 scmap.lighting.multiplier);

    // Pass stratum texture data for rendering
    if (!scmap.strata.empty()) {
        std::vector<map::StratumInfo> strata_info;
        strata_info.reserve(scmap.strata.size());
        for (auto& s : scmap.strata)
            strata_info.push_back({s.albedo_path, s.albedo_scale, s.normal_path, s.normal_scale});
        terrain->set_strata(std::move(strata_info),
                            std::move(scmap.blend_dds_0),
                            std::move(scmap.blend_dds_1));
        spdlog::info("  Terrain strata: {} layers, blend0={} bytes, blend1={} bytes",
                     terrain->strata().size(),
                     terrain->blend_dds_0().size(),
                     terrain->blend_dds_1().size());
    }

    // Pass decal data for rendering: every type, as Moho keeps them (the
    // renderer draws each by its technique: the normal decals into the
    // normal pass, M212e).
    if (!scmap.decals.empty()) {
        std::vector<map::DecalInfo> decals;
        decals.reserve(scmap.decals.size());
        std::array<u32, 10> by_type{};
        for (auto& d : scmap.decals) {
            if (d.texture1_path.empty()) continue;
            ++by_type[std::min<u32>(d.decal_type, 9)];
            map::DecalInfo info;
            info.type = static_cast<map::DecalType>(std::min<u32>(d.decal_type, 9));
            info.texture_path = d.texture1_path;
            info.texture2_path = d.texture2_path;
            info.position_x = d.position_x;
            info.position_y = d.position_y;
            info.position_z = d.position_z;
            info.scale_x = d.scale_x;
            info.scale_y = d.scale_y;
            info.scale_z = d.scale_z;
            info.rotation_x = d.rotation_x;
            info.rotation_y = d.rotation_y;
            info.rotation_z = d.rotation_z;
            info.cut_off_lod = d.cut_off_lod;
            info.near_cut_off_lod = d.near_cut_off_lod;
            decals.push_back(std::move(info));
        }
        terrain->set_decals(std::move(decals));
        spdlog::info("  Terrain decals: {} (by type 1-9: {} {} {} {} {} {} {} {} {})",
                     terrain->decals().size(), by_type[1], by_type[2], by_type[3], by_type[4],
                     by_type[5], by_type[6], by_type[7], by_type[8], by_type[9]);
    }

    sim.set_terrain(std::move(terrain));
    sim.build_pathfinding_grid();
    sim.build_intel_grids();
    sim.build_spatial_grid();

    // Step 5: Create prop entities from .scmap data
    if (!scmap.props.empty()) {
        u32 created = 0;
        for (auto& sp : scmap.props) {
            auto prop = std::make_unique<sim::Prop>();
            prop->set_blueprint_id(sim::normalize_prop_id(sp.blueprint_path));
            prop->set_position({sp.px, sp.py, sp.pz});
            const f32* r = sp.rot;
            const f32 rows[3][3] = {{r[0], r[1], r[2]}, {r[3], r[4], r[5]}, {r[6], r[7], r[8]}};
            prop->set_orientation(sim::map_prop_orientation(rows));
            prop->set_fraction_complete(1.0f);
            sim.entity_registry().register_entity(std::move(prop));
            created++;
        }
        spdlog::info("  SCMAP props: {} created", created);
    }

    return meta;
}

} // namespace osc::lua
