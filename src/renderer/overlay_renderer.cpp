#include "renderer/overlay_renderer.hpp"
#include "renderer/renderer.hpp"
#include "sim/build_placement.hpp"
#include "renderer/vk_cmd.hpp"
#include "renderer/beam_renderer.hpp"
#include "renderer/particle_system.hpp"
#include "renderer/trail_renderer.hpp"
#include "renderer/camera.hpp"
#include "renderer/recon_view.hpp"
#include "renderer/texture_cache.hpp"
#include "sim/world_snapshot.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace osc::renderer {

std::vector<std::array<f32, 4>> line_runs(f32 x0, f32 y0, f32 x1, f32 y1, f32 thick, u32 max_runs) {
    std::vector<std::array<f32, 4>> runs;
    const f32 dx = x1 - x0;
    const f32 dy = y1 - y0;
    const f32 width = std::max(2.0f * thick, 1.0f);
    const bool x_major = std::abs(dx) >= std::abs(dy);
    const f32 minor = x_major ? std::abs(dy) : std::abs(dx);
    const u32 steps =
        std::clamp(static_cast<u32>(std::ceil(minor / width)), 1u, std::max(max_runs, 1u));
    runs.reserve(steps);
    for (u32 i = 0; i < steps; ++i) {
        const f32 t0 = static_cast<f32>(i) / static_cast<f32>(steps);
        const f32 t1 = static_cast<f32>(i + 1) / static_cast<f32>(steps);
        const f32 xa = x0 + dx * t0;
        const f32 xb = x0 + dx * t1;
        const f32 ya = y0 + dy * t0;
        const f32 yb = y0 + dy * t1;
        // Along the main axis the step's span; across it, the step's span
        // and the line's width about it
        const f32 half = width * 0.5f;
        const f32 left = std::min(xa, xb) - (x_major ? 0.0f : half);
        const f32 right = std::max(xa, xb) + (x_major ? 0.0f : half);
        const f32 top = std::min(ya, yb) - (x_major ? half : 0.0f);
        const f32 bottom = std::max(ya, yb) + (x_major ? half : 0.0f);
        runs.push_back({left, top, right - left, bottom - top});
    }
    return runs;
}

void OverlayRenderer::init(VkDevice device, VmaAllocator allocator) {
    VkBufferCreateInfo buf_info{};
    buf_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    buf_info.size = MAX_OVERLAY_QUADS * sizeof(UIInstance);
    buf_info.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;

    VmaAllocationCreateInfo alloc_info{};
    alloc_info.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
    alloc_info.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
    alloc_info.requiredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;

    for (u32 i = 0; i < FRAMES_IN_FLIGHT; i++) {
        VmaAllocationInfo info{};
        vmaCreateBuffer(allocator, &buf_info, &alloc_info,
                        &instance_buf_[i].buffer, &instance_buf_[i].allocation, &info);
        instance_mapped_[i] = info.pMappedData;
    }
}

void OverlayRenderer::destroy(VkDevice /*device*/, VmaAllocator allocator) {
    for (u32 i = 0; i < FRAMES_IN_FLIGHT; i++) {
        if (instance_buf_[i].buffer)
            vmaDestroyBuffer(allocator, instance_buf_[i].buffer,
                             instance_buf_[i].allocation);
        instance_buf_[i] = {};
        instance_mapped_[i] = nullptr;
    }
}

bool OverlayRenderer::world_to_screen(f32 wx, f32 wy, f32 wz,
                                       const std::array<f32, 16>& vp,
                                       f32 sw, f32 sh,
                                       f32& out_x, f32& out_y) {
    // Column-major MVP multiply: clip = VP * [wx, wy, wz, 1]
    f32 cx = vp[0]*wx + vp[4]*wy + vp[8]*wz  + vp[12];
    f32 cy = vp[1]*wx + vp[5]*wy + vp[9]*wz  + vp[13];
    // cz unused for 2D projection
    f32 cw = vp[3]*wx + vp[7]*wy + vp[11]*wz + vp[15];

    if (cw <= 0.001f) return false; // behind camera

    f32 ndc_x = cx / cw;
    f32 ndc_y = cy / cw;

    // NDC [-1,1] → screen pixels
    // Our projection Y-flips, so ndc_y=-1 → top (0), ndc_y=+1 → bottom (sh)
    out_x = (ndc_x + 1.0f) * 0.5f * sw;
    out_y = (ndc_y + 1.0f) * 0.5f * sh;
    return true;
}

