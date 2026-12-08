#pragma once

#include "core/types.hpp"

#include <algorithm>
#include <vector>

namespace osc {

/// A grid's latest changes, each a rectangle of it with the stamp the grid took for it (and, for a
/// grid of layers, a mask of the layers changed), so a result worked out from one region of the
/// grid (PrepareMoveMemo) can outlive changes elsewhere. Stamps rise with each change. A grid
/// made, or changed everywhere at once, forgets what came before: a stamp older than that can't
/// be told unchanged.
class RectChangeLog {
public:
    explicit RectChangeLog(u64 created = 0) : forgotten_(created) {}

    /// The grid took `stamp` for a change within [x0, x1) x [z0, z1), to the layers in `layers`.
    void record(u64 stamp, i32 x0, i32 z0, i32 x1, i32 z1, u8 layers = 1) {
        if (ring_.empty()) ring_.resize(kSize);
        Change& slot = ring_[count_ % kSize];
        if (count_ >= kSize) forgotten_ = std::max(forgotten_, slot.stamp);
        slot = {stamp, x0, z0, x1, z1, layers};
        ++count_;
    }
    /// The grid changed everywhere, taking `stamp`.
    void forget_all(u64 stamp) {
        count_ = 0;
        forgotten_ = stamp;
    }
    /// No change since the grid's stamp `since` has touched [x0, x1) x [z0, z1) in any of
    /// `layers`. False when the log can't tell: `since` is older than what it remembers.
    bool unchanged_since(u64 since, i32 x0, i32 z0, i32 x1, i32 z1, u8 layers = 0xFF) const {
        if (since < forgotten_) return false;
        const size_t kept = std::min(count_, kSize);
        for (size_t k = 1; k <= kept; ++k) {
            const Change& c = ring_[(count_ - k) % kSize];
            if (c.stamp <= since) return true;
            if ((c.layers & layers) != 0 && c.x0 < x1 && x0 < c.x1 && c.z0 < z1 && z0 < c.z1)
                return false;
        }
        return true;
    }

    static constexpr size_t kSize = 2048;

private:
    struct Change {
        u64 stamp = 0;
        i32 x0 = 0, z0 = 0, x1 = 0, z1 = 0;
        u8 layers = 0;
    };
    // Heap-backed lazily on first record() so embedding RectChangeLog inside OccupancyGrid
    // (SimState) and Terrain keeps their sizeof small (Windows Debug default stack is 1 MB).
    std::vector<Change> ring_;
    size_t count_ = 0;
    u64 forgotten_ = 0; ///< the newest stamp the log can no longer see past
};

} // namespace osc
