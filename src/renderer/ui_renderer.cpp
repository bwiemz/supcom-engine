#include "renderer/ui_renderer.hpp"
#include "renderer/vk_cmd.hpp"
#include "core/utf8.hpp"
#include "ui/lazyvar.hpp"
#include "ui/font_metrics_provider.hpp"
#include "ui/scroll.hpp"
#include "ui/ui_layout.hpp"
#include "ui/world_view.hpp"

#include <spdlog/spdlog.h>
#include <vk_mem_alloc.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>

extern "C" {
#include <lauxlib.h>
#include <lhost.h>
#include <lua.h>
}

namespace osc::renderer {

using ui::read_lazyvar;

ClipRect ClipRect::intersect(const ClipRect& a, const ClipRect& b) {
    i32 x0 = std::max(a.x, b.x);
    i32 y0 = std::max(a.y, b.y);
    i32 x1 = std::min(a.x + a.w, b.x + b.w);
    i32 y1 = std::min(a.y + a.h, b.y + b.h);
    if (x1 <= x0 || y1 <= y0) return {0, 0, 0, 0};
    return {x0, y0, x1 - x0, y1 - y0};
}

void UIRenderer::init(VkDevice device, VmaAllocator allocator) {
    (void)device;
    allocator_ = allocator;
    warned_full_ = false;
    // Create persistently-mapped instance buffer for UI quads (grows dynamically if exceeded).
    VkBufferCreateInfo buf_info{};
    buf_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    buf_info.size = sizeof(UIInstance) * MAX_UI_QUADS;
    buf_info.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;

    VmaAllocationCreateInfo alloc_info{};
    alloc_info.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
    alloc_info.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                       VMA_ALLOCATION_CREATE_MAPPED_BIT;
    alloc_info.requiredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;

    for (u32 i = 0; i < FRAMES_IN_FLIGHT; i++) {
        VmaAllocationInfo result_info{};
        if (vmaCreateBuffer(allocator, &buf_info, &alloc_info,
                            &instance_buf_[i].buffer, &instance_buf_[i].allocation,
                            &result_info) != VK_SUCCESS) {
            spdlog::error("UIRenderer: failed to create instance buffer");
            return;
        }
        instance_mapped_[i] = result_info.pMappedData;
        instance_capacity_[i] = MAX_UI_QUADS;
    }
}

bool UIRenderer::ensure_instance_capacity(u32 needed) {
    if (needed <= instance_capacity_[fi_] && instance_mapped_[fi_] != nullptr) {
        return true;
    }
    if (allocator_ == VK_NULL_HANDLE) {
        return false;
    }

    u32 capacity = std::max(instance_capacity_[fi_], MAX_UI_QUADS);
    while (capacity < needed) {
        const u32 doubled = capacity * 2u;
        if (doubled <= capacity) {
            capacity = needed;
            break;
        }
        capacity = doubled;
    }

    VkBufferCreateInfo buf_info{};
    buf_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    buf_info.size = static_cast<VkDeviceSize>(sizeof(UIInstance)) * capacity;
    buf_info.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;

    VmaAllocationCreateInfo alloc_info{};
    alloc_info.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
    alloc_info.flags =
        VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    alloc_info.requiredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;

    AllocatedBuffer grown{};
    VmaAllocationInfo result_info{};
    if (vmaCreateBuffer(allocator_, &buf_info, &alloc_info, &grown.buffer, &grown.allocation,
                        &result_info) == VK_SUCCESS &&
        result_info.pMappedData != nullptr) {
        // Safe to destroy the slot's previous buffer: its prior frame fence was
        // waited on before this slot's update()/reuse_frame() ran.
        if (instance_buf_[fi_].buffer) {
            vmaDestroyBuffer(allocator_, instance_buf_[fi_].buffer, instance_buf_[fi_].allocation);
        }
        instance_buf_[fi_] = grown;
        instance_mapped_[fi_] = result_info.pMappedData;
        instance_capacity_[fi_] = capacity;
        return true;
    }
    if (grown.buffer) {
        vmaDestroyBuffer(allocator_, grown.buffer, grown.allocation);
    }
    if (!warned_full_) {
        spdlog::warn("UIRenderer: frame needs {} quads, but buffer holds {}; the rest go undrawn",
                     needed, instance_capacity_[fi_]);
        warned_full_ = true;
    }
    return false;
}

void UIRenderer::argb_to_rgba(u32 argb, f32 out[4]) {
    out[0] = static_cast<f32>((argb >> 16) & 0xFF) / 255.0f; // R
    out[1] = static_cast<f32>((argb >> 8) & 0xFF) / 255.0f;  // G
    out[2] = static_cast<f32>((argb >> 0) & 0xFF) / 255.0f;  // B
    out[3] = static_cast<f32>((argb >> 24) & 0xFF) / 255.0f;  // A
}

namespace {

/// A line of a control's font: its ascent and descent as the layout has
/// them, GDI's; the atlas's without the font file
struct FontLine {
    f32 ascent;
    f32 descent;
};

FontLine font_line(const ui::UIControl& ctrl, const FontAtlas& atlas) {
    if (atlas.gdi_cached) {
        return {atlas.gdi_ascent, atlas.gdi_descent};
    }
    auto& fonts = ui::FontMetricsProvider::instance();
    ui::FontMetricsProvider::Metrics m{};
    if (fonts.get_metrics(ctrl.font_family(), ctrl.font_pointsize(), m)) {
        atlas.gdi_ascent = m.ascent;
        atlas.gdi_descent = m.descent;
        atlas.gdi_cached = true;
        return {m.ascent, m.descent};
    }
    return {atlas.metrics.ascent, atlas.metrics.descent};
}

struct GlyphRaster {
    const FontAtlas* atlas = nullptr;
    f32 shrink = 1.0f;
};

GlyphRaster glyph_raster(FontCache& cache, const ui::UIControl& ctrl, const FontAtlas& layout,
                         f32 scale) {
    const i32 size = ctrl.font_pointsize();
    const i32 raster = raster_pointsize(size, scale);
    if (raster == size) {
        return {&layout, 1.0f};
    }
    const FontAtlas* atlas = cache.get(ctrl.font_family(), raster);
    if (!atlas || atlas->descriptor_set == VK_NULL_HANDLE) {
        return {&layout, 1.0f};
    }
    return {atlas, static_cast<f32>(size) / static_cast<f32>(raster)};
}

const GlyphInfo* raster_glyph(const GlyphRaster& raster, u32 codepoint) {
    return raster.atlas->find_glyph(codepoint);
}

} // namespace

VkDescriptorSet UIRenderer::resolve_control_texture(const ui::UIControl* ctrl,
                                                    const std::string& path,
                                                    TextureCache& tex_cache) {
    if (path.empty()) return VK_NULL_HANDLE;
    const u64 ep = tex_cache.epoch();
    if (ctrl_tex_owner_ != &tex_cache || ctrl_tex_epoch_ != ep) {
        ctrl_tex_cache_.clear();
        border_tex_cache_.clear();
        ctrl_tex_owner_ = &tex_cache;
        ctrl_tex_epoch_ = ep;
    }
    auto it = ctrl_tex_cache_.find(ctrl);
    if (it != ctrl_tex_cache_.end() && it->second.ds != VK_NULL_HANDLE && it->second.path == path) {
        it->second.last_seen_frame = ctrl_tex_frame_;
        return it->second.ds;
    }
    const GPUTexture* tex = tex_cache.get(path);
    if (!tex) return VK_NULL_HANDLE;
    if (it != ctrl_tex_cache_.end()) {
        it->second.path = path;
        it->second.ds = tex->descriptor_set;
        it->second.last_seen_frame = ctrl_tex_frame_;
    } else {
        ctrl_tex_cache_.emplace(ctrl, CachedControlTex{path, tex->descriptor_set, ctrl_tex_frame_});
    }
    return tex->descriptor_set;
}

std::array<VkDescriptorSet, 6> UIRenderer::resolve_border_textures(const ui::UIControl* ctrl,
                                                                   TextureCache& tex_cache) {
    const u64 ep = tex_cache.epoch();
    if (ctrl_tex_owner_ != &tex_cache || ctrl_tex_epoch_ != ep) {
        ctrl_tex_cache_.clear();
        border_tex_cache_.clear();
        ctrl_tex_owner_ = &tex_cache;
        ctrl_tex_epoch_ = ep;
    }
    const std::array<const std::string*, 6> want = {
        &ctrl->border_tex_ul(), &ctrl->border_tex_ur(),    &ctrl->border_tex_ll(),
        &ctrl->border_tex_lr(), &ctrl->border_tex_horiz(), &ctrl->border_tex_vert(),
    };
    CachedBorderTex& entry = border_tex_cache_[ctrl];
    entry.last_seen_frame = ctrl_tex_frame_;
    for (size_t i = 0; i < 6; ++i) {
        const std::string& path = *want[i];
        if (path.empty()) {
            entry.paths[i].clear();
            entry.ds[i] = VK_NULL_HANDLE;
            continue;
        }
        if (entry.ds[i] != VK_NULL_HANDLE && entry.paths[i] == path) {
            continue;
        }
        const GPUTexture* tex = tex_cache.get(path);
        entry.paths[i] = path;
        entry.ds[i] = tex ? tex->descriptor_set : VK_NULL_HANDLE;
    }
    return entry.ds;
}

void UIRenderer::emit_text_quads(ui::UIControl* ctrl, FontCache& font_cache,
                                  f32 left, f32 top, f32 width, f32 height,
                                  f32 depth, const ClipRect& clip) {
    const auto& text = ctrl->text_content();
    if (text.empty()) return;

    const FontAtlas* atlas = font_cache.get(ctrl->font_family(),
                                             ctrl->font_pointsize());
    if (!atlas || atlas->descriptor_set == VK_NULL_HANDLE) return;

    // Compute text color
    f32 color[4];
    argb_to_rgba(ctrl->text_color(), color);
    color[3] *= ctrl->alpha();

    // Starting position: the baseline at the font's ascent, as the layout
    // has it (GDI's metrics)
    const FontLine line = font_line(*ctrl, *atlas);
    f32 cursor_x = left;
    f32 baseline_y = top + line.ascent;

    // Vertical centering
    if (ctrl->centered_vertically()) {
        baseline_y = top + (height - (line.ascent + line.descent)) * 0.5f + line.ascent;
    }

    // Compute total advance for horizontal centering
    f32 total_advance = 0.0f;
    if (ctrl->centered_horizontally()) {
        total_advance = font_cache.string_advance(ctrl->font_family(),
                                                   ctrl->font_pointsize(),
                                                   text);
        cursor_x = left + (width - total_advance) * 0.5f;
    }

    const GlyphRaster raster = glyph_raster(font_cache, *ctrl, *atlas, scale_);
    const bool same_atlas = raster.atlas == atlas;
    const GlyphInfo* space_glyph = atlas->find_space();
    const f32 fallback_adv =
        space_glyph ? space_glyph->x_advance : static_cast<f32>(ctrl->font_pointsize()) * 0.6f;
    // Emit one quad per glyph
    for (size_t i = 0; i < text.size();) {
        const u32 codepoint = next_codepoint(text, i);
        const GlyphInfo* gi = atlas->find_glyph(codepoint);
        if (!gi) {
            // Unknown glyph — advance by space width
            cursor_x += fallback_adv;
            continue;
        }

        const GlyphInfo* rg = same_atlas ? gi : raster_glyph(raster, codepoint);

        // Skip spaces (no visible glyph)
        if (rg && rg->width > 0 && rg->height > 0) {
            // Clip to control bounds
            f32 gx = cursor_x + rg->x_offset * raster.shrink;
            f32 gy = baseline_y + rg->y_offset * raster.shrink;
            const f32 gw = rg->width * raster.shrink;

            if (ctrl->clip_to_width() && gx + gw > left + width) {
                break;
            }

            QuadEntry entry{};
            entry.texture_ds = raster.atlas->descriptor_set;
            entry.clip = clip;
            entry.inst.rect[0] = gx;
            entry.inst.rect[1] = gy;
            entry.inst.rect[2] = gw;
            entry.inst.rect[3] = rg->height * raster.shrink;
            entry.inst.uv[0] = rg->u0;
            entry.inst.uv[1] = rg->v0;
            entry.inst.uv[2] = rg->u1;
            entry.inst.uv[3] = rg->v1;
            std::memcpy(entry.inst.color, color, sizeof(color));
            entry.depth = depth + 0.01f; // text slightly above background

            // Drop shadow
            if (ctrl->drop_shadow()) {
                QuadEntry shadow = entry;
                shadow.inst.rect[0] += 1.0f;
                shadow.inst.rect[1] += 1.0f;
                shadow.inst.color[0] = 0.0f;
                shadow.inst.color[1] = 0.0f;
                shadow.inst.color[2] = 0.0f;
                shadow.inst.color[3] = color[3] * 0.7f;
                shadow.depth = depth + 0.005f; // shadow behind text
                quads_.push_back(shadow);
            }

            quads_.push_back(entry);
        }

        cursor_x += gi->x_advance;
    }
}

void UIRenderer::emit_edit_quads(ui::UIControl* ctrl, TextureCache& tex_cache,
                                  FontCache& font_cache,
                                  f32 left, f32 top, f32 width, f32 height,
                                  f32 depth, const ClipRect& clip) {
    f32 alpha = ctrl->alpha();
    f32 full_uv[4] = {0.0f, 0.0f, 1.0f, 1.0f};

    // 1. Background rect
    if (ctrl->bg_visible()) {
        QuadEntry bg{};
        bg.texture_ds = tex_cache.fallback_descriptor();
        bg.clip = clip;
        bg.depth = depth - 0.001f;
        bg.inst.rect[0] = left; bg.inst.rect[1] = top;
        bg.inst.rect[2] = width; bg.inst.rect[3] = height;
        std::memcpy(bg.inst.uv, full_uv, sizeof(full_uv));
        argb_to_rgba(ctrl->background_color(), bg.inst.color);
        bg.inst.color[3] *= alpha;
        quads_.push_back(bg);
    }

    // 2. Text content (uses foreground color)
    const auto& text = ctrl->text_content();
    if (!text.empty()) {
        // Temporarily override text_color for rendering
        u32 saved_color = ctrl->text_color();
        ctrl->set_text_color(ctrl->foreground_color());
        emit_text_quads(ctrl, font_cache, left, top, width, height, depth, clip);
        ctrl->set_text_color(saved_color);
    }

    // 3. Caret (blinking vertical line): only the focused Edit's, as Moho's
    if (ctrl->has_keyboard_focus() && ctrl->caret_visible() && ctrl->input_enabled()) {
        const FontAtlas* atlas = font_cache.get(ctrl->font_family(),
                                                 ctrl->font_pointsize());
        f32 caret_x = left + 2.0f; // small left padding
        if (atlas) {
            // Advance cursor_x through glyphs up to caret_position
            i32 pos = ctrl->caret_position();
            size_t at = 0;
            for (i32 n = 0; n < pos && at < text.size(); n++) {
                const GlyphInfo* gi = atlas->find_glyph(next_codepoint(text, at));
                caret_x += gi ? gi->x_advance : static_cast<f32>(ctrl->font_pointsize()) * 0.6f;
            }
        }

        f32 caret_w = 2.0f;
        f32 caret_h = height - 4.0f;
        if (caret_h < 4.0f) caret_h = height;
        f32 caret_y = top + 2.0f;

        QuadEntry caret{};
        caret.texture_ds = tex_cache.fallback_descriptor();
        caret.clip = clip;
        caret.depth = depth + 0.02f; // caret on top of text
        caret.inst.rect[0] = caret_x; caret.inst.rect[1] = caret_y;
        caret.inst.rect[2] = caret_w; caret.inst.rect[3] = caret_h;
        std::memcpy(caret.inst.uv, full_uv, sizeof(full_uv));
        argb_to_rgba(ctrl->caret_color(), caret.inst.color);
        caret.inst.color[3] = ctrl->caret_alpha() * alpha;
        quads_.push_back(caret);
    }
}

void UIRenderer::emit_itemlist_quads(ui::UIControl* ctrl,
                                      TextureCache& tex_cache,
                                      FontCache& font_cache,
                                      f32 left, f32 top, f32 width, f32 height,
                                      f32 depth, const ClipRect& clip) {
    const auto& items = ctrl->items();
    if (items.empty()) return;

    const FontAtlas* atlas = font_cache.get(ctrl->font_family(),
                                             ctrl->font_pointsize());
    const f32 row_height = ui::item_list_row_height(*ctrl);

    f32 alpha = ctrl->alpha();
    f32 full_uv[4] = {0.0f, 0.0f, 1.0f, 1.0f};
    i32 scroll_top = ctrl->scroll_top();
    i32 visible_rows = static_cast<i32>(height / row_height);
    if (visible_rows < 1) visible_rows = 1;
    i32 end_row = std::min(scroll_top + visible_rows,
                            static_cast<i32>(items.size()));

    // Background
    {
        QuadEntry bg{};
        bg.texture_ds = tex_cache.fallback_descriptor();
        bg.clip = clip;
        bg.depth = depth - 0.001f;
        bg.inst.rect[0] = left; bg.inst.rect[1] = top;
        bg.inst.rect[2] = width; bg.inst.rect[3] = height;
        std::memcpy(bg.inst.uv, full_uv, sizeof(full_uv));
        argb_to_rgba(ctrl->item_bg_color(), bg.inst.color);
        bg.inst.color[3] *= alpha;
        quads_.push_back(bg);
    }

    for (i32 i = scroll_top; i < end_row; i++) {
        f32 row_y = top + static_cast<f32>(i - scroll_top) * row_height;

        const ui::ItemRowColors colors = ui::item_list_row_colors(*ctrl, i);
        if (colors.has_bg) {
            QuadEntry sel{};
            sel.texture_ds = tex_cache.fallback_descriptor();
            sel.clip = clip;
            sel.depth = depth;
            sel.inst.rect[0] = left;
            sel.inst.rect[1] = row_y;
            sel.inst.rect[2] = width;
            sel.inst.rect[3] = row_height;
            std::memcpy(sel.inst.uv, full_uv, sizeof(full_uv));
            argb_to_rgba(colors.bg, sel.inst.color);
            sel.inst.color[3] *= alpha;
            quads_.push_back(sel);
        }

        // Row text — emit glyphs directly
        if (!items[i].empty() && atlas && atlas->descriptor_set != VK_NULL_HANDLE) {
            const u32 text_color = colors.fg;
            f32 color[4];
            argb_to_rgba(text_color, color);
            color[3] *= alpha;

            f32 baseline_y = row_y + font_line(*ctrl, *atlas).ascent;
            f32 cursor_x = left + 2.0f;
            const GlyphRaster raster = glyph_raster(font_cache, *ctrl, *atlas, scale_);
            const bool same_atlas = raster.atlas == atlas;
            const GlyphInfo* space_glyph = atlas->find_space();
            const f32 fallback_adv = space_glyph ? space_glyph->x_advance
                                                 : static_cast<f32>(ctrl->font_pointsize()) * 0.6f;

            for (size_t at = 0; at < items[i].size();) {
                const u32 codepoint = next_codepoint(items[i], at);
                const GlyphInfo* gi = atlas->find_glyph(codepoint);
                if (!gi) {
                    cursor_x += fallback_adv;
                    continue;
                }
                const GlyphInfo* rg = same_atlas ? gi : raster_glyph(raster, codepoint);
                if (rg && rg->width > 0 && rg->height > 0) {
                    f32 gx = cursor_x + rg->x_offset * raster.shrink;
                    f32 gy = baseline_y + rg->y_offset * raster.shrink;
                    const f32 gw = rg->width * raster.shrink;
                    if (gx + gw > left + width) {
                        break;
                    }

                    QuadEntry glyph{};
                    glyph.texture_ds = raster.atlas->descriptor_set;
                    glyph.clip = clip;
                    glyph.depth = depth + 0.01f;
                    glyph.inst.rect[0] = gx; glyph.inst.rect[1] = gy;
                    glyph.inst.rect[2] = gw;
                    glyph.inst.rect[3] = rg->height * raster.shrink;
                    glyph.inst.uv[0] = rg->u0;
                    glyph.inst.uv[1] = rg->v0;
                    glyph.inst.uv[2] = rg->u1;
                    glyph.inst.uv[3] = rg->v1;
                    std::memcpy(glyph.inst.color, color, sizeof(color));
                    quads_.push_back(glyph);
                }
                cursor_x += gi->x_advance;
            }
        }
    }
}

void UIRenderer::emit_scrollbar_quads(lua_State* L, ui::UIControl* ctrl,
                                       TextureCache& tex_cache,
                                       f32 left, f32 top, f32 width, f32 height,
                                       f32 depth, const ClipRect& clip) {
    f32 alpha = ctrl->alpha();
    f32 full_uv[4] = {0.0f, 0.0f, 1.0f, 1.0f};
    f32 white[4] = {1.0f, 1.0f, 1.0f, alpha};
    bool is_vert = (ctrl->scroll_axis() == "Vert");

    // Background texture
    if (!ctrl->sb_bg_texture().empty()) {
        const GPUTexture* tex = tex_cache.get(ctrl->sb_bg_texture());
        if (tex) {
            QuadEntry bg{};
            bg.texture_ds = tex->descriptor_set;
            bg.clip = clip;
            bg.depth = depth - 0.001f;
            bg.inst.rect[0] = left; bg.inst.rect[1] = top;
            bg.inst.rect[2] = width; bg.inst.rect[3] = height;
            std::memcpy(bg.inst.uv, full_uv, sizeof(full_uv));
            std::memcpy(bg.inst.color, white, sizeof(white));
            quads_.push_back(bg);
        }
    }

    // The thumb: its caps at their textures' heights, its middle between
    const GPUTexture* cap_top =
        ctrl->sb_thumb_top().empty() ? nullptr : tex_cache.get(ctrl->sb_thumb_top());
    const GPUTexture* cap_bottom =
        ctrl->sb_thumb_bot().empty() ? nullptr : tex_cache.get(ctrl->sb_thumb_bot());
    const GPUTexture* middle =
        ctrl->sb_thumb_mid().empty() ? nullptr : tex_cache.get(ctrl->sb_thumb_mid());
    const auto cap_len = [&](const GPUTexture* tex) {
        return tex ? static_cast<f32>(is_vert ? tex->height : tex->width) : 0.0f;
    };
    const f32 top_len = cap_len(cap_top);
    const f32 bottom_len = cap_len(cap_bottom);
    const ui::ThumbSpan span = ui::thumb_span(ui::scroll_values(L, *ctrl), is_vert ? height : width,
                                              std::max(top_len + bottom_len, 16.0f));
    ctrl->set_drawn_thumb(span.start, span.length);

    const auto emit = [&](const GPUTexture* tex, f32 from, f32 length) {
        if (!tex || length <= 0) {
            return;
        }
        QuadEntry quad{};
        quad.texture_ds = tex->descriptor_set;
        quad.clip = clip;
        quad.depth = depth;
        if (is_vert) {
            quad.inst.rect[0] = left;
            quad.inst.rect[1] = top + from;
            quad.inst.rect[2] = width;
            quad.inst.rect[3] = length;
        } else {
            quad.inst.rect[0] = left + from;
            quad.inst.rect[1] = top;
            quad.inst.rect[2] = length;
            quad.inst.rect[3] = height;
        }
        std::memcpy(quad.inst.uv, full_uv, sizeof(full_uv));
        std::memcpy(quad.inst.color, white, sizeof(white));
        quads_.push_back(quad);
    };
    emit(cap_top, span.start, top_len);
    emit(middle, span.start + top_len, span.length - top_len - bottom_len);
    emit(cap_bottom, span.start + span.length - bottom_len, bottom_len);
}

void UIRenderer::collect_control(lua_State* L, ui::UIControl* ctrl,
                                 TextureCache& tex_cache,
                                 FontCache& font_cache,
                                 u32 vp_w, u32 vp_h,
                                 const ClipRect& parent_clip) {
    if (!ctrl || ctrl->destroyed()) return;
    // Moho draws by each control's own flag: a hidden control's children
    // still draw unless hidden themselves (SetHidden hides them with it, but
    // an OnHide returning true keeps them as they are -- a Grid's cells).
    if (ctrl->hidden()) {
        for (auto* child : ctrl->children())
            collect_control(L, child, tex_cache, font_cache, vp_w, vp_h, parent_clip);
        return;
    }

    // Get the control's Lua table
    int ref = ctrl->lua_table_ref();
    if (ref < 0) {
        for (auto* child : ctrl->children())
            collect_control(L, child, tex_cache, font_cache, vp_w, vp_h, parent_clip);
        return;
    }
    lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        for (auto* child : ctrl->children())
            collect_control(L, child, tex_cache, font_cache, vp_w, vp_h, parent_clip);
        return;
    }

