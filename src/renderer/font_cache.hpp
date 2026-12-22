#pragma once

#include "renderer/vk_types.hpp"
#include "core/types.hpp"

#include <vulkan/vulkan.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace osc::vfs {
class VirtualFileSystem;
}

namespace osc::renderer {

class GpuUploads;

/// Per-glyph data for a rasterized character.
struct GlyphInfo {
    f32 u0, v0, u1, v1;  // UV coords in atlas
    f32 x_offset;         // left bearing in pixels
    f32 y_offset;         // baseline to the bitmap's top, negative above it (stb_truetype's yoff)
    f32 width;            // glyph bitmap width in pixels
    f32 height;           // glyph bitmap height in pixels
    f32 x_advance;        // horizontal advance in pixels
};

/// Font metrics for a loaded font at a specific point size.
struct FontMetrics {
    f32 ascent;           // pixels above baseline
    f32 descent;          // pixels below baseline (positive value)
    f32 line_gap;         // extra leading between lines
    f32 line_height;      // ascent + descent + line_gap
};

/// A GPU-resident font atlas with glyph data.
struct FontAtlas {
    AllocatedImage image{};
    VkDescriptorSet descriptor_set = VK_NULL_HANDLE;
    FontMetrics metrics{};
    // GDI line metrics (ascent, descent) cached once on first UI draw against
    // FontMetricsProvider, avoiding per-control string lowercasing & map lookups.
    mutable f32 gdi_ascent = 0.0f;
    mutable f32 gdi_descent = 0.0f;
    mutable bool gdi_cached = false;
    std::unordered_map<u32, GlyphInfo> glyphs; // codepoint → glyph
    std::array<const GlyphInfo*, 128> ascii_glyphs{};
    const GlyphInfo* space_glyph = nullptr;
    bool ascii_ready = false;
    u32 atlas_width = 0;
    u32 atlas_height = 0;

    /// Fast glyph lookup: O(1) array index for ASCII once load_font() freezes
    /// the map, falling back to hash lookup for non-ASCII or manually populated atlases.
    const GlyphInfo* find_glyph(u32 codepoint) const {
        if (ascii_ready && codepoint < ascii_glyphs.size()) {
            return ascii_glyphs[codepoint];
        }
        const auto it = glyphs.find(codepoint);
        return it != glyphs.end() ? &it->second : nullptr;
    }

    const GlyphInfo* find_space() const {
        if (ascii_ready) return space_glyph;
        const auto it = glyphs.find(32);
        return it != glyphs.end() ? &it->second : nullptr;
    }
};

/// One line of single-byte text with its top at y: emit(x, y, glyph) per drawn glyph's top-left.
template <typename Emit>
f32 place_glyphs(const FontAtlas& atlas, const std::string& text, f32 x, f32 y, Emit&& emit) {
    f32 cursor_x = x;
    const f32 baseline_y = y + atlas.metrics.ascent;
    const GlyphInfo* space = atlas.find_space();
    for (char c : text) {
        const GlyphInfo* gi = atlas.find_glyph(static_cast<u32>(static_cast<u8>(c)));
        if (!gi) {
            if (space) cursor_x += space->x_advance;
            continue;
        }
        if (gi->width > 0 && gi->height > 0) {
            emit(cursor_x + gi->x_offset, baseline_y + gi->y_offset, *gi);
        }
        cursor_x += gi->x_advance;
    }
    return cursor_x - x;
}

inline i32 raster_pointsize(i32 pointsize, f32 scale) {
    return std::max(1, static_cast<i32>(std::lround(static_cast<f32>(pointsize) * scale)));
}

/// Caches rasterized font atlases keyed by (family, pointsize).
class FontCache {
public:
    void init(VkDevice device, VmaAllocator allocator, GpuUploads& uploads,
              VkDescriptorSetLayout ds_layout, VkSampler sampler, vfs::VirtualFileSystem* vfs);

    /// Get or lazily load a font atlas for a given family and pointsize.
    /// Returns nullptr if the font cannot be loaded.
    const FontAtlas* get(const std::string& family, i32 pointsize);

    bool loaded(const std::string& family, i32 pointsize) const {
        return find_loaded(family, pointsize) != nullptr;
    }

    /// Get the metrics for a font (loads if needed).
    const FontMetrics* get_metrics(const std::string& family, i32 pointsize);

    /// Compute pixel width of a string at a given font and size.
    f32 string_advance(const std::string& family, i32 pointsize,
                       const std::string& text);

    void destroy(VkDevice device, VmaAllocator allocator);

private:
    struct CacheEntry {
        std::string family;
        i32 pointsize = 0;
        std::unique_ptr<FontAtlas> atlas;
    };
    const FontAtlas* find_loaded(const std::string& family, i32 pointsize) const;
    std::string resolve_font_path(const std::string& family) const;
    FontAtlas* load_font(const std::string& family, i32 pointsize);
    VkDescriptorPool create_descriptor_pool();
    VkDescriptorSet allocate_descriptor_set();

    std::vector<CacheEntry> cache_;
    std::unordered_map<std::string, std::vector<char>> ttf_data_cache_;

    static constexpr u32 kSetsPerPool = 64;
    std::vector<VkDescriptorPool> descriptor_pools_;
    u32 sets_in_pool_ = 0;
    VkDescriptorSetLayout ds_layout_ = VK_NULL_HANDLE;
    VkSampler sampler_ = VK_NULL_HANDLE;

    VkDevice device_ = VK_NULL_HANDLE;
    VmaAllocator allocator_ = VK_NULL_HANDLE;
    GpuUploads* uploads_ = nullptr;
    vfs::VirtualFileSystem* vfs_ = nullptr;
};

} // namespace osc::renderer
