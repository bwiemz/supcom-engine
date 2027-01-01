#include "renderer/minimap_renderer.hpp"
#include "renderer/vk_cmd.hpp"
#include "renderer/camera.hpp"
#include "renderer/recon_view.hpp"
#include "renderer/texture_cache.hpp"
#include "map/terrain.hpp"
#include "map/heightmap.hpp"
#include "sim/world_snapshot.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace osc::renderer {

namespace {

u32 grow_minimap_capacity(u32 current, u32 needed, u32 limit) {
    u32 cap = std::max(current, MinimapRenderer::INITIAL_MINIMAP_QUADS);
    const u32 target = std::min(needed, limit);
    while (cap < target) {
        if (cap >= limit / 2) {
            cap = limit;
            break;
        }
        cap *= 2;
    }
    return cap;
}

} // namespace

void MinimapRenderer::init(VkDevice /*device*/, VmaAllocator allocator) {
    allocator_ = allocator;
    if (!allocator_) return;
    for (u32 i = 0; i < FRAMES_IN_FLIGHT; i++) {
        instance_cap_[i] = 0;
        (void)ensure_instance_capacity(i, INITIAL_MINIMAP_QUADS);
    }
}

bool MinimapRenderer::ensure_instance_capacity(u32 fi, u32 needed) {
    if (!allocator_ || fi >= FRAMES_IN_FLIGHT) return false;
    const u32 target = std::min(needed, HARD_MAX_MINIMAP_QUADS);
    if (target <= instance_cap_[fi] && instance_buf_[fi].buffer != VK_NULL_HANDLE) {
        return true;
    }
    const u32 new_cap = grow_minimap_capacity(instance_cap_[fi], target, HARD_MAX_MINIMAP_QUADS);

    VkBufferCreateInfo buf_info{};
    buf_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    buf_info.size = static_cast<VkDeviceSize>(new_cap) * sizeof(UIInstance);
    buf_info.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;

    VmaAllocationCreateInfo alloc_info{};
    alloc_info.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
    alloc_info.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
    alloc_info.requiredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;

    AllocatedBuffer next{};
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(allocator_, &buf_info, &alloc_info, &next.buffer, &next.allocation,
                        &info) != VK_SUCCESS) {
        spdlog::warn("MinimapRenderer: failed to grow instance buffer to {} quads", new_cap);
        return false;
    }
    if (instance_buf_[fi].buffer) {
        vmaDestroyBuffer(allocator_, instance_buf_[fi].buffer, instance_buf_[fi].allocation);
    }
    instance_buf_[fi] = next;
    instance_mapped_[fi] = info.pMappedData;
    instance_cap_[fi] = new_cap;
    return true;
}

void MinimapRenderer::destroy(VkDevice /*device*/, VmaAllocator allocator) {
    if (allocator) allocator_ = allocator;
    for (u32 i = 0; i < FRAMES_IN_FLIGHT; i++) {
        if (instance_buf_[i].buffer && allocator_) {
            vmaDestroyBuffer(allocator_, instance_buf_[i].buffer, instance_buf_[i].allocation);
        }
        instance_buf_[i] = {};
        instance_mapped_[i] = nullptr;
        instance_cap_[i] = 0;
    }
    allocator_ = VK_NULL_HANDLE;
    icon_cache_valid_ = false;
    cached_icon_quads_.clear();
}

