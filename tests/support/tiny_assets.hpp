#pragma once

#include "core/types.hpp"

#include <array>
#include <cstddef>
#include <cstring>
#include <vector>

namespace osc::test::tiny_assets {

inline std::vector<char> white_dds() {
    constexpr osc::u32 kSide = 4;
    std::vector<char> d(128 + kSide * kSide * 4, static_cast<char>(0xFF));
    std::memset(d.data(), 0, 128);
    const auto put = [&](size_t offset, osc::u32 v) { std::memcpy(d.data() + offset, &v, 4); };
    std::memcpy(d.data(), "DDS ", 4);
    put(4, 124);
    put(8, 0x1 | 0x2 | 0x4 | 0x8 | 0x1000);
    put(12, kSide);
    put(16, kSide);
    put(20, kSide * 4);
    put(28, 1);
    put(76, 32);
    put(80, 0x40 | 0x1);
    put(88, 32);
    put(92, 0x00FF0000);
    put(96, 0x0000FF00);
    put(100, 0x000000FF);
    put(104, 0xFF000000);
    put(108, 0x1000);
    return d;
}

inline std::vector<char> triangle_scm() {
    constexpr osc::u32 kHeaderSize = 48;
    constexpr osc::u32 kVertCount = 3;
    constexpr osc::u32 kVertSize = 68;
    constexpr osc::u32 kIndexCount = 3;
    constexpr osc::u32 kVertOffset = kHeaderSize;
    constexpr osc::u32 kIndexOffset = kVertOffset + kVertCount * kVertSize;
    constexpr osc::u32 kTotalSize = kIndexOffset + kIndexCount * 2;
    std::vector<char> d(kTotalSize, 0);
    const auto put_u32 = [&](size_t off, osc::u32 v) { std::memcpy(d.data() + off, &v, 4); };
    const auto put_u16 = [&](size_t off, osc::u16 v) { std::memcpy(d.data() + off, &v, 2); };
    const auto put_f32 = [&](size_t off, osc::f32 v) { std::memcpy(d.data() + off, &v, 4); };
    std::memcpy(d.data(), "MODL", 4);
    put_u32(4, 5); // version
    put_u32(8, kHeaderSize);
    put_u32(12, 0); // bone_count
    put_u32(16, kVertOffset);
    put_u32(20, 0);
    put_u32(24, kVertCount);
    put_u32(28, kIndexOffset);
    put_u32(32, kIndexCount);
    const std::array<std::array<osc::f32, 3>, 3> pos = {
        {{0.0f, 0.0f, 0.0f}, {1.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}}};
    for (osc::u32 i = 0; i < kVertCount; ++i) {
        const size_t base = kVertOffset + static_cast<size_t>(i) * kVertSize;
        put_f32(base + 0, pos[i][0]);
        put_f32(base + 4, pos[i][1]);
        put_f32(base + 8, pos[i][2]);
        put_f32(base + 16, 1.0f); // normal y = 1
    }
    put_u16(kIndexOffset + 0, 0);
    put_u16(kIndexOffset + 2, 1);
    put_u16(kIndexOffset + 4, 2);
    return d;
}

} // namespace osc::test::tiny_assets
