#include "renderer/runtime_decal_renderer.hpp"
#include "renderer/vk_cmd.hpp"

#include "map/terrain.hpp"
#include "renderer/decal_math.hpp"
#include "renderer/frustum.hpp"
#include "renderer/pipeline_builder.hpp"
#include "renderer/shader_utils.hpp"
#include "renderer/terrain_mesh.hpp"
#include "renderer/texture_cache.hpp"
#include "sim/world_snapshot.hpp"
#include "ui/user_decals.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <limits>

namespace osc::renderer {

namespace {

/// A splat's vertex: its corner on the terrain, its UV and its alpha
/// (CWldSplat::SplatVertex).
struct SplatVertex {
    f32 position[3];
    f32 uv[2];
    f32 alpha;
};
static_assert(sizeof(SplatVertex) == 24);

/// Two triangles a quad (cull none: their winding doesn't matter).
constexpr u32 kVerticesPerSplat = 6;

/// The decals' push block (decal_lit's and the splats'), 128 bytes.
struct DecalPush {
    f32 view_proj[16];
    f32 u[4];
    f32 v[4];
    f32 map_alpha[4];
    f32 eye[4];
};
static_assert(sizeof(DecalPush) == 128);

AllocatedBuffer make_mapped(VmaAllocator allocator, VkDeviceSize size, VkBufferUsageFlags usage,
                            void*& mapped) {
    VkBufferCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    ci.size = size;
    ci.usage = usage;
    VmaAllocationCreateInfo alloc_ci{};
    alloc_ci.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
    alloc_ci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
    alloc_ci.requiredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    AllocatedBuffer buf{};
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(allocator, &ci, &alloc_ci, &buf.buffer, &buf.allocation, &info) !=
        VK_SUCCESS) {
        spdlog::error("Runtime decals: a buffer of {} bytes failed", size);
        mapped = nullptr;
        return {};
    }
    mapped = info.pMappedData;
    return buf;
}

/// Conservative lower bound on decal_lod_metric over an AABB.
f32 aabb_min_lod_metric(const std::array<f32, 16>& view, const std::array<f32, 3>& eye,
                        f32 half_width, const std::array<f32, 3>& bmin,
                        const std::array<f32, 3>& bmax) {
    // depth = -(view[2]*(x-ex) + view[6]*(y-ey) + view[10]*(z-ez)).
    const f32 px = view[2] >= 0.0f ? bmax[0] : bmin[0];
    const f32 py = view[6] >= 0.0f ? bmax[1] : bmin[1];
    const f32 pz = view[10] >= 0.0f ? bmax[2] : bmin[2];
    return decal_lod_metric(view, eye, half_width, px, py, pz) - 1e-3f;
}

void expand_box(std::array<f32, 3>& bmin, std::array<f32, 3>& bmax, const std::array<f32, 3>& pmin,
                const std::array<f32, 3>& pmax, bool first) {
    if (first) {
        bmin = pmin;
        bmax = pmax;
        return;
    }
    for (size_t k = 0; k < 3; ++k) {
        if (pmin[k] < bmin[k]) bmin[k] = pmin[k];
        if (pmax[k] > bmax[k]) bmax[k] = pmax[k];
    }
}

f32 effective_cutoff(f32 cutoff) {
    return cutoff <= 0.0f ? std::numeric_limits<f32>::infinity() : cutoff;
}

/// The strategic-zoom bypass before any grid is synced: true when no entry
/// of a list can draw, judged from its conservative bounds (every LOD point
/// within its XZ box and the terrain's height range, no cutoff above its
/// largest). Whenever this holds the grid's own bypass would too (its box
/// and cutoff lie within these), so skipping the grid changes nothing drawn.
bool lod_bounds_bypass(const RuntimeDecals::LodBounds& b, const map::Terrain& terrain,
                       const std::array<f32, 16>& view, const std::array<f32, 3>& eye,
                       f32 half_width, bool inclusive) {
    if (!b.any) return true;
    if (!(half_width > 0.0f) || !std::isfinite(b.max_cutoff)) return false;
    // Every LOD point's height is the terrain's somewhere: within its range
    // (which only ever widens), padded against rounding.
    constexpr f32 kPad = 1.0f;
    const map::Heightmap& hm = terrain.heightmap();
    const std::array<f32, 3> bmin = {b.min_x, hm.min_height() - kPad, b.min_z};
    const std::array<f32, 3> bmax = {b.max_x, hm.max_height() + kPad, b.max_z};
    const f32 metric = aabb_min_lod_metric(view, eye, half_width, bmin, bmax);
    return inclusive ? metric >= b.max_cutoff : metric > b.max_cutoff;
}

} // namespace

