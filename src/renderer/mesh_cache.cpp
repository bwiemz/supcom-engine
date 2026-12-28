#include "renderer/mesh_cache.hpp"
#include "renderer/cartographic_technique.hpp"
#include "renderer/gpu_uploads.hpp"
#include "renderer/minimap_meshes.hpp"
#include "sim/scm_parser.hpp"
#include "blueprints/blueprint_store.hpp"
#include "vfs/virtual_file_system.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>

extern "C" {
#include "lua.h"
}

namespace osc::renderer {

const char* mesh_technique_name(MeshTechnique technique) {
    switch (technique) {
    case MeshTechnique::Unit: return "Unit";
    case MeshTechnique::Aeon: return "Aeon";
    case MeshTechnique::Insect: return "Insect";
    case MeshTechnique::Metal: return "Metal";
    case MeshTechnique::Seraphim: return "Seraphim";
    case MeshTechnique::UEFBuild: return "UEFBuild";
    case MeshTechnique::AeonBuild: return "AeonBuild";
    case MeshTechnique::CybranBuild: return "CybranBuild";
    case MeshTechnique::SeraphimBuild: return "SeraphimBuild";
    case MeshTechnique::NormalMappedAlpha: return "NormalMappedAlpha";
    case MeshTechnique::NormalMappedGlow: return "NormalMappedGlow";
    case MeshTechnique::AlphaFade: return "AlphaFade";
    case MeshTechnique::UEFBuildCube: return "UEFBuildCube";
    case MeshTechnique::AeonBuildPuddle: return "AeonBuildPuddle";
    case MeshTechnique::BlackenedNormalMappedAlpha: return "BlackenedNormalMappedAlpha";
    case MeshTechnique::VertexNormal: return "VertexNormal";
    case MeshTechnique::NormalMappedTerrain: return "NormalMappedTerrain";
    case MeshTechnique::UndulatingNormalMappedAlpha: return "UndulatingNormalMappedAlpha";
    case MeshTechnique::ShieldUEF: return "ShieldUEF";
    case MeshTechnique::ShieldCybran: return "ShieldCybran";
    case MeshTechnique::ShieldAeon: return "ShieldAeon";
    case MeshTechnique::ShieldSeraphim: return "ShieldSeraphim";
    case MeshTechnique::ShieldFill: return "ShieldFill";
    case MeshTechnique::ShieldImpact: return "ShieldImpact";
    case MeshTechnique::CybranShieldImpact: return "CybranShieldImpact";
    case MeshTechnique::PhaseShield: return "PhaseShield";
    case MeshTechnique::SeraphimPersonalShield: return "SeraphimPersonalShield";
    case MeshTechnique::UnitPlace: return "UnitPlace";
    case MeshTechnique::CommandFeedback: return "CommandFeedback";
    case MeshTechnique::CommandFeedback2: return "CommandFeedback2";
    case MeshTechnique::RallyPoint: return "RallyPoint";
    case MeshTechnique::MapImager: return "MapImager";
    case MeshTechnique::Effect: return "Effect";
    case MeshTechnique::Cloud: return "Cloud";
    case MeshTechnique::OuterCloud: return "OuterCloud";
    case MeshTechnique::NukeUEF: return "NukeUEF";
    case MeshTechnique::NukeEMP: return "NukeEMP";
    case MeshTechnique::NukeQuantum: return "NukeQuantum";
    case MeshTechnique::PhalanxEffect: return "PhalanxEffect";
    case MeshTechnique::UEFQuantumGate: return "UEFQuantumGate";
    case MeshTechnique::CommandFeedback3: return "CommandFeedback3";
    case MeshTechnique::CommandFeedback4: return "CommandFeedback4";
    case MeshTechnique::AeonCZAR: return "AeonCZAR";
    case MeshTechnique::Flat: return "Flat";
    case MeshTechnique::GlassAlpha: return "GlassAlpha";
    case MeshTechnique::BloatingNormalMappedAlpha: return "BloatingNormalMappedAlpha";
    case MeshTechnique::NormalMappedAlphaNoShadow: return "NormalMappedAlphaNoShadow";
    case MeshTechnique::Clutter: return "Clutter";
    case MeshTechnique::UnderwaterClutter: return "UnderwaterClutter";
    case MeshTechnique::UndulatingClutter: return "UndulatingClutter";
    case MeshTechnique::Explosion: return "Explosion";
    case MeshTechnique::Shield: return "Shield";
    case MeshTechnique::EditorMarker: return "EditorMarker";
    }
    return "Unknown";
}

namespace {
/// The mesh's cartographic technique at each fidelity, by its resolved shader.
void set_cartographic(GPUMesh& mesh, const std::string& shader) {
    for (int lane = 0; lane < 3; ++lane)
        mesh.cartographic[static_cast<size_t>(lane)] = cartographic_technique(shader, lane);
}
} // namespace

/// Lowercase a string in-place (blueprint IDs in __blueprints are lowercased).
static void to_lower(std::string& s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return std::tolower(c); });
}

namespace {
u64 next_texture_epoch() {
    static std::atomic<u64> counter{1};
    return counter.fetch_add(1, std::memory_order_relaxed);
}
} // namespace