std::vector<std::array<f32, 4>> convex_rows(const std::array<f32, 4>& xs,
                                            const std::array<f32, 4>& ys, f32 row) {
    std::vector<std::array<f32, 4>> rows;
    const f32 top = *std::min_element(ys.begin(), ys.end());
    const f32 bottom = *std::max_element(ys.begin(), ys.end());
    const int count = row > 0.0f ? static_cast<int>(std::ceil((bottom - top) / row)) : 0;
    for (int k = 0; k < count; ++k) {
        const f32 y = top + static_cast<f32>(k) * row;
        const f32 mid = y + row * 0.5f;
        f32 left = 1e9f;
        f32 right = -1e9f;
        for (size_t i = 0; i < 4; ++i) {
            const size_t j = (i + 1) % 4;
            const f32 y0 = ys[i];
            const f32 y1 = ys[j];
            if ((mid < y0) == (mid < y1)) {
                continue;
            }
            const f32 x = xs[i] + (xs[j] - xs[i]) * (mid - y0) / (y1 - y0);
            left = std::min(left, x);
            right = std::max(right, x);
        }
        if (right > left) {
            rows.push_back({left, y, right - left, row});
        }
    }
    return rows;
}

std::vector<StructurePad> structure_pads(const sim::FrameView& view, i32 army) {
    std::vector<StructurePad> pads;
    view.for_each_unit([&](const sim::EntityRecord& e) {
        if (!e.is_unit || !e.is_structure || e.army != army || e.is_dying) {
            return;
        }
        const sim::Vector3 pos = view.position(e);
        pads.push_back({sim::StructureSite::of(pos.x, pos.z, e.footprint_size_x, e.footprint_size_z,
                                               e.skirt_size_x, e.skirt_size_z, e.skirt_offset_x,
                                               e.skirt_offset_z),
                        pos.x, pos.y, pos.z, e.id});
    });
    return pads;
}

void OverlayRenderer::emit_quad(f32 x, f32 y, f32 w, f32 h,
                                 f32 r, f32 g, f32 b, f32 a) {
    if (quad_count_ >= MAX_OVERLAY_QUADS) return;
    UIInstance inst{};
    inst.rect[0] = x; inst.rect[1] = y; inst.rect[2] = w; inst.rect[3] = h;
    inst.uv[0] = 0; inst.uv[1] = 0; inst.uv[2] = 1; inst.uv[3] = 1;
    inst.color[0] = r; inst.color[1] = g; inst.color[2] = b; inst.color[3] = a;
    quads_.push_back(inst);
    quad_count_++;
}

void OverlayRenderer::emit_line(f32 x0, f32 y0, f32 x1, f32 y1, f32 thick, f32 r, f32 g, f32 b,
                                f32 a) {
    if (quad_count_ >= MAX_OVERLAY_QUADS) return;
    const f32 dx = x1 - x0;
    const f32 dy = y1 - y0;
    const f32 width = std::max(2.0f * thick, 1.0f);
    const bool x_major = std::abs(dx) >= std::abs(dy);
    const f32 minor = x_major ? std::abs(dy) : std::abs(dx);
    const u32 steps = std::clamp(static_cast<u32>(std::ceil(minor / width)), 1u, 256u);
    const f32 half = width * 0.5f;
    const f32 inv_steps = 1.0f / static_cast<f32>(steps);
    for (u32 i = 0; i < steps && quad_count_ < MAX_OVERLAY_QUADS; ++i) {
        const f32 t0 = static_cast<f32>(i) * inv_steps;
        const f32 t1 = static_cast<f32>(i + 1) * inv_steps;
        const f32 xa = x0 + dx * t0;
        const f32 xb = x0 + dx * t1;
        const f32 ya = y0 + dy * t0;
        const f32 yb = y0 + dy * t1;
        const f32 left = std::min(xa, xb) - (x_major ? 0.0f : half);
        const f32 right = std::max(xa, xb) + (x_major ? 0.0f : half);
        const f32 top = std::min(ya, yb) - (x_major ? half : 0.0f);
        const f32 bottom = std::max(ya, yb) + (x_major ? half : 0.0f);
        emit_quad(left, top, right - left, bottom - top, r, g, b, a);
    }
}

