#pragma once

#include "renderer/vk_types.hpp"
#include "renderer/entity_cache.hpp"
#include "renderer/mesh_cache.hpp"
#include "renderer/frustum.hpp"
#include "core/interned_string.hpp"
#include "core/types.hpp"
#include "sim/entity_id.hpp"
#include "sim/game_colors.hpp"

#include <array>
#include <iosfwd>
#include <optional>
#include <string>
#include <utility>
#include <vector>

struct lua_State;

namespace osc::sim {
class FrameView;
struct ArmyRecord;
struct EntityRecord;
struct WorldSnapshot;
}

namespace osc::renderer {

class Camera;       // forward
class ReconView;    // forward
class UserPlayableRect; // forward
class TextureCache; // forward
class GpuUploads;

/// Per-instance data for cube fallback (old format).
struct CubeInstance {
    f32 x, y, z;     // world position
    f32 scale;        // footprint-based scale
    f32 r, g, b, a;  // army color + alpha
};

/// Per-instance data for real mesh rendering.
struct MeshInstance {
    f32 model[16];    // column-major 4x4 model matrix
    f32 r, g, b, a;  // army color + alpha
    f32 color_lookup; // the row of the mesh's lookup texture (team_color_lookup)
    f32 shader_time;  // FA's material.x: the tick its mesh instance was made (mod 36000)
    f32 parameter; // FA's material.y: the fraction complete (M211f), or a shield's health (M211k)
    f32 scroll_u, scroll_v; // FA's material.zw: the texture scroll, on a Scrolling LOD
};

/// FA's colorLookup (UserUnit::CreateMeshInstance), the row a mesh's lookup
/// texture is read at for its army: (i + 0.5) / n. i is the army colour's
/// index in GameColors.ArmyColors (func_GetColorIndex: 3 if it isn't there,
/// 0 for no army), clamped below n, the count of PlayerColors (at least 1).
f32 team_color_lookup(const sim::ArmyRecord* army, const sim::GameColors& colors);

/// A per-frame buffer's new capacity to hold `need` elements: `have`
/// doubled until it does, but not past `limit` (so it may fall short).
u32 grown_capacity(u32 have, u32 need, u32 limit);

/// When each entity's mesh instance was made: FA makes one when an entity
/// appears or changes mesh, stamped with the tick (material.x). Each update
/// asks for those it draws, in ascending id as a snapshot holds them (any
/// order works; that one is walked in step); those it didn't ask for are
/// gone at finish().
class MeshBirths {
public:
    /// The tick entity `id`'s mesh instance was made: the one it had at the
    /// last update with these `mesh_changes`, else `now`.
    u32 tick(sim::EntityId id, u32 mesh_changes, u32 now);
    /// Look up a preserved birth tick in the previous update without recording.
    std::optional<u32> find(sim::EntityId id, u32 mesh_changes) const;
    /// Ends the update: keeps what it asked for, one each.
    void finish();
    void clear() {
        births_.clear();
        next_.clear();
        cursor_ = 0;
    }
    size_t size() const { return births_.size(); }

private:
    struct Birth {
        sim::EntityId id{};
        u32 mesh_changes = 0; ///< the entity's Entity::mesh_changes when drawn
        u32 tick = 0;
    };
    std::vector<Birth> births_; ///< the last update's, ascending id
    std::vector<Birth> next_;   ///< this update's, as asked
    size_t cursor_ = 0;         ///< into births_: the first not below the last id asked
};

/// A group of instances sharing the same GPU mesh.
struct MeshDrawGroup {
    const GPUMesh* mesh = nullptr;
    u32 instance_offset = 0;  // offset into shared instance buffer
    u32 instance_count = 0;
    VkDescriptorSet texture_ds = VK_NULL_HANDLE;  // albedo texture descriptor (set=0)
    VkDescriptorSet specteam_ds = VK_NULL_HANDLE; // SpecTeam texture descriptor (set=2)
    VkDescriptorSet normal_ds = VK_NULL_HANDLE;   // Normal map descriptor (set=3)
    VkDescriptorSet lookup_ds = VK_NULL_HANDLE;   // The mesh's lookup texture (set=5)
    VkDescriptorSet secondary_ds = VK_NULL_HANDLE; // The mesh's secondary texture (set=6)
    u32 bone_base_offset = 0; // index into bone SSBO (in mat4 units)
    u32 bones_per_instance = 0; // 0 = no skinning, else bone count
    /// Its instances blend (the build ghost's fade, a build technique's own
    /// alpha), drawn after the opaque groups.
    bool fading = false;
    /// Its instances are units, which the water reflects (M213b): Moho makes
    /// a unit's mesh instance reflected, and clears any other entity's.
    bool reflected = false;
    bool ghost = false;
    // Explicit dump recording collects decisions at the draw sites.
    mutable std::vector<std::string> dump_dispatch;
};

inline MeshTechnique drawn_technique(const MeshDrawGroup& group) {
    return group.ghost ? MeshTechnique::UnitPlace : group.mesh->technique;
}

/// Which mesh draw pass a group belongs to (pre-bucketed during UnitRenderer::update).
enum class MeshStage : u8 {
    BeforeWater = 0,
    AfterWater = 1,
    AfterEffects = 2,
    BeforeWaterAfterEffects = 3,
    Reflection = 4,
    Count = 5,
};
inline constexpr size_t kMeshStageCount = static_cast<size_t>(MeshStage::Count);

/// Renders units as real SCM meshes where available, with cube fallback.
class UnitRenderer {
public:
    /// Upload static cube mesh to GPU.
    void build(VmaAllocator allocator, GpuUploads& uploads);