void RuntimeDecalRenderer::SpatialGrid::reset(u32 map_w, u32 map_h) {
    const u32 w =
        std::max<u32>(1, (map_w + static_cast<u32>(kTileSize) - 1) / static_cast<u32>(kTileSize));
    const u32 h =
        std::max<u32>(1, (map_h + static_cast<u32>(kTileSize) - 1) / static_cast<u32>(kTileSize));
    if (width != w || height != h || tiles.size() != static_cast<size_t>(w) * h) {
        width = w;
        height = h;
        tiles.assign(static_cast<size_t>(w) * h, SpatialTile{});
    } else {
        for (u32 idx : non_empty) {
            tiles[idx].indices.clear();
            tiles[idx].max_cutoff_lod = 0.0f;
        }
    }
    non_empty.clear();
    all_max_cutoff_lod = 0.0f;
    has_any = false;
}

void RuntimeDecalRenderer::SpatialGrid::clear() {
    for (u32 idx : non_empty) {
        tiles[idx].indices.clear();
        tiles[idx].max_cutoff_lod = 0.0f;
    }
    non_empty.clear();
    all_max_cutoff_lod = 0.0f;
    has_any = false;
}

void RuntimeDecalRenderer::SpatialGrid::insert(u32 entry_index, f32 mid_x, f32 mid_y, f32 mid_z,
                                               f32 cull_radius, f32 lod_x, f32 lod_y, f32 lod_z,
                                               f32 cutoff_lod) {
    if (tiles.empty()) return;
    const i32 raw_tx = static_cast<i32>(std::floor(mid_x / kTileSize));
    const i32 raw_tz = static_cast<i32>(std::floor(mid_z / kTileSize));
    const u32 tx = static_cast<u32>(std::clamp<i32>(raw_tx, 0, static_cast<i32>(width) - 1));
    const u32 tz = static_cast<u32>(std::clamp<i32>(raw_tz, 0, static_cast<i32>(height) - 1));
    const u32 tid = tz * width + tx;
    SpatialTile& tile = tiles[tid];
    const bool tile_first = tile.indices.empty();
    if (tile_first) non_empty.push_back(tid);
    tile.indices.push_back(entry_index);

    const std::array<f32, 3> cmin = {mid_x - cull_radius, mid_y - cull_radius, mid_z - cull_radius};
    const std::array<f32, 3> cmax = {mid_x + cull_radius, mid_y + cull_radius, mid_z + cull_radius};
    const std::array<f32, 3> lp = {lod_x, lod_y, lod_z};
    expand_box(tile.cull_min, tile.cull_max, cmin, cmax, tile_first);
    expand_box(tile.lod_min, tile.lod_max, lp, lp, tile_first);
    const f32 eff = effective_cutoff(cutoff_lod);
    tile.max_cutoff_lod = tile_first ? eff : std::max(tile.max_cutoff_lod, eff);

    expand_box(all_lod_min, all_lod_max, lp, lp, !has_any);
    all_max_cutoff_lod = has_any ? std::max(all_max_cutoff_lod, eff) : eff;
    has_any = true;
}

void RuntimeDecalRenderer::init(VkDevice device, VmaAllocator allocator, VkRenderPass render_pass,
                                VkDescriptorSetLayout terrain_layout,
                                VkDescriptorSetLayout shadow_layout,
                                VkDescriptorSetLayout texture_layout) {
    device_ = device;
    allocator_ = allocator;
    for (u32 i = 0; i < FRAMES_IN_FLIGHT; ++i)
        splat_buf_[i] = make_mapped(allocator, sizeof(SplatVertex) * kVerticesPerSplat * kMaxSplats,
                                    VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, splat_mapped_[i]);

    VkShaderModule vert = compile_glsl(device, shaders::splat_vert, "splat.vert", true);
    VkShaderModule frag = compile_glsl(device, shaders::splat_frag(), "splat.frag", false);
    if (vert && frag) {
        VkVertexInputBindingDescription binding{};
        binding.binding = 0;
        binding.stride = sizeof(SplatVertex);
        binding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
        const std::array<VkVertexInputAttributeDescription, 3> attrs = {{
            {0, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(SplatVertex, position)},
            {1, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(SplatVertex, uv)},
            {2, 0, VK_FORMAT_R32_SFLOAT, offsetof(SplatVertex, alpha)},
        }};
        // TSplats: SrcAlpha / InvSrcAlpha into RGB (the glow in alpha
        // stays), depth LessEqual unwritten, no culling, the bias in the
        // shader.
        splat_pipeline_ =
            PipelineBuilder()
                .set_shaders(vert, frag)
                .set_vertex_input(&binding, 1, attrs.data(), static_cast<u32>(attrs.size()))
                .set_depth_test(true, false)
                .set_blend(true)
                .set_cull_mode(VK_CULL_MODE_NONE, VK_FRONT_FACE_COUNTER_CLOCKWISE)
                .set_push_constant(sizeof(DecalPush),
                                   VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT)
                .set_descriptor_set_layout(terrain_layout)
                .add_descriptor_set_layout(shadow_layout)
                .add_descriptor_set_layout(texture_layout)
                .set_color_write_mask(VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                      VK_COLOR_COMPONENT_B_BIT)
                .build(device, render_pass, &splat_layout_);
    } else {
        spdlog::error("Runtime decals: the splat shaders failed to compile");
    }
    if (vert) vkDestroyShaderModule(device, vert, nullptr);
    if (frag) vkDestroyShaderModule(device, frag, nullptr);
}