std::vector<PadOutline> build_outlines(const std::vector<StructurePad>& pads,
                                       const BuildGhost& ghost, const AdjacencyBonus& bonus) {
    std::vector<const BuildGhost*> sites{&ghost};
    for (const BuildGhost& site : ghost.line) sites.push_back(&site);

    // A site lit is a mesh no longer dim, which Moho's scan passes over
    std::vector<bool> lit(pads.size(), false);
    std::vector<bool> site_lit(sites.size(), false);
    for (size_t i = 0; i < pads.size(); ++i) {
        for (size_t g = 0; g < sites.size(); ++g) {
            const BuildGhost& site = *sites[g];
            if (!site.valid || site_lit[g]) continue;
            const sim::StructureSite site_pad{site.pad_x0, site.pad_z0, site.pad_x1, site.pad_z1};
            if (pads[i].site.touches(site_pad) && bonus && bonus(pads[i].id, site.blueprint_id)) {
                lit[i] = true;
                site_lit[g] = true;
                break;
            }
        }
    }
    std::vector<PadOutline> out;
    out.reserve(sites.size() + pads.size());
    for (size_t g = 0; g < sites.size(); ++g) {
        const BuildGhost& site = *sites[g];
        out.push_back({{site.pad_x0, site.pad_z0, site.pad_x1, site.pad_z1},
                       site.y,
                       !site.valid   ? kOutlineInvalid
                       : site_lit[g] ? kOutlineLit
                                     : kOutlineDim});
    }
    for (size_t i = 0; i < pads.size(); ++i)
        out.push_back({pads[i].site, pads[i].y, lit[i] ? kOutlineLit : kOutlineDim});
    return out;
}

namespace {

/// Moho's lifebar console defaults (faf-re CWldSession.cpp): ui_LifebarWidth,
/// ui_lifebarHeight and ui_LifebarOffset in world units, ui_LifebarLOD the
/// zoom bars show below, and the ui_LifeBar*/ui_*BarColor colours.
constexpr f32 kLifebarWidth = 1.5f;
constexpr f32 kLifebarHeight = 0.125f;
constexpr f32 kLifebarOffset = 0.1f;
constexpr f32 kLifebarLod = 200.0f;
constexpr f32 kLifebarRowGap = 2.0f;
constexpr f32 kLifebarMinFill = 2.0f;
constexpr u32 kLifebarBackdrop = 0xFF000000u;
constexpr u32 kLifeBarGood = 0xFF00FF00u;
constexpr u32 kLifeBarMed = 0xFFFFFF00u;
constexpr u32 kLifeBarBad = 0xFFFF0000u;
constexpr f32 kLifeBarGoodCutoff = 0.75f;
constexpr f32 kLifeBarBadCutoff = 0.25f;
constexpr u32 kFuelBar = 0xFFF4EC4Du;
constexpr u32 kFuelWarning = 0xFFFF0000u;
constexpr u32 kShieldBar = 0xFF00C3F7u;
constexpr u32 kProgressBar = 0xFFFF9900u;
constexpr f32 kFuelEmptyBlinkRate = 0.1f;

} // namespace

void OverlayRenderer::emit_argb(f32 left, f32 top, f32 right, f32 bottom, u32 argb) {
    emit_quad(left, top, right - left, bottom - top, static_cast<f32>((argb >> 16) & 0xFF) / 255.0f,
              static_cast<f32>((argb >> 8) & 0xFF) / 255.0f, static_cast<f32>(argb & 0xFF) / 255.0f,
              static_cast<f32>((argb >> 24) & 0xFF) / 255.0f);
}