void MeshCache::init(VkDevice device, VmaAllocator allocator, GpuUploads& uploads,
                     vfs::VirtualFileSystem* vfs, blueprints::BlueprintStore* store) {
    const u64 blueprints = store ? store->mutation_epoch() : 0;
    if (store_ && (store != store_ || blueprints != blueprints_epoch_)) {
        if (device_ != VK_NULL_HANDLE) {
            vkDeviceWaitIdle(device_);
        }
        destroy(device_, allocator_);
    }
    blueprints_epoch_ = blueprints;
    device_ = device;
    allocator_ = allocator;
    uploads_ = &uploads;
    vfs_ = vfs;
    store_ = store;
    if (texture_epoch_ <= 1) {
        texture_epoch_ = next_texture_epoch();
    }
    if (lod_epoch_ <= 1) {
        lod_epoch_ = next_texture_epoch();
    }
}

void MeshCache::invalidate_textures() {
    texture_epoch_ = next_texture_epoch();
}

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

const GPUMesh* MeshCache::get(InternedString blueprint_id, lua_State* L) {
    return get_lod(blueprint_id, 0.0f, L);
}

const GPUMesh* MeshCache::get(const std::string& blueprint_id, lua_State* L) {
    return get(InternedString(blueprint_id), L);
}

const GPUMesh* MeshCache::get_file(const std::string& scm_path, const std::string& albedo,
                                   const std::string& shader) {
    if (device_ == VK_NULL_HANDLE || scm_path.empty()) return nullptr;
    const std::string resolved = resolve_shader_name(shader);
    const std::string key = "file:" + scm_path + "|" + albedo + "|" + resolved;
    if (auto it = file_cache_.find(key); it != file_cache_.end()) return &it->second;
    if (file_failed_.count(key)) return nullptr;
    GPUMesh mesh = upload_scm_mesh(scm_path);
    if (mesh.index_count == 0) {
        file_failed_.insert(key);
        return nullptr;
    }
    mesh.texture_path = albedo;
    mesh.technique = mesh_technique(resolved);
    set_cartographic(mesh, resolved);
    return &file_cache_.emplace(key, std::move(mesh)).first->second;
}

const GPUMesh* lod_at(const LODSet& set, f32 metric) {
    for (const LODEntry& entry : set.lods) {
        if (entry.cutoff <= 0.0f || metric <= entry.cutoff) {
            return &entry.mesh;
        }
    }
    return nullptr;
}

std::vector<u8> lod_bone_remap(const std::vector<std::string>& bones,
                               const std::vector<std::string>& reference) {
    std::vector<u8> remap(bones.size(), 0);
    for (size_t i = 0; i < bones.size(); ++i) {
        const auto found = std::find(reference.begin(), reference.end(), bones[i]);
        if (found != reference.end()) {
            remap[i] = static_cast<u8>(found - reference.begin());
        }
    }
    return remap;
}

void remap_vertex_bones(sim::SCMMesh& mesh, const std::vector<u8>& remap) {
    for (sim::SCMMesh::Vertex& v : mesh.vertices) {
        for (u8& index : v.bone_indices) {
            index = index < remap.size() ? remap[index] : 0;
        }
    }
}

const LODSet* MeshCache::get_or_load_lod_set(InternedString blueprint_id, lua_State* L) {
    if (device_ == VK_NULL_HANDLE) return nullptr;

    if (auto it = lod_cache_.find(blueprint_id); it != lod_cache_.end()) {
        return &it->second;
    }

    if (failed_.count(blueprint_id)) return nullptr;

    // Try loading all LODs
    if (!load_lod_set(blueprint_id, L)) {
        failed_.insert(blueprint_id);
        return nullptr;
    }

    auto it = lod_cache_.find(blueprint_id);
    return it != lod_cache_.end() ? &it->second : nullptr;
}

const GPUMesh* MeshCache::get_lod(InternedString blueprint_id, f32 metric, lua_State* L) {
    const LODSet* set = get_or_load_lod_set(blueprint_id, L);
    return set ? lod_at(*set, metric) : nullptr;
}

const GPUMesh* MeshCache::get_lod(const std::string& blueprint_id, f32 metric, lua_State* L) {
    return get_lod(InternedString(blueprint_id), metric, L);
}

const LODSet* MeshCache::get_lod_set(InternedString blueprint_id) const {
    auto it = lod_cache_.find(blueprint_id);
    if (it != lod_cache_.end()) return &it->second;
    return nullptr;
}

const LODSet* MeshCache::get_lod_set(const std::string& blueprint_id) const {
    return get_lod_set(InternedString(blueprint_id));
}

// ---------------------------------------------------------------------------
// LOD loading
// ---------------------------------------------------------------------------

std::vector<std::string> MeshCache::scm_bone_names(const std::string& mesh_path) {
    std::vector<std::string> names;
    const auto file_data = vfs_->read_file(mesh_path);
    const auto bones = file_data ? sim::parse_scm_bones(*file_data) : std::nullopt;
    if (bones) {
        names.reserve(bones->bones.size());
        for (const sim::BoneInfo& bone : bones->bones) {
            names.push_back(bone.name);
        }
    }
    return names;
}