void RuntimeDecalRenderer::clear() {
    decals_.clear();
    gathered_.clear();
    indices_.clear();
    scratch_gathered_.clear();
    scratch_indices_.clear();
    dead_indices_ = 0;
    gathered_generation_ = ~0u;
    gathered_erase_generation_ = ~0u;
    ++index_base_version_;
    last_tick_.reset();
    last_terrain_ = nullptr;
    last_mesh_ = nullptr;
    last_textures_ = nullptr;
    gathered_decals_total_ = 0;
    index_compactions_total_ = 0;
    for (u32 i = 0; i < FRAMES_IN_FLIGHT; ++i) {
        index_slot_version_[i] = 0;
        index_slot_uploaded_[i] = 0;
    }
    decal_grid_.clear();
    decal_grid_erase_gen_ = ~0u;
    decal_grid_count_ = 0;
    decal_grid_valid_ = false;
    visible_decals_.clear();
    splat_grid_.clear();
    splat_grid_erase_gen_ = ~0u;
    splat_grid_valid_ = false;
    splat_grid_count_ = 0;
    visible_splats_.clear();
    splat_tex_cache_.clear();
    decal_draws_.clear();
    runs_.clear();
    splat_count_ = 0;
}

void RuntimeDecalRenderer::update(const sim::WorldSnapshot* snap, i32 focus_army,
                                  const map::Terrain& terrain, const TerrainMesh& mesh,
                                  const std::array<f32, 16>& view, const std::array<f32, 3>& eye,
                                  f32 half_width, const Frustum& frustum, TextureCache& textures,
                                  u32 fi, int graphics_fidelity, const ui::UserDecals* user_decals,
                                  bool sync_textures, f32 lod_metric_scale) {
    half_width *= std::clamp(lod_metric_scale, 0.05f, 8.0f);
    decal_draws_.clear();
    runs_.clear();
    splat_count_ = 0;
    if (!snap) return;
    if ((last_tick_ && snap->tick < *last_tick_) || last_terrain_ != &terrain ||
        last_mesh_ != &mesh) {
        gathered_.clear();
        indices_.clear();
        dead_indices_ = 0;
        gathered_generation_ = ~0u;
        gathered_erase_generation_ = ~0u;
        ++index_base_version_;
        for (u32 i = 0; i < FRAMES_IN_FLIGHT; ++i) {
            index_slot_version_[i] = 0;
            index_slot_uploaded_[i] = 0;
        }
        decal_grid_.reset(terrain.map_width(), terrain.map_height());
        decal_grid_count_ = 0;
        decal_grid_valid_ = false;
        splat_grid_.reset(terrain.map_width(), terrain.map_height());
        splat_grid_erase_gen_ = ~0u;
        splat_grid_valid_ = false;
        splat_grid_count_ = 0;
        splat_tex_cache_.clear();
    }
    if (last_textures_ != &textures) {
        splat_tex_cache_.clear();
        last_textures_ = &textures;
    }
    last_tick_ = snap->tick;
    last_terrain_ = &terrain;
    last_mesh_ = &mesh;
    decals_.update(*snap, focus_army);
    if (decals_.generation() != gathered_generation_) {
        gather(terrain, mesh, textures, sync_textures);
    }
    upload_indices(fi);

    // The decals: O(1) strategic-zoom bypass (first from the list's own
    // bounds, before the grid is touched: zoomed out, the grid is never
    // synced, and catches up the first frame it is needed) + 64x64 spatial
    // tile culling, sorting surviving indices back into exact insertion order.
    const auto& decals = decals_.decals();
    bool decals_bypassed =
        !index_buf_[fi].buffer ||
        lod_bounds_bypass(decals_.decal_lod_bounds(), terrain, view, eye, half_width, true);
    if (!decals_bypassed) {
        sync_decal_grid(terrain);
        decals_bypassed =
            !decal_grid_.has_any ||
            (half_width > 0.0f && std::isfinite(decal_grid_.all_max_cutoff_lod) &&
             aabb_min_lod_metric(view, eye, half_width, decal_grid_.all_lod_min,
                                 decal_grid_.all_lod_max) >= decal_grid_.all_max_cutoff_lod);
    }
    if (!decals_bypassed) {
        visible_decals_.clear();
        for (u32 tid : decal_grid_.non_empty) {
            const SpatialTile& tile = decal_grid_.tiles[tid];
            if (!frustum.is_box_visible(tile.cull_min, tile.cull_max)) continue;
            if (half_width > 0.0f && std::isfinite(tile.max_cutoff_lod) &&
                aabb_min_lod_metric(view, eye, half_width, tile.lod_min, tile.lod_max) >=
                    tile.max_cutoff_lod) {
                continue;
            }
            for (u32 idx : tile.indices) {
                const RuntimeDecals::Decal& d = decals[idx];
                if (d.expired) continue;
                const Gathered& g = gathered_[idx];
                if (graphics_fidelity == 0 && d.fidelity > 0) continue;
                if (!frustum.is_sphere_visible(g.mid_x, g.ground_y, g.mid_z, g.radius + 64.0f))
                    continue;
                const f32 alpha = decal_lod_alpha(d.info.cut_off_lod, d.info.near_cut_off_lod,
                                                  decal_lod_metric(view, eye, half_width, g.mid_x,
                                                                   g.ground_y, g.mid_z)) *
                                  d.alpha;
                if (alpha < 1.0f / 255.0f) continue;
                visible_decals_.push_back(idx);
            }
        }
        if (!std::is_sorted(visible_decals_.begin(), visible_decals_.end())) {
            std::sort(visible_decals_.begin(), visible_decals_.end());
        }
        decal_draws_.reserve(visible_decals_.size());
        for (u32 idx : visible_decals_) {
            const RuntimeDecals::Decal& d = decals[idx];
            const Gathered& g = gathered_[idx];
            const f32 alpha = decal_lod_alpha(d.info.cut_off_lod, d.info.near_cut_off_lod,
                                              decal_lod_metric(view, eye, half_width, g.mid_x,
                                                               g.ground_y, g.mid_z)) *
                              d.alpha;
            DecalDraw draw;
            draw.decal = &d;
            draw.technique = *decal_technique(d.info.type);
            std::memcpy(draw.u, g.u, sizeof(draw.u));
            std::memcpy(draw.v, g.v, sizeof(draw.v));
            draw.alpha = alpha;
            draw.first_index = g.first_index;
            draw.index_count = g.index_count;
            decal_draws_.push_back(draw);
        }
    }

    build_splats(terrain, view, eye, half_width, frustum, textures, fi, graphics_fidelity,
                 user_decals);
}

