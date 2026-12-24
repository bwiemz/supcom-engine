#pragma once

#include <cstddef>

#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#endif

namespace osc {

/// Ask the processor for the cache lines from `p` on, so that a loop finds them there when it
/// gets to them. Only a hint: nothing but the time changes, and null asks for nothing.
inline void prefetch(const void* p, std::size_t lines = 1) noexcept {
    if (!p) return; // (not to be stepped from)
    const char* at = static_cast<const char*>(p);
    for (std::size_t i = 0; i < lines; ++i) {
#if defined(_MSC_VER) && !defined(__clang__)
#if defined(_M_X64) || defined(_M_IX86)
        _mm_prefetch(at + i * 64, _MM_HINT_T0);
#endif
#else
        __builtin_prefetch(at + i * 64);
#endif
    }
}

} // namespace osc