void MinimapRenderer::build_terrain_texture(
    const map::Terrain& terrain, TextureCache& tex_cache) {

    map_w_ = static_cast<f32>(terrain.map_width());
    map_h_ = static_cast<f32>(terrain.map_height());

    const auto& hm = terrain.heightmap();
    constexpr u32 TEX = MINIMAP_TEX_SIZE;

    // Generate RGBA pixels from heightmap
    std::vector<u8> pixels(TEX * TEX * 4);

    // Find height range for normalization
    f32 min_h = 1e9f, max_h = -1e9f;
    for (u32 gz = 0; gz < hm.grid_height(); gz += 4) {
        for (u32 gx = 0; gx < hm.grid_width(); gx += 4) {
            f32 h = hm.get_height_at_grid(gx, gz);
            min_h = std::min(min_h, h);
            max_h = std::max(max_h, h);
        }
    }
    if (max_h - min_h < 1.0f) max_h = min_h + 1.0f;

    f32 water_h = terrain.water_elevation();

    for (u32 ty = 0; ty < TEX; ty++) {
        for (u32 tx = 0; tx < TEX; tx++) {
            // Map texture pixel to world position
            f32 wx = (static_cast<f32>(tx) + 0.5f) / TEX * map_w_;
            f32 wz = (static_cast<f32>(ty) + 0.5f) / TEX * map_h_;
            f32 h = terrain.get_terrain_height(wx, wz);

            u32 idx = (ty * TEX + tx) * 4;

            if (terrain.has_water() && h < water_h) {
                // Water: blue tones, darker for deeper
                f32 depth_frac = std::clamp(
                    (water_h - h) / (water_h - min_h + 1.0f), 0.0f, 1.0f);
                pixels[idx + 0] = static_cast<u8>(20 + (1.0f - depth_frac) * 40);
                pixels[idx + 1] = static_cast<u8>(40 + (1.0f - depth_frac) * 60);
                pixels[idx + 2] = static_cast<u8>(80 + (1.0f - depth_frac) * 80);
            } else {
                // Land: green-brown gradient by height
                f32 t = std::clamp((h - min_h) / (max_h - min_h), 0.0f, 1.0f);
                // Low = dark green, mid = green, high = brown/grey
                if (t < 0.4f) {
                    f32 s = t / 0.4f;
                    pixels[idx + 0] = static_cast<u8>(30 + s * 30);
                    pixels[idx + 1] = static_cast<u8>(50 + s * 50);
                    pixels[idx + 2] = static_cast<u8>(20 + s * 10);
                } else if (t < 0.7f) {
                    f32 s = (t - 0.4f) / 0.3f;
                    pixels[idx + 0] = static_cast<u8>(60 + s * 60);
                    pixels[idx + 1] = static_cast<u8>(100 - s * 30);
                    pixels[idx + 2] = static_cast<u8>(30 + s * 20);
                } else {
                    f32 s = (t - 0.7f) / 0.3f;
                    pixels[idx + 0] = static_cast<u8>(120 + s * 40);
                    pixels[idx + 1] = static_cast<u8>(70 + s * 50);
                    pixels[idx + 2] = static_cast<u8>(50 + s * 40);
                }
            }
            pixels[idx + 3] = 255; // fully opaque
        }
    }

    // Upload via TextureCache::upload_rgba
    auto* gpu_tex = tex_cache.upload_rgba("__osc_minimap_terrain",
                                           pixels.data(), TEX, TEX);
    if (gpu_tex) {
        terrain_ds_ = gpu_tex->descriptor_set;
    }
}

MapArea fit_map_area(f32 x, f32 y, f32 w, f32 h, f32 map_w, f32 map_h) {
    if (w <= 0 || h <= 0 || map_w <= 0 || map_h <= 0) return {};
    const f32 scale = std::min(w / map_w, h / map_h);
    const f32 aw = map_w * scale;
    const f32 ah = map_h * scale;
    return {x + (w - aw) * 0.5f, y + (h - ah) * 0.5f, aw, ah};
}

MinimapWorld whole_map_world(f32 w, f32 h, f32 map_w, f32 map_h) {
    if (w <= 0 || h <= 0 || map_w <= 0 || map_h <= 0) {
        return {};
    }
    const f32 scale = std::min(w / map_w, h / map_h);
    const f32 across = w / scale;
    const f32 down = h / scale;
    return {(map_w - across) * 0.5f, (map_h - down) * 0.5f, (map_w + across) * 0.5f,
            (map_h + down) * 0.5f};
}

MinimapWorld camera_world(const Camera& camera) {
    const f32 across = camera.zoom();
    const f32 down = across * camera.viewport_height() / camera.viewport_width();
    const f32 x0 = camera.focus_x() - across * 0.5f +
                   across * 0.5f / static_cast<f32>(std::max(static_cast<int>(across), 1));
    const f32 z0 = camera.focus_z() - down * 0.5f +
                   down * 0.5f / static_cast<f32>(std::max(static_cast<int>(down), 1));
    return {x0, z0, x0 + across, z0 + down};
}

