#pragma once

#include "renderer/cartographic_technique.hpp"
#include "renderer/vk_types.hpp"
#include "core/interned_string.hpp"
#include "core/types.hpp"
#include "sim/entity.hpp"
#include "sim/scm_parser.hpp"

#include <array>
#include <cmath>
#include <string>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

struct lua_State;

namespace osc::vfs {
class VirtualFileSystem;
}

namespace osc::blueprints {
class BlueprintStore;
}

namespace osc::renderer {

class GpuUploads;
class TextureCache;

/// GPU-resident mesh data for a single blueprint.
/// Which of FA's mesh.fx techniques draws a mesh (its LOD's ShaderName).
enum class MeshTechnique : u32 {
    Unit = 0,     ///< NormalMappedPS: UEF, props, and anything unported
    Aeon = 1,     ///< AeonPS
    Insect = 2,   ///< NormalMappedInsectPS: Cybran
    Metal = 3,    ///< NormalMappedMetalPS
    Seraphim = 4, ///< UnitFalloffPS
    // A unit under construction's build mesh (M211f).
    UEFBuild = 5,      ///< UEFBuildHiFiPS, then UEFBuildOverlayHiFiPS
    AeonBuild = 6,     ///< AeonBuildPS, then AeonBuildOverlayPS; grows from 75%
    CybranBuild = 7,   ///< CybranBuildPS, then CybranBuildOverlayPS
    SeraphimBuild = 8, ///< SeraphimBuildPS; grows from 25%
    // Props' and the build effects' (M211g).
    NormalMappedAlpha = 9,           ///< NormalMappedPS unmasked, alpha-tested by f * albedo.a
    NormalMappedGlow = 10,           ///< NormalMappedPS unmasked, glowing
    AlphaFade = 11,                  ///< AlphaFadePS: fades out from two ticks old
    UEFBuildCube = 12,               ///< UEFBuildCubePS: unlit, writes no depth
    AeonBuildPuddle = 13,            ///< AeonBuildPuddlePS: scrolling, glowing
    BlackenedNormalMappedAlpha = 14, ///< burnt trees: NormalMappedAlpha, greyed
    // The props' (M211i).
    VertexNormal = 15,                ///< lit by the vertex's normal; blended, tested over 0x23
    NormalMappedTerrain = 16,         ///< unshadowed, no highlight
    UndulatingNormalMappedAlpha = 17, ///< NormalMappedAlpha, swaying in FA's wind
    // The shields' (M211k), drawn by the shield shaders.
    ShieldUEF = 18,          ///< ShieldPS: four scrolled layers, unculled
    ShieldCybran = 19,       ///< ShieldCybranPS, twice: then pushed out along the normal
    ShieldAeon = 20,         ///< ShieldAeonPS: normal-mapped, reflecting the environment
    ShieldSeraphim = 21,     ///< ShieldSeraphimPS: added, fading to the dome's top
    ShieldFill = 22,         ///< ShieldFillPS: depth alone, hiding the far side
    ShieldImpact = 23,       ///< ShieldImpactPS: a hit's patch, added
    CybranShieldImpact = 24, ///< CybranShieldImpactPS: a hit's patch, blended
    // The personal shields' (M211l): the unit, then an electric shell.
    PhaseShield = 25,            ///< the Unit technique, then PhaseShieldPS
    SeraphimPersonalShield = 26, ///< the Seraphim technique, then SeraphimPhaseShieldPS
    UnitPlace = 27,              ///< UnitPlacePS: a build ghost, its colour lit, at alpha 0.2
    // The UI's order marks (AddCommandFeedbackBlip): unlit, fading as they
    // shrink to 0.7 or grow to 1.1 over their lifetime, over everything.
    CommandFeedback = 28,  ///< CommandFeedbackVS(0.7), CommandFeedbackPS0
    CommandFeedback2 = 29, ///< CommandFeedbackVS(1.1), CommandFeedbackPS0
    RallyPoint = 30,       ///< CommandFeedbackVS(0.7), CommandFeedbackPS0 unfaded
    /// The map's border (MapBorderAdd): MapImagerPS0, the albedo lit by the
    /// sun where the SpecTeam's blue doesn't mask it, glowing nowhere; then
    /// MapImagerPS1, the glow alone.
    MapImager = 31,
    // The explosions' and effects' (EffectVS: unlit, as old as their mesh
    // instance). None casts a shadow (no STAGE_DEPTH).
    Effect = 32,      ///< EffectPS: TMeshAdd; opaque, its glow 1 - albedo.a
    Cloud = 33,       ///< EffectFadePS: TMeshCloud; the ambience alone, blended
    OuterCloud = 34,  ///< AlphaFadeTexShiftScalePS: TMeshOuterCloud; blended, no depth written
    NukeUEF = 35,     ///< NukeHeadPS: the UEF nuke's dome; blended, alpha-tested
    NukeEMP = 36,     ///< AlphaFadeTexShiftScalePS: OuterCloud's, its alpha written too
    NukeQuantum = 37, ///< AlphaFadeTexShiftScalePS: red, blue and alpha written
    // The script entities' (TwoTexShiftScalePS, TexSubAlphaMaskStaticLoFiPS).
    PhalanxEffect = 38,  ///< the Cybran zapper's sphere: added, darkening what's behind a fifth
    UEFQuantumGate = 39, ///< the UEF gate's field: blended, unculled
    // The pings' and the ferry beacons' (VertexNormalVS, CommandFeedbackPS0(false)): unlit,
    // blended by the albedo's alpha.
    CommandFeedback3 = 40, ///< over everything
    CommandFeedback4 = 41, ///< depth tested, unwritten, biased nearer
    AeonCZAR = 42,   ///< AeonCZARPS at High: AeonPS's light, the secondary's energy; else Aeon
    Flat = 43,       ///< FlatPS (TMeshNoLighting): unlit, alpha-tested over 0x7F by f * albedo.a
    GlassAlpha = 44, ///< GlassAlphaPS (Medium's at High): lit, blended, no depth written
    BloatingNormalMappedAlpha = 45, ///< NormalMappedAlpha, swelling; its shadow swaying
    NormalMappedAlphaNoShadow = 46, ///< NormalMappedAlpha after the water, casting no shadow
    // The clutter props' (ClutterPS, one lane): lit by the normal map,
    // unshadowed, alpha-tested over 0x70 by the albedo's alpha and the
    // dissolve noise; colour only, no shadow (no STAGE_DEPTH).
    Clutter = 47,           ///< ClutterVS: after the effects above the water
    UnderwaterClutter = 48, ///< ClutterVS: after the effects under the water, before it
    UndulatingClutter = 49, ///< UndulatingClutterVS: Clutter, swaying in FA's wind
    /// ExplosionPS (TMeshExplosion, by EffectVS): the albedo and specular
    /// scrolling, fading out; the normals fading in, dissolving them. Blended,
    /// colour only, depth tested strictly less and written; alpha-tested over 0x40.
    Explosion = 50,
    /// TMeshShield's: mesh.fx has no technique Shield (only the factions'), so
    /// Moho's material reads renderStage 0 and no pass draws it (has_render_stage).
    Shield = 51,
    /// EditorMarkerPS (VertexNormalVS): the instance's colour lit by the
    /// vertex's normal; opaque, colour only, after the water.
    EditorMarker = 52,
};

/// Stable names for render dumps.
const char* mesh_technique_name(MeshTechnique technique);

/// The order marks' techniques, drawn by the feedback pipeline.
inline bool is_feedback_technique(MeshTechnique t) {
    return t == MeshTechnique::CommandFeedback || t == MeshTechnique::CommandFeedback2 ||
           t == MeshTechnique::RallyPoint;
}

/// Moho's ShaderDictionary (ResolveShaderAnnotationName): a legacy
/// ShaderName's current one (TMeshGlow is NormalMappedGlow); any other
/// unchanged, and an empty one "Unit".
std::string resolve_shader_name(const std::string& shader_name);

/// The technique a ShaderName names, once resolved; Unit for any other.
MeshTechnique mesh_technique(const std::string& shader_name);

/// Whether the renderer has a technique for a ShaderName, once resolved:
/// one it lacks draws as Unit (mesh_technique). No GPU needed (--check-mods).
bool has_mesh_technique(const std::string& shader_name);

/// One of the build techniques: translucent, drawn after the opaque meshes,
/// fed the instance's fraction complete.
inline bool is_build_technique(MeshTechnique t) {
    return t == MeshTechnique::UEFBuild || t == MeshTechnique::AeonBuild ||
           t == MeshTechnique::CybranBuild || t == MeshTechnique::SeraphimBuild;
}

/// A technique that blends: drawn after the opaque meshes (M211f-i).
inline bool is_blended_technique(MeshTechnique t) {
    return is_build_technique(t) || t == MeshTechnique::AlphaFade ||
           t == MeshTechnique::UEFBuildCube || t == MeshTechnique::VertexNormal ||
           is_feedback_technique(t) || t == MeshTechnique::Cloud ||
           t == MeshTechnique::OuterCloud || t == MeshTechnique::NukeUEF ||
           t == MeshTechnique::NukeEMP || t == MeshTechnique::NukeQuantum ||
           t == MeshTechnique::PhalanxEffect || t == MeshTechnique::UEFQuantumGate ||
           t == MeshTechnique::CommandFeedback3 || t == MeshTechnique::CommandFeedback4 ||
           t == MeshTechnique::GlassAlpha || t == MeshTechnique::Explosion;
}

/// A shield's technique (M211k), which the shield shaders draw.
inline bool is_shield_technique(MeshTechnique t) {
    return static_cast<u32>(t) >= static_cast<u32>(MeshTechnique::ShieldUEF) &&
           static_cast<u32>(t) <= static_cast<u32>(MeshTechnique::CybranShieldImpact);
}

/// A personal shield's technique (M211l): the unit drawn by its base
/// technique, then a translucent shell pushed out along its normals.
inline bool is_personal_shield_technique(MeshTechnique t) {
    return t == MeshTechnique::PhaseShield || t == MeshTechnique::SeraphimPersonalShield;
}

/// The technique a mesh's first pass, and its shadow, draw as: a personal
/// shield's P0 is the Unit technique's NormalMappedPS (PhaseShield) or the
/// Seraphim's UnitFalloffPS; any other technique is its own.
inline MeshTechnique base_technique(MeshTechnique t) {
    if (t == MeshTechnique::PhaseShield) return MeshTechnique::Unit;
    if (t == MeshTechnique::SeraphimPersonalShield) return MeshTechnique::Seraphim;
    return t;
}

/// A technique mesh.fx gives the POSTWATER render stage: Moho draws it after
/// the water (M213b), which writes no depth, so it shows over the surface.
/// The others the engine ports are PREWATER. (The shields are POSTWATER
/// too, but drawn later still: is_post_effect_technique.)
inline bool is_post_water_technique(MeshTechnique t) {
    return t == MeshTechnique::AlphaFade || t == MeshTechnique::BlackenedNormalMappedAlpha ||
           t == MeshTechnique::VertexNormal || t == MeshTechnique::UndulatingNormalMappedAlpha ||
           is_feedback_technique(t) || t == MeshTechnique::OuterCloud ||
           t == MeshTechnique::BloatingNormalMappedAlpha ||
           t == MeshTechnique::NormalMappedAlphaNoShadow || t == MeshTechnique::NukeUEF ||
           t == MeshTechnique::NukeEMP || t == MeshTechnique::PhalanxEffect ||
           t == MeshTechnique::UEFQuantumGate || t == MeshTechnique::CommandFeedback3 ||
           t == MeshTechnique::CommandFeedback4 ||
           t == MeshTechnique::EditorMarker; // STAGE_POSTWATER + STAGE_PREEFFECT
}

/// A technique of the POSTWATER + POSTEFFECT stage, the last meshes Moho
/// draws: after the water and the beams, particles and trails above it
/// (WRenViewport::Render's RenderMeshes(0x28)). The shields' (M211k), UnitPlace,
/// Effect, Cloud, NukeQuantum, GlassAlpha, Explosion, Clutter and UndulatingClutter.
inline bool is_post_effect_technique(MeshTechnique t) {
    return is_shield_technique(t) || t == MeshTechnique::UnitPlace || t == MeshTechnique::Effect ||
           t == MeshTechnique::Cloud || t == MeshTechnique::NukeQuantum ||
           t == MeshTechnique::GlassAlpha || t == MeshTechnique::Explosion ||
           t == MeshTechnique::Clutter || t == MeshTechnique::UndulatingClutter;
}

/// A technique some pass draws. Moho's MeshRenderer::Render lets a material
/// through when its renderStage annotation shares a bit with the pass's
/// (0x14, 0x18, 0x24, 0x28), RenderDepth when it has STAGE_DEPTH; a name
/// mesh.fx has no technique for reads 0 (CD3DEffect::GetIntegerAnnotation
/// warns and returns 0), so none does, nor the cartographic pass (no
/// cartographicTechnique). Only the reflection pass lets every stage
/// through, and it draws units alone, which would select no technique.
/// Shield (TMeshShield: retail's sphere_prop alone) is such a name.
inline bool has_render_stage(MeshTechnique t) {
    return t != MeshTechnique::Shield;
}

/// A technique of the PREWATER + POSTEFFECT stage (RenderMeshes(0x18)): drawn
/// after the effects under the water and before the water itself, so the
/// water refracts it as it does the meshes before them. UnderwaterClutter's
/// (the kelp), alone.
inline bool is_pre_water_post_effect_technique(MeshTechnique t) {
    return t == MeshTechnique::UnderwaterClutter;
}

/// The mesh.fx states the shields' passes draw with (M211k): blended
/// (SrcAlpha, InvSrcAlpha, RGBA), the same unculled, added colour (SrcAlpha,
/// One, RGB), added colour and glow (RGBA), the fill's depth alone, and a
/// personal shield's shell, blended with its depth written (M211l).
enum class ShieldState : u8 { Blend, BlendUnculled, AddRGB, AddRGBA, Fill, BlendDepthWrite };

/// A shield technique's passes: the state they draw with, and how many
/// (ShieldCybran's second is pushed out along the normal).
struct ShieldPasses {
    ShieldState state = ShieldState::Blend;
    u32 count = 1;
};

/// mesh.fx's table: UEF's and Cybran's impact cull nothing; Seraphim's
/// shield adds colour, the impact colour and glow; Cybran's draws twice.
inline ShieldPasses shield_passes(MeshTechnique t) {
    switch (t) {
    case MeshTechnique::ShieldUEF:
    case MeshTechnique::CybranShieldImpact: return {ShieldState::BlendUnculled, 1};
    case MeshTechnique::ShieldCybran: return {ShieldState::Blend, 2};
    case MeshTechnique::ShieldSeraphim: return {ShieldState::AddRGB, 1};
    case MeshTechnique::ShieldImpact: return {ShieldState::AddRGBA, 1};
    case MeshTechnique::ShieldFill: return {ShieldState::Fill, 1};
    default: return {ShieldState::Blend, 1}; // ShieldAeon's
    }
}

/// A technique with a depth stage (STAGE_DEPTH), which casts a shadow. Not
/// AeonBuild or AlphaFade: a unit Aeon are building, and UEF's build
/// slices, cast none (M211f/g); nor do shields (M211k), nor the map's
/// border (MapImager_LowFi is PREWATER + PREEFFECT alone), nor the effects'
/// (Effect names a depthTechnique but, like NormalMappedAlphaNoShadow, no
/// STAGE_DEPTH), nor Explosion or EditorMarker, nor Shield (no stage at all), nor the
/// clutter's (no depthTechnique or STAGE_DEPTH).
inline bool has_depth_stage(MeshTechnique t) {
    return t != MeshTechnique::AeonBuild && t != MeshTechnique::AlphaFade &&
           t != MeshTechnique::UnitPlace && t != MeshTechnique::MapImager &&
           !is_shield_technique(t) && !is_feedback_technique(t) && t != MeshTechnique::Effect &&
           t != MeshTechnique::Cloud && t != MeshTechnique::OuterCloud &&
           t != MeshTechnique::NukeUEF && t != MeshTechnique::NukeEMP &&
           t != MeshTechnique::NukeQuantum && t != MeshTechnique::PhalanxEffect &&
           t != MeshTechnique::UEFQuantumGate && t != MeshTechnique::CommandFeedback3 &&
           t != MeshTechnique::CommandFeedback4 && t != MeshTechnique::GlassAlpha &&
           t != MeshTechnique::NormalMappedAlphaNoShadow && t != MeshTechnique::Explosion &&
           t != MeshTechnique::EditorMarker && t != MeshTechnique::Clutter &&
           t != MeshTechnique::UnderwaterClutter && t != MeshTechnique::UndulatingClutter &&
           has_render_stage(t);
}

/// What a technique reads as its instance's material.y (its `parameter`
/// annotation; HardwareMeshBatch::FillBatch).
enum class MeshParameter : u8 {
    FractionComplete, ///< how far built (the unit techniques, the build shaders)
    FractionHealth,   ///< health over max health (the shields, M211k)
};

inline MeshParameter mesh_parameter(MeshTechnique t) {
    return is_shield_technique(t) && t != MeshTechnique::ShieldImpact &&
                   t != MeshTechnique::CybranShieldImpact
               ? MeshParameter::FractionHealth
               : MeshParameter::FractionComplete;
}

struct GPUMesh {
    AllocatedBuffer vertex_buf{};
    AllocatedBuffer index_buf{};
    u32 index_count = 0;
    f32 uniform_scale = 1.0f;
    sim::Vector3 bounds_min, bounds_max; ///< its vertices' box, unscaled
    /// Local-space bounding sphere radius around the mesh origin (unscaled).
    f32 local_bound_radius() const {
        const auto reach = [](f32 lo, f32 hi) { return std::max(std::abs(lo), std::abs(hi)); };
        const f32 rx = reach(bounds_min.x, bounds_max.x);
        const f32 ry = reach(bounds_min.y, bounds_max.y);
        const f32 rz = reach(bounds_min.z, bounds_max.z);
        return std::sqrt(rx * rx + ry * ry + rz * rz);
    }
    std::string texture_path;   // VFS path to albedo DDS (empty = no texture)
    std::string specteam_path;  // VFS path to SpecTeam DDS (empty = no team color mask)
    std::string normal_path;    // VFS path to normal map DDS (empty = no normal map)
    std::string lookup_path;    // VFS path to the LOD's LookupName (Seraphim's falloff)
    std::string secondary_path; // VFS path to the LOD's SecondaryName (the build shaders')
    bool wreckage = false;      // drawn with the Wreckage shader: a unit's wreck mesh
    MeshTechnique technique = MeshTechnique::Unit;
    /// What a cartographic view draws it with, at graphics fidelity 0, 1
    /// and 2 (its shader's cartographicTechnique, by lane)
    std::array<CartographicTechnique, 3> cartographic{};
    /// The mesh blueprint's SortOrder: Moho draws meshes by it, smallest
    /// first (MeshBatchKeyLess; M211k).
    f32 sort_order = 0.0f;
    bool scrolling = false;