    int tbl_idx = lua_gettop(L);
    const size_t first_quad = quads_.size();

    // Read all 7 layout LazyVars in one host-key pass (100% coherent with Lua SetDirty()).
    const ui::UILayout layout = ui::read_ui_layout(L, tbl_idx);
    const f32 left = layout.left;
    const f32 top = layout.top;
    const f32 depth = layout.depth;
    const auto bitmap = ui::bitmap_quad(layout.left, layout.top, layout.right, layout.bottom,
                                        layout.width, layout.height);

    // Drawn over its edges (see ui::control_rect).
    const auto rect = ui::control_rect(layout.left, layout.top, layout.right, layout.bottom,
                                       layout.width, layout.height);
    const f32 width = rect.w;
    const f32 height = rect.h;

    // Moho does not clip a control to its parent: `parent_clip` is the
    // viewport, and children are walked even when this control is empty or
    // off screen (a container that is never laid out -- retail's
    // borderGroup -- has no rect but holds the whole control cluster).
    // Only an edit, list or scrollbar clips its own content to itself.
    ClipRect self_clip = ClipRect::intersect(
        parent_clip,
        {static_cast<i32>(left), static_cast<i32>(top),
         static_cast<i32>(width), static_cast<i32>(height)});
    const bool on_screen = self_clip.w > 0 && self_clip.h > 0;