MapArea map_area(f32 x, f32 y, f32 w, f32 h, const MinimapWorld& world, f32 map_w, f32 map_h) {
    const f32 across = world.x1 - world.x0;
    const f32 down = world.z1 - world.z0;
    if (!(across > 0) || !(down > 0) || w <= 0 || h <= 0) {
        return {};
    }
    const f32 sx = w / across;
    const f32 sz = h / down;
    return {x - world.x0 * sx, y - world.z0 * sz, map_w * sx, map_h * sz};
}

std::optional<CartographicMinimap> cartographic_minimap(f32 x, f32 y, f32 w, f32 h, f32 map_w,
                                                        f32 map_h, f32 scale) {
    if (!(map_w > 0) || !(map_h > 0) || !std::isfinite(x) || !std::isfinite(y) ||
        !std::isfinite(w) || !std::isfinite(h))
        return std::nullopt;
    const f32 left = std::trunc(x);
    const f32 top = std::trunc(y);
    const f32 width = std::max(1.0f, std::trunc(w));
    const f32 height = std::max(1.0f, std::trunc(h));
    const f32 px0 = std::floor(left * scale);
    const f32 py0 = std::floor(top * scale);
    const f32 pw = std::ceil((left + width) * scale) - px0;
    const f32 ph = std::ceil((top + height) * scale) - py0;
    CartographicMinimap m;
    m.rect = {px0 / scale, py0 / scale, pw / scale, ph / scale};
    const MapArea area = fit_map_area(m.rect.x, m.rect.y, m.rect.w, m.rect.h, map_w, map_h);
    if (area.w <= 0 || area.h <= 0) {
        return std::nullopt;
    }
    m.frame.width = static_cast<u32>(pw);
    m.frame.height = static_cast<u32>(ph);
    m.frame.x0 = (m.rect.x - area.x) / area.w * map_w;
    m.frame.x1 = (m.rect.x + m.rect.w - area.x) / area.w * map_w;
    m.frame.z0 = (m.rect.y - area.y) / area.h * map_h;
    m.frame.z1 = (m.rect.y + m.rect.h - area.y) / area.h * map_h;
    return m;
}

bool minimap_to_world(const MapArea& view, const MapArea& area, f32 mx, f32 my,
                      f32 map_w, f32 map_h, f32& out_wx, f32& out_wz) {
    if (view.w <= 0 || view.h <= 0 || area.w <= 0 || area.h <= 0) return false;
    if (mx < view.x || mx > view.x + view.w || my < view.y || my > view.y + view.h)
        return false;
    out_wx = std::clamp((mx - area.x) / area.w, 0.0f, 1.0f) * map_w;
    out_wz = std::clamp((my - area.y) / area.h, 0.0f, 1.0f) * map_h;
    return true;
}

void MinimapRenderer::emit_quad(f32 x, f32 y, f32 w, f32 h,
                                 f32 r, f32 g, f32 b, f32 a,
                                 VkDescriptorSet ds) {
    if (quads_.size() >= HARD_MAX_MINIMAP_QUADS) return;
    UIQuad q{};
    q.inst.rect[0] = x; q.inst.rect[1] = y; q.inst.rect[2] = w; q.inst.rect[3] = h;
    q.inst.uv[0] = 0; q.inst.uv[1] = 0; q.inst.uv[2] = 1; q.inst.uv[3] = 1;
    q.inst.color[0] = r; q.inst.color[1] = g; q.inst.color[2] = b; q.inst.color[3] = a;
    q.texture_ds = ds;
    quads_.push_back(q);
}