    // Cached material descriptors resolved against a TextureCache & MeshCache
    // texture epoch, avoiding 5 string-keyed TextureCache hash lookups per draw
    // group each frame once the mesh's textures have settled.
    mutable const TextureCache* cached_tex_cache = nullptr;
    mutable u64 cached_tex_epoch = 0;
    mutable bool cached_textures_ready = false;
    mutable bool cached_descriptors_ready = false;
    mutable VkDescriptorSet cached_texture_ds = VK_NULL_HANDLE;
    mutable VkDescriptorSet cached_specteam_ds = VK_NULL_HANDLE;
    mutable VkDescriptorSet cached_normal_ds = VK_NULL_HANDLE;
    mutable VkDescriptorSet cached_lookup_ds = VK_NULL_HANDLE;
    mutable VkDescriptorSet cached_secondary_ds = VK_NULL_HANDLE;
};

/// A single LOD level: mesh data + its LODCutoff.
struct LODEntry {
    GPUMesh mesh;
    f32 cutoff = 0.0f; ///< the largest LOD metric it draws at; 0 or less, any
};

/// A blueprint's LODs, in its order.
struct LODSet {
    std::vector<LODEntry> lods;

    /// Conservative local-space bounding radius across all LODs (unscaled).
    f32 max_local_bound_radius() const {
        f32 best = 0.0f;
        for (const LODEntry& entry : lods) {
            best = std::max(best, entry.mesh.local_bound_radius());
        }
        return best;
    }
};

/// The LOD Mesh::ComputeLOD draws at `metric`: the first whose cutoff is 0
/// or less or at least the metric; none past them all.
const GPUMesh* lod_at(const LODSet& set, f32 metric);

/// MeshBatch::Initialize's bone remap: each of an LOD's `bones` as the index
/// of the first LOD's bone of the same name, or 0.
std::vector<u8> lod_bone_remap(const std::vector<std::string>& bones,
                               const std::vector<std::string>& reference);
/// `mesh`'s vertices' bone indices through `remap`.
void remap_vertex_bones(sim::SCMMesh& mesh, const std::vector<u8>& remap);

/// Caches GPU mesh buffers per blueprint ID.
/// Lazily loads .scm files via VFS, parses vertices+indices, uploads to GPU.
/// Supports multiple LOD levels per blueprint with distance-based selection.
class MeshCache {
public:
    void init(VkDevice device, VmaAllocator allocator, GpuUploads& uploads,
              vfs::VirtualFileSystem* vfs, blueprints::BlueprintStore* store);