bool RuntimeDecalRenderer::same_decal_geometry(const Gathered& g, const RuntimeDecals::Decal& d) {
    return g.id == d.id && g.type == d.info.type && g.pos_x == d.info.position_x &&
           g.pos_z == d.info.position_z && g.scale_x == d.info.scale_x &&
           g.scale_z == d.info.scale_z && g.rotation_y == d.info.rotation_y;
}

void RuntimeDecalRenderer::gather_one(const RuntimeDecals::Decal& d, const map::Terrain& terrain,
                                      const TerrainMesh& mesh, TextureCache& textures, Gathered& g,
                                      std::vector<u32>& out_indices, bool sync_textures) {
    g = {};
    g.id = d.id;
    g.type = d.info.type;
    g.pos_x = d.info.position_x;
    g.pos_z = d.info.position_z;
    g.scale_x = d.info.scale_x;
    g.scale_z = d.info.scale_z;
    g.rotation_y = d.info.rotation_y;
    ++gathered_decals_total_;
    // Those drawn over the terrain's colour (normals and water apart).
    if (!decal_technique(d.info.type)) return;
    if (d.info.scale_x == 0.0f || d.info.scale_z == 0.0f) return;
    decal_texture_matrix(d.info, g.u, g.v);
    f32 min_x = 0;
    f32 min_z = 0;
    f32 max_x = 0;
    f32 max_z = 0;
    decal_bounds(d.info, min_x, min_z, max_x, max_z);
    g.mid_x = (min_x + max_x) * 0.5f;
    g.mid_z = (min_z + max_z) * 0.5f;
    g.ground_y = terrain.get_terrain_height(g.mid_x, g.mid_z);
    g.radius = 0.5f * std::hypot(max_x - min_x, max_z - min_z);
    // Interactive play prefetches asynchronously so decal spawns never stall the
    // render thread; offscreen/dispatch captures block so frame-1 goldens are deterministic.
    if (sync_textures) {
        if (!d.info.texture_path.empty()) (void)textures.get_blocking(d.info.texture_path);
        if (!d.info.texture2_path.empty()) (void)textures.get_blocking(d.info.texture2_path);
    } else {
        if (!d.info.texture_path.empty()) (void)textures.get(d.info.texture_path);
        if (!d.info.texture2_path.empty()) (void)textures.get(d.info.texture2_path);
    }
    g.first_index = static_cast<u32>(out_indices.size());
    mesh.collect_indices(min_x, min_z, max_x, max_z, out_indices);
    g.index_count = static_cast<u32>(out_indices.size()) - g.first_index;
}

