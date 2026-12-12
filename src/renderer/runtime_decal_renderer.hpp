#pragma once

#include "core/types.hpp"
#include "renderer/decal_math.hpp"
#include "renderer/runtime_decals.hpp"
#include "renderer/vk_types.hpp"

#include <vulkan/vulkan.h>

#include <array>
#include <optional>
#include <vector>

namespace osc::map {
class Terrain;
}
namespace osc::sim {
struct WorldSnapshot;
}
namespace osc::ui {
class UserDecals;
}

namespace osc::renderer {

class Camera;
class Frustum;
class TerrainMesh;
class TextureCache;

/// Draws the runtime decals and splats (M212c) as HighFidelityTerrain does:
/// the decals in the map's decal passes (TDecals, TDecalsXP) over the
/// terrain's own triangles, and the splats after them (TSplats), each a
/// quad on its four corners.
class RuntimeDecalRenderer {
public:
    /// The splat pipeline: set 0 the terrain's textures, set 1 the shadow
    /// and light, set 2 the splat's albedo; the decals' push block.
    void init(VkDevice device, VmaAllocator allocator, VkRenderPass render_pass,
              VkDescriptorSetLayout terrain_layout, VkDescriptorSetLayout shadow_layout,
              VkDescriptorSetLayout texture_layout);

    /// This frame: `snap`'s tick for `focus_army` (-1: an observer), the
    /// decals' triangles (gathered again as they come and go) and fades,
    /// and the splats' quads. Their textures load as they are first drawn,
    /// as Moho loads them. `view` and `eye` are the camera's.
    /// At graphics fidelity 0 only those of fidelity 0 draw (the low
    /// fidelity terrain's rule, M212h).
    void update(const sim::WorldSnapshot* snap, i32 focus_army, const map::Terrain& terrain,
                const TerrainMesh& mesh, const std::array<f32, 16>& view,
                const std::array<f32, 3>& eye, f32 half_width, const Frustum& frustum,
                TextureCache& textures, u32 fi, int graphics_fidelity = 2,
                const ui::UserDecals* user_decals = nullptr, bool sync_textures = false,
                f32 lod_metric_scale = 1.0f);

    /// A runtime decal this frame draws, over the terrain's vertices with
    /// index_buffer(), in its technique's pass.
    struct DecalDraw {
        const RuntimeDecals::Decal* decal = nullptr;
        DecalTechnique technique = DecalTechnique::Albedo;
        f32 u[4] = {};
        f32 v[4] = {};
        f32 alpha = 1; ///< its LOD fade times its own
        u32 first_index = 0, index_count = 0;
    };
    const std::vector<DecalDraw>& decal_draws() const { return decal_draws_; }
    VkBuffer index_buffer(u32 fi) const { return index_buf_[fi].buffer; }

    /// Draw the splats (the scene pass open, after the decals), lit over the
    /// terrain's sets; `low`: unlit (LowFidelitySplat, M212h).
    void draw_splats(VkCommandBuffer cmd, u32 fi, const std::array<f32, 16>& view_proj,
                     const std::array<f32, 3>& eye, f32 map_width, f32 map_height,
                     VkDescriptorSet terrain_set, VkDescriptorSet shadow_set,
                     bool low = false) const;

    /// Forget them all (a new scene).
    void clear();
    void destroy(VkDevice device, VmaAllocator allocator);

    const RuntimeDecals& decals() const { return decals_; }
    /// The splats this frame draws.
    u32 splat_count() const { return splat_count_; }
    /// Gathered terrain indices for the current live decals.
    const std::vector<u32>& gathered_indices() const { return indices_; }
    /// Cumulative number of decals freshly gathered (excludes reused survivors).
    u64 gathered_decals_total() const { return gathered_decals_total_; }
    /// Cumulative number of index-buffer compactions (for tests).
    u64 index_compactions_total() const { return index_compactions_total_; }