    /// Get or lazily load GPU mesh for a blueprint ID (highest detail LOD).
    /// Returns nullptr if mesh unavailable (caller falls back to cube).
    const GPUMesh* get(InternedString blueprint_id, lua_State* L);
    const GPUMesh* get(const std::string& blueprint_id, lua_State* L);

    /// The blueprint's LOD at the LOD metric `metric` (lod_at); nullptr
    /// past them all or without a mesh.
    const GPUMesh* get_lod(InternedString blueprint_id, f32 metric, lua_State* L);
    const GPUMesh* get_lod(const std::string& blueprint_id, f32 metric, lua_State* L);

    /// Get the full LODSet for introspection. Returns nullptr if not loaded.
    const LODSet* get_lod_set(InternedString blueprint_id) const;
    const LODSet* get_lod_set(const std::string& blueprint_id) const;

    /// Returns the blueprint's LODSet, loading and caching it on first access.
    /// Pointer stays stable across insertions until `destroy()` bumps `lod_epoch()`.
    const LODSet* get_or_load_lod_set(InternedString blueprint_id, lua_State* L);

    /// An SCM file drawn with `albedo` by the shader `shader` (a UI world
    /// mesh's, MeshName's), loaded once. Null if it can't be.
    const GPUMesh* get_file(const std::string& scm_path, const std::string& albedo,
                            const std::string& shader);