    /// The game's colour tables, which pick each army's lookup row.
    void set_game_colors(sim::GameColors colors) { game_colors_ = std::move(colors); }

    /// The player's intel, which hides what it doesn't see and freezes the
    /// structures it remembers (null: everything seen; M215a).
    void set_recon(const ReconView* recon) { recon_ = recon; }

    /// The user side's playable rect, whose last sync hid the meshes then
    /// outside it (null: none hidden).
    void set_playable_rect(const UserPlayableRect* rect) { playable_rect_ = rect; }

    /// Pre-load GPU meshes for these blueprints (sim::world_blueprints).
    void preload_meshes(const std::vector<std::string>& bp_ids, MeshCache& mesh_cache,
                        TextureCache* tex_cache, lua_State* L);

    /// Update per-frame instance data from the world as `view` draws it
    /// (between the last two ticks).
    /// `meshes_drawn` false (strategic zoom, which draws icons in their
    /// place): no instances, only each entity's mesh birth kept.
    /// A mesh draws at the LOD Moho's LOD metric picks (the view's width at
    /// its depth), and not at all past its last LOD's cutoff.
    /// `lod_metric`: an orthographic view's LOD metric, the same for every
    /// entity (the cartographic minimap's, minimap_meshes.hpp); a unit
    /// without a mesh then draws no cube, and no birth is kept (the
    /// cartographic techniques read no time).
    void update(const sim::FrameView& view, MeshCache& mesh_cache, lua_State* L,
                TextureCache* tex_cache = nullptr, const Camera* camera = nullptr,
                const Frustum* frustum = nullptr, bool meshes_drawn = true,
                std::optional<f32> lod_metric = std::nullopt);

    /// Multiplier applied to perspective LOD metric (1.0 = retail parity;
    /// smaller values keep LOD0 meshes and distant props visible farther out).
    void set_lod_metric_scale(f32 scale) { lod_metric_scale_ = std::clamp(scale, 0.05f, 8.0f); }
    f32 lod_metric_scale() const { return lod_metric_scale_; }

    void destroy(VkDevice device, VmaAllocator allocator);

    // --- Cube fallback accessors ---
    VkBuffer cube_vertex_buffer() const { return cube_verts_.buffer; }
    VkBuffer cube_index_buffer() const { return cube_indices_.buffer; }
    VkBuffer cube_instance_buffer() const { return cubes_[fi_].buf.buffer; }
    u32 cube_index_count() const { return 36; }
    u32 cube_instance_count() const { return cube_instance_count_; }