void OverlayRenderer::emit_lifebars(const sim::EntityRecord& e, const sim::Vector3& pos, f32 cx,
                                    f32 cy, const f32 right[3], const f32 up[3],
                                    const std::array<f32, 16>& vp, f32 sw, f32 sh,
                                    bool fuel_blink) {
    // Who gets bars (CWldSession::RenderStrategicIcons): zoomed in closer
    // than ui_LifebarLOD, not dead, its blueprint's LifeBarRender; the
    // player's and allies' units, another's only while hovered (its health
    // known: the caller drew only seen ones); none for a unit being upgraded
    // (the upgrade's own progress shows), one on a transport unless the
    // show_attached_unit_lifebars option says, or one whose
    // Display.HideLifebars.
    if (e.is_dying || !e.life_bar_render) return;
    const bool friendly = !recon_ || recon_->friendly(e.army);
    if (!friendly && e.id != hovered_) return;
    if (e.being_upgraded || (e.attached && !attached_lifebars_) || e.hide_lifebars) return;

    // Its size in world units at its own depth, so bars shrink as the
    // camera pulls back; the stack hangs below the unit along the camera's
    // up axis by its blueprint's LifeBarOffset (DrawUnitLifebars).
    f32 rx = 0, ry = 0;
    if (!world_to_screen(pos.x + right[0], pos.y + right[1], pos.z + right[2], vp, sw, sh, rx,
                         ry)) {
        return;
    }
    const f32 px_per_unit = std::hypot(rx - cx, ry - cy);
    const f32 bar_w = px_per_unit * (e.life_bar_size > 0 ? e.life_bar_size : kLifebarWidth);
    const f32 bar_h = px_per_unit * (e.life_bar_height > 0 ? e.life_bar_height : kLifebarHeight);
    const f32 drop = e.life_bar_offset + kLifebarOffset;
    f32 ax = 0, ay = 0;
    if (!world_to_screen(pos.x - up[0] * drop, pos.y - up[1] * drop, pos.z - up[2] * drop, vp, sw,
                         sh, ax, ay)) {
        return;
    }
    ax = std::floor(ax);
    ay = std::floor(ay);
    const f32 left = ax - bar_w * 0.5f;
    const f32 right_edge = left + bar_w;
    const f32 top = ay - bar_h * 0.5f;

    f32 health = e.max_health > 0 ? e.health / e.max_health : 1.0f;
    if (!(health < 1.0f)) health = 1.0f;
    if (health < 0.0f) health = 0.0f;
    const u32 health_color = health > kLifeBarGoodCutoff  ? kLifeBarGood
                             : health > kLifeBarBadCutoff ? kLifeBarMed
                                                          : kLifeBarBad;

    // Rows two and three: a shield's, then fuel (or, with no fuel at all,
    // work progress); without a shield, one row of whichever of fuel and
    // work progress is further along. Empty fuel blinks in the warning
    // colour, full.
    constexpr f32 kNoFuel = -1.0f;
    f32 second = 0, third = 0;
    u32 second_color = 0, third_color = 0;
    if (e.is_unit) {
        if (e.shield_ratio > 0) {
            second_color = kShieldBar;
            second = e.shield_ratio;
            if (!(e.fuel_ratio > kNoFuel)) {
                third_color = kProgressBar;
                third = e.work_progress;
            } else {
                third_color = kFuelBar;
                third = e.fuel_ratio;
                if (!(e.fuel_ratio > 0.0f) && fuel_blink) {
                    third_color = kFuelWarning;
                    third = 1.0f;
                }
            }
        } else {
            if (e.fuel_ratio > e.work_progress) {
                second_color = kFuelBar;
                second = e.fuel_ratio;
            } else {
                second_color = kProgressBar;
                second = e.work_progress;
            }
            if (e.fuel_ratio > kNoFuel && !(e.fuel_ratio > 0.0f) && fuel_blink) {
                second_color = kFuelWarning;
                second = 1.0f;
            }
        }
        second = std::clamp(second, 0.0f, 1.0f);
        third = std::clamp(third, 0.0f, 1.0f);
    }

    const f32 second_top = top + bar_h + kLifebarRowGap;
    const f32 third_top = second_top + bar_h + kLifebarRowGap;
    emit_argb(left, top, right_edge, top + bar_h, kLifebarBackdrop);
    if (second > 0) {
        emit_argb(left, second_top, right_edge, second_top + bar_h, kLifebarBackdrop);
        if (third > 0) emit_argb(left, third_top, right_edge, third_top + bar_h, kLifebarBackdrop);
    }
    // The fills, inset a pixel
    const f32 track = bar_w - 1.0f;
    const f32 fill_h = std::max(kLifebarMinFill, (bar_h - kLifebarRowGap) + 1.0f);
    emit_argb(left + 1.0f, top + 1.0f, left + health * track, top + fill_h, health_color);
    if (second > 0) {
        emit_argb(left + 1.0f, second_top + 1.0f, left + second * track, second_top + fill_h,
                  second_color);
        if (third > 0)
            emit_argb(left + 1.0f, third_top + 1.0f, left + third * track, third_top + fill_h,
                      third_color);
    }
}