    /// The SCM file a blueprint's LOD 0 draws (empty without one).
    std::string mesh_file(const std::string& blueprint_id, lua_State* L) {
        return resolve_mesh_path(blueprint_id, L);
    }

    /// A blueprint's Display.UniformScale (1 without one), cached. A mesh
    /// set with SetMesh is a mesh blueprint, which has no scale: the
    /// entity's own blueprint gives it.
    f32 blueprint_scale(InternedString blueprint_id, lua_State* L);
    f32 blueprint_scale(const std::string& blueprint_id, lua_State* L);
    /// A mesh blueprint's own UniformScale (RMeshBlueprint's; 1 without
    /// one), which the map's border is drawn at (MapImager::AddBorder).
    f32 mesh_uniform_scale(const std::string& mesh_bp_id, lua_State* L);

    /// How far the mesh a blueprint draws with shows (lod_reach of its mesh
    /// blueprint's LODs, minimap_meshes.hpp), cached: a unit's or prop's
    /// Display.MeshBlueprint, or a mesh blueprint itself. 0 without one.
    f32 lod_reach(InternedString bp_id, lua_State* L);
    f32 lod_reach(const std::string& bp_id, lua_State* L);
    /// A new map's blueprints: the reaches are read again.
    void forget_reaches() { reach_cache_.clear(); }