    // Only render controls with valid dimensions
    bool has_visual = false;
    bool is_bitmap = false;
    QuadEntry entry{};

    if (on_screen && width > 0 && height > 0) {
        // Determine what to render
        if (!ctrl->texture_path().empty()) {
            VkDescriptorSet ds = resolve_control_texture(ctrl, ctrl->frame_texture(), tex_cache);
            if (ds != VK_NULL_HANDLE) {
                entry.texture_ds = ds;
                f32 cm[4];
                argb_to_rgba(ctrl->color_mask(), cm);
                cm[3] *= ctrl->alpha();
                std::memcpy(entry.inst.color, cm, sizeof(cm));
                // The bitmap's size leaves out the texture's one-pixel
                // border (ui_texture_dimensions); tiles repeat the file
                const f32 bw = static_cast<f32>(ctrl->bitmap_width());
                const f32 bh = static_cast<f32>(ctrl->bitmap_height());
                if (ctrl->tiled() && bw > 0 && bh > 0) {
                    entry.inst.uv[0] = 0.0f;
                    entry.inst.uv[1] = 0.0f;
                    entry.inst.uv[2] = bitmap.rect.w / (bw + 2.0f);
                    entry.inst.uv[3] = bitmap.rect.h / (bh + 2.0f);
                } else if (bw > 0 && bh > 0) {
                    // Inside the border, as Moho draws it
                    const auto inner = [](f32 uv, f32 size) {
                        return (1.0f + uv * size) / (size + 2.0f);
                    };
                    entry.inst.uv[0] = inner(ctrl->uv_u0(), bw);
                    entry.inst.uv[1] = inner(ctrl->uv_v0(), bh);
                    entry.inst.uv[2] = inner(ctrl->uv_u1(), bw);
                    entry.inst.uv[3] = inner(ctrl->uv_v1(), bh);
                } else {
                    entry.inst.uv[0] = ctrl->uv_u0();
                    entry.inst.uv[1] = ctrl->uv_v0();
                    entry.inst.uv[2] = ctrl->uv_u1();
                    entry.inst.uv[3] = ctrl->uv_v1();
                }
                has_visual = true;
                is_bitmap = true;
            }
        } else if (ctrl->control_type() == ui::UIControl::ControlType::Movie) {
            // Moho's CMauiMovie::DoRender: the movie's frame over the
            // control, in its alpha, while it plays.
            VkDescriptorSet ds =
                movies_ && ctrl->movie_playing() ? movies_->descriptor(ctrl) : VK_NULL_HANDLE;
            if (ds) {
                entry.texture_ds = ds;
                entry.movie = ctrl;
                entry.inst.color[0] = entry.inst.color[1] = entry.inst.color[2] = 1.0f;
                entry.inst.color[3] = ctrl->alpha();
                entry.inst.uv[0] = 0.0f;
                entry.inst.uv[1] = 0.0f;
                entry.inst.uv[2] = 1.0f;
                entry.inst.uv[3] = 1.0f;
                has_visual = true;
                has_staged_movies_ = true;
            }
        } else if (ctrl->has_solid_color()) {
            // Solid color — use white fallback texture
            entry.texture_ds = tex_cache.fallback_descriptor();
            argb_to_rgba(ctrl->solid_color(), entry.inst.color);
            entry.inst.color[3] *= ctrl->alpha();
            entry.inst.uv[0] = 0.0f; entry.inst.uv[1] = 0.0f;
            entry.inst.uv[2] = 1.0f; entry.inst.uv[3] = 1.0f;
            has_visual = true;
            is_bitmap = true;
        }

        // Border rendering: solid color fill OR 8-piece ninepatch
        if (ctrl->has_border_solid_color() && !has_visual) {
            entry.texture_ds = tex_cache.fallback_descriptor();
            argb_to_rgba(ctrl->border_solid_color(), entry.inst.color);
            entry.inst.color[3] *= ctrl->alpha();
            entry.inst.uv[0] = 0.0f; entry.inst.uv[1] = 0.0f;
            entry.inst.uv[2] = 1.0f; entry.inst.uv[3] = 1.0f;
            has_visual = true;
        }

        // 8-piece border: 4 corners + 4 edges
        if (!ctrl->border_tex_ul().empty()) {
            f32 bw = read_lazyvar(L, tbl_idx, "BorderWidth");
            f32 bh = read_lazyvar(L, tbl_idx, "BorderHeight");
            if (bw > 0 && bh > 0) {
                f32 alpha = ctrl->alpha();
                f32 white[4] = {1.0f, 1.0f, 1.0f, alpha};
                f32 full_uv[4] = {0.0f, 0.0f, 1.0f, 1.0f};
                const std::array<VkDescriptorSet, 6> border_ds =
                    resolve_border_textures(ctrl, tex_cache);

                auto emit_border_quad = [&](VkDescriptorSet ds, f32 qx, f32 qy, f32 qw, f32 qh) {
                    if (ds == VK_NULL_HANDLE) return;
                    QuadEntry q{};
                    q.texture_ds = ds;
                    q.clip = parent_clip;
                    q.depth = depth - 0.001f; // border behind content
                    q.inst.rect[0] = qx;
                    q.inst.rect[1] = qy;
                    q.inst.rect[2] = qw;
                    q.inst.rect[3] = qh;
                    std::memcpy(q.inst.uv, full_uv, sizeof(full_uv));
                    std::memcpy(q.inst.color, white, sizeof(white));
                    quads_.push_back(q);
                };

                f32 inner_w = width - 2.0f * bw;
                f32 inner_h = height - 2.0f * bh;
                if (inner_w < 0) inner_w = 0;
                if (inner_h < 0) inner_h = 0;

                // Corners (ul, ur, ll, lr)
                emit_border_quad(border_ds[0], left, top, bw, bh);
                emit_border_quad(border_ds[1], left + bw + inner_w, top, bw, bh);
                emit_border_quad(border_ds[2], left, top + bh + inner_h, bw, bh);
                emit_border_quad(border_ds[3], left + bw + inner_w, top + bh + inner_h, bw, bh);
                // Edges (horiz, vert)
                emit_border_quad(border_ds[4], left + bw, top, inner_w, bh); // top
                emit_border_quad(border_ds[4], left + bw, top + bh + inner_h, inner_w,
                                 bh);                                        // bottom
                emit_border_quad(border_ds[5], left, top + bh, bw, inner_h); // left
                emit_border_quad(border_ds[5], left + bw + inner_w, top + bh, bw, inner_h); // right
            }
        }

        if (has_visual) {
            entry.inst.rect[0] = left;
            entry.inst.rect[1] = top;
            entry.inst.rect[2] = width;
            entry.inst.rect[3] = height;
            if (is_bitmap) {
                entry.inst.rect[0] = bitmap.rect.x;
                entry.inst.rect[1] = bitmap.rect.y;
                entry.inst.rect[2] = bitmap.rect.w;
                entry.inst.rect[3] = bitmap.rect.h;
                if (bitmap.mirror_x) {
                    std::swap(entry.inst.uv[0], entry.inst.uv[2]);
                }
                if (bitmap.mirror_y) {
                    std::swap(entry.inst.uv[1], entry.inst.uv[3]);
                }
            }
            entry.clip = parent_clip;
            entry.depth = depth;
            quads_.push_back(entry);

        }

        // Edit control: background + text + caret
        if (ctrl->control_type() == ui::UIControl::ControlType::Edit) {
            emit_edit_quads(ctrl, tex_cache, font_cache, left, top, width,
                            height, depth, self_clip);
        }
        // ItemList control: multi-row text + selection highlight
        else if (ctrl->control_type() == ui::UIControl::ControlType::ItemList) {
            emit_itemlist_quads(ctrl, tex_cache, font_cache, left, top, width,
                                height, depth, self_clip);
        }
        // Scrollbar control: background + thumb
        else if (ctrl->control_type() == ui::UIControl::ControlType::Scrollbar) {
            emit_scrollbar_quads(L, ctrl, tex_cache, left, top, width, height,
                                  depth, self_clip);
        }
        // Regular text quads (for non-edit controls with text content)
        else if (!ctrl->text_content().empty()) {
            emit_text_quads(ctrl, font_cache, left, top, width, height, depth,
                            parent_clip);
        }

    }