GPUMesh MeshCache::upload_scm_mesh(const std::string& mesh_path,
                                   const std::vector<std::string>& reference) {
    GPUMesh result{};

    auto file_data = vfs_->read_file(mesh_path);
    if (!file_data) {
        spdlog::debug("MeshCache: VFS read failed for '{}'", mesh_path);
        return result;
    }

    auto mesh = sim::parse_scm_mesh(*file_data);
    if (!mesh || mesh->vertices.empty() || mesh->indices.empty()) {
        spdlog::debug("MeshCache: SCM parse failed for '{}'", mesh_path);
        return result;
    }
    if (!reference.empty()) {
        if (const auto bones = sim::parse_scm_bones(*file_data)) {
            std::vector<std::string> names;
            names.reserve(bones->bones.size());
            for (const sim::BoneInfo& bone : bones->bones) {
                names.push_back(bone.name);
            }
            remap_vertex_bones(*mesh, lod_bone_remap(names, reference));
        }
    }

    auto vert_buf = uploads_->buffer(mesh->vertices.data(),
                                     mesh->vertices.size() * sizeof(sim::SCMMesh::Vertex),
                                     VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);

    if (!vert_buf.buffer) {
        spdlog::warn("MeshCache: vertex upload failed for '{}'", mesh_path);
        return result;
    }

    auto idx_buf = uploads_->buffer(mesh->indices.data(), mesh->indices.size() * sizeof(u32),
                                    VK_BUFFER_USAGE_INDEX_BUFFER_BIT);

    if (!idx_buf.buffer) {
        uploads_->finish();
        vmaDestroyBuffer(allocator_, vert_buf.buffer, vert_buf.allocation);
        spdlog::warn("MeshCache: index upload failed for '{}'", mesh_path);
        return result;
    }

    result.vertex_buf = vert_buf;
    result.index_buf = idx_buf;
    result.index_count = static_cast<u32>(mesh->indices.size());
    sim::Vector3& lo = result.bounds_min;
    sim::Vector3& hi = result.bounds_max;
    lo = {mesh->vertices[0].px, mesh->vertices[0].py, mesh->vertices[0].pz};
    hi = lo;
    for (const auto& v : mesh->vertices) {
        lo = {std::min(lo.x, v.px), std::min(lo.y, v.py), std::min(lo.z, v.pz)};
        hi = {std::max(hi.x, v.px), std::max(hi.y, v.py), std::max(hi.z, v.pz)};
    }

    spdlog::debug("MeshCache: uploaded '{}' ({} verts, {} indices)",
                   mesh_path, mesh->vertices.size(), mesh->indices.size());
    return result;
}

namespace {
/// The shader Blueprints.lua gives a unit's wreck mesh (ExtractWreckageBlueprint).
/// (A tree's, BlackenedNormalMappedAlpha, is a technique of its own.)
bool is_wreckage_shader(const std::string& shader) {
    return shader == "Wreckage";
}

} // namespace

std::string resolve_shader_name(const std::string& shader_name) {
    // ShaderDictionary's table (faf-re mesh/ShaderDictionary.cpp).
    static const std::pair<const char*, const char*> kRemaps[] = {
        {"TMeshNoLighting", "Flat"},
        {"TMeshNoNormals", "VertexNormal"},
        {"TMeshAlpha", "NormalMappedAlpha"},
        {"TMeshGlow", "NormalMappedGlow"},
        {"TMeshTerrain", "NormalMappedTerrain"},
        {"Simple", "Unit"},
        {"Team", "Unit"},
        {"TMeshAlphaGlowFade", "UnitBuild"},
        {"TMeshMetalBuild", "AeonBuild"},
        {"TMeshShield", "Shield"},
        {"TMeshZFill", "ShieldFill"},
        {"TMeshAdd", "Effect"},
        {"TMeshExplosion", "Explosion"},
        {"TMeshCloud", "Cloud"},
        {"TMeshOuterCloud", "OuterCloud"},
        {"TMeshEMPNuke", "NukeEMP"},
        {"TMeshQuantumNuke", "NukeQuantum"},
        {"TMeshTemporalBubble", "TemporalBubble"},
    };
    for (const auto& [legacy, current] : kRemaps)
        if (shader_name == legacy) return current;
    return shader_name.empty() ? std::string("Unit") : shader_name;
}