void RuntimeDecalRenderer::gather(const map::Terrain& terrain, const TerrainMesh& mesh,
                                  TextureCache& textures, bool sync_textures) {
    const auto& decals = decals_.decals();
    // Append-only fast path: existing decals remain an intact prefix, so only
    // gather geometry and terrain indices for newly appended decals. With no
    // compaction since the last gather (expired decals stay in place as
    // tombstones) the prefix is intact by construction; only after one is it
    // checked entry by entry.
    bool prefix_matches = gathered_.size() <= decals.size();
    if (prefix_matches && gathered_erase_generation_ != decals_.decal_erase_generation()) {
        for (size_t i = 0; prefix_matches && i < gathered_.size(); ++i) {
            if (!same_decal_geometry(gathered_[i], decals[i])) prefix_matches = false;
        }
    }
    gathered_erase_generation_ = decals_.decal_erase_generation();
    if (prefix_matches) {
        for (size_t i = gathered_.size(); i < decals.size(); ++i) {
            Gathered& g = gathered_.emplace_back();
            gather_one(decals[i], terrain, mesh, textures, g, indices_, sync_textures);
        }
        gathered_generation_ = decals_.generation();
        return;
    }

    // Expiration/replacement path: match survivors in insertion order while
    // tracking tombstoned index holes. Defer full index-buffer compaction until
    // >= 25% of indices_ are dead so single decal expirations cost zero GPU
    // re-uploads.
    scratch_gathered_.clear();
    scratch_gathered_.reserve(decals.size());

    size_t oi = 0;
    size_t newly_dead = 0;
    for (const RuntimeDecals::Decal& d : decals) {
        size_t match = oi;
        while (match < gathered_.size() && !same_decal_geometry(gathered_[match], d)) ++match;
        if (match < gathered_.size()) {
            for (size_t skipped = oi; skipped < match; ++skipped) {
                newly_dead += gathered_[skipped].index_count;
            }
            scratch_gathered_.push_back(gathered_[match]);
            oi = match + 1;
        } else {
            for (size_t skipped = oi; skipped < gathered_.size(); ++skipped) {
                newly_dead += gathered_[skipped].index_count;
            }
            oi = gathered_.size();
            Gathered& g = scratch_gathered_.emplace_back();
            gather_one(d, terrain, mesh, textures, g, indices_, sync_textures);
        }
    }
    for (size_t skipped = oi; skipped < gathered_.size(); ++skipped) {
        newly_dead += gathered_[skipped].index_count;
    }
    dead_indices_ += newly_dead;
    gathered_.swap(scratch_gathered_);

    if (dead_indices_ > 0 && dead_indices_ * 4 >= indices_.size()) {
        scratch_indices_.clear();
        scratch_indices_.reserve(indices_.size() > dead_indices_ ? indices_.size() - dead_indices_
                                                                 : 0);
        for (Gathered& g : gathered_) {
            if (g.index_count == 0) {
                g.first_index = static_cast<u32>(scratch_indices_.size());
                continue;
            }
            const auto begin_off = static_cast<std::ptrdiff_t>(g.first_index);
            const auto end_off = begin_off + static_cast<std::ptrdiff_t>(g.index_count);
            g.first_index = static_cast<u32>(scratch_indices_.size());
            scratch_indices_.insert(scratch_indices_.end(), indices_.begin() + begin_off,
                                    indices_.begin() + end_off);
        }
        indices_.swap(scratch_indices_);
        dead_indices_ = 0;
        ++index_base_version_;
        ++index_compactions_total_;
    }

    gathered_generation_ = decals_.generation();
}

