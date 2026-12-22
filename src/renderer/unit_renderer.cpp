#include "renderer/unit_renderer.hpp"
#include "renderer/gpu_uploads.hpp"
#include "renderer/army_colors.hpp"
#include "renderer/camera.hpp"
#include "renderer/command_feedback.hpp"
#include "renderer/playable_rect.hpp"
#include "renderer/recon_view.hpp"
#include "renderer/texture_cache.hpp"
#include "renderer/vk_types.hpp"
#include "sim/world_snapshot.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <iterator>
#include <limits>
#include <ostream>
#include <string>

namespace osc::renderer {

// Cube vertex: position + normal
struct CubeVertex {
    f32 x, y, z;
    f32 nx, ny, nz;
};

static VkDescriptorSet texture_set(const std::string& path, VkDescriptorSet stand_in,
                                   TextureCache& tex_cache) {
    const GPUTexture* texture = tex_cache.drawable(path);
    return texture ? texture->descriptor_set : stand_in;
}

/// FA wraps an instance's time (HardwareMeshBatch's kMeshShaderTimeWrapSeconds).
constexpr f32 kShaderTimeWrap = 36000.0f;

f32 team_color_lookup(const sim::ArmyRecord* army, const sim::GameColors& colors) {
    u32 index = 0;
    if (army) {
        index = 3;
        // Moho compares packed colours; an army's is opaque.
        const u32 argb = 0xFF000000u | (u32{army->r} << 16) | (u32{army->g} << 8) | army->b;
        for (u32 i = 0; army->has_color && i < colors.army_colors.size(); ++i) {
            if (colors.army_colors[i] == argb) {
                index = i;
                break;
            }
        }
    }
    const u32 count = std::max<u32>(1, static_cast<u32>(colors.player_colors.size()));
    index = std::min(index, count - 1);
    return (static_cast<f32>(index) + 0.5f) / static_cast<f32>(count);
}

u32 MeshBirths::tick(sim::EntityId id, u32 mesh_changes, u32 now) {
    // Below an id passed (a ghost's, after the entities): looked for afresh.
    if (cursor_ > 0 && births_[cursor_ - 1].id >= id)
        cursor_ = static_cast<size_t>(
            std::lower_bound(births_.begin(), births_.end(), id,
                             [](const Birth& b, sim::EntityId v) { return b.id < v; }) -
            births_.begin());
    while (cursor_ < births_.size() && births_[cursor_].id < id) ++cursor_;
    Birth birth{id, mesh_changes, now};
    if (cursor_ < births_.size() && births_[cursor_].id == id &&
        births_[cursor_].mesh_changes == mesh_changes)
        birth.tick = births_[cursor_].tick;
    next_.push_back(birth);
    return birth.tick;
}

std::optional<u32> MeshBirths::find(sim::EntityId id, u32 mesh_changes) const {
    const auto it = std::lower_bound(births_.begin(), births_.end(), id,
                                     [](const Birth& b, sim::EntityId v) { return b.id < v; });
    if (it != births_.end() && it->id == id && it->mesh_changes == mesh_changes) {
        return it->tick;
    }
    return std::nullopt;
}

void MeshBirths::finish() {
    // Out of order or asked twice (a ghost of a live entity): the first
    // answer stands.
    const auto not_after = [](const Birth& a, const Birth& b) { return a.id >= b.id; };
    if (std::adjacent_find(next_.begin(), next_.end(), not_after) != next_.end()) {
        std::stable_sort(next_.begin(), next_.end(),
                         [](const Birth& a, const Birth& b) { return a.id < b.id; });
        next_.erase(std::unique(next_.begin(), next_.end(),
                                [](const Birth& a, const Birth& b) { return a.id == b.id; }),
                    next_.end());
    }
    births_.swap(next_);
    next_.clear();
    cursor_ = 0;
}

u32 grown_capacity(u32 have, u32 need, u32 limit) {
    u64 capacity = std::max<u32>(have, 1);
    while (capacity < need && capacity < limit) capacity *= 2;
    return static_cast<u32>(std::min<u64>(capacity, std::max(have, limit)));
}

bool UnitRenderer::reserve(MappedBuffer& buffer, u32 need, VkDeviceSize size,
                           VkBufferUsageFlags usage, u32 limit) {
    if (need <= buffer.capacity) return true;
    const u32 capacity = grown_capacity(buffer.capacity, need, limit);
    if (capacity > buffer.capacity && allocator_) {
        VkBufferCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        ci.size = static_cast<VkDeviceSize>(capacity) * size;
        ci.usage = usage;

        VmaAllocationCreateInfo alloc_ci{};
        alloc_ci.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
        alloc_ci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT |
                         VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT;
        alloc_ci.requiredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;

        MappedBuffer grown;
        VmaAllocationInfo info{};
        if (vmaCreateBuffer(allocator_, &ci, &alloc_ci, &grown.buf.buffer, &grown.buf.allocation,
                            &info) == VK_SUCCESS &&
            info.pMappedData) {
            // The slot's last frame is done with the old one (its fence was
            // waited on before the frame's updates).
            release(buffer);
            grown.mapped = info.pMappedData;
            grown.capacity = capacity;
            buffer = grown;
        } else if (grown.buf.buffer) {
            vmaDestroyBuffer(allocator_, grown.buf.buffer, grown.buf.allocation);
        }
    }
    if (need <= buffer.capacity) return true;
    if (!warned_full_) {
        spdlog::warn("UnitRenderer: a frame needs {} elements of {} bytes, but its buffer holds "
                     "{}; the rest go undrawn",
                     need, size, buffer.capacity);
        warned_full_ = true;
    }
    return false;
}

void UnitRenderer::release(MappedBuffer& buffer) {
    if (buffer.buf.buffer && allocator_)
        vmaDestroyBuffer(allocator_, buffer.buf.buffer, buffer.buf.allocation);
    buffer = {};
}

/// Build column-major 4x4 model matrix from position + quaternion + non-uniform scale.
static void build_model_matrix(f32* out, const sim::Vector3& pos,
                                const sim::Quaternion& q,
                                f32 sx, f32 sy, f32 sz) {
    // Quaternion to 3x3 rotation matrix with per-axis scale
    f32 xx = q.x * q.x, yy = q.y * q.y, zz = q.z * q.z;
    f32 xy = q.x * q.y, xz = q.x * q.z, yz = q.y * q.z;
    f32 wx = q.w * q.x, wy = q.w * q.y, wz = q.w * q.z;

    // Column 0 (X-axis, scaled by sx)
    out[0]  = (1.0f - 2.0f * (yy + zz)) * sx;
    out[1]  = (2.0f * (xy + wz)) * sx;
    out[2]  = (2.0f * (xz - wy)) * sx;
    out[3]  = 0.0f;
    // Column 1 (Y-axis, scaled by sy)
    out[4]  = (2.0f * (xy - wz)) * sy;
    out[5]  = (1.0f - 2.0f * (xx + zz)) * sy;
    out[6]  = (2.0f * (yz + wx)) * sy;
    out[7]  = 0.0f;
    // Column 2 (Z-axis, scaled by sz)
    out[8]  = (2.0f * (xz + wy)) * sz;
    out[9]  = (2.0f * (yz - wx)) * sz;
    out[10] = (1.0f - 2.0f * (xx + yy)) * sz;
    out[11] = 0.0f;
    // Column 3 (translation)
    out[12] = pos.x;
    out[13] = pos.y;
    out[14] = pos.z;
    out[15] = 1.0f;
}

void UnitRenderer::build(VmaAllocator allocator, GpuUploads& uploads) {
    // Unit cube: centered at origin, 1x1x1
    static const CubeVertex cube_verts[] = {
        // Front (+Z)
        {-0.5f, 0, -0.5f,  0, 0, -1}, { 0.5f, 0, -0.5f,  0, 0, -1},
        { 0.5f, 1, -0.5f,  0, 0, -1}, {-0.5f, 1, -0.5f,  0, 0, -1},
        // Back (-Z)
        { 0.5f, 0,  0.5f,  0, 0,  1}, {-0.5f, 0,  0.5f,  0, 0,  1},
        {-0.5f, 1,  0.5f,  0, 0,  1}, { 0.5f, 1,  0.5f,  0, 0,  1},
        // Left (-X)
        {-0.5f, 0,  0.5f, -1, 0,  0}, {-0.5f, 0, -0.5f, -1, 0,  0},
        {-0.5f, 1, -0.5f, -1, 0,  0}, {-0.5f, 1,  0.5f, -1, 0,  0},
        // Right (+X)
        { 0.5f, 0, -0.5f,  1, 0,  0}, { 0.5f, 0,  0.5f,  1, 0,  0},
        { 0.5f, 1,  0.5f,  1, 0,  0}, { 0.5f, 1, -0.5f,  1, 0,  0},
        // Top (+Y)
        {-0.5f, 1, -0.5f,  0, 1,  0}, { 0.5f, 1, -0.5f,  0, 1,  0},
        { 0.5f, 1,  0.5f,  0, 1,  0}, {-0.5f, 1,  0.5f,  0, 1,  0},
        // Bottom (-Y)
        {-0.5f, 0,  0.5f,  0, -1, 0}, { 0.5f, 0,  0.5f,  0, -1, 0},
        { 0.5f, 0, -0.5f,  0, -1, 0}, {-0.5f, 0, -0.5f,  0, -1, 0},
    };

    static const u32 cube_indices[] = {
        0,1,2, 2,3,0,       // front
        4,5,6, 6,7,4,       // back
        8,9,10, 10,11,8,    // left
        12,13,14, 14,15,12, // right
        16,17,18, 18,19,16, // top
        20,21,22, 22,23,20, // bottom
    };

    cube_verts_ = uploads.buffer(cube_verts, sizeof(cube_verts), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
    cube_indices_ =
        uploads.buffer(cube_indices, sizeof(cube_indices), VK_BUFFER_USAGE_INDEX_BUFFER_BIT);

    // The per-frame instance buffers and bone SSBO (persistently mapped),
    // which update() grows as a frame needs.
    allocator_ = allocator;
    warned_full_ = false;
    for (u32 i = 0; i < FRAMES_IN_FLIGHT; i++) {
        reserve(cubes_[i], kInitialCubes, sizeof(CubeInstance), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                kMaxInstances);
        reserve(meshes_[i], kInitialMeshInstances, sizeof(MeshInstance),
                VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, kMaxInstances);
        reserve(bones_[i], kInitialBones, sizeof(f32) * 16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                kMaxBones);
        ++bone_generation_[i];
    }
}

void UnitRenderer::preload_meshes(const std::vector<std::string>& bp_ids, MeshCache& mesh_cache,
                                  TextureCache* tex_cache, lua_State* L) {
    texture_epoch_ = mesh_cache.texture_epoch();
    u32 loaded = 0, failed = 0;
    for (const auto& id : bp_ids) {
        const InternedString key(id);
        if (mesh_cache.get(key, L)) loaded++;
        else
            failed++;
    }
    if (tex_cache) {
        for (const auto& id : bp_ids) {
            prefetch(InternedString(id), mesh_cache, *tex_cache, L);
        }
        tex_cache->wait_reads();
        tex_cache->flush_uploads();
    }

    spdlog::info("MeshCache: preloaded {} unique blueprints ({} loaded, {} failed)",
                 bp_ids.size(), loaded, failed);
}

bool UnitRenderer::textures_ready(const GPUMesh& mesh, TextureCache& tex_cache) const {
    if (mesh.cached_textures_ready && mesh.cached_tex_cache == &tex_cache &&
        mesh.cached_tex_epoch == texture_epoch_) {
        return true;
    }
    bool ready = true;
    bool descriptors_final = true;
    for (const std::string* path : {&mesh.texture_path, &mesh.specteam_path, &mesh.normal_path,
                                    &mesh.lookup_path, &mesh.secondary_path}) {
        if (path->empty()) continue;
        if (tex_cache.get(*path)) continue;
        if (tex_cache.pending(*path)) {
            ready = false;
            descriptors_final = false;
        } else if (!tex_cache.drawable(*path) && tex_cache.loading()) {
            // Permanently failed texture falls back to kFailsToLoad which loads async on first
            // miss.
            descriptors_final = false;
        }
    }
    if (ready) {
        mesh.cached_tex_cache = &tex_cache;
        mesh.cached_tex_epoch = texture_epoch_;
        mesh.cached_textures_ready = true;
        if (descriptors_final) {
            mesh.cached_texture_ds =
                texture_set(mesh.texture_path, tex_cache.fallback_descriptor(), tex_cache);
            mesh.cached_specteam_ds = texture_set(
                mesh.specteam_path, tex_cache.specteam_fallback_descriptor(), tex_cache);
            mesh.cached_normal_ds =
                texture_set(mesh.normal_path, tex_cache.normal_fallback_descriptor(), tex_cache);
            mesh.cached_lookup_ds =
                texture_set(mesh.lookup_path, tex_cache.specteam_fallback_descriptor(), tex_cache);
            mesh.cached_secondary_ds = texture_set(
                mesh.secondary_path, tex_cache.specteam_fallback_descriptor(), tex_cache);
            mesh.cached_descriptors_ready = true;
        } else {
            mesh.cached_descriptors_ready = false;
        }
    }
    return ready;
}

void UnitRenderer::prefetch(InternedString id, MeshCache& mesh_cache, TextureCache& tex_cache,
                            lua_State* L) const {
    if (id.empty() || !mesh_cache.get(id, L)) {
        return;
    }
    if (const LODSet* set = mesh_cache.get_lod_set(id)) {
        for (const LODEntry& lod : set->lods) {
            (void)textures_ready(lod.mesh, tex_cache);
        }
    }
}

void UnitRenderer::classify_group_stages(u32 idx) {
    const MeshDrawGroup& group = mesh_groups_[idx];
    if (!group.mesh || group.instance_count == 0) return;
    const MeshTechnique technique = drawn_technique(group);
    if (!has_render_stage(technique)) return;
    if (technique == MeshTechnique::MapImager) has_map_imager_ = true;
    if (is_post_effect_technique(technique)) {
        stage_groups_[static_cast<size_t>(MeshStage::AfterEffects)].push_back(idx);
        return;
    }
    if (is_pre_water_post_effect_technique(technique)) {
        stage_groups_[static_cast<size_t>(MeshStage::BeforeWaterAfterEffects)].push_back(idx);
        return;
    }
    if (is_post_water_technique(technique)) {
        stage_groups_[static_cast<size_t>(MeshStage::AfterWater)].push_back(idx);
    } else {
        stage_groups_[static_cast<size_t>(MeshStage::BeforeWater)].push_back(idx);
    }
    if (group.reflected) {
        stage_groups_[static_cast<size_t>(MeshStage::Reflection)].push_back(idx);
    }
}

void UnitRenderer::rebuild_stage_buckets() {
    for (auto& bucket : stage_groups_) bucket.clear();
    has_map_imager_ = false;
    for (u32 i = 0; i < static_cast<u32>(mesh_groups_.size()); ++i) {
        classify_group_stages(i);
    }
}

static bool sorts_before(const MeshDrawGroup& a, const MeshDrawGroup& b) {
    return a.mesh->sort_order < b.mesh->sort_order;
}

static bool state_sorts_before(const MeshDrawGroup& a, const MeshDrawGroup& b) {
    if (a.mesh->sort_order != b.mesh->sort_order) {
        return a.mesh->sort_order < b.mesh->sort_order;
    }
    if (a.fading != b.fading) return !a.fading; // opaque strictly before blended
    if (a.fading) return false;                 // preserve blended order via stable_sort
    const u8 ta = static_cast<u8>(drawn_technique(a));
    const u8 tb = static_cast<u8>(drawn_technique(b));
    if (ta != tb) return ta < tb;
    const std::less<VkDescriptorSet> ds_less;
    if (a.texture_ds != b.texture_ds) return ds_less(a.texture_ds, b.texture_ds);
    if (a.specteam_ds != b.specteam_ds) return ds_less(a.specteam_ds, b.specteam_ds);
    return ds_less(a.normal_ds, b.normal_ds);
}

static f32 tile_min_lod_metric(const std::array<f32, 3>& bmin, const std::array<f32, 3>& bmax,
                               const sim::Vector3& eye, const sim::Vector3& forward, f32 fov) {
    const sim::Vector3 p{forward.x >= 0.0f ? bmin[0] : bmax[0],
                         forward.y >= 0.0f ? bmin[1] : bmax[1],
                         forward.z >= 0.0f ? bmin[2] : bmax[2]};
    return renderer::lod_metric(p, eye, forward, fov) - 1e-3f;
}

std::optional<u32> UnitRenderer::find_static_prop_birth(sim::EntityId id, u32 mesh_changes) const {
    const auto it =
        std::lower_bound(static_prop_births_.begin(), static_prop_births_.end(), id,
                         [](const StaticPropBirth& b, sim::EntityId v) { return b.id < v; });
    if (it != static_prop_births_.end() && it->id == id && it->mesh_changes == mesh_changes &&
        it->birth_tick != kUnborn) {
        return it->birth_tick;
    }
    return std::nullopt;
}

void UnitRenderer::sync_static_prop_grid(const sim::WorldSnapshot* cur, MeshCache& mesh_cache,
                                         lua_State* L, TextureCache* tex_cache, u32 now,
                                         bool has_lod_metric) {
    const sim::StaticPropTable* table = cur ? cur->static_props.get() : nullptr;
    const u64 pr_gen = playable_rect_ ? playable_rect_->generation() : 0;
    const i32 recon_focus = recon_ ? recon_->focus_army() : -2;
    const bool playable_changed =
        playable_rect_ != last_playable_rect_ || pr_gen != last_playable_rect_gen_;
    const bool recon_changed = recon_focus != last_recon_focus_;

    if (!table || table->entities.empty()) {
        if (static_prop_grid_.table_ptr != nullptr) {
            static_prop_grid_.clear();
            static_prop_births_.clear();
        }
        last_playable_rect_ = playable_rect_;
        last_playable_rect_gen_ = pr_gen;
        last_recon_focus_ = recon_focus;
        last_static_tick_ = now;
        return;
    }

    const u64 mesh_lod_epoch = mesh_cache.lod_epoch();
    const bool has_lua = L != nullptr;
    const bool need_rebuild =
        static_prop_grid_.table_ptr != static_cast<const void*>(table) ||
        static_prop_grid_.table_gen != table->generation ||
        static_prop_grid_.mesh_cache_ptr != &mesh_cache ||
        static_prop_grid_.mesh_lod_epoch != mesh_lod_epoch ||
        (has_lua && !static_prop_grid_.had_lua) ||
        (tex_cache != nullptr && static_prop_grid_.tex_cache_ptr != tex_cache);

    if (need_rebuild) {
        if (now < last_static_tick_) {
            static_prop_births_.clear();
        }
        const auto& props = table->entities;
        f32 min_x = props[0].position.x;
        f32 max_x = min_x;
        f32 min_z = props[0].position.z;
        f32 max_z = min_z;
        for (const sim::EntityRecord& e : props) {
            min_x = std::min(min_x, e.position.x);
            max_x = std::max(max_x, e.position.x);
            min_z = std::min(min_z, e.position.z);
            max_z = std::max(max_z, e.position.z);
        }
        const f32 origin_x = std::floor(min_x / kStaticPropTileSize) * kStaticPropTileSize;
        const f32 origin_z = std::floor(min_z / kStaticPropTileSize) * kStaticPropTileSize;
        const u32 gw = std::clamp<u32>(
            static_cast<u32>(std::floor((max_x - origin_x) / kStaticPropTileSize)) + 1u, 1u, 256u);
        const u32 gh = std::clamp<u32>(
            static_cast<u32>(std::floor((max_z - origin_z) / kStaticPropTileSize)) + 1u, 1u, 256u);

        static_prop_grid_.width = gw;
        static_prop_grid_.height = gh;
        static_prop_grid_.tiles.assign(static_cast<size_t>(gw) * gh, StaticPropTile{});
        static_prop_grid_.non_empty.clear();
        static_prop_grid_.entries.resize(props.size());

        std::vector<StaticPropBirth> next_births;
        next_births.reserve(props.size());
        size_t old_cursor = 0;

        for (size_t i = 0; i < props.size(); ++i) {
            const sim::EntityRecord& e = props[i];
            StaticPropEntry& entry = static_prop_grid_.entries[i];
            entry = {};

            f32 r = e.mesh_override.empty() ? 0.0f : mesh_cache.lod_reach(e.mesh_override, L);
            if (r <= 0.0f && !e.blueprint_id.empty()) {
                r = mesh_cache.lod_reach(e.blueprint_id, L);
            }
            entry.reach = r;
            const f32 max_scale =
                std::max({std::abs(e.scale_x), std::abs(e.scale_y), std::abs(e.scale_z)});
            f32 mesh_radius = 0.0f;
            if (!e.mesh_override.empty()) {
                if (const LODSet* set = mesh_cache.get_or_load_lod_set(e.mesh_override, L)) {
                    const f32 bp_scale = e.blueprint_id.empty()
                                             ? 1.0f
                                             : mesh_cache.blueprint_scale(e.blueprint_id, L);
                    mesh_radius = set->max_local_bound_radius() * bp_scale * max_scale;
                }
            }
            if (mesh_radius <= 0.0f && !e.blueprint_id.empty()) {
                if (const LODSet* set = mesh_cache.get_or_load_lod_set(e.blueprint_id, L)) {
                    const f32 u_scale = set->lods.empty() ? 1.0f : set->lods[0].mesh.uniform_scale;
                    mesh_radius = set->max_local_bound_radius() * u_scale * max_scale;
                }
            }
            entry.bound_radius = std::max(std::max(max_scale * 2.0f, 2.0f), mesh_radius);
            if (tex_cache) {
                prefetch(e.mesh_override, mesh_cache, *tex_cache, L);
                prefetch(e.blueprint_id, mesh_cache, *tex_cache, L);
            }

            // Preserve birth tick from previous static-prop table or dynamic MeshBirths.
            while (old_cursor < static_prop_births_.size() &&
                   static_prop_births_[old_cursor].id < e.id) {
                ++old_cursor;
            }
            u32 prev_birth = kUnborn;
            if (old_cursor < static_prop_births_.size() &&
                static_prop_births_[old_cursor].id == e.id &&
                static_prop_births_[old_cursor].mesh_changes == e.mesh_changes) {
                prev_birth = static_prop_births_[old_cursor].birth_tick;
            } else if (const auto dyn = births_.find(e.id, e.mesh_changes)) {
                prev_birth = *dyn;
            }

            const bool hidden = playable_rect_ && playable_rect_->hides(e.id);
            const bool viz_never =
                recon_ ? recon_->viz_never(e) : e.viz_to(0) == sim::VizMode::NEVER;
            entry.hidden_by_playable = hidden;
            if (!hidden && !viz_never && !has_lod_metric) {
                entry.birth_tick = prev_birth != kUnborn ? prev_birth : now;
                next_births.push_back({e.id, e.mesh_changes, entry.birth_tick});
            } else {
                entry.birth_tick = kUnborn;
            }

            const i32 raw_tx =
                static_cast<i32>(std::floor((e.position.x - origin_x) / kStaticPropTileSize));
            const i32 raw_tz =
                static_cast<i32>(std::floor((e.position.z - origin_z) / kStaticPropTileSize));
            const u32 tx = static_cast<u32>(std::clamp<i32>(raw_tx, 0, static_cast<i32>(gw) - 1));
            const u32 tz = static_cast<u32>(std::clamp<i32>(raw_tz, 0, static_cast<i32>(gh) - 1));
            const u32 tid = tz * gw + tx;
            StaticPropTile& tile = static_prop_grid_.tiles[tid];
            const bool first = tile.indices.empty();
            if (first) static_prop_grid_.non_empty.push_back(tid);
            tile.indices.push_back(static_cast<u32>(i));

            const f32 rad = entry.bound_radius;
            const std::array<f32, 3> cmin = {e.position.x - rad, e.position.y - rad,
                                             e.position.z - rad};
            const std::array<f32, 3> cmax = {e.position.x + rad, e.position.y + rad,
                                             e.position.z + rad};
            const std::array<f32, 3> pt = {e.position.x, e.position.y, e.position.z};
            if (first) {
                tile.cull_min = cmin;
                tile.cull_max = cmax;
                tile.pos_min = pt;
                tile.pos_max = pt;
            } else {
                for (size_t k = 0; k < 3; ++k) {
                    if (cmin[k] < tile.cull_min[k]) tile.cull_min[k] = cmin[k];
                    if (cmax[k] > tile.cull_max[k]) tile.cull_max[k] = cmax[k];
                    if (pt[k] < tile.pos_min[k]) tile.pos_min[k] = pt[k];
                    if (pt[k] > tile.pos_max[k]) tile.pos_max[k] = pt[k];
                }
            }
            // If reach <= 0 and a manually-registered mesh could still exist without Lua,
            // treat tile max_reach as uncapped so tile LOD culling never falsely skips it.
            const bool maybe_uncapped =
                entry.reach <= 0.0f &&
                (!has_lua ||
                 (!e.mesh_override.empty() && mesh_cache.get_lod_set(e.mesh_override) != nullptr) ||
                 (!e.blueprint_id.empty() && mesh_cache.get_lod_set(e.blueprint_id) != nullptr));
            const f32 eff_reach =
                maybe_uncapped ? std::numeric_limits<f32>::infinity() : entry.reach;
            tile.max_reach = first ? eff_reach : std::max(tile.max_reach, eff_reach);
        }

        static_prop_births_.swap(next_births);
        static_prop_grid_.table_ptr = static_cast<const void*>(table);
        static_prop_grid_.table_gen = table->generation;
        static_prop_grid_.mesh_cache_ptr = &mesh_cache;
        static_prop_grid_.mesh_lod_epoch = mesh_lod_epoch;
        static_prop_grid_.tex_cache_ptr = tex_cache;
        static_prop_grid_.had_lua = has_lua;
        static_prop_grid_.births_stamped = !has_lod_metric;
        ++static_prop_grid_.rebuilds;
        last_playable_rect_ = playable_rect_;
        last_playable_rect_gen_ = pr_gen;
        last_recon_focus_ = recon_focus;
        last_static_tick_ = now;
        return;
    }

    if (playable_changed || recon_changed ||
        (!has_lod_metric && !static_prop_grid_.births_stamped)) {
        const auto& props = table->entities;
        static_prop_births_.clear();
        static_prop_births_.reserve(props.size());
        for (size_t i = 0; i < props.size(); ++i) {
            const sim::EntityRecord& e = props[i];
            StaticPropEntry& entry = static_prop_grid_.entries[i];
            const bool hidden = playable_rect_ && playable_rect_->hides(e.id);
            const bool viz_never =
                recon_ ? recon_->viz_never(e) : e.viz_to(0) == sim::VizMode::NEVER;
            entry.hidden_by_playable = hidden;
            if (hidden || viz_never) {
                entry.birth_tick = kUnborn;
            } else if (!has_lod_metric) {
                if (entry.birth_tick == kUnborn) entry.birth_tick = now;
                static_prop_births_.push_back({e.id, e.mesh_changes, entry.birth_tick});
            }
        }
        if (!has_lod_metric) static_prop_grid_.births_stamped = true;
        last_playable_rect_ = playable_rect_;
        last_playable_rect_gen_ = pr_gen;
        last_recon_focus_ = recon_focus;
    }
}

void UnitRenderer::update(const sim::FrameView& view, MeshCache& mesh_cache, lua_State* L,
                          TextureCache* tex_cache, const Camera* camera, const Frustum* frustum,
                          bool meshes_drawn, std::optional<f32> lod_metric) {
    texture_epoch_ = mesh_cache.texture_epoch();
    mesh_groups_.clear();
    for (auto& bucket : stage_groups_) bucket.clear();
    has_map_imager_ = false;
    mesh_instance_total_ = 0;
    cube_instance_count_ = 0;
    last_static_tiles_visited_ = 0;
    last_static_props_evaluated_ = 0;

    if (!cubes_[fi_].mapped || !meshes_[fi_].mapped) return;

    const sim::WorldSnapshot* const cur = view.cur();
    const u32 now = cur ? cur->tick : 0;
    shader_time_ = static_cast<f32>(std::fmod(view.time(), static_cast<f64>(kShaderTimeWrap)));

    const u64 pr_gen = playable_rect_ ? playable_rect_->generation() : 0;
    const i32 recon_focus = recon_ ? recon_->focus_army() : -2;
    const size_t recon_ghost_count = recon_ ? recon_->ghosts().size() : 0;
    const bool playable_unchanged =
        playable_rect_ == last_playable_rect_ && pr_gen == last_playable_rect_gen_;
    const bool recon_unchanged =
        recon_focus == last_recon_focus_ && recon_ghost_count == last_recon_ghost_count_;

    // Keep StaticPropGrid (and static-prop birth ticks) synchronized in O(1)
    // when StaticPropTable::generation and playable_rect_ are unchanged.
    sync_static_prop_grid(cur, mesh_cache, L, tex_cache, now, lod_metric.has_value());

    // Strategic zoom (!meshes_drawn): no mesh instances are emitted. Static props
    // are already handled in O(1) above; skip dynamic reaches_/births_ maintenance
    // entirely on repeated-tick frames when serial, playable_rect_, and recon are
    // unchanged.
    if (!meshes_drawn) {
        const bool same_dynamic =
            cur && cur->serial != 0 && cur->serial == last_dynamic_birth_serial_ && !lod_metric &&
            playable_unchanged && recon_unchanged && (L != nullptr) == last_dynamic_had_lua_ &&
            tex_cache == last_dynamic_tex_cache_;
        if (same_dynamic) return;

        const auto touch_dynamic = [&](const sim::EntityRecord& entity) {
            CachedReach& cached = reaches_.at(entity.id);
            const bool script_mesh = !entity.is_unit && !entity.is_prop && !entity.is_projectile;
            if (script_mesh && entity.mesh_override.empty()) return;
            if (cached.reach < 0.0f || cached.mesh_changes != entity.mesh_changes ||
                cached.blueprint_id != entity.blueprint_id ||
                cached.mesh_override != entity.mesh_override) {
                f32 r = entity.mesh_override.empty()
                            ? 0.0f
                            : mesh_cache.lod_reach(entity.mesh_override, L);
                if (r <= 0.0f && !script_mesh && !entity.blueprint_id.empty()) {
                    r = mesh_cache.lod_reach(entity.blueprint_id, L);
                }
                if (cached.blueprint_id != entity.blueprint_id) cached.last_drawn = nullptr;
                cached.mesh_changes = entity.mesh_changes;
                cached.reach = r;
                cached.blueprint_id = entity.blueprint_id;
                cached.mesh_override = entity.mesh_override;
                cached.override_lods = nullptr;
                cached.bp_lods = nullptr;
                cached.override_resolved = false;
                cached.bp_resolved = false;
                cached.lod_epoch = 0;
                if (tex_cache) {
                    prefetch(entity.mesh_override, mesh_cache, *tex_cache, L);
                    if (!script_mesh) prefetch(entity.blueprint_id, mesh_cache, *tex_cache, L);
                }
            }
            if (lod_metric && cached.reach < *lod_metric) return;
            if (playable_rect_ && playable_rect_->hides(entity.id)) return;
            if (recon_ ? recon_->viz_never(entity) : entity.viz_to(0) == sim::VizMode::NEVER)
                return;
            if (!lod_metric) {
                u32 fallback = now;
                if (entity.is_prop) {
                    if (const auto sb = find_static_prop_birth(entity.id, entity.mesh_changes)) {
                        fallback = *sb;
                    }
                }
                (void)births_.tick(entity.id, entity.mesh_changes, fallback);
            }
        };
        if (cur) {
            for (const sim::EntityRecord& entity : cur->entities) touch_dynamic(entity);
        }
        if (recon_) {
            for (const sim::EntityRecord& ghost : recon_->ghosts()) touch_dynamic(ghost);
        }
        births_.finish();
        reaches_.finish();
        if (!lod_metric) {
            last_dynamic_birth_serial_ = cur ? cur->serial : 0;
            last_dynamic_had_lua_ = L != nullptr;
            last_dynamic_tex_cache_ = tex_cache;
            last_recon_ghost_count_ = recon_ghost_count;
        }
        return;
    }

    cube_scratch_.clear();
    u32 mesh_count = 0;

    // Reset persistent flat group map in O(1) via generation bump.
    ++group_map_gen_;
    if (group_map_gen_ == 0) {
        for (auto& slot : group_map_) slot.gen = 0;
        group_map_gen_ = 1;
    }
    if (group_map_.empty()) {
        group_map_.resize(256);
    }
    for (auto& b : bucket_groups_) b.clear();
    u32 used_groups = 0;

    const auto hash_key = [](const GPUMesh* key, u8 bucket) -> size_t {
        const u64 p = static_cast<u64>(reinterpret_cast<uintptr_t>(key));
        return static_cast<size_t>(((p >> 4u) * 11400714819323198485ULL) ^
                                   (static_cast<u64>(bucket) * 0x9e3779b97f4a7c15ULL));
    };
    const auto get_or_add_group = [&](u8 bucket, const GPUMesh* gpu,
                                      sim::EntityId first_entity) -> GroupData& {
        size_t mask = group_map_.size() - 1;
        size_t pos = hash_key(gpu, bucket) & mask;
        while (group_map_[pos].gen == group_map_gen_) {
            if (group_map_[pos].key == gpu && group_map_[pos].bucket == bucket) {
                GroupData& existing = group_pool_[group_map_[pos].group_index];
                if (first_entity < existing.first_entity) existing.first_entity = first_entity;
                return existing;
            }
            pos = (pos + 1) & mask;
        }
        if ((static_cast<size_t>(used_groups) + 1) * 2 > group_map_.size()) {
            const size_t new_size = group_map_.size() * 2;
            group_map_.assign(new_size, GroupMapSlot{});
            group_map_gen_ = 1;
            mask = new_size - 1;
            for (u8 b = 0; b < 4; ++b) {
                for (u32 idx : bucket_groups_[b]) {
                    const GPUMesh* k = group_pool_[idx].mesh;
                    size_t p = hash_key(k, b) & mask;
                    while (group_map_[p].gen == group_map_gen_) p = (p + 1) & mask;
                    group_map_[p] = {k, idx, group_map_gen_, b};
                }
            }
            pos = hash_key(gpu, bucket) & mask;
            while (group_map_[pos].gen == group_map_gen_) pos = (pos + 1) & mask;
        }
        const u32 idx = used_groups++;
        if (idx == group_pool_.size()) group_pool_.emplace_back();
        GroupData& gd = group_pool_[idx];
        gd.mesh = gpu;
        gd.instances.clear();
        gd.bones.clear();
        gd.bones_per_instance = 0;
        gd.first_entity = first_entity;
        bucket_groups_[bucket].push_back(idx);
        group_map_[pos] = {gpu, idx, group_map_gen_, bucket};
        return gd;
    };

    // Precompute per-army colours and team_color_lookup rows once per frame.
    const f32 default_color_lookup = team_color_lookup(nullptr, game_colors_);
    army_lut_.clear();
    if (cur) {
        const auto& armies = cur->armies;
        army_lut_.resize(armies.size());
        for (size_t i = 0; i < armies.size(); ++i) {
            const sim::ArmyRecord& brain = armies[i];
            ArmyVisual& av = army_lut_[i];
            if (brain.has_color) {
                av.r = brain.r / 255.0f;
                av.g = brain.g / 255.0f;
                av.b = brain.b / 255.0f;
            } else if (i < 8) {
                av.r = ARMY_COLORS[i][0];
                av.g = ARMY_COLORS[i][1];
                av.b = ARMY_COLORS[i][2];
            } else {
                av.r = av.g = av.b = 0.7f;
            }
            av.color_lookup = team_color_lookup(&brain, game_colors_);
        }
    }

    // The eye and view direction, for each mesh's LOD metric.
    sim::Vector3 eye;
    sim::Vector3 forward;
    if (camera) {
        camera->eye_position(eye.x, eye.y, eye.z);
        const std::array<f32, 3> d = camera->direction();
        forward = {d[0], d[1], d[2]};
    }
    const u64 mesh_lod_epoch = mesh_cache.lod_epoch();
    // Dynamic entities + remembered ghosts (stationary props are emitted via
    // StaticPropGrid below without touching reaches_ or births_).
    const auto draw_dynamic = [&](const sim::EntityRecord& entity) {
        // Kept while the entity has no mesh too: the LOD it last drew stands
        // in while the textures of the mesh it's given next load.
        CachedReach& cached = reaches_.at(entity.id);
        // Any other entity draws once it has a mesh (M211k): a shield, its
        // depth fill and its impacts, script entities given one by SetMesh.
        const bool script_mesh = !entity.is_unit && !entity.is_prop && !entity.is_projectile;
        if (script_mesh && entity.mesh_override.empty()) return;
        // A mesh no LOD of which takes the metric shows nothing
        // (Mesh::ComputeLOD).
        if (cached.reach < 0.0f || cached.mesh_changes != entity.mesh_changes ||
            cached.blueprint_id != entity.blueprint_id ||
            cached.mesh_override != entity.mesh_override) {
            f32 r =
                entity.mesh_override.empty() ? 0.0f : mesh_cache.lod_reach(entity.mesh_override, L);
            if (r <= 0.0f && !script_mesh && !entity.blueprint_id.empty()) {
                r = mesh_cache.lod_reach(entity.blueprint_id, L);
            }
            if (cached.blueprint_id != entity.blueprint_id) {
                cached.last_drawn = nullptr;
            }
            cached.mesh_changes = entity.mesh_changes;
            cached.reach = r;
            cached.blueprint_id = entity.blueprint_id;
            cached.mesh_override = entity.mesh_override;
            cached.override_lods = nullptr;
            cached.bp_lods = nullptr;
            cached.override_resolved = false;
            cached.bp_resolved = false;
            cached.lod_epoch = 0;
            // Seen or not, as UserEntity::CreateMeshInstance loads it.
            if (tex_cache) {
                prefetch(entity.mesh_override, mesh_cache, *tex_cache, L);
                if (!script_mesh) {
                    prefetch(entity.blueprint_id, mesh_cache, *tex_cache, L);
                }
            }
        }
        // At a fixed metric, first, before anything else is looked up
        if (lod_metric && cached.reach < *lod_metric) {
            return;
        }
        // Outside the playable rect when the scripts last synced it.
        if (playable_rect_ && playable_rect_->hides(entity.id)) return;
        // What its script hides from the player (SetVizTo...('Never')).
        if (recon_ ? recon_->viz_never(entity) : entity.viz_to(0) == sim::VizMode::NEVER) return;

        // The entity's mesh instance, made when it appeared or changed mesh
        // (whether or not it is in view): its blueprint never changes, its
        // override's changes are counted.
        u32 birth = 0;
        if (!lod_metric) {
            u32 fallback = now;
            if (entity.is_prop) {
                if (const auto sb = find_static_prop_birth(entity.id, entity.mesh_changes)) {
                    fallback = *sb;
                }
            }
            birth = births_.tick(entity.id, entity.mesh_changes, fallback);
        }

        // What the player's intel doesn't show, it doesn't draw (M215a).
        const Sight sight = recon_ ? recon_->sight(entity) : Sight::Seen;
        if (!shows_mesh(sight)) return;
        const bool remembered = sight == Sight::Remembered;

        const sim::Vector3 pos = view.position(entity);
        // Another army's shield or script entity shows where the player's
        // army sees (shield.lua's SetVizToEnemies('Intel'), a script
        // entity's default; UserEntity::UpdateVisibility's CanSeePoint).
        if (script_mesh && recon_ && !recon_->sees_at(view, entity.army, pos.x, pos.z)) return;

        // Moho's LOD metric: the view's width at the entity's depth. Past its
        // mesh's last cutoff nothing draws; a unit without a mesh, its cube.
        f32 metric = lod_metric.value_or(0.0f);
        if (camera && !lod_metric) {
            metric = renderer::lod_metric(pos, eye, forward, camera->fov()) * lod_metric_scale_;
            if (cached.reach > 0.0f && cached.reach < metric) {
                return;
            }
        }

        // Try mesh lookup (mesh_override from SetMesh takes priority). An
        // override is a mesh blueprint (a wreck, build or enhancement mesh),
        // which has no scale of its own: the entity's blueprint gives it.
        if (cached.lod_epoch != mesh_lod_epoch || (!cached.lod_had_lua && L != nullptr)) {
            if (cached.lod_epoch != 0 && cached.lod_epoch != mesh_lod_epoch) {
                cached.last_drawn = nullptr;
            }
            cached.override_lods = nullptr;
            cached.bp_lods = nullptr;
            cached.override_scale = 0.0f;
            cached.override_resolved = false;
            cached.bp_resolved = false;
            cached.lod_epoch = mesh_lod_epoch;
            cached.lod_had_lua = L != nullptr;
        }
        const GPUMesh* gpu = nullptr;
        f32 mesh_scale = 0.0f;
        if (!entity.mesh_override.empty()) {
            if (!cached.override_resolved) {
                cached.override_lods = mesh_cache.get_or_load_lod_set(entity.mesh_override, L);
                // A shield or script entity has no blueprint: its draw scale
                // alone (M211k)
                cached.override_scale = (cached.override_lods && !script_mesh)
                                            ? mesh_cache.blueprint_scale(entity.blueprint_id, L)
                                            : 1.0f;
                cached.override_resolved = true;
            }
            if (cached.override_lods) {
                gpu = lod_at(*cached.override_lods, metric);
                if (gpu) mesh_scale = cached.override_scale;
            }
        }
        if (!gpu && !script_mesh && !entity.blueprint_id.empty()) {
            if (!cached.bp_resolved) {
                cached.bp_lods = mesh_cache.get_or_load_lod_set(entity.blueprint_id, L);
                cached.bp_resolved = true;
            }
            if (cached.bp_lods) {
                gpu = lod_at(*cached.bp_lods, metric);
                if (gpu) mesh_scale = gpu->uniform_scale;
            }
        }
        // Frustum cull using the real scaled mesh bounds when available (so large
        // units, long ships, tall experimentals, and battleship wrecks never clip
        // early at the screen edge), falling back to footprint/scale without a mesh.
        if (frustum) {
            const f32 ent_scale = std::max(
                {std::abs(entity.scale_x), std::abs(entity.scale_y), std::abs(entity.scale_z)});
            f32 bound_radius = 5.0f;
            if (entity.is_unit) {
                bound_radius = std::max(
                    {entity.footprint_size_x * 1.5f, entity.footprint_size_z * 1.5f, 5.0f});
            } else if (entity.is_prop) {
                bound_radius = std::max(ent_scale * 2.0f, 2.0f);
            } else if (script_mesh) {
                bound_radius = ent_scale + 5.0f;
            }
            if (gpu) {
                const f32 mesh_r = gpu->local_bound_radius() * std::abs(mesh_scale) * ent_scale;
                bound_radius = std::max(bound_radius, mesh_r);
            }
            if (!frustum->is_sphere_visible(pos.x, pos.y, pos.z, bound_radius)) {
                return;
            }
        }
        if (gpu && tex_cache && !textures_ready(*gpu, *tex_cache)) {
            if (!cached.last_drawn) {
                return;
            }
            gpu = cached.last_drawn;
            mesh_scale = cached.last_drawn_scale;
        }
        if (gpu) {
            cached.last_drawn = gpu;
            cached.last_drawn_scale = mesh_scale;
        }

        // Resolve army colour via precomputed per-army LUT.
        const bool valid_army =
            entity.army >= 0 && static_cast<size_t>(entity.army) < army_lut_.size();
        f32 r = 1.0f;
        f32 g = 1.0f;
        f32 b = 1.0f;
        if (entity.is_unit && valid_army) {
            const ArmyVisual& av = army_lut_[static_cast<size_t>(entity.army)];
            r = av.r;
            g = av.g;
            b = av.b;
        }

        if (gpu) {
            MeshInstance inst{};
            f32 sx = entity.scale_x * mesh_scale;
            f32 sy = entity.scale_y * mesh_scale;
            f32 sz = entity.scale_z * mesh_scale;
            build_model_matrix(inst.model, pos, view.orientation(entity), sx, sy, sz);
            // A wreck has no team colour: a negative red tells the mesh
            // shaders to crumple it and draw it as FA's WreckagePS does.
            const bool wreck = entity.is_wreckage || gpu->wreckage;
            if (wreck) {
                r = -1.0f;
                g = 0.0f;
                b = 0.0f;
            }
            // A prop has no team mask: a negative green tells mesh.frag,
            // which then tints its albedo by white (FA's NormalMappedAlpha).
            else if (entity.is_prop) {
                g = -1.0f;
            }
            inst.r = r;
            inst.g = g;
            inst.b = b;
            inst.a = 1.0f;
            inst.color_lookup = valid_army
                                    ? army_lut_[static_cast<size_t>(entity.army)].color_lookup
                                    : default_color_lookup;
            inst.shader_time = std::fmod(static_cast<f32>(birth), kShaderTimeWrap);
            // The technique's parameter, which UserEntity copies at each
            // sync: the fraction complete (a remembered structure's, when
            // it was last seen), or a shield's health (M211k).
            if (mesh_parameter(gpu->technique) == MeshParameter::FractionHealth)
                inst.parameter =
                    entity.max_health > 0.0f ? entity.health / entity.max_health : 1.0f;
            else
                inst.parameter = remembered
                                     ? recon_->frozen_fraction(entity.id, entity.fraction_complete)
                                     : entity.fraction_complete;
            if (gpu->scrolling) {
                const sim::Scroll scroll = view.scroll(entity);
                inst.scroll_u = scroll.u;
                inst.scroll_v = scroll.v;
            }

            // Only a unit is reflected: Moho clears the flag for every other
            // entity's mesh instance, and a wreck is a prop; a remembered
            // structure is its recon blip's.
            const bool reflected = entity.is_unit && !entity.is_wreckage && !remembered;
            const u8 bucket = static_cast<u8>((is_blended_technique(gpu->technique) ? 2 : 0) +
                                              (reflected ? 1 : 0));
            GroupData& gd = get_or_add_group(bucket, gpu, entity.id);
            gd.instances.push_back(inst);

            // Track bone data for this instance (a prop has a pose only when
            // TryCopyPose gave it its unit's)
            if (entity.is_unit || entity.bone_count > 0) {
                const std::vector<sim::BoneMatrix>* frozen =
                    remembered ? recon_->frozen_pose(entity.id) : nullptr;
                u32 bc = remembered ? (frozen ? static_cast<u32>(frozen->size()) : 0u)
                                    : entity.bone_count;
                if (entity.hidden_bones != 0) {
                    const u32 min_hidden =
                        64u - static_cast<u32>(std::countl_zero(entity.hidden_bones));
                    bc =
                        std::max(bc, std::max(static_cast<u32>(entity.skeleton_bones), min_hidden));
                }
                if (bc > MAX_BONES_PER_UNIT) bc = MAX_BONES_PER_UNIT;
                gd.bones.push_back({remembered ? nullptr : &entity, bc, entity.hidden_bones, frozen,
                                    remembered, false});
                gd.bones_per_instance = std::max(gd.bones_per_instance, bc);
            } else {
                gd.bones.push_back({});
            }

            mesh_count++;
        } else if (entity.is_unit && !lod_metric) {
            // FA draws nothing for an entity without a mesh: projectiles that
            // only carry effects (NullShell, the ACU's warp-in) and markers.
            // A unit without one is a gap worth seeing, so it stands in as a
            // cube in its army's colour.
            const f32 a = (entity.fraction_complete < 1.0f) ? 0.4f : 1.0f;
            cube_scratch_.push_back({pos.x, pos.y, pos.z, 2.0f, r, g, b, a});
        }
    };
    if (cur) {
        for (const sim::EntityRecord& entity : cur->entities) draw_dynamic(entity);
    }
    if (recon_) {
        for (const sim::EntityRecord& ghost : recon_->ghosts()) draw_dynamic(ghost);
    }

    // Dynamic entities gone since the last update take their mesh instances with them.
    births_.finish();
    reaches_.finish();
    if (!lod_metric) {
        last_dynamic_birth_serial_ = cur ? cur->serial : 0;
        last_dynamic_had_lua_ = L != nullptr;
        last_dynamic_tex_cache_ = tex_cache;
        last_recon_ghost_count_ = recon_ghost_count;
    }

    // Stationary props: tile-culled via 64x64 StaticPropGrid, skipping tombstoned
    // props without touching reaches_ or births_.
    if (cur && cur->static_props && !static_prop_grid_.non_empty.empty()) {
        const auto& props = cur->static_props->entities;
        const bool has_tombstones = !cur->static_prop_tombstones.empty();
        for (u32 tid : static_prop_grid_.non_empty) {
            const StaticPropTile& tile = static_prop_grid_.tiles[tid];
            if (frustum && !frustum->is_box_visible(tile.cull_min, tile.cull_max)) continue;
            if (lod_metric && tile.max_reach < *lod_metric) continue;
            if (!lod_metric && camera && tile.max_reach > 0.0f && std::isfinite(tile.max_reach) &&
                tile_min_lod_metric(tile.pos_min, tile.pos_max, eye, forward, camera->fov()) *
                        lod_metric_scale_ >
                    tile.max_reach) {
                continue;
            }
            ++last_static_tiles_visited_;
            for (u32 idx : tile.indices) {
                const sim::EntityRecord& entity = props[idx];
                if (has_tombstones && cur->is_static_prop_tombstoned(entity.id)) continue;
                StaticPropEntry& entry = static_prop_grid_.entries[idx];
                if (entry.hidden_by_playable) continue;
                if (lod_metric && entry.reach < *lod_metric) continue;
                if (recon_ ? recon_->viz_never(entity) : entity.viz_to(0) == sim::VizMode::NEVER)
                    continue;
                if (recon_ && !shows_mesh(recon_->sight(entity))) continue;

                ++last_static_props_evaluated_;
                const sim::Vector3& pos = entity.position;
                if (frustum && !frustum->is_sphere_visible(pos.x, pos.y, pos.z, entry.bound_radius))
                    continue;

                f32 metric = lod_metric.value_or(0.0f);
                if (camera && !lod_metric) {
                    metric =
                        renderer::lod_metric(pos, eye, forward, camera->fov()) * lod_metric_scale_;
                    if (entry.reach > 0.0f && entry.reach < metric) continue;
                }

                const GPUMesh* gpu = nullptr;
                f32 mesh_scale = 0.0f;
                if (!entity.mesh_override.empty()) {
                    if (!entry.override_resolved) {
                        entry.override_lods =
                            mesh_cache.get_or_load_lod_set(entity.mesh_override, L);
                        entry.override_scale =
                            entry.override_lods ? mesh_cache.blueprint_scale(entity.blueprint_id, L)
                                                : 0.0f;
                        entry.override_resolved = true;
                    }
                    if (entry.override_lods) {
                        gpu = lod_at(*entry.override_lods, metric);
                        if (gpu) mesh_scale = entry.override_scale;
                    }
                }
                if (!gpu && !entity.blueprint_id.empty()) {
                    if (!entry.bp_resolved) {
                        entry.bp_lods = mesh_cache.get_or_load_lod_set(entity.blueprint_id, L);
                        entry.bp_resolved = true;
                    }
                    if (entry.bp_lods) {
                        gpu = lod_at(*entry.bp_lods, metric);
                        if (gpu) mesh_scale = gpu->uniform_scale;
                    }
                }
                if (!gpu) continue;
                if (tex_cache && !textures_ready(*gpu, *tex_cache)) {
                    if (!entry.last_drawn) continue;
                    gpu = entry.last_drawn;
                    mesh_scale = entry.last_drawn_scale;
                } else {
                    entry.last_drawn = gpu;
                    entry.last_drawn_scale = mesh_scale;
                }

                const bool valid_army =
                    entity.army >= 0 && static_cast<size_t>(entity.army) < army_lut_.size();
                const f32 color_lookup =
                    valid_army ? army_lut_[static_cast<size_t>(entity.army)].color_lookup
                               : default_color_lookup;
                const u32 birth =
                    lod_metric ? 0 : (entry.birth_tick != kUnborn ? entry.birth_tick : now);
                const bool cacheable = !gpu->scrolling;

                const u8 bucket = static_cast<u8>(is_blended_technique(gpu->technique) ? 2 : 0);
                GroupData& gd = get_or_add_group(bucket, gpu, entity.id);
                if (cacheable && entry.cached_valid && entry.cached_gpu == gpu &&
                    entry.cached_scale == mesh_scale && entry.cached_color_lookup == color_lookup &&
                    entry.cached_birth == birth) {
                    gd.instances.push_back(entry.cached_inst);
                    ++static_prop_inst_hits_;
                } else {
                    MeshInstance inst{};
                    const f32 sx = entity.scale_x * mesh_scale;
                    const f32 sy = entity.scale_y * mesh_scale;
                    const f32 sz = entity.scale_z * mesh_scale;
                    build_model_matrix(inst.model, pos, entity.orientation, sx, sy, sz);
                    const bool wreck = entity.is_wreckage || gpu->wreckage;
                    if (wreck) {
                        inst.r = -1.0f;
                        inst.g = 0.0f;
                        inst.b = 0.0f;
                    } else {
                        inst.r = 1.0f;
                        inst.g = -1.0f;
                        inst.b = 1.0f;
                    }
                    inst.a = 1.0f;
                    inst.color_lookup = color_lookup;
                    inst.shader_time = std::fmod(static_cast<f32>(birth), kShaderTimeWrap);
                    if (mesh_parameter(gpu->technique) == MeshParameter::FractionHealth) {
                        inst.parameter =
                            entity.max_health > 0.0f ? entity.health / entity.max_health : 1.0f;
                    } else {
                        inst.parameter = entity.fraction_complete;
                    }
                    if (gpu->scrolling) {
                        const sim::Scroll scroll = view.scroll(entity);
                        inst.scroll_u = scroll.u;
                        inst.scroll_v = scroll.v;
                    }
                    if (cacheable) {
                        entry.cached_inst = inst;
                        entry.cached_gpu = gpu;
                        entry.cached_scale = mesh_scale;
                        entry.cached_color_lookup = color_lookup;
                        entry.cached_birth = birth;
                        entry.cached_valid = true;
                    }
                    gd.instances.push_back(inst);
                    ++static_prop_inst_misses_;
                }

                if (entity.bone_count > 0) {
                    u32 bc = entity.bone_count;
                    if (entity.hidden_bones != 0) {
                        const u32 min_hidden =
                            64u - static_cast<u32>(std::countl_zero(entity.hidden_bones));
                        bc = std::max(
                            bc, std::max(static_cast<u32>(entity.skeleton_bones), min_hidden));
                    }
                    if (bc > MAX_BONES_PER_UNIT) bc = MAX_BONES_PER_UNIT;
                    gd.bones.push_back({&entity, bc, entity.hidden_bones, nullptr, false, true});
                    gd.bones_per_instance = std::max(gd.bones_per_instance, bc);
                } else {
                    gd.bones.push_back({});
                }
                mesh_count++;
            }
        }
    }

    // The slot's buffers grow to hold the frame: its cubes, its mesh
    // instances and the build ghost's, and its groups' bones. What a buffer
    // can't hold (past its limit, or with no memory to grow) goes undrawn.
    u64 bone_need = 0;
    for (u32 i = 0; i < used_groups; ++i) {
        const GroupData& gd = group_pool_[i];
        bone_need += u64{gd.bones_per_instance} * gd.instances.size();
    }
    reserve(cubes_[fi_], static_cast<u32>(cube_scratch_.size()), sizeof(CubeInstance),
            VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, kMaxInstances);
    reserve(meshes_[fi_], mesh_count + ghost_slots_, sizeof(MeshInstance),
            VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, kMaxInstances);
    const u32 bone_capacity = bones_[fi_].capacity;
    reserve(bones_[fi_],
            static_cast<u32>(std::min<u64>(bone_need, std::numeric_limits<u32>::max())),
            sizeof(f32) * 16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, kMaxBones);
    if (bones_[fi_].capacity != bone_capacity) ++bone_generation_[fi_];

    cube_instance_count_ = std::min(static_cast<u32>(cube_scratch_.size()), cubes_[fi_].capacity);
    if (cube_instance_count_ > 0) {
        std::memcpy(cubes_[fi_].mapped, cube_scratch_.data(),
                    cube_instance_count_ * sizeof(CubeInstance));
    }
    auto* mesh_instances = static_cast<MeshInstance*>(meshes_[fi_].mapped);
    auto* bone_data = static_cast<f32*>(bones_[fi_].mapped);

    // Flatten mesh groups into contiguous instance buffer + bone SSBO
    u32 offset = 0;
    u32 bone_offset = 0; // in mat4 units (each mat4 = 16 floats)
    static_assert(sizeof(sim::BoneMatrix) == sizeof(f32) * 16, "BoneMatrix is 16 floats");
    static constexpr std::array<f32, MAX_BONES_PER_UNIT * 16> kIdentityBones = [] {
        std::array<f32, MAX_BONES_PER_UNIT * 16> out{};
        for (u32 b = 0; b < MAX_BONES_PER_UNIT; ++b) {
            out[static_cast<size_t>(b) * 16 + 0] = 1.0f;
            out[static_cast<size_t>(b) * 16 + 5] = 1.0f;
            out[static_cast<size_t>(b) * 16 + 10] = 1.0f;
            out[static_cast<size_t>(b) * 16 + 15] = 1.0f;
        }
        return out;
    }();
    // A hidden bone's skinning matrix (column-major): nothing but y -1000.
    static constexpr f32 kHiddenBone[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, -1000, 0, 1};
    const u32 max_bone_entries = bones_[fi_].capacity;
    const u32 max_instances = meshes_[fi_].capacity;

    const sim::WorldSnapshot* const prev = view.prev();
    const f32 alpha = view.alpha();
    const bool fast_prev = cur && prev && prev->serial != 0 &&
                           cur->previous_serial == prev->serial &&
                           cur->previous.size() == cur->entities.size() && !cur->entities.empty();
    const sim::EntityRecord* const cur_first = fast_prev ? cur->entities.data() : nullptr;
    const sim::EntityRecord* const cur_last =
        fast_prev ? cur_first + cur->entities.size() : nullptr;
    const std::less<const sim::EntityRecord*> ptr_before;

    const auto resolve_prev = [&](const sim::EntityRecord& e) -> const sim::EntityRecord* {
        if (!prev) return nullptr;
        if (fast_prev && !ptr_before(&e, cur_first) && ptr_before(&e, cur_last)) {
            const u32 j = cur->previous[static_cast<size_t>(&e - cur_first)];
            if (j == sim::WorldSnapshot::kNoPrevious) return nullptr;
            if ((j & sim::WorldSnapshot::kPrevInStaticBit) != 0) {
                const u32 idx = j & ~sim::WorldSnapshot::kPrevInStaticBit;
                if (prev->static_props && idx < prev->static_props->entities.size() &&
                    prev->static_props->entities[idx].id == e.id &&
                    !prev->is_static_prop_tombstoned(e.id)) {
                    return &prev->static_props->entities[idx];
                }
            } else if (j < prev->entities.size() && prev->entities[j].id == e.id) {
                return &prev->entities[j];
            }
        }
        const sim::EntityRecord* from = prev->find(e.id);
        if (from && from->snap_serial != e.snap_serial) from = nullptr;
        return from;
    };

    mesh_groups_.clear();
    mesh_groups_.reserve(used_groups);
    for (size_t fading = 0; fading < 2; ++fading) {
        for (size_t reflected = 0; reflected < 2; ++reflected) {
            auto& slots = bucket_groups_[fading * 2 + reflected];
            // Equal SortOrder groups follow entity order, independent of GPU addresses.
            if (!std::is_sorted(slots.begin(), slots.end(), [&](u32 a, u32 b) {
                    return group_pool_[a].first_entity < group_pool_[b].first_entity;
                })) {
                std::sort(slots.begin(), slots.end(), [&](u32 a, u32 b) {
                    return group_pool_[a].first_entity < group_pool_[b].first_entity;
                });
            }
            for (u32 slot_idx : slots) {
                const GroupData& gd = group_pool_[slot_idx];
                const GPUMesh* gpu = gd.mesh;
                const u32 count =
                    std::min(static_cast<u32>(gd.instances.size()), max_instances - offset);
                if (count > 0) {
                    std::memcpy(mesh_instances + offset, gd.instances.data(),
                                count * sizeof(MeshInstance));
                }

                MeshDrawGroup group;
                group.mesh = gpu;
                group.instance_offset = offset;
                group.instance_count = count;
                group.fading = fading == 1;
                group.reflected = reflected == 1;

                // Each instance gets the most bones any in the group has
                // (all instances in a group share the same blueprint/mesh)
                const u32 group_bones = gd.bones_per_instance;

                // Write bone matrices to SSBO directly without per-entity lookup or vector copy.
                group.bone_base_offset = bone_offset;
                group.bones_per_instance = group_bones;

                if (bone_data && group_bones > 0 && bone_offset < max_bone_entries) {
                    const u32 max_for_bones = (max_bone_entries - bone_offset) / group_bones;
                    const u32 safe_count = std::min(count, max_for_bones);
                    for (u32 i = 0; i < safe_count; ++i) {
                        f32* const dst =
                            bone_data + static_cast<size_t>(bone_offset + i * group_bones) * 16;
                        const InstanceBones& ib = gd.bones[i];
                        u32 bc = 0;
                        if (ib.frozen) {
                            bc = std::min(static_cast<u32>(ib.frozen->size()), group_bones);
                            if (bc > 0) {
                                std::memcpy(dst, ib.frozen->data(),
                                            static_cast<size_t>(bc) * sizeof(sim::BoneMatrix));
                            }
                        } else if (!ib.remembered && ib.entity && cur &&
                                   ib.entity->bone_count > 0) {
                            const auto to = cur->bones_of(*ib.entity);
                            bc = std::min(static_cast<u32>(to.size()), group_bones);
                            if (bc > 0) {
                                const sim::EntityRecord* from_rec =
                                    ib.is_static_prop ? nullptr : resolve_prev(*ib.entity);
                                const bool same_pose =
                                    from_rec && from_rec->pose_version != 0 &&
                                    from_rec->pose_version == ib.entity->pose_version;
                                const bool blend = !same_pose && from_rec &&
                                                   from_rec->bone_count == ib.entity->bone_count;
                                const size_t bytes =
                                    static_cast<size_t>(bc) * sizeof(sim::BoneMatrix);
                                if (!blend) {
                                    std::memcpy(dst, to.data(), bytes);
                                } else {
                                    const auto from = prev->bones_of(*from_rec);
                                    if (alpha == 0.0f) {
                                        std::memcpy(dst, from.data(), bytes);
                                    } else if (alpha == 1.0f ||
                                               std::memcmp(from.data(), to.data(), bytes) == 0) {
                                        std::memcpy(dst, to.data(), bytes);
                                    } else {
                                        for (u32 b = 0; b < bc; ++b) {
                                            const f32* const f = from[b].data();
                                            const f32* const t = to[b].data();
                                            f32* const d = dst + static_cast<size_t>(b) * 16;
                                            for (u32 k = 0; k < 16; ++k) {
                                                d[k] = f[k] + (t[k] - f[k]) * alpha;
                                            }
                                        }
                                    }
                                }
                            }
                        }
                        // Fill remaining with identity in one contiguous copy
                        if (bc < group_bones) {
                            std::memcpy(dst + static_cast<size_t>(bc) * 16, kIdentityBones.data(),
                                        static_cast<size_t>(group_bones - bc) *
                                            sizeof(sim::BoneMatrix));
                        }
                        // A hidden bone is parked as Moho's HardwareMeshBatch
                        // parks it: no rotation or scale, far below the world
                        // (kHiddenBoneDepth), so its geometry, and its shadow,
                        // collapse out of sight (M211h).
                        u64 mask = ib.hidden;
                        if (group_bones < 64) {
                            mask &= (u64{1} << group_bones) - 1u;
                        }
                        while (mask != 0) {
                            const u32 b = static_cast<u32>(std::countr_zero(mask));
                            std::memcpy(dst + static_cast<size_t>(b) * 16, kHiddenBone,
                                        sizeof(f32) * 16);
                            mask &= mask - 1u;
                        }
                    }
                    bone_offset += safe_count * group_bones;
                }

                bind_mesh_textures(group, tex_cache);
                mesh_groups_.push_back(std::move(group));

                offset += count;
            }
        }
    }
    mesh_instance_total_ = offset;
    // Moho draws its mesh batches by their blueprint's SortOrder, smallest
    // first (MeshBatchKeyLess; M211k): a shield's impacts (500), its fill
    // (999), then the shield (1000). Within equal SortOrder, opaque groups are
    // state-sorted by (technique, albedo, specteam, normal) to minimize pipeline
    // and descriptor binds while keeping blended groups strictly after opaque
    // in stable entity order.
    std::stable_sort(mesh_groups_.begin(), mesh_groups_.end(), state_sorts_before);
    rebuild_stage_buckets();
}

bool UnitRenderer::inject_ghost(const GPUMesh* mesh, f32 x, f32 y, f32 z, f32 r, f32 g, f32 b,
                                TextureCache* tex_cache, f32 heading) {
    if (!mesh || !meshes_[fi_].mapped) return false;
    if (tex_cache && !textures_ready(*mesh, *tex_cache)) {
        return false;
    }

    const u32 total = mesh_instance_total_;
    if (total >= meshes_[fi_].capacity) return false;

    auto* instances = static_cast<MeshInstance*>(meshes_[fi_].mapped);
    auto& inst = instances[total];

    const f32 s = mesh->uniform_scale;
    build_model_matrix(inst.model, {x, y, z},
                       {0.0f, std::sin(heading * 0.5f), 0.0f, std::cos(heading * 0.5f)}, s, s, s);
    inst.r = r;
    inst.g = g;
    inst.b = b;
    inst.a = 1.0f;
    inst.color_lookup = team_color_lookup(nullptr, game_colors_);
    inst.shader_time = 0.0f;
    inst.parameter = 1.0f;
    inst.scroll_u = 0.0f;
    inst.scroll_v = 0.0f;

    // Find existing group for this mesh or create new one
    MeshDrawGroup* target = nullptr;
    for (auto& grp : mesh_groups_) {
        if (grp.mesh == mesh && grp.ghost && grp.instance_offset + grp.instance_count == total) {
            target = &grp;
            break;
        }
    }

    if (target) {
        target->instance_count++;
    } else {
        MeshDrawGroup grp;
        grp.mesh = mesh;
        // The ghost is a UI world mesh, made reflected like any mesh
        // instance no entity made (M213b).
        grp.reflected = true;
        grp.instance_offset = total;
        grp.instance_count = 1;
        grp.ghost = true;
        grp.bone_base_offset = 0;
        grp.bones_per_instance = 0;

        bind_mesh_textures(grp, tex_cache);

        // Moho's build preview is a MeshRenderer instance, batched by its
        // SortOrder with the rest (CBuildDragPreview::CreateBuildPreviewMeshInstance).
        mesh_groups_.insert(
            std::upper_bound(mesh_groups_.begin(), mesh_groups_.end(), grp, sorts_before),
            std::move(grp));
        rebuild_stage_buckets();
    }
    ++mesh_instance_total_;

    return true;
}

void UnitRenderer::bind_mesh_textures(MeshDrawGroup& grp, TextureCache* tex_cache) const {
    if (!tex_cache) {
        return;
    }
    const GPUMesh& mesh = *grp.mesh;
    if (mesh.cached_descriptors_ready && mesh.cached_tex_cache == tex_cache &&
        mesh.cached_tex_epoch == texture_epoch_) {
        grp.texture_ds = mesh.cached_texture_ds;
        grp.specteam_ds = mesh.cached_specteam_ds;
        grp.normal_ds = mesh.cached_normal_ds;
        grp.lookup_ds = mesh.cached_lookup_ds;
        grp.secondary_ds = mesh.cached_secondary_ds;
        return;
    }
    TextureCache& tex = *tex_cache;
    grp.texture_ds = texture_set(mesh.texture_path, tex.fallback_descriptor(), tex);
    grp.specteam_ds = texture_set(mesh.specteam_path, tex.specteam_fallback_descriptor(), tex);
    grp.normal_ds = texture_set(mesh.normal_path, tex.normal_fallback_descriptor(), tex);
    grp.lookup_ds = texture_set(mesh.lookup_path, tex.specteam_fallback_descriptor(), tex);
    grp.secondary_ds = texture_set(mesh.secondary_path, tex.specteam_fallback_descriptor(), tex);
    if (mesh.cached_textures_ready && mesh.cached_tex_cache == tex_cache &&
        mesh.cached_tex_epoch == texture_epoch_ && !tex.loading()) {
        mesh.cached_texture_ds = grp.texture_ds;
        mesh.cached_specteam_ds = grp.specteam_ds;
        mesh.cached_normal_ds = grp.normal_ds;
        mesh.cached_lookup_ds = grp.lookup_ds;
        mesh.cached_secondary_ds = grp.secondary_ds;
        mesh.cached_descriptors_ready = true;
    }
}

bool UnitRenderer::inject_mesh(const GPUMesh* mesh, const MeshInstance& instance,
                               TextureCache* tex_cache) {
    if (!mesh || !meshes_[fi_].mapped) return false;
    if (tex_cache && !textures_ready(*mesh, *tex_cache)) {
        return false;
    }
    const u32 total = mesh_instance_total_;
    if (total >= meshes_[fi_].capacity) return false;
    static_cast<MeshInstance*>(meshes_[fi_].mapped)[total] = instance;
    if (!mesh_groups_.empty()) {
        MeshDrawGroup& last = mesh_groups_.back();
        if (last.mesh == mesh && !last.ghost &&
            last.instance_offset + last.instance_count == total) {
            ++last.instance_count;
            ++mesh_instance_total_;
            return true;
        }
    }
    MeshDrawGroup grp;
    grp.mesh = mesh;
    // A UI world mesh is made reflected, as every mesh instance no entity
    // made is (M213b); not an order mark, which tests no depth and would
    // show through the reflected world, nor the map's border, whose
    // technique has no reflection stage.
    grp.reflected =
        !is_feedback_technique(mesh->technique) && mesh->technique != MeshTechnique::MapImager;
    grp.fading = is_blended_technique(mesh->technique);
    grp.instance_offset = total;
    grp.instance_count = 1;
    bind_mesh_textures(grp, tex_cache);
    mesh_groups_.push_back(std::move(grp));
    classify_group_stages(static_cast<u32>(mesh_groups_.size() - 1));
    ++mesh_instance_total_;
    return true;
}

void UnitRenderer::destroy(VkDevice device, VmaAllocator allocator) {
    auto safe_destroy = [&](AllocatedBuffer& buf) {
        if (buf.buffer)
            vmaDestroyBuffer(allocator, buf.buffer, buf.allocation);
        buf = {};
    };

    safe_destroy(cube_verts_);
    safe_destroy(cube_indices_);
    allocator_ = allocator;
    for (u32 i = 0; i < FRAMES_IN_FLIGHT; i++) {
        release(cubes_[i]);
        release(meshes_[i]);
        release(bones_[i]);
    }
    allocator_ = VK_NULL_HANDLE;
    cube_instance_count_ = 0;
    mesh_groups_.clear();
    for (auto& bucket : stage_groups_) bucket.clear();
    has_map_imager_ = false;
    mesh_instance_total_ = 0;
    group_pool_.clear();
    group_map_.clear();
    for (auto& bucket : bucket_groups_) bucket.clear();
    group_map_gen_ = 0;
    army_lut_.clear();
    reaches_.clear(); // the next map's entities
    // Preserve births_ and static_prop_births_ across clear_scene()/build_scene()
    // lighting/terrain rebuilds on the same live sim (births_.finish() and
    // sync_static_prop_grid()'s `now < last_static_tick_` clear stale entries on
    // a new game).
    static_prop_grid_.clear();
    last_playable_rect_ = nullptr;
    last_playable_rect_gen_ = ~0ull;
    last_recon_focus_ = -2;
    last_recon_ghost_count_ = 0;
    last_dynamic_birth_serial_ = 0;
    last_dynamic_tex_cache_ = nullptr;
    last_dynamic_had_lua_ = false;
    last_static_tiles_visited_ = 0;
    last_static_props_evaluated_ = 0;
}

void UnitRenderer::dump(std::ostream& out) const {
    auto fnv = [](const std::string& text) {
        u64 h = 1469598103934665603ULL;
        for (unsigned char c : text) {
            h ^= c;
            h *= 1099511628211ULL;
        }
        return h;
    };
    std::vector<std::string> lines;
    const auto* meshes = static_cast<const MeshInstance*>(meshes_[fi_].mapped);
    const auto* bones = static_cast<const f32*>(bones_[fi_].mapped);
    for (const auto& g : mesh_groups_) {
        for (u32 i = 0; meshes && i < g.instance_count; ++i) {
            const MeshInstance& m = meshes[g.instance_offset + i];
            std::string line = fmt::format("mesh {} |", g.mesh ? g.mesh->texture_path : "?");
            for (f32 v : m.model) line += fmt::format(" {:.4f}", v);
            line += fmt::format(" | {:.3f} {:.3f} {:.3f} {:.3f}", m.r, m.g, m.b, m.a);
            if (bones && g.bones_per_instance > 0) {
                std::string pose;
                const f32* b = bones + static_cast<size_t>(g.bone_base_offset +
                                                           i * g.bones_per_instance) * 16;
                for (u32 k = 0; k < g.bones_per_instance * 16; ++k) pose += fmt::format("{:.4f},", b[k]);
                line += fmt::format(" | bones {} {:016x}", g.bones_per_instance, fnv(pose));
            }
            if (!g.dump_dispatch.empty()) {
                line += fmt::format(" | instance={}", i);
                auto dispatch = g.dump_dispatch;
                std::sort(dispatch.begin(), dispatch.end());
                for (const auto& decision : dispatch) line += " | " + decision;
            }
            lines.push_back(std::move(line));
        }
    }
    const auto* cubes = static_cast<const CubeInstance*>(cubes_[fi_].mapped);
    for (u32 i = 0; cubes && i < cube_instance_count_; ++i) {
        const CubeInstance& c = cubes[i];
        lines.push_back(fmt::format("cube {:.4f} {:.4f} {:.4f} {:.3f} | {:.3f} {:.3f} {:.3f} {:.3f}",
                                    c.x, c.y, c.z, c.scale, c.r, c.g, c.b, c.a));
    }
    std::sort(lines.begin(), lines.end());
    for (const auto& l : lines) out << l << '\n';
}

} // namespace osc::renderer
