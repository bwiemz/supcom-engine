#pragma once

#include "core/types.hpp"

#include <vulkan/vulkan.h>

#include <optional>
#include <vector>

namespace osc::renderer {

/// One mip level within a DDS file.  data points into the source file buffer.
struct DDSMipLevel {
    const char* data;   // not owned — points into the file_data vector
    u32 width;
    u32 height;
    u32 size;           // byte size of this mip level's compressed data
};

/// Parsed DDS file metadata + mip-level pointers.
struct DDSTexture {
    VkFormat format = VK_FORMAT_UNDEFINED;
    u32 width = 0;
    u32 height = 0;
    u32 mip_count = 0;
    /// 6 for a cubemap (+X, -X, +Y, -Y, +Z, -Z, as the file stores them),
    /// else 1.
    u32 faces = 1;
    /// faces * mip_count levels, face by face: face f's mip m is
    /// mips[f * mip_count + m].
    std::vector<DDSMipLevel> mips;
    /// An alpha-only texture (D3D's A8): an R8 image, whose view reads it as
    /// (0, 0, 0, R) as D3D samples A8.
    bool alpha_only = false;
    /// Backing storage when parse_dds expands a format Vulkan doesn't natively
    /// sample (e.g. 24-bit uncompressed RGB/BGR expanded to 32-bit RGBA/BGRA).
    std::vector<char> owned_pixels;
};

/// Parse a DDS file (BC1/BC2/BC3 compressed).
/// The returned DDSMipLevel::data pointers reference bytes in file_data,
/// so file_data must outlive the DDSTexture.
/// Returns nullopt on failure (bad magic, unsupported format, truncated).
std::optional<DDSTexture> parse_dds(const std::vector<char>& file_data);

/// Zero the selected colour channels of an uncompressed 32-bit DDS in place
/// (every mip level), locating each channel through the header's bit masks.
/// channels: which of {R, G, B, A} to clear. Returns false, leaving the data
/// untouched, if the file is not uncompressed 32 bpp.
bool zero_dds_channels(std::vector<char>& file_data, const bool (&channels)[4]);

} // namespace osc::renderer