void MinimapRenderer::upload_quads() {
    draw_groups_.clear();
    if (quads_.size() > HARD_MAX_MINIMAP_QUADS) {
        quads_.resize(HARD_MAX_MINIMAP_QUADS);
    }
    const u32 total = static_cast<u32>(quads_.size());
    if (total > 0) {
        (void)ensure_instance_capacity(fi_, total);
    }
    const u32 cap = fi_ < FRAMES_IN_FLIGHT && instance_cap_[fi_] > 0 ? instance_cap_[fi_] : total;
    quad_count_ = std::min(total, cap);

    // Batch consecutive quads by texture and upload
    for (u32 i = 0; i < quad_count_; ++i) {
        if (draw_groups_.empty() || draw_groups_.back().ds != quads_[i].texture_ds)
            draw_groups_.push_back({quads_[i].texture_ds, i, 1});
        else draw_groups_.back().count++;
    }
    if (quad_count_ > 0 && fi_ < FRAMES_IN_FLIGHT && instance_mapped_[fi_]) {
        auto* dst = static_cast<UIInstance*>(instance_mapped_[fi_]);
        for (u32 i = 0; i < quad_count_; ++i) dst[i] = quads_[i].inst;
    }
}

void MinimapRenderer::update(const sim::FrameView& view, const Camera& camera,
                             TextureCache& tex_cache,
                             const std::unordered_set<sim::EntityId>* selected_ids, u32 viewport_w,
                             u32 viewport_h, lua_State* L) {
    quads_.clear();
    draw_groups_.clear();
    quad_count_ = 0;
    if (map_w_ <= 0 || map_h_ <= 0) return;

    // Bottom-left corner
    const f32 size = static_cast<f32>(MINIMAP_SIZE);
    const f32 margin = static_cast<f32>(MINIMAP_MARGIN);
    view_ = {margin, static_cast<f32>(viewport_h) - size - margin, size, size};
    area_ = fit_map_area(view_.x, view_.y, view_.w, view_.h, map_w_, map_h_);
    build(view, camera, tex_cache, viewport_w, viewport_h, /*framed=*/true, selected_ids, L);
    upload_quads();
}

std::vector<UIInstance> camera_outline(const std::array<std::array<f32, 2>, 4>& corners,
                                       const MapArea& view) {
    std::vector<UIInstance> runs;
    const f32 lo_x = std::floor(view.x);
    const f32 lo_y = std::floor(view.y);
    const f32 hi_x = std::ceil(view.x + view.w) - 1.0f;
    const f32 hi_y = std::ceil(view.y + view.h) - 1.0f;
    if (hi_x < lo_x || hi_y < lo_y) {
        return runs;
    }
    const auto emit = [&](f32 x, f32 y, f32 w, f32 h) {
        UIInstance q{};
        q.rect[0] = x;
        q.rect[1] = y;
        q.rect[2] = w;
        q.rect[3] = h;
        q.uv[2] = 1.0f;
        q.uv[3] = 1.0f;
        q.color[0] = 1.0f;
        q.color[1] = 1.0f;
        q.color[2] = 0.0f;
        q.color[3] = 1.0f;
        runs.push_back(q);
    };
    for (size_t i = 0; i < corners.size(); ++i) {
        const auto [x0, y0] = corners[i];
        const auto [x1, y1] = corners[(i + 1) % corners.size()];
        if (!std::isfinite(x0) || !std::isfinite(y0) || !std::isfinite(x1) || !std::isfinite(y1)) {
            continue;
        }
        const f32 dx = x1 - x0;
        const f32 dy = y1 - y0;
        f32 t0 = 0.0f;
        f32 t1 = 1.0f;
        const auto inside = [&](f32 p, f32 q) {
            if (p == 0.0f) {
                return q >= 0.0f;
            }
            const f32 r = q / p;
            if (p < 0.0f) {
                t0 = std::max(t0, r);
            } else {
                t1 = std::min(t1, r);
            }
            return t0 <= t1;
        };
        if (!inside(-dx, x0 - view.x) || !inside(dx, view.x + view.w - x0) ||
            !inside(-dy, y0 - view.y) || !inside(dy, view.y + view.h - y0)) {
            continue;
        }
        const f32 sx = x0 + t0 * dx;
        const f32 sy = y0 + t0 * dy;
        const f32 ex = (t1 - t0) * dx;
        const f32 ey = (t1 - t0) * dy;
        const bool along_x = std::abs(ex) >= std::abs(ey);
        const int steps =
            std::max(1, static_cast<int>(std::ceil(std::max(std::abs(ex), std::abs(ey)))));
        f32 run_x = 0.0f;
        f32 run_y = 0.0f;
        f32 run_end = 0.0f;
        bool open = false;
        const auto finish = [&] {
            if (along_x) {
                emit(std::min(run_x, run_end), run_y, std::abs(run_end - run_x) + 1.0f, 1.0f);
            } else {
                emit(run_x, std::min(run_y, run_end), 1.0f, std::abs(run_end - run_y) + 1.0f);
            }
        };
        for (int k = 0; k <= steps; ++k) {
            const f32 t = static_cast<f32>(k) / static_cast<f32>(steps);
            const f32 px = std::clamp(std::floor(sx + t * ex), lo_x, hi_x);
            const f32 py = std::clamp(std::floor(sy + t * ey), lo_y, hi_y);
            if (open && (along_x ? py == run_y : px == run_x)) {
                run_end = along_x ? px : py;
                continue;
            }
            if (open) {
                finish();
            }
            run_x = px;
            run_y = py;
            run_end = along_x ? px : py;
            open = true;
        }
        if (open) {
            finish();
        }
    }
    return runs;
}