    // --- Mesh draw groups ---
    const std::vector<MeshDrawGroup>& mesh_groups() const {
        return mesh_groups_;
    }
    /// Indices into mesh_groups() pre-bucketed for `stage`, in draw order.
    const std::vector<u32>& stage_groups(MeshStage stage) const {
        return stage_groups_[static_cast<size_t>(stage)];
    }
    /// True if any group this frame uses MeshTechnique::MapImager (the one
    /// mesh technique still drawn at strategic zoom).
    bool has_map_imager() const { return has_map_imager_; }
    VkBuffer mesh_instance_buffer() const { return meshes_[fi_].buf.buffer; }
    /// This frame's mesh instances, which the groups' offsets index (the
    /// tests read a shield's transform and parameter; M211k).
    const MeshInstance* mesh_instances() const {
        return static_cast<const MeshInstance*>(meshes_[fi_].mapped);
    }
    VkBuffer bone_ssbo_buffer(u32 fi) const { return bones_[fi].buf.buffer; }
    VkBuffer bone_ssbo_buffer() const { return bones_[fi_].buf.buffer; }
    /// Counts the times slot `fi`'s bone SSBO was made: update() replaces it
    /// when it grows, and its descriptor set must then be written again.
    u32 bone_ssbo_generation(u32 fi) const { return bone_generation_[fi]; }
    /// How many mesh instances, cubes and bone matrices slot `fi` holds now.
    u32 mesh_capacity(u32 fi) const { return meshes_[fi].capacity; }
    u32 cube_capacity(u32 fi) const { return cubes_[fi].capacity; }
    u32 bone_capacity(u32 fi) const { return bones_[fi].capacity; }

    /// FA's `time` for this frame: the newest tick plus the interpolant
    /// toward it, wrapped as instance times are (MeshRenderer::ConfigureShader).
    f32 shader_time() const { return shader_time_; }

    /// Inject a single ghost mesh instance (for build preview).
    /// Call after update(). Returns true if the ghost was added.
    /// Room the next update() leaves for build ghosts
    void set_ghost_slots(u32 n) { ghost_slots_ = n; }

    bool inject_ghost(const GPUMesh* mesh, f32 x, f32 y, f32 z, f32 r, f32 g, f32 b,
                      TextureCache* tex_cache, f32 heading = 0.0f);
    /// Inject one instance of a UI world mesh (an order's feedback blip),
    /// its own group unless it follows one of the same mesh. Call after
    /// update(), in the room set_ghost_slots left.
    bool inject_mesh(const GPUMesh* mesh, const MeshInstance& instance, TextureCache* tex_cache);

    /// Counters for spatial static-prop grid / strategic bypass verification.
    u64 static_prop_grid_rebuilds() const { return static_prop_grid_.rebuilds; }
    u32 static_prop_tiles_visited() const { return last_static_tiles_visited_; }
    u32 static_props_evaluated() const { return last_static_props_evaluated_; }
    u64 static_prop_instance_cache_hits() const { return static_prop_inst_hits_; }
    u64 static_prop_instance_cache_misses() const { return static_prop_inst_misses_; }

    void set_frame_index(u32 fi) { fi_ = fi; }

    /// This frame's instances, one sorted line each: mesh, model matrix,
    /// colour and a digest of the bone pose (the render-state dump).
    void dump(std::ostream& out) const;

    static constexpr u32 MAX_BONES_PER_UNIT = 64;
    static constexpr u32 FRAMES_IN_FLIGHT = 2;

    /// What each frame's buffers hold to start with; update() doubles them
    /// as a frame needs more. (A fixed 8192 instances left a whole map's
    /// worst meshes undrawn.)
    static constexpr u32 kInitialMeshInstances = 2048;
    static constexpr u32 kInitialCubes = 64;
    static constexpr u32 kInitialBones = 4096; ///< matrices: ~300 units' worth
    /// The most mesh instances or cubes a frame holds.
    static constexpr u32 kMaxInstances = 1u << 20;
    /// The most bone matrices: 128 MB, the storage buffer range every
    /// Vulkan device binds (maxStorageBufferRange's minimum).
    static constexpr u32 kMaxBones = (1u << 27) / (16 * sizeof(f32));

private:
    /// A per-frame buffer, persistently mapped, and how many elements it holds.
    struct MappedBuffer {
        AllocatedBuffer buf{};
        void* mapped = nullptr;
        u32 capacity = 0;
    };