    // This control's own quads draw in its render pass's band.
    if (const auto band = ui::control_draw_band(ctrl->render_pass());
        band != ui::DrawBand::Overlay) {
        for (size_t i = first_quad; i < quads_.size(); ++i) quads_[i].band = band;
    }

    // Record main WorldViews (occluders + scene views) fused into the same walk,
    // and paint minimap WorldViews directly as WorldContent.
    if (auto* wv = dynamic_cast<ui::WorldView*>(ctrl)) {
        if (!wv->is_minimap()) {
            if (rect.w > 0 && rect.h > 0) {
                world_views_.push_back({rect, depth});
                scene_views_.push_back({wv->camera(), rect.x, rect.y, rect.w, rect.h,
                                        wv->gets_global_camera_commands(), wv->resource_rendering(),
                                        wv});
            }
        } else if (on_screen) {
            if (minimap_painter_ && *minimap_painter_) {
                painted_.clear();
                (*minimap_painter_)(*wv, {left, top, width, height}, painted_);
                for (const auto& q : painted_) {
                    QuadEntry e{};
                    e.inst = q.inst;
                    e.texture_ds = q.texture_ds;
                    e.clip = self_clip;
                    e.depth = depth;
                    e.band = ui::DrawBand::WorldContent;
                    e.control = false;
                    quads_.push_back(e);
                }
            } else {
                pending_minimaps_.push_back(
                    {wv, {left, top, width, height}, self_clip, depth, quads_.size()});
            }
        }
    }

