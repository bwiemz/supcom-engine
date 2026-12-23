#pragma once

#include "core/open_table.hpp"
#include "core/types.hpp"
#include "sim/entity_id.hpp"

#include <memory>
#include <vector>

namespace osc::sim {

class Entity;

/// The live entities, owned and found by id (EntityRegistry::find, asked thousands of times a
/// tick): an open-addressed table of their keys, probed linearly from a multiplicative hash and
/// kept at most half full. A removed entity leaves a tombstone until the table is next rebuilt.
/// Never walked, so where an entity sits in it changes nothing.
class EntityTable {
public:
    EntityTable();
    ~EntityTable();
    EntityTable(EntityTable&&) noexcept;
    EntityTable& operator=(EntityTable&&) noexcept;
    EntityTable(const EntityTable&) = delete;
    EntityTable& operator=(const EntityTable&) = delete;

    /// The entity under `id`, or null.
    Entity* find(EntityId id) const {
        if (slots_.empty()) return nullptr;
        const u64 key = id.key();
        for (size_t i = home(key);; i = (i + 1) & mask_) {
            const Slot& slot = slots_[i];
            if (slot.key == key) return slot.entity.get(); // null for EntityId(), on an empty slot
            if (slot.key == kEmpty) return nullptr;
        }
    }
    bool contains(EntityId id) const { return find(id) != nullptr; }
    /// Takes `entity` under `id`. One already there is replaced and destroyed, as the map before
    /// this table did: once the table holds the new one, so its destructor finds that.
    void insert(EntityId id, std::unique_ptr<Entity> entity);
    /// Gives up the entity under `id`; null if none is.
    std::unique_ptr<Entity> take(EntityId id);
    /// Destroys every entity, once the table is empty (a destructor that looks one up finds none).
    /// A table moved from is left empty too.
    void clear();
    size_t size() const { return live_; }

private:
    static constexpr u64 kEmpty = 0;           // EntityId(), no entity's
    static constexpr u64 kTombstone = ~u64{0}; // nor this: keys are 53 bits
    struct Slot {
        u64 key = kEmpty;
        std::unique_ptr<Entity> entity;
    };
    size_t home(u64 key) const {
        return static_cast<size_t>((key * 0x9E3779B97F4A7C15ull) >> shift_);
    }
    /// Into a table of `capacity` slots (a power of two), the tombstones left out.
    void rebuild(size_t capacity);

    std::vector<Slot> slots_;
    size_t mask_ = 0;
    u32 shift_ = 64;  // 64 less log2 of the capacity, for home()
    size_t used_ = 0; // slots not empty: the live and the tombstones
    size_t live_ = 0;
};

} // namespace osc::sim