namespace {
/// The technique a ShaderName names, and in `known` whether the renderer has
/// one for it (Unit's own, and Wreckage's path, count).
MeshTechnique mesh_technique(const std::string& shader, bool& known) {
    const std::string shader_name = resolve_shader_name(shader);
    known = true;
    if (shader_name == "Aeon") return MeshTechnique::Aeon;
    if (shader_name == "Insect") return MeshTechnique::Insect;
    if (shader_name == "Metal") return MeshTechnique::Metal;
    if (shader_name == "Seraphim") return MeshTechnique::Seraphim;
    if (shader_name == "UEFBuild") return MeshTechnique::UEFBuild;
    if (shader_name == "AeonBuild") return MeshTechnique::AeonBuild;
    if (shader_name == "CybranBuild") return MeshTechnique::CybranBuild;
    if (shader_name == "SeraphimBuild") return MeshTechnique::SeraphimBuild;
    if (shader_name == "NormalMappedAlpha") return MeshTechnique::NormalMappedAlpha;
    if (shader_name == "NormalMappedGlow") return MeshTechnique::NormalMappedGlow;
    if (shader_name == "AlphaFade") return MeshTechnique::AlphaFade;
    if (shader_name == "UEFBuildCube") return MeshTechnique::UEFBuildCube;
    if (shader_name == "AeonBuildPuddle") return MeshTechnique::AeonBuildPuddle;
    if (shader_name == "BlackenedNormalMappedAlpha")
        return MeshTechnique::BlackenedNormalMappedAlpha;
    if (shader_name == "VertexNormal") return MeshTechnique::VertexNormal;
    if (shader_name == "NormalMappedTerrain") return MeshTechnique::NormalMappedTerrain;
    if (shader_name == "UndulatingNormalMappedAlpha")
        return MeshTechnique::UndulatingNormalMappedAlpha;
    if (shader_name == "ShieldUEF") return MeshTechnique::ShieldUEF;
    if (shader_name == "ShieldCybran") return MeshTechnique::ShieldCybran;
    if (shader_name == "ShieldAeon") return MeshTechnique::ShieldAeon;
    if (shader_name == "ShieldSeraphim") return MeshTechnique::ShieldSeraphim;
    if (shader_name == "ShieldFill") return MeshTechnique::ShieldFill;
    if (shader_name == "ShieldImpact") return MeshTechnique::ShieldImpact;
    if (shader_name == "CybranShieldImpact") return MeshTechnique::CybranShieldImpact;
    if (shader_name == "PhaseShield") return MeshTechnique::PhaseShield;
    if (shader_name == "SeraphimPersonalShield") return MeshTechnique::SeraphimPersonalShield;
    if (shader_name == "CommandFeedback") return MeshTechnique::CommandFeedback;
    if (shader_name == "CommandFeedback2") return MeshTechnique::CommandFeedback2;
    if (shader_name == "RallyPoint") {
        return MeshTechnique::RallyPoint;
    }
    if (shader_name == "MapImager") return MeshTechnique::MapImager;
    if (shader_name == "Effect") return MeshTechnique::Effect;
    if (shader_name == "Cloud") return MeshTechnique::Cloud;
    if (shader_name == "OuterCloud") return MeshTechnique::OuterCloud;
    if (shader_name == "NukeUEF") return MeshTechnique::NukeUEF;
    if (shader_name == "NukeEMP") {
        return MeshTechnique::NukeEMP;
    }
    if (shader_name == "NukeQuantum") {
        return MeshTechnique::NukeQuantum;
    }
    if (shader_name == "PhalanxEffect") {
        return MeshTechnique::PhalanxEffect;
    }
    if (shader_name == "UEFQuantumGate") {
        return MeshTechnique::UEFQuantumGate;
    }
    if (shader_name == "CommandFeedback3") {
        return MeshTechnique::CommandFeedback3;
    }
    if (shader_name == "CommandFeedback4") {
        return MeshTechnique::CommandFeedback4;
    }
    if (shader_name == "AeonCZAR") {
        return MeshTechnique::AeonCZAR;
    }
    if (shader_name == "Flat") {
        return MeshTechnique::Flat;
    }
    if (shader_name == "GlassAlpha") {
        return MeshTechnique::GlassAlpha;
    }
    if (shader_name == "BloatingNormalMappedAlpha") {
        return MeshTechnique::BloatingNormalMappedAlpha;
    }
    if (shader_name == "NormalMappedAlphaNoShadow") {
        return MeshTechnique::NormalMappedAlphaNoShadow;
    }
    if (shader_name == "Clutter") {
        return MeshTechnique::Clutter;
    }
    if (shader_name == "UnderwaterClutter") {
        return MeshTechnique::UnderwaterClutter;
    }
    if (shader_name == "UndulatingClutter") {
        return MeshTechnique::UndulatingClutter;
    }
    if (shader_name == "Explosion") {
        return MeshTechnique::Explosion;
    }
    // TMeshShield's: mesh.fx has no technique Shield, so no pass draws it
    // (has_render_stage); not one left to port.
    if (shader_name == "Shield") {
        return MeshTechnique::Shield;
    }
    if (shader_name == "EditorMarker") {
        return MeshTechnique::EditorMarker;
    }
    known = shader_name == "Unit" || is_wreckage_shader(shader_name);
    return MeshTechnique::Unit;
}
} // namespace

MeshTechnique mesh_technique(const std::string& shader) {
    bool known = true;
    const MeshTechnique technique = mesh_technique(shader, known);
    if (!known) {
        const std::string shader_name = resolve_shader_name(shader);
        static std::mutex mutex;
        static std::unordered_set<std::string> warned;
        const std::lock_guard lock(mutex);
        if (warned.insert(shader_name).second)
            spdlog::warn("MeshCache: no technique for ShaderName '{}'; drawing it as Unit",
                         shader_name);
    }
    return technique;
}

bool has_mesh_technique(const std::string& shader) {
    bool known = true;
    mesh_technique(shader, known);
    return known;
}