void RuntimeDecalRenderer::sync_decal_grid(const map::Terrain& terrain) {
    const auto& decals = decals_.decals();
    const size_t n = std::min(decals.size(), gathered_.size());
    const u32 erase_gen = decals_.decal_erase_generation();
    if (!decal_grid_valid_ || erase_gen != decal_grid_erase_gen_ || n < decal_grid_count_) {
        decal_grid_.reset(terrain.map_width(), terrain.map_height());
        decal_grid_count_ = 0;
        decal_grid_erase_gen_ = erase_gen;
        decal_grid_valid_ = true;
    }
    for (size_t i = decal_grid_count_; i < n; ++i) {
        const Gathered& g = gathered_[i];
        if (g.index_count == 0) continue;
        decal_grid_.insert(static_cast<u32>(i), g.mid_x, g.ground_y, g.mid_z, g.radius + 64.0f,
                           g.mid_x, g.ground_y, g.mid_z, decals[i].info.cut_off_lod);
    }
    decal_grid_count_ = n;
}

void RuntimeDecalRenderer::sync_splat_grid(const map::Terrain& terrain) {
    const auto& splats = decals_.splats();
    const u32 erase_gen = decals_.splat_erase_generation();
    const bool full_rebuild = !splat_grid_valid_ || erase_gen != splat_grid_erase_gen_ ||
                              splats.size() < splat_grid_count_;
    if (full_rebuild) {
        splat_grid_.reset(terrain.map_width(), terrain.map_height());
        splat_grid_count_ = 0;
        splat_grid_erase_gen_ = erase_gen;
        splat_grid_valid_ = true;
    }
    if (splat_tex_cache_.size() != splats.size()) {
        splat_tex_cache_.resize(splats.size());
    }
    constexpr std::array<std::array<f32, 2>, 4> kLocal = {{{0, 0}, {1, 0}, {1, 1}, {0, 1}}};
    for (size_t i = splat_grid_count_; i < splats.size(); ++i) {
        const RuntimeDecals::Decal& s = splats[i];
        if (!s.placed) {
            f32 min_y = std::numeric_limits<f32>::max();
            f32 max_y = std::numeric_limits<f32>::lowest();
            for (size_t c = 0; c < 4; ++c) {
                const auto xz = decal_corner(s.info, kLocal[c][0], kLocal[c][1]);
                const f32 y = terrain.get_terrain_height(xz[0], xz[1]);
                s.corners[c] = {xz[0], y, xz[1]};
                min_y = std::min(min_y, y);
                max_y = std::max(max_y, y);
            }
            s.mid_x = (s.corners[0][0] + s.corners[2][0]) * 0.5f;
            s.mid_z = (s.corners[0][2] + s.corners[2][2]) * 0.5f;
            s.radius = 0.5f * std::hypot(s.info.scale_x, s.info.scale_z);
            s.min_y = min_y;
            s.max_y = max_y;
            s.placed = true;
        }
        splat_grid_.insert(static_cast<u32>(i), s.mid_x, s.corners[0][1], s.mid_z, s.radius + 64.0f,
                           s.corners[0][0], s.corners[0][1], s.corners[0][2], s.info.cut_off_lod);
    }
    splat_grid_count_ = splats.size();
}

void RuntimeDecalRenderer::upload_indices(u32 fi) {
    const u32 need = static_cast<u32>(indices_.size());
    if (index_slot_version_[fi] == index_base_version_ && index_slot_uploaded_[fi] == need) return;
    if (need == 0) {
        index_slot_version_[fi] = index_base_version_;
        index_slot_uploaded_[fi] = 0;
        return;
    }
    if (!allocator_) return;
    bool full_copy = index_slot_version_[fi] != index_base_version_ ||
                     need < index_slot_uploaded_[fi] || !index_buf_[fi].buffer;
    if (need > index_capacity_[fi]) {
        // This frame's fence has been waited on: its buffer is free.
        if (index_buf_[fi].buffer)
            vmaDestroyBuffer(allocator_, index_buf_[fi].buffer, index_buf_[fi].allocation);
        const u32 capacity = std::max(need, index_capacity_[fi] * 2);
        index_buf_[fi] = make_mapped(allocator_, sizeof(u32) * static_cast<VkDeviceSize>(capacity),
                                     VK_BUFFER_USAGE_INDEX_BUFFER_BIT, index_mapped_[fi]);
        index_capacity_[fi] = index_buf_[fi].buffer ? capacity : 0;
        full_copy = true;
    }
    if (!index_mapped_[fi]) return;
    auto* dst = static_cast<u32*>(index_mapped_[fi]);
    if (full_copy) {
        std::memcpy(dst, indices_.data(), sizeof(u32) * need);
    } else if (need > index_slot_uploaded_[fi]) {
        const u32 start = index_slot_uploaded_[fi];
        std::memcpy(dst + start, indices_.data() + start, sizeof(u32) * (need - start));
    }
    index_slot_version_[fi] = index_base_version_;
    index_slot_uploaded_[fi] = need;
}

