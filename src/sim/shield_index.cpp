#include "sim/shield_index.hpp"

#include "sim/entity.hpp"
#include "sim/entity_registry.hpp"

#include <algorithm>
#include <cmath>

namespace osc::sim {

i32 ShieldIndex::cell_of(f32 world) {
    const f32 cell = std::floor(world / kCellSize);
    return static_cast<i32>(std::clamp(cell, 0.0f, static_cast<f32>(kCells - 1)));
}

size_t ShieldIndex::cell_at(i32 x, i32 z) {
    return static_cast<size_t>(z) * static_cast<size_t>(kCells) + static_cast<size_t>(x);
}

ShieldIndex::Span ShieldIndex::span_of(const Entity& shield) {
    const Vector3& p = shield.position();
    // One unit of slack for the rounding of a blast's own distance test.
    const f32 reach = std::max(EntityRegistry::COLLIDER_REACH, shield.shape_reach()) + 1.0f;
    Span span;
    if (!std::isfinite(p.x) || !std::isfinite(p.z) || !std::isfinite(reach)) {
        span.wide = true;
        return span;
    }
    const i32 x0 = cell_of(p.x - reach);
    const i32 z0 = cell_of(p.z - reach);
    const i32 x1 = cell_of(p.x + reach);
    const i32 z1 = cell_of(p.z + reach);
    if ((x1 - x0 + 1) * (z1 - z0 + 1) > kMaxCellsCovered) {
        span.wide = true;
        return span;
    }
    span.x0 = static_cast<u8>(x0);
    span.z0 = static_cast<u8>(z0);
    span.x1 = static_cast<u8>(x1);
    span.z1 = static_cast<u8>(z1);
    return span;
}

void ShieldIndex::clear() {
    all_.clear();
    members_.clear();
    cells_.clear();
    wide_.clear();
}

size_t ShieldIndex::place(EntityId id) const {
    const auto it = std::lower_bound(members_.begin(), members_.end(), id,
                                     [](const Member& m, EntityId v) { return m.id < v; });
    return static_cast<size_t>(it - members_.begin());
}

void ShieldIndex::link(const Member& m) {
    if (m.span.wide) {
        wide_.push_back(m);
        return;
    }
    if (cells_.empty()) {
        cells_.resize(static_cast<size_t>(kCells) * kCells);
    }
    for (i32 z = m.span.z0; z <= m.span.z1; ++z) {
        for (i32 x = m.span.x0; x <= m.span.x1; ++x) {
            cells_[cell_at(x, z)].push_back(m);
        }
    }
}

void ShieldIndex::unlink(const Member& m) {
    const auto drop = [&](std::vector<Member>& list) {
        std::erase_if(list, [&](const Member& other) { return other.entity == m.entity; });
    };
    if (m.span.wide) {
        drop(wide_);
        return;
    }
    for (i32 z = m.span.z0; z <= m.span.z1; ++z) {
        for (i32 x = m.span.x0; x <= m.span.x1; ++x) {
            drop(cells_[cell_at(x, z)]);
        }
    }
}

void ShieldIndex::add(Entity& shield) {
    const EntityId id = shield.entity_id();
    const size_t at = place(id);
    if (at < members_.size() && members_[at].id == id) {
        return;
    }
    const Member m{id, &shield, span_of(shield)};
    members_.insert(members_.begin() + static_cast<std::ptrdiff_t>(at), m);
    all_.insert(all_.begin() + static_cast<std::ptrdiff_t>(at), &shield);
    link(m);
}

void ShieldIndex::remove(const Entity& shield) {
    const size_t at = place(shield.entity_id());
    if (at >= members_.size() || members_[at].entity != &shield) {
        return;
    }
    unlink(members_[at]);
    members_.erase(members_.begin() + static_cast<std::ptrdiff_t>(at));
    all_.erase(all_.begin() + static_cast<std::ptrdiff_t>(at));
}

void ShieldIndex::update(Entity& shield) {
    const size_t at = place(shield.entity_id());
    if (at >= members_.size() || members_[at].entity != &shield) {
        return;
    }
    const Span span = span_of(shield);
    if (span == members_[at].span) {
        return;
    }
    unlink(members_[at]);
    members_[at].span = span;
    link(members_[at]);
}

void ShieldIndex::near(f32 x, f32 z, f32 radius,
                       std::vector<std::pair<EntityId, Entity*>>& out) const {
    out.clear();
    if (!std::isfinite(x) || !std::isfinite(z) || !std::isfinite(radius)) {
        for (const Member& m : members_) {
            out.emplace_back(m.id, m.entity);
        }
        return;
    }
    for (const Member& m : wide_) {
        out.emplace_back(m.id, m.entity);
    }
    if (!cells_.empty()) {
        const f32 half = std::max(radius, 0.0f) + 1.0f;
        const i32 x0 = cell_of(x - half);
        const i32 z0 = cell_of(z - half);
        const i32 x1 = cell_of(x + half);
        const i32 z1 = cell_of(z + half);
        for (i32 cz = z0; cz <= z1; ++cz) {
            for (i32 cx = x0; cx <= x1; ++cx) {
                for (const Member& m : cells_[cell_at(cx, cz)]) {
                    // Taken in the first cell it shares with the square.
                    if (cx == std::max<i32>(x0, m.span.x0) && cz == std::max<i32>(z0, m.span.z0)) {
                        out.emplace_back(m.id, m.entity);
                    }
                }
            }
        }
    }
    std::sort(out.begin(), out.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
}

} // namespace osc::sim