f32 MeshCache::blueprint_scale(InternedString blueprint_id, lua_State* L) {
    if (auto it = scale_cache_.find(blueprint_id); it != scale_cache_.end()) return it->second;
    const f32 scale = resolve_uniform_scale(blueprint_id.str(), L);
    scale_cache_.emplace(blueprint_id, scale);
    return scale;
}

f32 MeshCache::blueprint_scale(const std::string& blueprint_id, lua_State* L) {
    return blueprint_scale(InternedString(blueprint_id), L);
}

f32 MeshCache::mesh_uniform_scale(const std::string& mesh_bp_id, lua_State* L) {
    const std::string id = resolve_mesh_bp_id(mesh_bp_id, L);
    const f32 scale = id.empty() ? 0.0f : read_mesh_number(id, "UniformScale", L);
    return scale > 0.0f ? scale : 1.0f;
}

std::vector<MeshCache::LodFields> MeshCache::read_lods(const std::string& mesh_bp_id,
                                                       lua_State* L) {
    std::vector<LodFields> lods;
    if (!L) return lods;
    if (blueprints::push_blueprint(L, mesh_bp_id)) {
        lua_pushstring(L, "LODs");
        lua_rawget(L, -2);
        if (lua_istable(L, -1)) {
            for (int i = 1;; ++i) {
                lua_rawgeti(L, -1, i);
                if (!lua_istable(L, -1)) {
                    lua_pop(L, 1);
                    break;
                }
                LodFields lod;
                lua_pushstring(L, "LODCutoff");
                lua_rawget(L, -2);
                if (lua_isnumber(L, -1)) lod.cutoff = static_cast<f32>(lua_tonumber(L, -1));
                lua_pop(L, 1);
                lua_pushstring(L, "ShaderName");
                lua_rawget(L, -2);
                lod.shader =
                    resolve_shader_name(lua_type(L, -1) == LUA_TSTRING ? lua_tostring(L, -1) : "");
                lua_pop(L, 2); // ShaderName, the LOD
                lods.push_back(std::move(lod));
            }
        }
        lua_pop(L, 2); // LODs, the mesh blueprint
    }
    return lods;
}

f32 MeshCache::lod_reach(InternedString bp_id, lua_State* L) {
    if (auto it = reach_cache_.find(bp_id); it != reach_cache_.end()) return it->second;
    const std::string mesh_bp_id = resolve_mesh_bp_id(bp_id.str(), L);
    std::vector<std::optional<f32>> cutoffs;
    if (!mesh_bp_id.empty()) {
        const std::vector<LodFields> lods = read_lods(mesh_bp_id, L);
        cutoffs.reserve(lods.size());
        for (const LodFields& lod : lods) cutoffs.push_back(lod.cutoff);
    }
    const f32 reach = renderer::lod_reach(cutoffs);
    // Not cached without a state to read the blueprints from
    if (L) reach_cache_.emplace(bp_id, reach);
    return reach;
}

f32 MeshCache::lod_reach(const std::string& bp_id, lua_State* L) {
    return lod_reach(InternedString(bp_id), L);
}