void OverlayRenderer::update(const sim::FrameView& view, sim::WorldEvents& events,
                             const Camera& camera, const std::array<f32, 16>& vp_matrix,
                             const std::unordered_set<sim::EntityId>* selected_ids,
                             TextureCache& tex_cache, u32 viewport_w, u32 viewport_h,
                             i32 game_result, f32 dt, const Frustum* frustum) {
    quads_.clear();
    quads_.reserve(MAX_OVERLAY_QUADS);
    quad_count_ = 0;
    white_ds_ = tex_cache.fallback_descriptor();
    static const sim::WorldSnapshot kNoWorld;
    const sim::WorldSnapshot& snap = view.cur() ? *view.cur() : kNoWorld;

    f32 sw = static_cast<f32>(viewport_w);
    f32 sh = static_cast<f32>(viewport_h);

    // Camera distance for LOD (skip overlays when very far)
    f32 cam_dist = camera.eye_distance();

    // Eye position for distance culling
    f32 eye_x, eye_y, eye_z;
    camera.eye_position(eye_x, eye_y, eye_z);

    // A death draws nothing of the engine's own: its effects are the unit
    // script's (FA's CreateDefault*Explosion emitters, through the particle
    // system). The flash the engine drew in their stead before they worked
    // showed as a square.
    events.deaths.clear();

    // The unit bars are the icon pass's (RenderStrategicIcons): none while
    // the view spins or is free (CUIWorldView::Render)
    if (camera.icons_visible())
        add_unit_overlays(view, snap, camera, vp_matrix, selected_ids, frustum, sw, sh, cam_dist);
    if (selected_ids && !selected_ids->empty() && cam_dist < 600.0f)
        add_intel_rings(view, snap, vp_matrix, selected_ids, sw, sh);
    if (cam_dist < 600.0f) add_beams(view, vp_matrix, sw, sh, eye_x, eye_z);
    if (cam_dist < 600.0f && quad_count_ < MAX_OVERLAY_QUADS)
        add_effect_particles(view, snap, vp_matrix, sw, sh, eye_x, eye_z);
    if (game_result != 0) add_game_over_banner(game_result, sw, sh);

    // Upload to GPU
    if (!quads_.empty() && instance_mapped_[fi_]) {
        u32 count = std::min(quad_count_, MAX_OVERLAY_QUADS);
        std::memcpy(instance_mapped_[fi_], quads_.data(),
                    count * sizeof(UIInstance));
    }
}

void OverlayRenderer::add_unit_overlays(const sim::FrameView& view, const sim::WorldSnapshot& snap,
                                        const Camera& camera, const std::array<f32, 16>& vp_matrix,
                                        const std::unordered_set<sim::EntityId>* selected_ids,
                                        const Frustum* frustum, f32 sw, f32 sh, f32 cam_dist) {
    // Nothing in this pass draws when unit bars are off or zoomed past both
    // lifebar and chevron/cargo cutoffs: skip scanning all entities.
    const bool lifebars_active = camera.zoom() < kLifebarLod;
    const bool extras_active = cam_dist < 400.0f;
    if (!unit_bars_ || (!lifebars_active && !extras_active)) return;

    const auto cam_view = camera.view();
    const f32 right[3] = {cam_view[0], cam_view[4], cam_view[8]};
    const f32 up[3] = {cam_view[1], cam_view[5], cam_view[9]};
    const bool fuel_blink = std::fmod(view.time() * kFuelEmptyBlinkRate, 1.0) > 0.5;

    view.for_each_unit([&](const sim::EntityRecord& entity) {
        if (quad_count_ >= MAX_OVERLAY_QUADS) return;
        if (!entity.is_unit) return;

        auto pos = view.position(entity);

        // Frustum cull before recon intel lookup so off-screen units skip sight().
        if (frustum && !frustum->is_sphere_visible(pos.x, pos.y, pos.z, 10.0f)) return;
        if (recon_ && recon_->sight(entity) != Sight::Seen) return;

        // Project unit position to screen
        f32 sx, sy;
        if (!world_to_screen(pos.x, pos.y, pos.z, vp_matrix, sw, sh, sx, sy)) return;

        // --- Lifebars (Moho's lifebar pass) ---
        if (lifebars_active) {
            emit_lifebars(entity, pos, sx, sy, right, up, vp_matrix, sw, sh, fuel_blink);
        }
        if (!extras_active) return;

        const sim::EntityRecord* unit = &entity;
        // --- Veterancy indicators (gold chevrons above health bar) ---
        if (unit->vet_level > 0) {
            const f32 hp_frac = (entity.max_health > 0) ? entity.health / entity.max_health : 1.0f;
            const bool is_selected = selected_ids && selected_ids->count(entity.id) > 0;
            if (hp_frac < 0.999f || is_selected) {
                constexpr f32 CHEV_SIZE = 5.0f;      // each chevron square
                constexpr f32 CHEV_GAP = 1.5f;       // gap between chevrons
                constexpr f32 CHEV_Y_OFFSET = 26.0f; // above health bar
                u8 vl = unit->vet_level;
                if (vl > 5) vl = 5;
                f32 total_w = vl * CHEV_SIZE + (vl - 1) * CHEV_GAP;
                f32 start_x = sx - total_w * 0.5f;
                f32 cy = sy - CHEV_Y_OFFSET;
                for (u8 v = 0; v < vl; v++) {
                    f32 cx = start_x + v * (CHEV_SIZE + CHEV_GAP);
                    emit_quad(cx, cy, CHEV_SIZE, CHEV_SIZE, 1.0f, 0.85f, 0.1f, 0.9f); // gold
                }
            }
        }

        // --- Transport cargo indicators (small dots below unit) ---
        if (unit->cargo_count > 0) {
            constexpr f32 CARGO_DOT = 4.0f;
            constexpr f32 CARGO_GAP = 2.0f;
            constexpr f32 CARGO_Y = 8.0f; // below unit center
            u32 cargo_count = unit->cargo_count;
            if (cargo_count > 8) cargo_count = 8; // cap display at 8
            f32 total_cw = cargo_count * CARGO_DOT + (cargo_count - 1) * CARGO_GAP;
            f32 cx_start = sx - total_cw * 0.5f;
            for (u32 ci = 0; ci < cargo_count; ci++) {
                f32 cx = cx_start + ci * (CARGO_DOT + CARGO_GAP);
                emit_quad(cx, sy + CARGO_Y, CARGO_DOT, CARGO_DOT,
                          0.3f, 0.8f, 1.0f, 0.8f); // light blue
            }
        }
    });
}