    lua_pop(L, 1); // pop Lua table

    // Recurse into children, clipped to the viewport only (see above)
    for (auto* child : ctrl->children()) {
        collect_control(L, child, tex_cache, font_cache, vp_w, vp_h,
                        parent_clip);
    }
}

void UIRenderer::collect_ui(lua_State* L, const ui::UIControlRegistry& /*registry*/,
                            TextureCache& tex_cache, FontCache& font_cache, u32 viewport_w,
                            u32 viewport_h, f32 mouse_x, f32 mouse_y) {
    mouse_x_ = mouse_x;
    mouse_y_ = mouse_y;
    world_views_.clear();
    scene_views_.clear();
    pending_minimaps_.clear();
    collected_cursor_.reset();
    has_staged_movies_ = false;
    has_staged_ui_ = true;
    ++ctrl_tex_frame_;
    if (ctrl_tex_frame_ % 128 == 0) {
        const u32 cur_frame = ctrl_tex_frame_;
        if (!ctrl_tex_cache_.empty()) {
            std::erase_if(ctrl_tex_cache_, [cur_frame](const auto& kv) {
                return cur_frame - kv.second.last_seen_frame > 128;
            });
        }
        if (!border_tex_cache_.empty()) {
            std::erase_if(border_tex_cache_, [cur_frame](const auto& kv) {
                return cur_frame - kv.second.last_seen_frame > 128;
            });
        }
    }

    // Collect into staged_quads_ while keeping `quads_` intact (so an early
    // frame skip before finish_and_upload leaves the last finalized frame's
    // quads available for reuse_frame()).
    quads_.swap(staged_quads_);
    quads_.clear();

    // Find the root frame from Lua registry
    ui::UIControl* root = nullptr;
    if (L) {
        lua_pushstring(L, "__osc_root_frame");
        lua_rawget(L, LUA_REGISTRYINDEX);
        void* root_ptr = nullptr;
        lua_get_cobject(L, -1, &root_ptr, nullptr, nullptr);
        lua_pop(L, 1);
        root = static_cast<ui::UIControl*>(root_ptr);
    }

    if (root) {
        ClipRect viewport_clip{0, 0, static_cast<i32>(viewport_w), static_cast<i32>(viewport_h)};
        minimap_painter_ = nullptr;
        collect_control(L, root, tex_cache, font_cache, viewport_w, viewport_h, viewport_clip);

        // Collect cursor quad separately so it is never culled by hidden_by_world
        // and Phase B needs no Lua read for __osc_active_cursor.
        const size_t before_cursor = quads_.size();
        emit_cursor_quad(L, tex_cache, viewport_w, viewport_h, viewport_clip);
        if (quads_.size() > before_cursor) {
            collected_cursor_ = quads_.back();
            quads_.pop_back();
        }
    }

    quads_.swap(staged_quads_);
}

