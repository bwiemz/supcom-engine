#include "sim/platoon.hpp"
#include "sim/army_brain.hpp"
#include "sim/entity_registry.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <mutex>
#include <unordered_set>

namespace osc::sim {

namespace {

inline size_t flat_hash(u64 key, size_t mask) {
    const u64 h = key * 11400714819323198485ull;
    return static_cast<size_t>(h ^ (h >> 32)) & mask;
}

inline size_t next_pow2(size_t n) {
    size_t cap = 32;
    while (cap < n) cap <<= 1;
    return cap;
}

struct LivePlatoonRegistry {
    std::mutex mutex;
    std::unordered_set<const void*> ptrs;
};

LivePlatoonRegistry& live_platoons() {
    static LivePlatoonRegistry reg;
    return reg;
}

} // namespace

Platoon::Platoon() {
    auto& reg = live_platoons();
    const std::lock_guard<std::mutex> lock(reg.mutex);
    reg.ptrs.insert(this);
}

Platoon::~Platoon() {
    auto& reg = live_platoons();
    const std::lock_guard<std::mutex> lock(reg.mutex);
    reg.ptrs.erase(this);
}

bool Platoon::is_live_instance(const void* ptr) {
    if (!ptr) return false;
    auto& reg = live_platoons();
    const std::lock_guard<std::mutex> lock(reg.mutex);
    return reg.ptrs.count(ptr) > 0;
}

bool Platoon::FlatUnitSet::contains(EntityId id) const {
    if (slots.empty()) return false;
    const u64 key = id.key();
    const size_t mask = slots.size() - 1;
    size_t idx = flat_hash(key, mask);
    for (;;) {
        const u64 k = slots[idx];
        if (k == key) return true;
        if (k == kEmptyKey) return false;
        idx = (idx + 1) & mask;
    }
}

void Platoon::FlatUnitSet::rehash(size_t new_cap) {
    std::vector<u64> old = std::move(slots);
    slots.assign(new_cap, kEmptyKey);
    count = 0;
    used = 0;
    const size_t mask = new_cap - 1;
    for (u64 key : old) {
        if (key == kEmptyKey || key == kTombstoneKey) continue;
        size_t idx = flat_hash(key, mask);
        while (slots[idx] != kEmptyKey) idx = (idx + 1) & mask;
        slots[idx] = key;
        ++count;
        ++used;
    }
}

void Platoon::FlatUnitSet::reserve_for(size_t n) {
    const size_t want = next_pow2(n * 2 + 1);
    if (slots.size() < want) {
        rehash(want);
    }
}

bool Platoon::FlatUnitSet::insert(EntityId id) {
    if (slots.empty() || (used + 1) * 2 > slots.size()) {
        rehash(next_pow2(std::max<size_t>(count * 4, 32)));
    }
    const u64 key = id.key();
    const size_t mask = slots.size() - 1;
    size_t idx = flat_hash(key, mask);
    size_t first_tomb = slots.size();
    for (;;) {
        const u64 k = slots[idx];
        if (k == key) return false;
        if (k == kEmptyKey) {
            if (first_tomb < slots.size()) {
                slots[first_tomb] = key;
            } else {
                slots[idx] = key;
                ++used;
            }
            ++count;
            return true;
        }
        if (k == kTombstoneKey && first_tomb == slots.size()) {
            first_tomb = idx;
        }
        idx = (idx + 1) & mask;
    }
}

bool Platoon::FlatUnitSet::erase(EntityId id) {
    if (slots.empty()) return false;
    const u64 key = id.key();
    const size_t mask = slots.size() - 1;
    size_t idx = flat_hash(key, mask);
    for (;;) {
        const u64 k = slots[idx];
        if (k == key) {
            slots[idx] = kTombstoneKey;
            --count;
            return true;
        }
        if (k == kEmptyKey) return false;
        idx = (idx + 1) & mask;
    }
}

void Platoon::activate_unit_set() {
    unit_set_.reserve_for(unit_ids_.size() + 1);
    for (EntityId id : unit_ids_) {
        unit_set_.insert(id);
    }
}

void Platoon::rebuild_caches() {
    unit_set_.clear();
    if (unit_ids_.size() > kInlineSetThreshold) {
        activate_unit_set();
    }
}

void Platoon::set_unique_name(const std::string& n) {
    unique_name_ = n;
    if (owner_brain_) {
        owner_brain_->on_platoon_unique_name_changed(this);
    }
}

void Platoon::mark_destroyed() {
    if (destroyed_) return;
    destroyed_ = true;
    if (owner_brain_) {
        owner_brain_->on_platoon_destroyed(this);
    }
}

void Platoon::add_unit(EntityId entity_id) {
    if (!unit_set_.empty()) {
        if (!unit_set_.insert(entity_id)) return;
        unit_ids_.push_back(entity_id);
    } else {
        if (std::find(unit_ids_.begin(), unit_ids_.end(), entity_id) != unit_ids_.end()) return;
        unit_ids_.push_back(entity_id);
        if (unit_ids_.size() > kInlineSetThreshold) {
            activate_unit_set();
        }
    }
    if (owner_brain_) {
        owner_brain_->on_platoon_unit_added(this, entity_id);
    }
}

bool Platoon::is_army_pool() const {
    return unique_name_.size() == 8 &&
           std::equal(unique_name_.begin(), unique_name_.end(), "ArmyPool", [](char a, char b) {
               return std::tolower(static_cast<unsigned char>(a)) ==
                      std::tolower(static_cast<unsigned char>(b));
           });
}

void Platoon::remove_unit(EntityId entity_id) {
    bool removed = false;
    if (!unit_set_.empty()) {
        if (unit_set_.erase(entity_id)) {
            const auto it = std::find(unit_ids_.begin(), unit_ids_.end(), entity_id);
            if (it != unit_ids_.end()) {
                unit_ids_.erase(it);
            }
            removed = true;
        }
    } else {
        const auto it = std::find(unit_ids_.begin(), unit_ids_.end(), entity_id);
        if (it != unit_ids_.end()) {
            unit_ids_.erase(it);
            removed = true;
        }
    }
    squad_map_.erase(entity_id);
    formation_map_.erase(entity_id);
    if (removed && owner_brain_) {
        owner_brain_->on_platoon_unit_removed(this, entity_id);
    }
}

void Platoon::remove_units(const std::vector<EntityId>& ids) {
    if (ids.empty()) return;
    if (ids.size() == 1) {
        remove_unit(ids[0]);
        return;
    }
    if (ids.size() <= kInlineSetThreshold) {
        std::erase_if(unit_ids_, [&](EntityId id) {
            return std::find(ids.begin(), ids.end(), id) != ids.end();
        });
    } else {
        FlatUnitSet to_remove;
        to_remove.reserve_for(ids.size());
        for (EntityId id : ids) to_remove.insert(id);
        std::erase_if(unit_ids_, [&](EntityId id) { return to_remove.contains(id); });
    }
    const bool use_set = !unit_set_.empty();
    for (EntityId id : ids) {
        const bool was_present = use_set ? unit_set_.erase(id) : true;
        squad_map_.erase(id);
        formation_map_.erase(id);
        if (was_present && owner_brain_) {
            owner_brain_->on_platoon_unit_removed(this, id);
        }
    }
}

void Platoon::clear_units() {
    if (owner_brain_) {
        for (EntityId id : unit_ids_) {
            owner_brain_->on_platoon_unit_removed(this, id);
        }
    }
    unit_ids_.clear();
    unit_set_.clear();
    squad_map_.clear();
    formation_map_.clear();
}

void Platoon::set_unit_formation(EntityId entity_id, const std::string& formation) {
    formation_map_[entity_id] = formation;
}

std::string Platoon::unit_formation(EntityId entity_id) const {
    if (!formation_override_.empty()) return formation_override_;
    const auto it = formation_map_.find(entity_id);
    return it != formation_map_.end() ? it->second : std::string();
}

bool Platoon::has_unit(EntityId entity_id) const {
    if (!unit_set_.empty()) {
        return unit_set_.contains(entity_id);
    }
    return std::find(unit_ids_.begin(), unit_ids_.end(), entity_id) != unit_ids_.end();
}

std::optional<Vector3> Platoon::try_get_position(const EntityRegistry& registry) const {
    f32 sx = 0, sy = 0, sz = 0;
    i32 count = 0;
    for (EntityId id : unit_ids_) {
        auto* e = registry.find(id);
        if (e && !e->destroyed()) {
            sx += e->position().x;
            sy += e->position().y;
            sz += e->position().z;
            ++count;
        }
    }
    if (count == 0) return std::nullopt;
    const auto denom = static_cast<f32>(count);
    return Vector3{sx / denom, sy / denom, sz / denom};
}

Vector3 Platoon::get_position(const EntityRegistry& registry) const {
    return try_get_position(registry).value_or(Vector3{});
}

void Platoon::set_unit_squad(EntityId entity_id, const std::string& squad) {
    const auto cls = static_cast<i16>(squad_class(squad));
    SquadEntry& entry = squad_map_[entity_id];
    entry.name = squad;
    entry.cls = cls;
}

static const std::string empty_squad;

const std::string& Platoon::get_unit_squad(EntityId entity_id) const {
    auto it = squad_map_.find(entity_id);
    return (it != squad_map_.end()) ? it->second.name : empty_squad;
}

int Platoon::unit_squad_class(EntityId entity_id) const {
    auto it = squad_map_.find(entity_id);
    return (it != squad_map_.end()) ? static_cast<int>(it->second.cls) : 0;
}

int Platoon::squad_class(std::string_view squad) {
    static constexpr std::array<std::string_view, 6> kClasses = {
        "Unassigned", "Attack", "Artillery", "Guard", "Support", "Scout"};
    if (squad.empty()) return 0;
    for (size_t i = 0; i < kClasses.size(); ++i) {
        const std::string_view name = kClasses[i];
        if (name.size() == squad.size() &&
            std::equal(name.begin(), name.end(), squad.begin(), [](char a, char b) {
                return std::tolower(static_cast<unsigned char>(a)) ==
                       std::tolower(static_cast<unsigned char>(b));
            }))
            return static_cast<int>(i);
    }
    return -1;
}

bool Platoon::in_squad_precomputed(EntityId entity_id, int target_class,
                                   std::string_view squad) const {
    const auto it = squad_map_.find(entity_id);
    const int mine_class = (it != squad_map_.end()) ? static_cast<int>(it->second.cls) : 0;
    if (mine_class >= 0 || target_class >= 0) {
        return mine_class == target_class;
    }
    return it != squad_map_.end() && it->second.name == squad;
}

bool Platoon::in_squad(EntityId entity_id, std::string_view squad) const {
    return in_squad_precomputed(entity_id, squad_class(squad), squad);
}

} // namespace osc::sim