void OverlayRenderer::add_intel_rings(const sim::FrameView& view, const sim::WorldSnapshot& snap,
                                      const std::array<f32, 16>& vp_matrix,
                                      const std::unordered_set<sim::EntityId>* selected_ids, f32 sw,
                                      f32 sh) {
    constexpr u32 INTEL_SEGMENTS = 24;
    constexpr f32 INTEL_LINE_THICK = 1.5f;
    constexpr f32 PI2 = 6.2831853f;

    for (sim::EntityId uid : *selected_ids) {
        auto* e = view.find(uid);
        if (!e || !e->is_unit) continue;
        auto pos = view.position(*e);

        for (const auto& intel : snap.intel_of(*e)) {
            // Captured with a radius of at least 1; ringed when on.
            if (!intel.enabled || !intel_ring_types_.count(intel.type.str())) continue;

            // Color by intel type
            f32 cr = 0, cg = 0, cb = 0, ca = 0.35f;
            switch (intel.type.kind) {
            case sim::IntelType::Radar:
                cg = 0.8f;
                cb = 0.3f;
                break;
            case sim::IntelType::Sonar:
                cg = 0.4f;
                cb = 0.9f;
                break;
            case sim::IntelType::Omni:
                cr = 0.9f;
                cg = 0.9f;
                cb = 0.3f;
                break;
            case sim::IntelType::Vision:
                cg = 0.6f;
                ca = 0.2f;
                break;
            default: continue; // skip unknown intel types
            }

            f32 radius = intel.radius;
            f32 prev_sx2 = 0, prev_sy2 = 0;
            bool prev_valid2 = false;

            for (u32 i = 0; i <= INTEL_SEGMENTS; i++) {
                f32 angle = PI2 * static_cast<f32>(i) / INTEL_SEGMENTS;
                f32 wx = pos.x + radius * std::cos(angle);
                f32 wz = pos.z + radius * std::sin(angle);

                f32 sx_pt = 0, sy_pt = 0;
                bool valid = world_to_screen(wx, pos.y, wz, vp_matrix, sw, sh, sx_pt, sy_pt);

                if (valid && prev_valid2 && i > 0) {
                    f32 ldx = sx_pt - prev_sx2;
                    f32 ldy = sy_pt - prev_sy2;
                    f32 len = std::sqrt(ldx * ldx + ldy * ldy);
                    if (len >= 1.0f) {
                        emit_line(prev_sx2, prev_sy2, sx_pt, sy_pt, INTEL_LINE_THICK, cr, cg, cb,
                                  ca);
                    }
                }

                prev_sx2 = sx_pt;
                prev_sy2 = sy_pt;
                prev_valid2 = valid;
            }
        }
    }
}

void OverlayRenderer::add_beams(const sim::FrameView& view, const std::array<f32, 16>& vp_matrix,
                                f32 sw, f32 sh, f32 eye_x, f32 eye_z) {
    view.for_each_beam([&](const sim::EntityRecord& entity) {
        if (!entity.is_collision_beam || !entity.beam_enabled) return;
        if (beams_ && beams_->drew_on_entity(entity.id)) return; // drawn as FA's

        auto src_pos = view.position(entity);
        auto dst_pos = view.beam_end(entity);
        // A beam shows where the player's army sees either end
        // (CEfxBeam::CanSeeCam; M215b).
        if (recon_ && !recon_->sees_beam(view, src_pos, dst_pos)) return;

        f32 dx = src_pos.x - eye_x;
        f32 dz = src_pos.z - eye_z;
        if (dx * dx + dz * dz > 600.0f * 600.0f) return;

        f32 sx0, sy0, sx1, sy1;
        if (!world_to_screen(src_pos.x, src_pos.y, src_pos.z, vp_matrix, sw, sh, sx0, sy0)) return;
        if (!world_to_screen(dst_pos.x, dst_pos.y, dst_pos.z, vp_matrix, sw, sh, sx1, sy1)) return;

        f32 ldx = sx1 - sx0, ldy = sy1 - sy0;
        f32 len = std::sqrt(ldx * ldx + ldy * ldy);
        if (len < 2.0f) return;

        constexpr f32 BEAM_THICK = 3.5f; // thicker for weapons
        // Red/orange for weapon beams
        emit_line(sx0, sy0, sx1, sy1, BEAM_THICK, 1.0f, 0.4f, 0.1f, 0.8f);
    });
}