void UIRenderer::finish_and_upload(const ui::UIControlRegistry& registry,
                                   const WorldViewPainter& minimap) {
    groups_.clear();
    quad_count_ = 0;
    if (!has_staged_ui_) return;
    has_staged_ui_ = false;

    if (!instance_mapped_[fi_]) {
        staged_quads_.clear();
        pending_minimaps_.clear();
        collected_cursor_.reset();
        return;
    }

    // Sort, refresh movies, and world-occlude ONLY UI control quads first
    // (UnderWorld and Overlay bands). Minimap quads live exclusively in the
    // WorldContent band, so they splice directly at the UnderWorld/Overlay
    // boundary post-sort without paying O(N log N) sort or per-quad occlusion
    // over 8k-16k minimap icons.
    quads_.swap(staged_quads_);
    staged_quads_.clear();

    // Refresh movie descriptors post-prepare() so any replaced or retired movie
    // never references a stale descriptor set.
    if (has_staged_movies_) {
        has_staged_movies_ = false;
        for (QuadEntry& q : quads_) {
            if (q.movie) {
                q.texture_ds = movies_ ? movies_->descriptor(q.movie) : VK_NULL_HANDLE;
            }
        }
        std::erase_if(quads_, [](const QuadEntry& q) {
            return q.movie != nullptr && q.texture_ds == VK_NULL_HANDLE;
        });
    }

    // UI below a main world view is hidden where the view covers it: FA
    // draws the 3D world into the view (here: the scene underneath all UI).
    if (!world_views_.empty()) {
        std::erase_if(quads_, [&](const QuadEntry& q) {
            return ui::hidden_by_world(
                {q.inst.rect[0], q.inst.rect[1], q.inst.rect[2], q.inst.rect[3]},
                q.depth, world_views_);
        });
    }

    // Which movies reached the screen: one that didn't (hidden, or under a
    // world view) decodes nothing until it does (UIDispatch::movie_frame).
    const auto& movies = registry.movies();
    if (!movies.empty()) {
        drawn_movies_.clear();
        for (const QuadEntry& q : quads_) {
            if (q.movie) drawn_movies_.push_back(q.movie);
        }
        for (ui::UIControl* ctrl : movies) {
            if (!ctrl || ctrl->destroyed()) continue;
            ctrl->set_movie_on_screen(std::find(drawn_movies_.begin(), drawn_movies_.end(), ctrl) !=
                                      drawn_movies_.end());
        }
    }

    if (collected_cursor_) {
        quads_.push_back(*collected_cursor_);
        collected_cursor_.reset();
    }

    // Sort UI control quads by band, then depth (lower = drawn first = further back).
    std::stable_sort(quads_.begin(), quads_.end(),
                     [](const QuadEntry& a, const QuadEntry& b) {
                         if (a.band != b.band) return a.band < b.band;
                         return a.depth < b.depth;
                     });

    if (!pending_minimaps_.empty() && minimap) {
        if (pending_minimaps_.size() > 1) {
            std::stable_sort(
                pending_minimaps_.begin(), pending_minimaps_.end(),
                [](const PendingMinimap& a, const PendingMinimap& b) { return a.depth < b.depth; });
        }

        // Partition point between UnderWorld (< WorldContent) and Overlay (> WorldContent).
        const auto split_it =
            std::partition_point(quads_.begin(), quads_.end(), [](const QuadEntry& q) {
                return q.band < ui::DrawBand::WorldContent;
            });
        const size_t split_idx = static_cast<size_t>(split_it - quads_.begin());

        // Paint minimap quads into staged_quads_ (reused as assembly buffer) in
        // one linear pass: [UnderWorld] + [WorldContent minimaps] + [Overlay].
        staged_quads_.clear();
        staged_quads_.reserve(quads_.size() + pending_minimaps_.size() * 256);
        staged_quads_.insert(
            staged_quads_.end(), std::make_move_iterator(quads_.begin()),
            std::make_move_iterator(quads_.begin() + static_cast<std::ptrdiff_t>(split_idx)));

        for (const PendingMinimap& pm : pending_minimaps_) {
            painted_.clear();
            minimap(*pm.view, pm.rect, painted_);
            bool may_occlude = false;
            for (const ui::WorldOccluder& occ : world_views_) {
                if (pm.depth < occ.depth) {
                    may_occlude = true;
                    break;
                }
            }
            staged_quads_.reserve(staged_quads_.size() + painted_.size() +
                                  (quads_.size() - split_idx));
            for (const UIQuad& q : painted_) {
                if (may_occlude && ui::hidden_by_world({q.inst.rect[0], q.inst.rect[1],
                                                        q.inst.rect[2], q.inst.rect[3]},
                                                       pm.depth, world_views_)) {
                    continue;
                }
                QuadEntry e{};
                e.inst = q.inst;
                e.texture_ds = q.texture_ds;
                e.clip = pm.clip;
                e.depth = pm.depth;
                e.band = ui::DrawBand::WorldContent;
                e.control = false;
                staged_quads_.push_back(e);
            }
        }

        staged_quads_.insert(
            staged_quads_.end(),
            std::make_move_iterator(quads_.begin() + static_cast<std::ptrdiff_t>(split_idx)),
            std::make_move_iterator(quads_.end()));
        quads_.swap(staged_quads_);
        staged_quads_.clear();
    }
    pending_minimaps_.clear();

    if (quads_.empty()) return;

    reuse_frame();
}