    /// HighFidelityTerrain's kMaxSplatsPerFrame.
    static constexpr u32 kMaxSplats = 2500;
    static constexpr u32 FRAMES_IN_FLIGHT = 2;
    static constexpr f32 kTileSize = 64.0f;

private:
    /// A decal's triangles and matrix, gathered once when the decal appears.
    struct Gathered {
        u32 id = 0;
        map::DecalType type = map::DecalType::Albedo;
        f32 pos_x = 0, pos_z = 0;
        f32 scale_x = 0, scale_z = 0;
        f32 rotation_y = 0;
        f32 u[4] = {};
        f32 v[4] = {};
        f32 mid_x = 0, mid_z = 0;
        f32 ground_y = 0;
        f32 radius = 0;
        u32 first_index = 0, index_count = 0;
    };
    /// A run of splats with one texture.
    struct Run {
        VkDescriptorSet texture = VK_NULL_HANDLE;
        u32 first_vertex = 0, vertex_count = 0;
    };
    /// 64x64 world-unit spatial grid over decals or splats.
    struct SpatialTile {
        std::array<f32, 3> cull_min{};
        std::array<f32, 3> cull_max{};
        std::array<f32, 3> lod_min{};
        std::array<f32, 3> lod_max{};
        f32 max_cutoff_lod = 0.0f;
        std::vector<u32> indices;
    };
    struct SpatialGrid {
        u32 width = 0;
        u32 height = 0;
        std::vector<SpatialTile> tiles;
        std::vector<u32> non_empty;
        std::array<f32, 3> all_lod_min{};
        std::array<f32, 3> all_lod_max{};
        f32 all_max_cutoff_lod = 0.0f;
        bool has_any = false;

        void reset(u32 map_w, u32 map_h);
        void clear();
        void insert(u32 entry_index, f32 mid_x, f32 mid_y, f32 mid_z, f32 cull_radius, f32 lod_x,
                    f32 lod_y, f32 lod_z, f32 cutoff_lod);
    };
    struct CachedSplatTex {
        u32 id = 0;
        u64 epoch = 0;
        VkDescriptorSet ds = VK_NULL_HANDLE;
    };

    static bool same_decal_geometry(const Gathered& g, const RuntimeDecals::Decal& d);
    void gather_one(const RuntimeDecals::Decal& d, const map::Terrain& terrain,
                    const TerrainMesh& mesh, TextureCache& textures, Gathered& g,
                    std::vector<u32>& out_indices, bool sync_textures);
    void gather(const map::Terrain& terrain, const TerrainMesh& mesh, TextureCache& textures,
                bool sync_textures);
    /// Brings the decal grid up to date: a rebuild after a compaction, else
    /// only the decals appended since.
    void sync_decal_grid(const map::Terrain& terrain);
    void sync_splat_grid(const map::Terrain& terrain);
    void upload_indices(u32 fi);
    void build_splats(const map::Terrain& terrain, const std::array<f32, 16>& view,
                      const std::array<f32, 3>& eye, f32 half_width, const Frustum& frustum,
                      TextureCache& textures, u32 fi, int graphics_fidelity,
                      const ui::UserDecals* user_decals);

    VkDevice device_ = VK_NULL_HANDLE;
    VmaAllocator allocator_ = nullptr;
    VkPipeline splat_pipeline_ = VK_NULL_HANDLE;
    VkPipelineLayout splat_layout_ = VK_NULL_HANDLE;

    RuntimeDecals decals_;
    std::vector<Gathered> gathered_; ///< per decals_.decals()
    std::vector<u32> indices_;
    std::vector<Gathered> scratch_gathered_;
    std::vector<u32> scratch_indices_;
    size_t dead_indices_ = 0;
    u32 gathered_generation_ = ~0u;
    u32 gathered_erase_generation_ = ~0u;
    u64 index_base_version_ = 1;
    u64 index_compactions_total_ = 0;
    std::optional<u32> last_tick_;
    const map::Terrain* last_terrain_ = nullptr;
    const TerrainMesh* last_mesh_ = nullptr;
    const TextureCache* last_textures_ = nullptr;
    u64 gathered_decals_total_ = 0;
    std::vector<DecalDraw> decal_draws_;

    SpatialGrid decal_grid_;
    u32 decal_grid_erase_gen_ = ~0u;
    size_t decal_grid_count_ = 0;
    bool decal_grid_valid_ = false;
    std::vector<u32> visible_decals_;

    SpatialGrid splat_grid_;
    u32 splat_grid_erase_gen_ = ~0u;
    bool splat_grid_valid_ = false;
    size_t splat_grid_count_ = 0;
    std::vector<u32> visible_splats_;
    std::vector<CachedSplatTex> splat_tex_cache_;

    AllocatedBuffer index_buf_[FRAMES_IN_FLIGHT] = {};
    void* index_mapped_[FRAMES_IN_FLIGHT] = {};
    u32 index_capacity_[FRAMES_IN_FLIGHT] = {};
    u64 index_slot_version_[FRAMES_IN_FLIGHT] = {};
    u32 index_slot_uploaded_[FRAMES_IN_FLIGHT] = {};

    AllocatedBuffer splat_buf_[FRAMES_IN_FLIGHT] = {};
    void* splat_mapped_[FRAMES_IN_FLIGHT] = {};
    std::vector<Run> runs_;
    u32 splat_count_ = 0;
};

} // namespace osc::renderer