void RuntimeDecalRenderer::build_splats(const map::Terrain& terrain,
                                        const std::array<f32, 16>& view,
                                        const std::array<f32, 3>& eye, f32 half_width,
                                        const Frustum& frustum, TextureCache& textures, u32 fi,
                                        int graphics_fidelity, const ui::UserDecals* user_decals) {
    auto* out = static_cast<SplatVertex*>(splat_mapped_[fi]);
    if (!out || !splat_pipeline_) return;

    constexpr std::array<std::array<f32, 2>, 4> kLocal = {{{0, 0}, {1, 0}, {1, 1}, {0, 1}}};
    const u64 tex_epoch = textures.epoch();
    u32 budget = 0;
    u32 written = 0;

    const auto emit_quad = [&](const RuntimeDecals::Decal& s, f32 alpha, VkDescriptorSet ds) {
        std::array<SplatVertex, 4> quad{};
        for (size_t c = 0; c < 4; ++c)
            quad[c] = {{s.corners[c][0], s.corners[c][1], s.corners[c][2]},
                       {kLocal[c][0], kLocal[c][1]},
                       alpha};
        for (const size_t c : {0u, 1u, 2u, 0u, 2u, 3u}) out[written++] = quad[c];
        if (runs_.empty() || runs_.back().texture != ds)
            runs_.push_back({ds, written - kVerticesPerSplat, 0});
        runs_.back().vertex_count += kVerticesPerSplat;
        ++splat_count_;
    };

    // Runtime splats: O(1) strategic-zoom bypass + 64x64 spatial tile culling,
    // sorting surviving indices back into exact insertion order before applying
    // the kMaxSplats budget.
    // Zoomed out, the grid is never synced (nor new splats placed) until a
    // frame needs it.
    const auto& splats = decals_.splats();
    bool splats_bypassed =
        lod_bounds_bypass(decals_.splat_lod_bounds(), terrain, view, eye, half_width, false);
    if (!splats_bypassed) {
        sync_splat_grid(terrain);
        splats_bypassed =
            !splat_grid_.has_any ||
            (half_width > 0.0f && std::isfinite(splat_grid_.all_max_cutoff_lod) &&
             aabb_min_lod_metric(view, eye, half_width, splat_grid_.all_lod_min,
                                 splat_grid_.all_lod_max) > splat_grid_.all_max_cutoff_lod);
    }
    if (!splats_bypassed) {
        visible_splats_.clear();
        for (u32 tid : splat_grid_.non_empty) {
            const SpatialTile& tile = splat_grid_.tiles[tid];
            if (!frustum.is_box_visible(tile.cull_min, tile.cull_max)) continue;
            if (half_width > 0.0f && std::isfinite(tile.max_cutoff_lod) &&
                aabb_min_lod_metric(view, eye, half_width, tile.lod_min, tile.lod_max) >
                    tile.max_cutoff_lod) {
                continue;
            }
            for (u32 idx : tile.indices) {
                const RuntimeDecals::Decal& s = splats[idx];
                if (s.expired) continue;
                if (graphics_fidelity == 0 && s.fidelity > 0) continue;
                const auto& corners = s.corners;
                if (!frustum.is_sphere_visible(s.mid_x, corners[0][1], s.mid_z, s.radius + 64.0f))
                    continue;
                const f32 distance = decal_lod_metric(view, eye, half_width, corners[0][0],
                                                      corners[0][1], corners[0][2]);
                if (distance > s.info.cut_off_lod) continue;
                visible_splats_.push_back(idx);
            }
        }
        if (!std::is_sorted(visible_splats_.begin(), visible_splats_.end())) {
            std::sort(visible_splats_.begin(), visible_splats_.end());
        }
        for (u32 idx : visible_splats_) {
            if (++budget >= kMaxSplats) break;
            const RuntimeDecals::Decal& s = splats[idx];
            const auto& corners = s.corners;
            const f32 distance = decal_lod_metric(view, eye, half_width, corners[0][0],
                                                  corners[0][1], corners[0][2]);
            const f32 alpha =
                decal_lod_alpha(s.info.cut_off_lod, s.info.near_cut_off_lod, distance) * s.alpha;
            CachedSplatTex& cache = splat_tex_cache_[idx];
            VkDescriptorSet ds = VK_NULL_HANDLE;
            if (cache.id == s.id && cache.epoch == tex_epoch && cache.ds != VK_NULL_HANDLE) {
                ds = cache.ds;
            } else {
                const GPUTexture* texture = textures.drawable(s.info.texture_path);
                if (!texture) continue;
                ds = texture->descriptor_set;
                cache = {s.id, tex_epoch, ds};
            }
            emit_quad(s, alpha, ds);
        }
    }

    // User decals (cursor/build-range splats): few entries, infinite cutoff LOD.
    if (user_decals && budget < kMaxSplats) {
        for (const ui::UserDecals::Decal* d : user_decals->splats()) {
            RuntimeDecals::Decal s;
            s.splat = true;
            s.fidelity = 0;
            s.info.texture_path = d->texture;
            s.info.position_x = d->corner[0];
            s.info.position_y = d->corner[1];
            s.info.position_z = d->corner[2];
            s.info.scale_x = d->scale[0];
            s.info.scale_y = d->scale[1];
            s.info.scale_z = d->scale[2];
            s.info.cut_off_lod = std::numeric_limits<f32>::max();
            s.info.near_cut_off_lod = 0.0f;
            for (size_t c = 0; c < 4; ++c) {
                const auto xz = decal_corner(s.info, kLocal[c][0], kLocal[c][1]);
                s.corners[c] = {xz[0], terrain.get_terrain_height(xz[0], xz[1]), xz[1]};
            }
            s.mid_x = (s.corners[0][0] + s.corners[2][0]) * 0.5f;
            s.mid_z = (s.corners[0][2] + s.corners[2][2]) * 0.5f;
            s.radius = 0.5f * std::hypot(s.info.scale_x, s.info.scale_z);
            if (!frustum.is_sphere_visible(s.mid_x, s.corners[0][1], s.mid_z, s.radius + 64.0f))
                continue;
            const f32 distance = decal_lod_metric(view, eye, half_width, s.corners[0][0],
                                                  s.corners[0][1], s.corners[0][2]);
            if (distance > s.info.cut_off_lod) continue;
            if (++budget >= kMaxSplats) break;
            const f32 alpha =
                decal_lod_alpha(s.info.cut_off_lod, s.info.near_cut_off_lod, distance) * s.alpha;
            const GPUTexture* texture = textures.drawable(s.info.texture_path);
            if (!texture) continue;
            emit_quad(s, alpha, texture->descriptor_set);
        }
    }
}