    /// Monotonic token stamped on GPUMesh cached material descriptors; bump on
    /// scene teardown or TextureCache rebuild to invalidate stale descriptors.
    u64 texture_epoch() const { return texture_epoch_; }
    void invalidate_textures();

    /// Monotonic token guarding cached `const LODSet*` pointers across `destroy()`.
    u64 lod_epoch() const { return lod_epoch_; }

    void destroy(VkDevice device, VmaAllocator allocator);

private:
    std::string resolve_mesh_path(const std::string& bp_id, lua_State* L);
    f32 resolve_uniform_scale(const std::string& bp_id, lua_State* L);
    /// The mesh blueprint a blueprint draws with: a unit's or prop's
    /// Display.MeshBlueprint, or the id itself when it names a mesh
    /// blueprint (SetMesh's wreck, build and enhancement meshes).
    std::string resolve_mesh_bp_id(const std::string& bp_id, lua_State* L);
    /// Derive base path from mesh bp ID: "/units/uel0001/uel0001_mesh" -> "/units/uel0001/uel0001".
    /// The variants Blueprints.lua derives ("_mesh_wreck", "_mesh_build") share the files.
    static std::string derive_base_path(const std::string& mesh_bp_id);

    /// Load all LOD levels for a blueprint. Returns true if at least one LOD loaded.
    bool load_lod_set(InternedString bp_id, lua_State* L);