std::vector<ResourceIcon> minimap_resource_icons(std::span<const sim::ResourceDeposit> deposits,
                                                 const MapArea& area, f32 map_w, f32 map_h,
                                                 const PlayableRect& playable) {
    std::vector<ResourceIcon> icons;
    if (map_w <= 0.0f || map_h <= 0.0f) {
        return icons;
    }
    for (const sim::ResourceDeposit& d : deposits) {
        if (!deposit_in_rect(d, playable)) {
            continue;
        }
        const auto [x, z] = deposit_centre(d);
        icons.push_back({std::floor(area.x + x / map_w * area.w),
                         std::floor(area.y + z / map_h * area.h), d.type});
    }
    return icons;
}

void MinimapRenderer::paint(const sim::FrameView& view, const Camera& camera,
                            TextureCache& tex_cache, f32 x, f32 y, f32 w, f32 h, u32 viewport_w,
                            u32 viewport_h, const std::unordered_set<sim::EntityId>* selected_ids,
                            lua_State* L, std::vector<UIQuad>& out,
                            const std::optional<PlayableRect>& resources,
                            VkDescriptorSet cartographic, const std::optional<MapArea>& map) {
    quads_.clear();
    if (map_w_ <= 0 || map_h_ <= 0) return;
    view_ = {x, y, w, h};
    area_ = map ? *map : fit_map_area(x, y, w, h, map_w_, map_h_);
    if (area_.w <= 0 || area_.h <= 0) return;
    build(view, camera, tex_cache, viewport_w, viewport_h, /*framed=*/false, selected_ids, L,
          resources, cartographic);
    out.insert(out.end(), quads_.begin(), quads_.end());
}

void MinimapRenderer::paint_direct(const sim::FrameView& view, const Camera& camera,
                                   TextureCache& tex_cache, f32 x, f32 y, f32 w, f32 h,
                                   u32 viewport_w, u32 viewport_h,
                                   const std::unordered_set<sim::EntityId>* selected_ids,
                                   lua_State* L, const std::optional<PlayableRect>& resources,
                                   VkDescriptorSet cartographic) {
    quads_.clear();
    draw_groups_.clear();
    quad_count_ = 0;
    if (map_w_ <= 0 || map_h_ <= 0) return;
    view_ = {x, y, w, h};
    area_ = fit_map_area(x, y, w, h, map_w_, map_h_);
    if (area_.w <= 0 || area_.h <= 0) return;
    build(view, camera, tex_cache, viewport_w, viewport_h, /*framed=*/false, selected_ids, L,
          resources, cartographic);
    upload_quads();
}