void RuntimeDecalRenderer::draw_splats(VkCommandBuffer cmd, u32 fi,
                                       const std::array<f32, 16>& view_proj,
                                       const std::array<f32, 3>& eye, f32 map_width, f32 map_height,
                                       VkDescriptorSet terrain_set, VkDescriptorSet shadow_set,
                                       bool low) const {
    if (runs_.empty() || !splat_pipeline_ || !terrain_set || !shadow_set) return;
    vkc::bind_pipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, splat_pipeline_);
    const std::array<VkDescriptorSet, 2> shared = {terrain_set, shadow_set};
    vkc::bind_descriptor_sets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, splat_layout_, 0,
                              static_cast<u32>(shared.size()), shared.data(), 0, nullptr);
    const VkDeviceSize no_offset = 0;
    vkCmdBindVertexBuffers(cmd, 0, 1, &splat_buf_[fi].buffer, &no_offset);
    DecalPush pc{};
    std::memcpy(pc.view_proj, view_proj.data(), sizeof(pc.view_proj));
    pc.map_alpha[0] = map_width;
    pc.map_alpha[1] = map_height;
    pc.eye[0] = eye[0];
    pc.eye[1] = eye[1];
    pc.eye[2] = eye[2];
    pc.eye[3] = low ? 1.0f : 0.0f; // LowFidelitySplat: unlit
    vkc::push_constants(cmd, splat_layout_,
                        VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc),
                        &pc);
    for (const Run& run : runs_) {
        vkc::bind_descriptor_sets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, splat_layout_, 2, 1,
                                  &run.texture, 0, nullptr);
        vkc::draw(cmd, run.vertex_count, 1, run.first_vertex, 0);
    }
}

void RuntimeDecalRenderer::destroy(VkDevice device, VmaAllocator allocator) {
    for (u32 i = 0; i < FRAMES_IN_FLIGHT; ++i) {
        if (index_buf_[i].buffer)
            vmaDestroyBuffer(allocator, index_buf_[i].buffer, index_buf_[i].allocation);
        if (splat_buf_[i].buffer)
            vmaDestroyBuffer(allocator, splat_buf_[i].buffer, splat_buf_[i].allocation);
        index_buf_[i] = {};
        splat_buf_[i] = {};
        index_mapped_[i] = nullptr;
        splat_mapped_[i] = nullptr;
        index_capacity_[i] = 0;
    }
    if (splat_pipeline_) vkDestroyPipeline(device, splat_pipeline_, nullptr);
    if (splat_layout_) vkDestroyPipelineLayout(device, splat_layout_, nullptr);
    splat_pipeline_ = VK_NULL_HANDLE;
    splat_layout_ = VK_NULL_HANDLE;
    clear();
}

} // namespace osc::renderer
