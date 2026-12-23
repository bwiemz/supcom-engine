#pragma once

#include <cstddef>

namespace osc {

// When an open-addressed table (linear probing, a power of two of slots) is rebuilt, and how large:
// a game's worth of entities is tens of thousands, so one that doubles early is megabytes of
// empty slots.

/// Whether a table of `slots` slots, `used` of them taken or once taken, is to be rebuilt before
/// it takes another: past five eighths.
constexpr bool open_table_full(std::size_t used, std::size_t slots) {
    return (used + 1) * 8 > slots * 5;
}

/// The slots of the table rebuilt for `live` entries and one more: the least that leaves it at most
/// nine sixteenths full, so with some way to go to the next.
constexpr std::size_t open_table_slots(std::size_t live, std::size_t least = 16) {
    std::size_t slots = least;
    while ((live + 1) * 16 > slots * 9) slots *= 2;
    return slots;
}

} // namespace osc