bool MeshCache::load_lod_set(InternedString bp_id, lua_State* L) {
    const std::string& bp_str = bp_id.str();
    std::string mesh_bp_id = resolve_mesh_bp_id(bp_str, L);
    if (mesh_bp_id.empty()) {
        if (failed_.size() < 5)
            spdlog::info(
                "MeshCache: no mesh blueprint for '{}' (a unit draws a cube, else nothing)",
                bp_str);
        else spdlog::debug("MeshCache: no mesh blueprint for '{}'", bp_str);
        return false;
    }

    f32 scale = resolve_uniform_scale(bp_str, L);
    const f32 sort_order = read_mesh_number(mesh_bp_id, "SortOrder", L);
    LODSet lod_set;

    // Each LOD skins onto the first's bones (Mesh::CreateLOD's previous
    // resource).
    const std::vector<LodFields> fields = read_lods(mesh_bp_id, L);
    std::vector<std::string> first_bones;
    for (i32 lod_index = 1; lod_index <= static_cast<i32>(fields.size()); ++lod_index) {
        std::string mesh_path = resolve_mesh_path_for_lod(mesh_bp_id, lod_index, L);
        if (mesh_path.empty()) continue;
        if (lod_index == 1) first_bones = scm_bone_names(mesh_path);

        GPUMesh gpu =
            lod_index == 1 ? upload_scm_mesh(mesh_path) : upload_scm_mesh(mesh_path, first_bones);
        if (!gpu.vertex_buf.buffer) continue;

        gpu.uniform_scale = scale;

        // Resolve textures for this LOD, falling back to LOD 1 textures
        gpu.texture_path = resolve_albedo_path_for_lod(mesh_bp_id, lod_index, L);
        gpu.specteam_path = resolve_specteam_path_for_lod(mesh_bp_id, lod_index, L);
        gpu.normal_path = resolve_normal_path_for_lod(mesh_bp_id, lod_index, L);
        gpu.lookup_path = resolve_lod_file(mesh_bp_id, lod_index, "LookupName", L);
        gpu.secondary_path = resolve_lod_file(mesh_bp_id, lod_index, "SecondaryName", L);
        const std::string shader = read_lod_string_field(mesh_bp_id, lod_index, "ShaderName", L);
        gpu.wreckage = is_wreckage_shader(shader);
        gpu.technique = mesh_technique(shader);
        set_cartographic(gpu, resolve_shader_name(shader));
        gpu.sort_order = sort_order;
        gpu.scrolling = read_lod_flag(mesh_bp_id, lod_index, "Scrolling", L);

        LODEntry entry;
        entry.mesh = std::move(gpu);
        entry.cutoff =
            fields[static_cast<size_t>(lod_index - 1)].cutoff.value_or(kDefaultLodCutoff);
        lod_set.lods.push_back(std::move(entry));
    }

    // If no LODs found with MeshName fields (common due to ExtractMeshBlueprint
    // overwriting LODs[1]), fall back to existing single-LOD loading
    if (lod_set.lods.empty()) {
        std::string mesh_path = resolve_mesh_path(bp_str, L);
        if (mesh_path.empty()) {
            if (failed_.size() < 5)
                spdlog::info("MeshCache: no mesh path for '{}' (a unit draws a cube, else nothing)",
                             bp_str);
            else spdlog::debug("MeshCache: no mesh path for '{}'", bp_str);
            return false;
        }

        GPUMesh gpu = upload_scm_mesh(mesh_path);
        if (!gpu.vertex_buf.buffer) {
            if (failed_.size() < 5)
                spdlog::warn(
                    "MeshCache: upload failed for '{}' (a unit draws a cube, else nothing)",
                    mesh_path);
            else
                spdlog::debug("MeshCache: upload failed for '{}'", mesh_path);
            return false;
        }

        gpu.uniform_scale = scale;
        gpu.texture_path = resolve_albedo_path_for_lod(mesh_bp_id, 1, L);
        gpu.specteam_path = resolve_specteam_path_for_lod(mesh_bp_id, 1, L);
        gpu.normal_path = resolve_normal_path_for_lod(mesh_bp_id, 1, L);
        gpu.lookup_path = resolve_lod_file(mesh_bp_id, 1, "LookupName", L);
        gpu.secondary_path = resolve_lod_file(mesh_bp_id, 1, "SecondaryName", L);
        const std::string shader = read_lod_string_field(mesh_bp_id, 1, "ShaderName", L);
        gpu.wreckage = is_wreckage_shader(shader);
        gpu.technique = mesh_technique(shader);
        set_cartographic(gpu, resolve_shader_name(shader));
        gpu.sort_order = sort_order;
        gpu.scrolling = read_lod_flag(mesh_bp_id, 1, "Scrolling", L);

        LODEntry entry;
        entry.mesh = std::move(gpu);
        entry.cutoff = 0.0f; // no limit — single LOD
        lod_set.lods.push_back(std::move(entry));
    }

    spdlog::debug("MeshCache: loaded '{}' with {} LOD level(s), scale={:.2f}", bp_str,
                  lod_set.lods.size(), scale);

    lod_cache_[bp_id] = std::move(lod_set);
    return true;
}

// ---------------------------------------------------------------------------
// LOD field readers
// ---------------------------------------------------------------------------

int MeshCache::push_lod_field(const std::string& mesh_bp_id, i32 lod_index, const char* field_name,
                              lua_State* L) {
    if (!L || !blueprints::push_blueprint(L, mesh_bp_id)) {
        return 0;
    }
    lua_pushstring(L, "LODs");
    lua_rawget(L, -2);
    if (!lua_istable(L, -1)) {
        lua_pop(L, 2);
        return 0;
    }
    lua_rawgeti(L, -1, lod_index);
    if (!lua_istable(L, -1)) {
        lua_pop(L, 3);
        return 0;
    }
    lua_pushstring(L, field_name);
    lua_rawget(L, -2);
    return 4;
}

std::string MeshCache::read_lod_string_field(const std::string& mesh_bp_id,
                                              i32 lod_index,
                                              const char* field_name,
                                              lua_State* L) {
    const int pushed = push_lod_field(mesh_bp_id, lod_index, field_name, L);
    std::string result;
    if (pushed > 0 && lua_type(L, -1) == LUA_TSTRING) {
        result = lua_tostring(L, -1);
    }
    lua_pop(L, pushed);
    return result;
}

bool MeshCache::read_lod_flag(const std::string& mesh_bp_id, i32 lod_index, const char* field_name,
                              lua_State* L) {
    const int pushed = push_lod_field(mesh_bp_id, lod_index, field_name, L);
    const bool result = pushed > 0 && lua_toboolean(L, -1) != 0;
    lua_pop(L, pushed);
    return result;
}

f32 MeshCache::read_mesh_number(const std::string& mesh_bp_id, const char* field, lua_State* L) {
    if (!L || !blueprints::push_blueprint(L, mesh_bp_id)) return 0.0f;
    lua_pushstring(L, field);
    lua_rawget(L, -2);
    const f32 value = lua_isnumber(L, -1) ? static_cast<f32>(lua_tonumber(L, -1)) : 0.0f;
    lua_pop(L, 2); // value, the mesh blueprint
    return value;
}

