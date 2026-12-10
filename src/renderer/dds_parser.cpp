#include "renderer/dds_parser.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstring>

namespace osc::renderer {

// DDS magic number: "DDS " = 0x20534444
static constexpr u32 DDS_MAGIC = 0x20534444;

// FourCC codes
static constexpr u32 FOURCC_DXT1 = 0x31545844; // 'DXT1'
static constexpr u32 FOURCC_DXT3 = 0x33545844; // 'DXT3'
static constexpr u32 FOURCC_DXT5 = 0x35545844; // 'DXT5'

// DDS header offsets (relative to byte 4, i.e. after magic)
// DDS_HEADER:
//   dwSize(4) dwFlags(4) dwHeight(4) dwWidth(4) dwPitchOrLinearSize(4)
//   dwDepth(4) dwMipMapCount(4) dwReserved1[11](44)
//   ddspf { dwSize(4) dwFlags(4) dwFourCC(4) dwRGBBitCount(4)
//           dwRBitMask(4) dwGBitMask(4) dwBBitMask(4) dwABitMask(4) }(32)
//   ...
// Total DDS_HEADER = 124 bytes, so file header = 4 (magic) + 124 = 128 bytes

static constexpr size_t HEADER_SIZE = 128; // magic + DDS_HEADER

// Offsets from file start
static constexpr size_t OFF_HEIGHT    = 4 + 8;    // byte 12
static constexpr size_t OFF_WIDTH     = 4 + 12;   // byte 16
static constexpr size_t OFF_MIPCOUNT  = 4 + 24;   // byte 28
static constexpr size_t OFF_PF_FLAGS  = 4 + 72 + 4; // byte 80 (ddspf.dwFlags)
static constexpr size_t OFF_FOURCC    = 4 + 72 + 8; // byte 84 (ddspf.dwFourCC)
static constexpr size_t OFF_RGBBITCNT = 4 + 72 + 12; // byte 88 (ddspf.dwRGBBitCount)
static constexpr size_t OFF_RBITMASK  = 4 + 72 + 16; // byte 92 (ddspf.dwRBitMask)
static constexpr size_t OFF_GBITMASK  = 4 + 72 + 20; // byte 96 (ddspf.dwGBitMask)
static constexpr size_t OFF_BBITMASK  = 4 + 72 + 24; // byte 100 (ddspf.dwBBitMask)
static constexpr size_t OFF_ABITMASK  = 4 + 72 + 28; // byte 104 (ddspf.dwABitMask)
static constexpr size_t OFF_CAPS2 = 4 + 108;         // byte 112 (dwCaps2)

// dwCaps2: a cubemap, and all six of its faces
static constexpr u32 DDSCAPS2_CUBEMAP = 0x200;
static constexpr u32 DDSCAPS2_CUBEMAP_ALLFACES = 0xFC00;

// The widest side a texture may have
static constexpr u32 kMaxSide = 16384;

// Pixel format flags
static constexpr u32 DDPF_ALPHA = 0x2;
static constexpr u32 DDPF_FOURCC = 0x4;
static constexpr u32 DDPF_RGB    = 0x40;

static u32 read_u32(const char* data, size_t offset) {
    u32 val;
    std::memcpy(&val, data + offset, 4);
    return val;
}

std::optional<DDSTexture> parse_dds(const std::vector<char>& file_data) {
    if (file_data.size() < HEADER_SIZE) {
        spdlog::debug("DDS: file too small ({} bytes)", file_data.size());
        return std::nullopt;
    }

    const char* raw = file_data.data();

    // Validate magic
    u32 magic = read_u32(raw, 0);
    if (magic != DDS_MAGIC) {
        spdlog::debug("DDS: bad magic 0x{:08X}", magic);
        return std::nullopt;
    }

    u32 height   = read_u32(raw, OFF_HEIGHT);
    u32 width    = read_u32(raw, OFF_WIDTH);
    u32 mip_raw  = read_u32(raw, OFF_MIPCOUNT);
    u32 fourcc   = read_u32(raw, OFF_FOURCC);

    // Detect format: compressed (FourCC) or uncompressed (RGB flags)
    u32 pf_flags = read_u32(raw, OFF_PF_FLAGS);
    VkFormat format = VK_FORMAT_UNDEFINED;
    u32 bytes_per_block = 0;
    bool compressed = false;
    bool alpha_only = false;
    bool expand_24bpp = false;

    if (pf_flags & DDPF_FOURCC) {
        compressed = true;
        switch (fourcc) {
            case FOURCC_DXT1:
                format = VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
                bytes_per_block = 8;
                break;
            case FOURCC_DXT3:
                format = VK_FORMAT_BC2_UNORM_BLOCK;
                bytes_per_block = 16;
                break;
            case FOURCC_DXT5:
                format = VK_FORMAT_BC3_UNORM_BLOCK;
                bytes_per_block = 16;
                break;
            default:
                spdlog::debug("DDS: unsupported FourCC 0x{:08X}", fourcc);
                return std::nullopt;
        }
    } else if (pf_flags & DDPF_RGB) {
        // Uncompressed RGB/RGBA — used by SCMAP blend maps
        compressed = false;
        u32 bpp = read_u32(raw, OFF_RGBBITCNT);
        if (bpp == 32) {
            // Check bit masks to determine channel order
            u32 r_mask = read_u32(raw, OFF_RBITMASK);
            u32 g_mask = read_u32(raw, OFF_GBITMASK);
            u32 b_mask = read_u32(raw, OFF_BBITMASK);
            u32 a_mask = read_u32(raw, OFF_ABITMASK);
            spdlog::debug("DDS: 32bpp masks R=0x{:08X} G=0x{:08X} B=0x{:08X} A=0x{:08X}",
                          r_mask, g_mask, b_mask, a_mask);
            // BGRA byte order (DirectX default): R=0x00FF0000, B=0x000000FF
            if (r_mask == 0x00FF0000 && b_mask == 0x000000FF) {
                format = VK_FORMAT_B8G8R8A8_UNORM;
            } else {
                format = VK_FORMAT_R8G8B8A8_UNORM;
            }
            bytes_per_block = 4; // bytes per pixel
        } else if (bpp == 24) {
            // 24-bit uncompressed RGB/BGR (e.g. custom map normal maps): expand to
            // 32-bit BGRA/RGBA with alpha = 255 since Vulkan lacks 24-bit R8G8B8 formats.
            u32 r_mask = read_u32(raw, OFF_RBITMASK);
            u32 b_mask = read_u32(raw, OFF_BBITMASK);
            expand_24bpp = true;
            if (r_mask == 0x00FF0000 && b_mask == 0x000000FF) {
                format = VK_FORMAT_B8G8R8A8_UNORM;
            } else {
                format = VK_FORMAT_R8G8B8A8_UNORM;
            }
            bytes_per_block = 3; // source bytes per pixel
        } else if (bpp == 8) {
            format = VK_FORMAT_R8_UNORM;
            bytes_per_block = 1;
        } else {
            spdlog::debug("DDS: unsupported uncompressed bpp={}", bpp);
            return std::nullopt;
        }
    } else if ((pf_flags & DDPF_ALPHA) && read_u32(raw, OFF_RGBBITCNT) == 8) {
        // A8: the sky's horizon lookup (M210b)
        format = VK_FORMAT_R8_UNORM;
        bytes_per_block = 1;
        alpha_only = true;
    } else {
        spdlog::debug("DDS: unsupported pixel format flags 0x{:08X}", pf_flags);
        return std::nullopt;
    }

    if (width == 0 || height == 0) {
        spdlog::debug("DDS: zero dimensions {}x{}", width, height);
        return std::nullopt;
    }
    // D3D9 gives Moho no texture wider than this on any card it runs on.
    if (width > kMaxSide || height > kMaxSide) {
        spdlog::debug("DDS: {}x{} is past the {} limit", width, height, kMaxSide);
        return std::nullopt;
    }

    // Treat 0 as 1 mip level. A full chain ends at 1x1: levels past it
    // aren't a texture's (Vulkan refuses them), and the count is the file's
    // word, so it bounds nothing until it is clamped.
    u32 full_chain = 1;
    for (u32 side = std::max(width, height); side > 1; side /= 2) ++full_chain;
    u32 mip_count = std::min(std::max(mip_raw, 1u), full_chain);

    // A cubemap stores its six faces one after another, each with its mips.
    const u32 caps2 = read_u32(raw, OFF_CAPS2);
    const bool cube = (caps2 & DDSCAPS2_CUBEMAP) != 0;
    if (cube && (caps2 & DDSCAPS2_CUBEMAP_ALLFACES) != DDSCAPS2_CUBEMAP_ALLFACES) {
        spdlog::debug("DDS: cubemap without all six faces (caps2 0x{:X})", caps2);
        return std::nullopt;
    }

    DDSTexture tex;
    tex.format = format;
    tex.width = width;
    tex.height = height;
    tex.mip_count = mip_count;
    tex.faces = cube ? 6 : 1;
    tex.alpha_only = alpha_only;
    tex.mips.reserve(static_cast<size_t>(mip_count) * tex.faces);

    if (expand_24bpp) {
        u64 total_rgba_bytes = 0;
        for (u32 face = 0; face < tex.faces; ++face) {
            u32 mw = width;
            u32 mh = height;
            for (u32 i = 0; i < mip_count; ++i) {
                total_rgba_bytes += static_cast<u64>(mw) * mh * 4;
                mw = std::max(1u, mw / 2);
                mh = std::max(1u, mh / 2);
            }
        }
        if (total_rgba_bytes > 512ULL * 1024 * 1024) {
            spdlog::debug("DDS: 24bpp expanded size {} exceeds limit", total_rgba_bytes);
            return std::nullopt;
        }
        tex.owned_pixels.reserve(static_cast<size_t>(total_rgba_bytes));
    }

    size_t offset = HEADER_SIZE;
    for (u32 face = 0; face < tex.faces; ++face) {
        u32 mw = width;
        u32 mh = height;

        for (u32 i = 0; i < mip_count; i++) {
            // In 64 bits: a 65536 x 65536 DXT5 level is 4 GiB, which u32
            // wraps to 0 and a 0-byte level passes any truncation check.
            u64 mip_size;
            if (compressed) {
                const u64 block_w = (static_cast<u64>(mw) + 3) / 4;
                const u64 block_h = (static_cast<u64>(mh) + 3) / 4;
                mip_size = block_w * block_h * bytes_per_block;
            } else {
                // bytes_per_block = bytes per pixel
                mip_size = static_cast<u64>(mw) * mh * bytes_per_block;
            }

            if (mip_size > file_data.size() - offset) {
                spdlog::debug("DDS: mip {} data truncated (need {} at offset {}, file={})", i,
                              mip_size, offset, file_data.size());
                // Use whatever mips we got; a cube needs every face whole.
                if (tex.mips.empty() || cube) return std::nullopt;
                tex.mip_count = static_cast<u32>(tex.mips.size());
                break;
            }

            DDSMipLevel level;
            level.width = mw;
            level.height = mh;
            if (expand_24bpp) {
                const size_t pixels = static_cast<size_t>(mw) * mh;
                const size_t dst_off = tex.owned_pixels.size();
                tex.owned_pixels.resize(dst_off + pixels * 4);
                const char* src = raw + offset;
                char* dst = tex.owned_pixels.data() + dst_off;
                for (size_t p = 0; p < pixels; ++p) {
                    dst[p * 4 + 0] = src[p * 3 + 0];
                    dst[p * 4 + 1] = src[p * 3 + 1];
                    dst[p * 4 + 2] = src[p * 3 + 2];
                    dst[p * 4 + 3] = static_cast<char>(0xFF);
                }
                level.data = tex.owned_pixels.data() + dst_off;
                level.size = static_cast<u32>(pixels * 4);
            } else {
                level.data = raw + offset;
                level.size = static_cast<u32>(mip_size); // < 4 GiB: it fit the file
            }
            tex.mips.push_back(level);

            offset += static_cast<size_t>(mip_size);
            mw = std::max(1u, mw / 2);
            mh = std::max(1u, mh / 2);
        }
    }

    spdlog::debug("DDS: {}x{} format=0x{:X} mips={}{}", width, height, static_cast<u32>(format),
                  tex.mip_count, cube ? " cube" : "");
    return tex;
}

bool zero_dds_channels(std::vector<char>& file_data, const bool (&channels)[4]) {
    constexpr size_t kHeaderEnd = 4 + 124; // magic + DDS_HEADER
    if (file_data.size() < kHeaderEnd) return false;
    auto u8_at = [&](size_t off) {
        return static_cast<u32>(static_cast<unsigned char>(file_data[off]));
    };
    auto read_u32_at = [&](size_t off) {
        return u8_at(off) | (u8_at(off + 1) << 8) | (u8_at(off + 2) << 16) |
               (u8_at(off + 3) << 24);
    };
    if (read_u32_at(0) != 0x20534444u) return false;              // "DDS "
    if (read_u32_at(OFF_FOURCC) != 0 || read_u32_at(OFF_RGBBITCNT) != 32) return false;

    const u32 masks[4] = {read_u32_at(OFF_RBITMASK), read_u32_at(OFF_GBITMASK),
                          read_u32_at(OFF_BBITMASK), read_u32_at(OFF_ABITMASK)};
    // Little-endian pixels: mask 0x000000FF is byte 0, 0x0000FF00 byte 1, ...
    int byte_of[4] = {-1, -1, -1, -1};
    for (int c = 0; c < 4; ++c) {
        for (int b = 0; b < 4; ++b) {
            if (masks[c] == (0xFFu << (8 * b))) byte_of[c] = b;
        }
    }
    for (size_t px = kHeaderEnd; px + 4 <= file_data.size(); px += 4) {
        for (int c = 0; c < 4; ++c) {
            if (channels[c] && byte_of[c] >= 0) file_data[px + byte_of[c]] = 0;
        }
    }
    return true;
}

} // namespace osc::renderer