void MinimapRenderer::build(const sim::FrameView& view, const Camera& camera,
                            TextureCache& tex_cache, u32 viewport_w, u32 viewport_h, bool framed,
                            const std::unordered_set<sim::EntityId>* selected_ids, lua_State* L,
                            const std::optional<PlayableRect>& resources,
                            VkDescriptorSet cartographic) {
    white_ds_ = tex_cache.fallback_descriptor();
    const f32 sw = static_cast<f32>(viewport_w);
    const f32 sh = static_cast<f32>(viewport_h);
    const auto [ax, ay, aw, ah] = area_;

    // --- Background border (the C++ HUD's own frame, round the whole view) ---
    if (framed)
        emit_quad(view_.x - 2, view_.y - 2, view_.w + 4, view_.h + 4, 0.3f, 0.3f, 0.35f, 0.9f,
                  white_ds_);

    // --- The map: the cartographic frame over the whole view (black past
    // the map, as Moho clears it), else the terrain texture over the map ---
    if (cartographic) {
        emit_quad(view_.x, view_.y, view_.w, view_.h, 1.0f, 1.0f, 1.0f, 1.0f, cartographic);
    } else {
        VkDescriptorSet bg_ds = terrain_ds_ ? terrain_ds_ : white_ds_;
        emit_quad(ax, ay, aw, ah, 1.0f, 1.0f, 1.0f, 1.0f, bg_ds);
    }

    // The icon pass, the deposits' and units' icons (not the projectiles'):
    // none with cam_Free, as CUIWorldView::Render gates the minimap's too
    // (`camera` is the world's, whose cam_Free is everyone's; the minimap's
    // own view takes no spin)
    const bool icon_pass = !camera.free();
    if (icon_pass && resources && view.cur()) {
        for (const ResourceIcon& icon :
             minimap_resource_icons(view.cur()->deposits, area_, map_w_, map_h_, *resources)) {
            const GPUTexture* tex =
                tex_cache.get(icon.type == sim::ResourceDeposit::Mass ? kMassIconTexture
                                                                      : kHydrocarbonIconTexture);
            if (!tex || tex->width == 0) {
                continue;
            }
            const auto half_w = static_cast<f32>(tex->width >> 2) * deposit_icon_scale_;
            const auto half_h = static_cast<f32>(tex->height >> 2) * deposit_icon_scale_;
            emit_quad(icon.x - half_w, icon.y - half_h, 2.0f * half_w, 2.0f * half_h, 1.0f, 1.0f,
                      1.0f, 1.0f, tex->descriptor_set);
        }
    }

    if (icons_) {
        const sim::WorldSnapshot* cur = view.cur();
        const u64 serial = cur ? cur->serial : 0;
        const ReconView* recon = icons_->recon();
        size_t sel_count = 0;
        u64 sel_xor = 0;
        u64 sel_sum = 0;
        if (selected_ids && !selected_ids->empty()) {
            sel_count = selected_ids->size();
            for (sim::EntityId id : *selected_ids) {
                const u64 v = id.key() * 0x9e3779b97f4a7c15ULL;
                sel_xor ^= v;
                sel_sum += v;
            }
        }
        const IconCacheKey key{
            serial,
            area_.x,
            area_.y,
            area_.w,
            area_.h,
            map_w_,
            map_h_,
            icons_->focus_army(),
            recon ? recon->focus_army() : -2,
            recon ? recon->ghosts().size() : 0,
            recon ? recon->fakes().size() : 0,
            sel_count,
            sel_xor,
            sel_sum,
            icon_pass,
            icons_->nis_icons(),
            icons_->weapons_yellow(),
            icons_->team_color_mode(),
            icons_->projectile_icons_on(),
            icons_->icon_scale(),
            icons_->projectile_icon_scale(),
            icons_->packed_atlas_icon_count(),
            tex_cache.epoch(),
            icons_,
            &tex_cache,
        };
        if (icon_cache_valid_ && serial != 0 && key == icon_cache_key_) {
            ++icon_cache_hits_;
            quads_.insert(quads_.end(), cached_icon_quads_.begin(), cached_icon_quads_.end());
        } else {
            ++icon_cache_misses_;
            const size_t before = quads_.size();
            icons_->paint_map(view, area_, map_w_, map_h_, selected_ids, tex_cache, L, quads_,
                              icon_pass);
            // Only cache settled frames (no pending async textures or unbaked atlas icons).
            if (serial != 0 && tex_cache.loading() == 0 && !icons_->has_pending_atlas_updates()) {
                cached_icon_quads_.assign(quads_.begin() + static_cast<std::ptrdiff_t>(before),
                                          quads_.end());
                icon_cache_key_ = key;
                icon_cache_valid_ = true;
            } else {
                icon_cache_valid_ = false;
            }
        }
    }

    // --- Camera frustum box ---
    // Unproject the 4 screen corners to world XZ to get the camera view area
    f32 corners_x[4], corners_z[4];
    bool all_valid = true;
    f32 screen_corners[4][2] = {
        {0, 0},           // top-left
        {sw, 0},          // top-right
        {sw, sh},         // bottom-right
        {0, sh},          // bottom-left
    };

    for (int i = 0; i < 4; i++) {
        if (!camera.screen_to_world(screen_corners[i][0], screen_corners[i][1], sw, sh,
                                    camera.focus_y(), corners_x[i], corners_z[i])) {
            all_valid = false;
            break;
        }
    }

    if (all_valid) {
        std::array<std::array<f32, 2>, 4> corners{};
        for (int i = 0; i < 4; ++i) {
            corners[i] = {ax + corners_x[i] / map_w_ * aw, ay + corners_z[i] / map_h_ * ah};
        }
        for (const UIInstance& run : camera_outline(corners, view_)) {
            emit_quad(run.rect[0], run.rect[1], run.rect[2], run.rect[3], run.color[0],
                      run.color[1], run.color[2], run.color[3], white_ds_);
        }
    }
}