std::string MeshCache::resolve_mesh_path_for_lod(const std::string& mesh_bp_id,
                                                  i32 lod_index, lua_State* L) {
    std::string mesh_name = read_lod_string_field(mesh_bp_id, lod_index, "MeshName", L);
    if (mesh_name.empty()) return {};

    // Make path absolute if relative
    if (mesh_name[0] != '/') {
        auto slash = mesh_bp_id.rfind('/');
        if (slash != std::string::npos) {
            mesh_name = mesh_bp_id.substr(0, slash + 1) + mesh_name;
        }
    }
    return mesh_name;
}

std::string MeshCache::resolve_albedo_path_for_lod(const std::string& mesh_bp_id,
                                                    i32 lod_index, lua_State* L) {
    // Try AlbedoName from this LOD
    std::string name = read_lod_string_field(mesh_bp_id, lod_index, "AlbedoName", L);

    // Fall back to LOD 1 if missing (textures often shared across LODs)
    if (name.empty() && lod_index != 1) {
        name = read_lod_string_field(mesh_bp_id, 1, "AlbedoName", L);
    }

    if (!name.empty()) {
        if (name[0] != '/') {
            auto slash = mesh_bp_id.rfind('/');
            if (slash != std::string::npos)
                name = mesh_bp_id.substr(0, slash + 1) + name;
        }
        return name;
    }

    // Convention-based fallback
    std::string base = derive_base_path(mesh_bp_id);
    if (!base.empty() && vfs_) {
        std::string path = base + "_Albedo.dds";
        if (vfs_->read_file(path)) return path;
    }
    return {};
}

std::string MeshCache::resolve_specteam_path_for_lod(const std::string& mesh_bp_id,
                                                      i32 lod_index, lua_State* L) {
    std::string name = read_lod_string_field(mesh_bp_id, lod_index, "SpecularName", L);

    if (name.empty() && lod_index != 1) {
        name = read_lod_string_field(mesh_bp_id, 1, "SpecularName", L);
    }

    if (!name.empty()) {
        if (name[0] != '/') {
            auto slash = mesh_bp_id.rfind('/');
            if (slash != std::string::npos)
                name = mesh_bp_id.substr(0, slash + 1) + name;
        }
        return name;
    }

    std::string base = derive_base_path(mesh_bp_id);
    if (!base.empty() && vfs_) {
        std::string path = base + "_SpecTeam.dds";
        if (vfs_->read_file(path)) return path;
    }
    return {};
}

std::string MeshCache::resolve_lod_file(const std::string& mesh_bp_id, i32 lod_index,
                                        const char* field, lua_State* L) {
    std::string name = read_lod_string_field(mesh_bp_id, lod_index, field, L);
    if (name.empty() && lod_index != 1) name = read_lod_string_field(mesh_bp_id, 1, field, L);
    if (!name.empty() && name[0] != '/') {
        const auto slash = mesh_bp_id.rfind('/');
        if (slash != std::string::npos) name = mesh_bp_id.substr(0, slash + 1) + name;
    }
    return name;
}

std::string MeshCache::resolve_normal_path_for_lod(const std::string& mesh_bp_id,
                                                    i32 lod_index, lua_State* L) {
    std::string name = read_lod_string_field(mesh_bp_id, lod_index, "NormalsName", L);

    if (name.empty() && lod_index != 1) {
        name = read_lod_string_field(mesh_bp_id, 1, "NormalsName", L);
    }

    if (!name.empty()) {
        if (name[0] != '/') {
            auto slash = mesh_bp_id.rfind('/');
            if (slash != std::string::npos)
                name = mesh_bp_id.substr(0, slash + 1) + name;
        }
        return name;
    }

    std::string base = derive_base_path(mesh_bp_id);
    if (!base.empty() && vfs_) {
        std::string path = base + "_normalsTS.dds";
        if (vfs_->read_file(path)) return path;
        path = base + "_NormalsTS.dds";
        if (vfs_->read_file(path)) return path;
    }
    return {};
}

// ---------------------------------------------------------------------------
// Existing resolve helpers (kept for single-LOD fallback path)
// ---------------------------------------------------------------------------

std::string MeshCache::resolve_mesh_path(const std::string& bp_id,
                                          lua_State* L) {
    // Same strategy as BoneCache::resolve_mesh_path
    std::string mesh_bp_id = resolve_mesh_bp_id(bp_id, L);
    if (mesh_bp_id.empty()) return {};

    if (!blueprints::push_blueprint(L, mesh_bp_id)) return {};
    int mesh_bp = lua_gettop(L);

    // Strategy 1: LODs[1].MeshName
    std::string mesh_name;
    lua_pushstring(L, "LODs");
    lua_rawget(L, mesh_bp);
    if (lua_istable(L, -1)) {
        int lods_table = lua_gettop(L);
        lua_rawgeti(L, lods_table, 1);
        if (lua_istable(L, -1)) {
            int lod1 = lua_gettop(L);
            lua_pushstring(L, "MeshName");
            lua_rawget(L, lod1);
            if (lua_isstring(L, -1)) {
                mesh_name = lua_tostring(L, -1);
            }
            lua_pop(L, 1);
        }
        lua_pop(L, 1);
    }
    lua_pop(L, 1);

    if (!mesh_name.empty()) {
        lua_pop(L, 1);
        if (mesh_name[0] != '/') {
            auto slash = mesh_bp_id.rfind('/');
            if (slash != std::string::npos) {
                mesh_name = mesh_bp_id.substr(0, slash + 1) + mesh_name;
            }
        }
        return mesh_name;
    }

    // Strategy 2: derive from BlueprintId
    lua_pushstring(L, "BlueprintId");
    lua_rawget(L, mesh_bp);
    std::string result;
    if (lua_type(L, -1) == LUA_TSTRING) {
        const std::string base = derive_base_path(lua_tostring(L, -1));
        if (!base.empty()) result = base + "_lod0.scm";
    }
    lua_pop(L, 2);
    return result;
}