void UIRenderer::update(lua_State* L, const ui::UIControlRegistry& registry,
                        TextureCache& tex_cache, FontCache& font_cache,
                        u32 viewport_w, u32 viewport_h,
                        f32 mouse_x, f32 mouse_y,
                        const WorldViewPainter& minimap) {
    if (!instance_mapped_[fi_]) {
        quads_.clear();
        groups_.clear();
        quad_count_ = 0;
        return;
    }
    collect_ui(L, registry, tex_cache, font_cache, viewport_w, viewport_h, mouse_x, mouse_y);
    finish_and_upload(registry, minimap);
}

UIInstance ui_upload_instance(UIInstance inst, bool control, f32 scale, f32 controls_alpha) {
    for (f32& v : inst.rect) {
        v *= scale;
    }
    if (control) {
        inst.color[3] *= controls_alpha;
    }
    return inst;
}

void UIRenderer::reuse_frame() {
    groups_.clear();
    quad_count_ = 0;
    if (quads_.empty()) return;
    u32 count = static_cast<u32>(quads_.size());
    if (!ensure_instance_capacity(count)) {
        count = std::min(count, instance_capacity_[fi_]);
        if (count == 0) return;
    }
    if (!instance_mapped_[fi_]) return;
    quad_count_ = count;
    // Upload instances and build draw groups (batch by consecutive same texture)
    auto* dst = static_cast<UIInstance*>(instance_mapped_[fi_]);

    // Scaled here, then written once: the instance buffer is the GPU's
    // (write-combined), and scaling it in place read every rect back from
    // it, uncached -- 7 ms a frame of an eight-AI match's 1,500 quads.
    for (u32 i = 0; i < count; i++) {
        dst[i] = ui_upload_instance(quads_[i].inst, quads_[i].control, scale_, controls_alpha_);
    }

    // Build draw groups — batch consecutive quads with same descriptor set AND clip rect
    UIDrawGroup current{};
    current.texture_ds = quads_[0].texture_ds;
    current.clip = quads_[0].clip;
    current.instance_offset = 0;
    current.instance_count = 1;

    for (u32 i = 1; i < count; i++) {
        if (quads_[i].texture_ds == current.texture_ds &&
            quads_[i].clip == current.clip) {
            current.instance_count++;
        } else {
            groups_.push_back(current);
            current.texture_ds = quads_[i].texture_ds;
            current.clip = quads_[i].clip;
            current.instance_offset = i;
            current.instance_count = 1;
        }
    }
    groups_.push_back(current);
}