void MinimapRenderer::render(VkCommandBuffer cmd, VkPipelineLayout layout, u32 viewport_w,
                             u32 viewport_h, f32 scale) {
    if (quad_count_ == 0 || fi_ >= FRAMES_IN_FLIGHT || !instance_buf_[fi_].buffer) return;

    // Push viewport size
    f32 vp[2] = {static_cast<f32>(viewport_w) / scale, static_cast<f32>(viewport_h) / scale};
    vkc::push_constants(cmd, layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(f32) * 2, vp);

    // Bind instance buffer
    VkBuffer buf = instance_buf_[fi_].buffer;
    VkDeviceSize offset = 0;
    vkCmdBindVertexBuffers(cmd, 0, 1, &buf, &offset);

    // Draw each group with its descriptor set
    for (auto& group : draw_groups_) {
        if (group.count == 0 || !group.ds) continue;

        // Set scissor to minimap area (with small border margin, clamped to >= 0)
        VkRect2D scissor{};
        scissor.offset.x = std::max(0, static_cast<i32>((view_.x - 2) * scale));
        scissor.offset.y = std::max(0, static_cast<i32>((view_.y - 2) * scale));
        scissor.extent.width = static_cast<u32>((view_.w + 4) * scale);
        scissor.extent.height = static_cast<u32>((view_.h + 4) * scale);
        vkCmdSetScissor(cmd, 0, 1, &scissor);

        vkc::bind_descriptor_sets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &group.ds, 0,
                                  nullptr);

        vkc::draw(cmd, 6, group.count, 0, group.offset);
    }

    // Restore full-screen scissor
    VkRect2D full_scissor{};
    full_scissor.extent = {viewport_w, viewport_h};
    vkCmdSetScissor(cmd, 0, 1, &full_scissor);
}

bool MinimapRenderer::world_at(f32 mx, f32 my, f32& out_wx, f32& out_wz) const {
    if (area_.w <= 0 || area_.h <= 0 || mx < view_.x || mx > view_.x + view_.w || my < view_.y ||
        my > view_.y + view_.h) {
        return false;
    }
    out_wx = (mx - area_.x) / area_.w * map_w_;
    out_wz = (my - area_.y) / area_.h * map_h_;
    return true;
}

bool MinimapRenderer::hit_test(f32 mx, f32 my, u32 /*viewport_w*/, u32 /*viewport_h*/,
                                f32 map_w, f32 map_h,
                                f32& out_wx, f32& out_wz) const {
    return minimap_to_world(view_, area_, mx, my, map_w, map_h, out_wx, out_wz);
}

} // namespace osc::renderer