    /// A group's textures, from its mesh's files (fallbacks without them).
    void bind_mesh_textures(MeshDrawGroup& grp, TextureCache* tex_cache) const;
    bool textures_ready(const GPUMesh& mesh, TextureCache& tex_cache) const;
    void prefetch(InternedString id, MeshCache& mesh_cache, TextureCache& tex_cache,
                  lua_State* L) const;
    void classify_group_stages(u32 idx);
    void rebuild_stage_buckets();
    void sync_static_prop_grid(const sim::WorldSnapshot* cur, MeshCache& mesh_cache, lua_State* L,
                               TextureCache* tex_cache, u32 now, bool has_lod_metric);
    std::optional<u32> find_static_prop_birth(sim::EntityId id, u32 mesh_changes) const;

    /// Make `buffer` hold `need` elements of `size` bytes, growing it to
    /// grown_capacity(), which drops what it held. False if it can't hold
    /// them all: it keeps what it has, and the frame draws what fits.
    bool reserve(MappedBuffer& buffer, u32 need, VkDeviceSize size, VkBufferUsageFlags usage,
                 u32 limit);
    void release(MappedBuffer& buffer);

    u32 fi_ = 0; // current frame index for double-buffering
    f32 lod_metric_scale_ = 1.0f;
    VmaAllocator allocator_ = VK_NULL_HANDLE;

    // Cube fallback geometry
    AllocatedBuffer cube_verts_{};
    AllocatedBuffer cube_indices_{};
    MappedBuffer cubes_[FRAMES_IN_FLIGHT];
    u32 cube_instance_count_ = 0;
    std::vector<CubeInstance> cube_scratch_; // this frame's cubes, before they're copied

    // Mesh instance buffer (shared across all mesh groups)
    MappedBuffer meshes_[FRAMES_IN_FLIGHT];

    // Bone SSBO (all bone matrices for all mesh instances)
    MappedBuffer bones_[FRAMES_IN_FLIGHT];
    u32 bone_generation_[FRAMES_IN_FLIGHT] = {};
    bool warned_full_ = false; // a frame fell short of a limit (logged once)

    // Per-frame draw groups (rebuilt each frame)
    std::vector<MeshDrawGroup> mesh_groups_;
    std::array<std::vector<u32>, kMeshStageCount> stage_groups_;
    bool has_map_imager_ = false;
    u32 mesh_instance_total_ = 0;

    // Persistent scratch buffers for update() — zero steady-state per-frame heap churn
    struct InstanceBones {
        const sim::EntityRecord* entity = nullptr; // live record in view.cur(), null if unskinned
        u32 bone_count = 0;                        // 0 = no skinning
        u64 hidden = 0;                            // bones Unit:HideBone hid (bit i, bone i)
        const std::vector<std::array<f32, 16>>* frozen = nullptr; // a remembered structure's pose
        bool remembered = false;     // frozen pose (even at rest: never fall back to live bones)
        bool is_static_prop = false; // stationary prop in StaticPropTable (no pose interpolation)
    };
    struct GroupData {
        const GPUMesh* mesh = nullptr;
        std::vector<MeshInstance> instances;
        std::vector<InstanceBones> bones;
        u32 bones_per_instance = 0; // the most any of its instances has
        sim::EntityId first_entity{};
    };
    struct GroupMapSlot {
        const GPUMesh* key = nullptr;
        u32 group_index = 0;
        u32 gen = 0;
        u8 bucket = 0;
    };
    struct ArmyVisual {
        f32 r = 1.0f, g = 1.0f, b = 1.0f;
        f32 color_lookup = 0.5f;
    };
    std::vector<GroupData> group_pool_;
    std::vector<GroupMapSlot> group_map_;
    std::array<std::vector<u32>, 4> bucket_groups_;
    u32 group_map_gen_ = 0;
    std::vector<ArmyVisual> army_lut_;
    u64 texture_epoch_ = 1;