std::string MeshCache::resolve_mesh_bp_id(const std::string& bp_id,
                                            lua_State* L) {
    if (!store_ || !L) return {};
    auto* entry = store_->find(bp_id);
    if (!entry) return {};
    if (entry->type == blueprints::BlueprintType::Mesh) return entry->id;
    store_->push_lua_table(*entry, L);
    if (!lua_istable(L, -1)) { lua_pop(L, 1); return {}; }
    int bp_table = lua_gettop(L);
    lua_pushstring(L, "Display");
    lua_rawget(L, bp_table);
    if (!lua_istable(L, -1)) { lua_pop(L, 2); return {}; }
    int display_table = lua_gettop(L);
    lua_pushstring(L, "MeshBlueprint");
    lua_rawget(L, display_table);
    std::string result;
    if (lua_type(L, -1) == LUA_TSTRING) {
        result = lua_tostring(L, -1);
        to_lower(result); // __blueprints keys are lowercased
    }
    lua_pop(L, 3);
    return result;
}

std::string MeshCache::derive_base_path(const std::string& mesh_bp_id) {
    // "/units/uel0001/uel0001_mesh" -> "/units/uel0001/uel0001"
    const auto ends_with = [](std::string_view s, std::string_view suffix) {
        return s.size() > suffix.size() &&
               s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
    };
    std::string_view id = mesh_bp_id;
    for (const std::string_view variant : {"_wreck", "_build"})
        if (ends_with(id, variant)) id.remove_suffix(variant.size());
    const std::string_view suffix = "_mesh";
    if (ends_with(id, suffix)) return std::string(id.substr(0, id.size() - suffix.size()));
    return {};
}

f32 MeshCache::resolve_uniform_scale(const std::string& bp_id,
                                      lua_State* L) {
    if (!store_ || !L) return 1.0f;

    auto* entry = store_->find(bp_id);
    // A mesh blueprint has no Display (its own UniformScale is
    // mesh_uniform_scale's); nor is its table the store's to push into
    // another Lua state than the store's.
    if (!entry || entry->type == blueprints::BlueprintType::Mesh) return 1.0f;

    store_->push_lua_table(*entry, L);
    if (!lua_istable(L, -1)) { lua_pop(L, 1); return 1.0f; }
    int bp_table = lua_gettop(L);

    lua_pushstring(L, "Display");
    lua_rawget(L, bp_table);
    if (!lua_istable(L, -1)) { lua_pop(L, 2); return 1.0f; }
    int display_table = lua_gettop(L);

    lua_pushstring(L, "UniformScale");
    lua_rawget(L, display_table);
    f32 scale = 1.0f;
    if (lua_isnumber(L, -1)) {
        scale = static_cast<f32>(lua_tonumber(L, -1));
    }
    lua_pop(L, 3);

    return scale > 0.0f ? scale : 1.0f;
}

// ---------------------------------------------------------------------------
// Cleanup
// ---------------------------------------------------------------------------

void MeshCache::destroy(VkDevice device, VmaAllocator allocator) {
    if (uploads_) {
        uploads_->finish();
    }
    for (auto& [id, lod_set] : lod_cache_) {
        for (auto& entry : lod_set.lods) {
            if (entry.mesh.vertex_buf.buffer)
                vmaDestroyBuffer(allocator, entry.mesh.vertex_buf.buffer,
                                 entry.mesh.vertex_buf.allocation);
            if (entry.mesh.index_buf.buffer)
                vmaDestroyBuffer(allocator, entry.mesh.index_buf.buffer,
                                 entry.mesh.index_buf.allocation);
        }
    }
    for (auto& [id, mesh] : file_cache_) {
        if (mesh.vertex_buf.buffer)
            vmaDestroyBuffer(allocator, mesh.vertex_buf.buffer, mesh.vertex_buf.allocation);
        if (mesh.index_buf.buffer)
            vmaDestroyBuffer(allocator, mesh.index_buf.buffer, mesh.index_buf.allocation);
    }
    lod_cache_.clear();
    file_cache_.clear();
    file_failed_.clear();
    failed_.clear();
    scale_cache_.clear();
    forget_reaches();
    invalidate_textures();
    lod_epoch_ = next_texture_epoch();
}

} // namespace osc::renderer