void OverlayRenderer::add_effect_particles(const sim::FrameView& view,
                                           const sim::WorldSnapshot& snap,
                                           const std::array<f32, 16>& vp_matrix, f32 sw, f32 sh,
                                           f32 eye_x, f32 eye_z) {
    for (const sim::EffectRecord& fx : snap.effects) {
        const sim::EffectRecord* fx_ptr = &fx;

        auto type = fx_ptr->type;

        // Dispatch by effect type so each effect checks only the renderers that can draw it.
        switch (type) {
        case sim::EffectType::DECAL:
        case sim::EffectType::SPLAT: continue;
        case sim::EffectType::BEAM_EMITTER:
        case sim::EffectType::ATTACHED_BEAM:
        case sim::EffectType::BEAM_ENTITY_TO_ENTITY:
            if (beams_ && beams_->drew_effect(fx_ptr->id)) continue;
            break;
        case sim::EffectType::TRAIL_EMITTER:
            if (trails_ && trails_->claims(fx_ptr->id)) continue;
            break;
        case sim::EffectType::ATTACHED_EMITTER:
            if (beams_ && beams_->drew_effect(fx_ptr->id)) {
                continue;
            }
            [[fallthrough]];
        case sim::EffectType::EMITTER_AT_ENTITY:
        case sim::EffectType::EMITTER_AT_BONE:
        case sim::EffectType::LIGHT_PARTICLE:
        case sim::EffectType::LIGHT_PARTICLE_INTEL:
            if (particles_ && particles_->claims(fx_ptr->id)) continue;
            break;
        }

        // Resolve effect world position from parent entity + offset
        f32 wx = fx_ptr->offset_x;
        f32 wy = fx_ptr->offset_y;
        f32 wz = fx_ptr->offset_z;

        if (fx_ptr->entity_id) {
            auto* parent = view.find(fx_ptr->entity_id);
            if (!parent) continue;
            auto pp = view.position(*parent);
            wx += pp.x;
            wy += pp.y;
            wz += pp.z;
        }

        // Distance cull
        f32 dx = wx - eye_x;
        f32 dz = wz - eye_z;
        if (dx * dx + dz * dz > 500.0f * 500.0f) continue;

        // Beam entity-to-entity: draw line between two entities
        if (type == sim::EffectType::BEAM_ENTITY_TO_ENTITY) {
            if (!fx_ptr->target_entity_id) {
                continue;
            }
            auto* target = view.find(fx_ptr->target_entity_id);
            if (!target) continue;

            auto tp = view.position(*target);
            if (recon_ && !recon_->sees_beam(view, {wx, wy, wz}, tp)) continue;
            f32 sx0, sy0, sx1, sy1;
            if (!world_to_screen(wx, wy, wz, vp_matrix, sw, sh, sx0, sy0)) continue;
            if (!world_to_screen(tp.x, tp.y, tp.z, vp_matrix, sw, sh, sx1, sy1)) continue;

            f32 ldx2 = sx1 - sx0, ldy2 = sy1 - sy0;
            f32 len = std::sqrt(ldx2 * ldx2 + ldy2 * ldy2);
            if (len < 2.0f) continue;

            f32 thick = fx_ptr->thickness;
            if (thick < 1.0f) thick = 2.0f;
            emit_line(sx0, sy0, sx1, sy1, thick, 0.8f, 0.9f, 1.0f, 0.6f); // pale blue beam
            continue;
        }

        // Attached beam: draw a line from entity in forward direction
        if (type == sim::EffectType::ATTACHED_BEAM) {
            f32 beam_len = fx_ptr->length;
            if (beam_len < 1.0f) beam_len = 5.0f;

            f32 sx0, sy0, sx1, sy1;
            if (!world_to_screen(wx, wy, wz, vp_matrix, sw, sh, sx0, sy0)) continue;
            // Use entity heading to orient the beam
            f32 fwd_x = 0.0f, fwd_y = 0.0f, fwd_z = 1.0f;
            if (fx_ptr->entity_id) {
                auto* beam_parent = view.find(fx_ptr->entity_id);
                if (beam_parent) {
                    const auto q = view.orientation(*beam_parent);
                    fwd_x = 2.0f * (q.x * q.z + q.w * q.y);
                    fwd_y = 2.0f * (q.y * q.z - q.w * q.x);
                    fwd_z = 1.0f - 2.0f * (q.x * q.x + q.y * q.y);
                }
            }
            if (recon_ && !recon_->sees_beam(view, {wx, wy, wz},
                                             {wx + fwd_x * beam_len, wy + fwd_y * beam_len,
                                              wz + fwd_z * beam_len}))
                continue;
            if (!world_to_screen(wx + fwd_x * beam_len, wy + fwd_y * beam_len,
                                 wz + fwd_z * beam_len, vp_matrix, sw, sh, sx1, sy1))
                continue;

            f32 ldx2 = sx1 - sx0, ldy2 = sy1 - sy0;
            f32 len = std::sqrt(ldx2 * ldx2 + ldy2 * ldy2);
            if (len >= 2.0f) {
                f32 thick = fx_ptr->thickness;
                if (thick < 1.0f) thick = 2.0f;
                emit_line(sx0, sy0, sx1, sy1, thick, 0.6f, 0.8f, 1.0f, 0.5f);
            }
            continue;
        }

        // An emitter shows where the player's army sees it
        // (CEfxEmitter::CanSeeCam; M215b).
        if (recon_ && !recon_->sees_at(view, -1, wx, wz)) continue;

        // Project position for particle effects
        f32 sx_fx, sy_fx;
        if (!world_to_screen(wx, wy, wz, vp_matrix, sw, sh, sx_fx, sy_fx)) continue;

        // Emitter particles: small colored dot at effect position
        f32 psize = 4.0f * fx_ptr->scale;
        // Color by army (simple hash)
        f32 pr = 0.7f, pg = 0.7f, pb = 0.7f;
        if (const auto* brain = snap.army(fx_ptr->army)) {
            if (brain->has_color) {
                pr = brain->r / 255.0f;
                pg = brain->g / 255.0f;
                pb = brain->b / 255.0f;
            }
        }

        emit_quad(sx_fx - psize * 0.5f, sy_fx - psize * 0.5f, psize, psize, pr, pg, pb, 0.7f);
    }
}