void UIRenderer::render(VkCommandBuffer cmd, VkPipelineLayout layout,
                        u32 viewport_w, u32 viewport_h) {
    if (groups_.empty() || !instance_buf_[fi_].buffer) return;

    // Push viewport dimensions
    f32 push[2] = {static_cast<f32>(viewport_w), static_cast<f32>(viewport_h)};
    vkc::push_constants(cmd, layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 8, push);
    const auto pixels = [this](i32 from, i32 to) {
        const auto lo = static_cast<i32>(std::floor(static_cast<f32>(from) * scale_));
        const auto hi = static_cast<i32>(std::ceil(static_cast<f32>(to) * scale_));
        return std::pair{std::max(lo, 0), std::max(hi - lo, 0)};
    };

    // Bind instance buffer at binding 0
    VkDeviceSize offset = 0;
    vkCmdBindVertexBuffers(cmd, 0, 1, &instance_buf_[fi_].buffer, &offset);

    // Track current scissor and descriptor set to avoid redundant state changes
    ClipRect current_scissor{-1, -1, -1, -1};
    VkDescriptorSet bound_ds = VK_NULL_HANDLE;

    // Draw each group
    for (const auto& group : groups_) {
        // Set scissor rect per group (clip children to parent bounds)
        if (group.clip != current_scissor) {
            const auto [x, w] = pixels(group.clip.x, group.clip.x + group.clip.w);
            const auto [y, h] = pixels(group.clip.y, group.clip.y + group.clip.h);
            VkRect2D scissor{};
            scissor.offset.x = x;
            scissor.offset.y = y;
            scissor.extent.width = static_cast<u32>(w);
            scissor.extent.height = static_cast<u32>(h);
            vkCmdSetScissor(cmd, 0, 1, &scissor);
            current_scissor = group.clip;
        }

        if (group.texture_ds != bound_ds) {
            vkc::bind_descriptor_sets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1,
                                      &group.texture_ds, 0, nullptr);
            bound_ds = group.texture_ds;
        }
        // 6 vertices per quad (2 triangles), N instances
        vkc::draw(cmd, 6, group.instance_count, 0, group.instance_offset);
    }

    // Restore full viewport scissor after UI rendering
    VkRect2D full_scissor{};
    full_scissor.extent = {viewport_w, viewport_h};
    vkCmdSetScissor(cmd, 0, 1, &full_scissor);
}

void UIRenderer::emit_cursor_quad(lua_State* L, TextureCache& tex_cache,
                                   u32 vp_w, u32 vp_h,
                                   const ClipRect& viewport_clip) {
    // Read active cursor from registry
    lua_pushstring(L, "__osc_active_cursor");
    lua_rawget(L, LUA_REGISTRYINDEX);
    void* cursor_ptr = nullptr;
    lua_get_cobject(L, -1, &cursor_ptr, nullptr, nullptr);
    lua_pop(L, 1);
    auto* cursor = static_cast<ui::UIControl*>(cursor_ptr);

    if (!draw_cursor_ || !cursor || !cursor->cursor_visible()) return;

    const std::string& tex_path = cursor->cursor_texture();
    if (tex_path.empty()) return;

    const GPUTexture* tex = tex_cache.get(tex_path);
    if (!tex) return;

    // Get cursor texture dimensions for quad size
    f32 cw = static_cast<f32>(cursor->bitmap_width());
    f32 ch = static_cast<f32>(cursor->bitmap_height());
    if (cw <= 0 || ch <= 0) { cw = 32.0f; ch = 32.0f; } // fallback size

    f32 cx = mouse_x_ - cursor->cursor_hotspot_x();
    f32 cy = mouse_y_ - cursor->cursor_hotspot_y();

    QuadEntry entry{};
    entry.inst.rect[0] = cx;
    entry.inst.rect[1] = cy;
    entry.inst.rect[2] = cw;
    entry.inst.rect[3] = ch;
    entry.inst.uv[0] = 0.0f;
    entry.inst.uv[1] = 0.0f;
    entry.inst.uv[2] = 1.0f;
    entry.inst.uv[3] = 1.0f;
    entry.inst.color[0] = 1.0f;
    entry.inst.color[1] = 1.0f;
    entry.inst.color[2] = 1.0f;
    entry.inst.color[3] = 1.0f;
    entry.texture_ds = tex->descriptor_set;
    entry.clip = viewport_clip;
    entry.depth = 999999.0f; // topmost
    entry.control = false;
    quads_.push_back(entry);
}

void UIRenderer::destroy(VkDevice device, VmaAllocator allocator) {
    (void)device;
    for (u32 i = 0; i < FRAMES_IN_FLIGHT; i++) {
        if (instance_buf_[i].buffer) {
            vmaDestroyBuffer(allocator, instance_buf_[i].buffer, instance_buf_[i].allocation);
            instance_buf_[i] = {};
        }
        instance_mapped_[i] = nullptr;
        instance_capacity_[i] = 0;
    }
    allocator_ = VK_NULL_HANDLE;
    warned_full_ = false;
    quad_count_ = 0;
    staged_quads_.clear();
    pending_minimaps_.clear();
    collected_cursor_.reset();
    has_staged_ui_ = false;
    has_staged_movies_ = false;
    ctrl_tex_cache_.clear();
    border_tex_cache_.clear();
    ctrl_tex_owner_ = nullptr;
    ctrl_tex_epoch_ = 0;
    ctrl_tex_frame_ = 0;
}

} // namespace osc::renderer