    /// A number at a mesh blueprint's top (its SortOrder), 0 without one.
    f32 read_mesh_number(const std::string& mesh_bp_id, const char* field, lua_State* L);

    /// Read MeshName from __blueprints[mesh_bp_id].LODs[lod_index].
    std::string resolve_mesh_path_for_lod(const std::string& mesh_bp_id, i32 lod_index,
                                          lua_State* L);

    /// Read texture paths from __blueprints[mesh_bp_id].LODs[lod_index].
    /// Falls back to LOD 1 texture if field missing (textures often shared).
    std::string resolve_albedo_path_for_lod(const std::string& mesh_bp_id, i32 lod_index,
                                            lua_State* L);
    std::string resolve_specteam_path_for_lod(const std::string& mesh_bp_id, i32 lod_index,
                                              lua_State* L);
    std::string resolve_normal_path_for_lod(const std::string& mesh_bp_id, i32 lod_index,
                                            lua_State* L);
    /// A file the LOD names in `field` (LookupName, SecondaryName), LOD 1's
    /// if it names none, relative to the mesh blueprint's folder unless
    /// absolute; empty if neither names one.
    std::string resolve_lod_file(const std::string& mesh_bp_id, i32 lod_index, const char* field,
                                 lua_State* L);

    /// Read a string field from __blueprints[mesh_bp_id].LODs[lod_index].
    /// Returns empty string if not found.
    std::string read_lod_string_field(const std::string& mesh_bp_id, i32 lod_index,
                                      const char* field_name, lua_State* L);
    bool read_lod_flag(const std::string& mesh_bp_id, i32 lod_index, const char* field_name,
                       lua_State* L);
    /// Pushes the LOD's field, returning how many values to pop (0 if none).
    int push_lod_field(const std::string& mesh_bp_id, i32 lod_index, const char* field_name,
                       lua_State* L);

