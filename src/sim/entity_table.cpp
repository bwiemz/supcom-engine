#include "sim/entity_table.hpp"

#include "sim/entity.hpp"

#include <algorithm>
#include <bit>
#include <cassert>
#include <utility>

namespace osc::sim {

EntityTable::EntityTable() = default;
EntityTable::~EntityTable() = default;
EntityTable::EntityTable(EntityTable&& other) noexcept
    : slots_(std::exchange(other.slots_, {})), mask_(std::exchange(other.mask_, 0)),
      shift_(std::exchange(other.shift_, 64)), used_(std::exchange(other.used_, 0)),
      live_(std::exchange(other.live_, 0)) {}

EntityTable& EntityTable::operator=(EntityTable&& other) noexcept {
    if (this != &other) {
        clear();
        slots_ = std::exchange(other.slots_, {});
        mask_ = std::exchange(other.mask_, 0);
        shift_ = std::exchange(other.shift_, 64);
        used_ = std::exchange(other.used_, 0);
        live_ = std::exchange(other.live_, 0);
    }
    return *this;
}

void EntityTable::insert(EntityId id, std::unique_ptr<Entity> entity) {
    assert(id);
    const u64 key = id.key();
    if (!slots_.empty()) {
        for (size_t i = home(key);; i = (i + 1) & mask_) {
            Slot& slot = slots_[i];
            if (slot.key == key) {
                // The first goes once the table is whole again.
                const std::unique_ptr<Entity> first = std::exchange(slot.entity, std::move(entity));
                return;
            }
            if (slot.key == kEmpty) break;
        }
    }
    if ((used_ + 1) * 2 > slots_.size()) {
        rebuild(std::max<size_t>(16, std::bit_ceil((live_ + 1) * 4)));
    }
    size_t i = home(key);
    while (slots_[i].key != kEmpty && slots_[i].key != kTombstone) i = (i + 1) & mask_;
    if (slots_[i].key == kEmpty) ++used_;
    slots_[i].key = key;
    slots_[i].entity = std::move(entity);
    ++live_;
}

std::unique_ptr<Entity> EntityTable::take(EntityId id) {
    const u64 key = id.key();
    if (slots_.empty() || key == kEmpty) return nullptr;
    for (size_t i = home(key);; i = (i + 1) & mask_) {
        Slot& slot = slots_[i];
        if (slot.key == key) {
            slot.key = kTombstone;
            --live_;
            return std::move(slot.entity);
        }
        if (slot.key == kEmpty) return nullptr;
    }
}

void EntityTable::clear() {
    std::vector<Slot> gone = std::exchange(slots_, {});
    mask_ = 0;
    shift_ = 64;
    used_ = 0;
    live_ = 0;
    gone.clear();
}

void EntityTable::rebuild(size_t capacity) {
    std::vector<Slot> old = std::exchange(slots_, std::vector<Slot>(capacity));
    mask_ = capacity - 1;
    shift_ = 64 - static_cast<u32>(std::countr_zero(capacity));
    used_ = 0;
    for (Slot& s : old) {
        if (s.key == kEmpty || s.key == kTombstone) continue;
        size_t i = home(s.key);
        while (slots_[i].key != kEmpty) i = (i + 1) & mask_;
        slots_[i] = std::move(s);
        ++used_;
    }
}

} // namespace osc::sim
