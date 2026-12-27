#pragma once

#include "core/types.hpp"
#include "sim/entity_id.hpp"

#include <utility>
#include <vector>

namespace osc::sim {

class Entity;

/// The live shields, in id order and by the cells their reach covers, so a
/// blast looks only at those near it.
class ShieldIndex {
public:
    void clear();
    void add(Entity& shield);
    void remove(const Entity& shield);
    /// After the shield's position or shape changed.
    void update(Entity& shield);

    /// Every shield, in ascending id order.
    const std::vector<Entity*>& all() const { return all_; }

    /// Into `out`, each once and in ascending id order: every shield whose
    /// reach (at least EntityRegistry::COLLIDER_REACH) meets the square of half-side `radius`
    /// round (x, z), and perhaps others close to it.
    void near(f32 x, f32 z, f32 radius, std::vector<std::pair<EntityId, Entity*>>& out) const;

private:
    /// The cells a shield covers, inclusive; `wide` ones are on wide_ instead.
    struct Span {
        u8 x0 = 0, z0 = 0, x1 = 0, z1 = 0;
        bool wide = false;
        bool operator==(const Span&) const = default;
    };
    struct Member {
        EntityId id{};
        Entity* entity = nullptr;
        Span span;
    };

    static constexpr f32 kCellSize = 32.0f;
    static constexpr i32 kCells = 128;
    static constexpr i32 kMaxCellsCovered = 64;

    static i32 cell_of(f32 world);
    static size_t cell_at(i32 x, i32 z);
    static Span span_of(const Entity& shield);
    void link(const Member& m);
    void unlink(const Member& m);
    size_t place(EntityId id) const;

    std::vector<Entity*> all_;
    std::vector<Member> members_; ///< all_'s, in the same order
    std::vector<std::vector<Member>> cells_;
    std::vector<Member> wide_; ///< too large for the cells, or with no finite place
};

} // namespace osc::sim