void OverlayRenderer::add_game_over_banner(i32 game_result, f32 sw, f32 sh) {
    // Full-screen dark overlay
    emit_quad(0, 0, sw, sh, 0.0f, 0.0f, 0.0f, 0.5f);

    // Centered banner bar
    f32 banner_w = 400.0f;
    f32 banner_h = 60.0f;
    f32 bx = (sw - banner_w) * 0.5f;
    f32 by = sh * 0.35f;

    // Banner background
    emit_quad(bx, by, banner_w, banner_h, 0.05f, 0.05f, 0.1f, 0.9f);

    // Color accent stripe at top of banner
    f32 ar = 0, ag = 0, ab = 0;
    if (game_result == 1) {
        ag = 0.8f;
        ab = 0.2f;
    } // victory = green
    if (game_result == 2) {
        ar = 0.9f;
        ag = 0.1f;
    } // defeat = red
    if (game_result == 3) {
        ar = 0.5f;
        ag = 0.5f;
        ab = 0.5f;
    } // draw = grey
    emit_quad(bx, by, banner_w, 4.0f, ar, ag, ab, 1.0f);

    // Sub-banner hint: "Press R to restart"
    f32 hint_w = 200.0f;
    f32 hint_h = 24.0f;
    f32 hx = (sw - hint_w) * 0.5f;
    f32 hy = by + banner_h + 10.0f;
    emit_quad(hx, hy, hint_w, hint_h, 0.1f, 0.1f, 0.15f, 0.7f);
}

void OverlayRenderer::render(VkCommandBuffer cmd, VkPipelineLayout layout, const Drawn& drawn,
                             const VkRect2D& area, f32 scale) const {
    if (drawn.quads == 0 || !white_ds_) {
        return;
    }

    f32 vp[2] = {static_cast<f32>(area.extent.width) / scale,
                 static_cast<f32>(area.extent.height) / scale};
    vkc::push_constants(cmd, layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(f32) * 2, vp);
    vkc::set_area(cmd, area);

    vkc::bind_descriptor_sets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &white_ds_, 0,
                              nullptr);

    VkBuffer buf = instance_buf_[drawn.slot].buffer;
    VkDeviceSize offset = 0;
    vkCmdBindVertexBuffers(cmd, 0, 1, &buf, &offset);

    vkc::draw(cmd, 6, drawn.quads, 0, 0);
}

} // namespace osc::renderer