    /// Upload a single SCM mesh to GPU buffers, its vertices' bones remapped
    /// onto `reference`'s by name unless that is empty. Returns empty GPUMesh
    /// on failure.
    GPUMesh upload_scm_mesh(const std::string& mesh_path,
                            const std::vector<std::string>& reference = {});
    /// An SCM file's bone names, in its order (empty if it can't be read).
    std::vector<std::string> scm_bone_names(const std::string& mesh_path);

    struct InternedHash {
        size_t operator()(InternedString s) const noexcept {
            return std::hash<const std::string*>{}(&s.str());
        }
    };

    std::unordered_map<InternedString, LODSet, InternedHash> lod_cache_;
    std::unordered_map<InternedString, f32, InternedHash> scale_cache_;
    std::unordered_map<InternedString, f32, InternedHash> reach_cache_;
    std::unordered_map<std::string, GPUMesh> file_cache_;
    std::unordered_set<std::string> file_failed_;
    /// A mesh blueprint's LODs: each one's LODCutoff (none if it gives none)
    /// and resolved ShaderName.
    struct LodFields {
        std::optional<f32> cutoff;
        std::string shader;
    };
    std::vector<LodFields> read_lods(const std::string& mesh_bp_id, lua_State* L);
    std::unordered_set<InternedString, InternedHash> failed_;
    u64 texture_epoch_ = 1;
    u64 lod_epoch_ = 1;

    VkDevice device_ = VK_NULL_HANDLE;
    VmaAllocator allocator_ = VK_NULL_HANDLE;
    GpuUploads* uploads_ = nullptr;
    vfs::VirtualFileSystem* vfs_ = nullptr;
    blueprints::BlueprintStore* store_ = nullptr;
    u64 blueprints_epoch_ = 0;
};

} // namespace osc::renderer