    /// Each entity's LOD reach, read at the entity's mesh_changes and
    /// blueprint (a SetMesh, or a later entity of the id, reads it again),
    /// and the LOD it last drew. A whole map's props then cost a look each,
    /// not a blueprint lookup. Every entity is looked at every frame, before
    /// any cull (a new mesh's textures load as its entity appears), so the
    /// look is a step along the snapshot's walk, not a hash, and its
    /// blueprint an interned pointer, not a string to compare.
    struct CachedReach {
        u32 mesh_changes = 0;
        f32 reach = -1.0f; ///< below 0: not read
        InternedString blueprint_id;
        InternedString mesh_override;
        const GPUMesh* last_drawn = nullptr;
        f32 last_drawn_scale = 0.0f;
        const LODSet* override_lods = nullptr;
        const LODSet* bp_lods = nullptr;
        f32 override_scale = 0.0f;
        u64 lod_epoch = 0;
        bool override_resolved = false;
        bool bp_resolved = false;
        bool lod_had_lua = false;
    };
    EntityCache<CachedReach> reaches_;

    // 64x64 world-unit spatial grid over StaticPropTable, rebuilt once per
    // StaticPropTable::generation so stationary props never touch reaches_ or
    // births_ per frame and frustum/LOD-cull at tile granularity.
    static constexpr f32 kStaticPropTileSize = 64.0f;
    static constexpr u32 kUnborn = ~0u;
    struct StaticPropBirth {
        sim::EntityId id{};
        u32 mesh_changes = 0;
        u32 birth_tick = kUnborn;
    };
    struct StaticPropEntry {
        f32 reach = -1.0f;
        f32 bound_radius = 2.0f;
        u32 birth_tick = kUnborn;
        const GPUMesh* last_drawn = nullptr;
        f32 last_drawn_scale = 0.0f;
        const LODSet* override_lods = nullptr;
        const LODSet* bp_lods = nullptr;
        f32 override_scale = 0.0f;
        bool override_resolved = false;
        bool bp_resolved = false;
        bool hidden_by_playable = false;
        // Cached finished MeshInstance (model matrix + color/params) reused
        // across frames while mesh/scale/color_lookup/birth stay identical.
        MeshInstance cached_inst{};
        const GPUMesh* cached_gpu = nullptr;
        f32 cached_scale = 0.0f;
        f32 cached_color_lookup = -1.0f;
        u32 cached_birth = kUnborn;
        bool cached_valid = false;
    };
    struct StaticPropTile {
        std::array<f32, 3> cull_min{};
        std::array<f32, 3> cull_max{};
        std::array<f32, 3> pos_min{};
        std::array<f32, 3> pos_max{};
        f32 max_reach = 0.0f;
        std::vector<u32> indices;
    };
    struct StaticPropGrid {
        const void* table_ptr = nullptr;
        u64 table_gen = ~0ull;
        const MeshCache* mesh_cache_ptr = nullptr;
        u64 mesh_lod_epoch = 0;
        const TextureCache* tex_cache_ptr = nullptr;
        bool had_lua = false;
        bool births_stamped = false;
        u32 width = 0;
        u32 height = 0;
        std::vector<StaticPropEntry> entries;
        std::vector<StaticPropTile> tiles;
        std::vector<u32> non_empty;
        u64 rebuilds = 0;

        void clear() {
            table_ptr = nullptr;
            table_gen = ~0ull;
            mesh_cache_ptr = nullptr;
            mesh_lod_epoch = 0;
            tex_cache_ptr = nullptr;
            had_lua = false;
            births_stamped = false;
            width = 0;
            height = 0;
            entries.clear();
            tiles.clear();
            non_empty.clear();
        }
    };
    StaticPropGrid static_prop_grid_;
    std::vector<StaticPropBirth> static_prop_births_;
    const UserPlayableRect* last_playable_rect_ = nullptr;
    u64 last_playable_rect_gen_ = ~0ull;
    i32 last_recon_focus_ = -2;
    size_t last_recon_ghost_count_ = 0;
    u32 last_static_tick_ = 0;
    u64 last_dynamic_birth_serial_ = 0;
    const TextureCache* last_dynamic_tex_cache_ = nullptr;
    bool last_dynamic_had_lua_ = false;
    u32 last_static_tiles_visited_ = 0;
    u32 last_static_props_evaluated_ = 0;
    u64 static_prop_inst_hits_ = 0;
    u64 static_prop_inst_misses_ = 0;

    sim::GameColors game_colors_;
    const ReconView* recon_ = nullptr;
    const UserPlayableRect* playable_rect_ = nullptr;

    MeshBirths births_;
    f32 shader_time_ = 0.0f;
    u32 ghost_slots_ = 1;
};

} // namespace osc::renderer
