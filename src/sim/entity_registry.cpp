#include "sim/entity_registry.hpp"
#include "sim/collision.hpp"
#include "sim/entity.hpp"
#include "sim/fnv.hpp"
#include "sim/projectile.hpp"
#include "sim/prop.hpp"
#include "sim/unit.hpp"
#include "sim/world_snapshot.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <new>
#include <utility>
#include <spdlog/spdlog.h>

namespace osc::sim {

namespace {

u64 next_static_prop_gen() {
    static std::atomic<u64> s_gen{1};
    return s_gen.fetch_add(1, std::memory_order_relaxed);
}

} // namespace

struct ProjectilePool::Slab {
    struct alignas(Projectile) Slot {
        std::byte storage[sizeof(Projectile)];
    };
    std::array<Slot, kSlabSlots> slots;
    size_t bump = 0;
};

ProjectilePool::ProjectilePool() = default;
ProjectilePool::~ProjectilePool() {
    assert(live_count_ == 0 && "all pooled Projectiles must be released before pool destruction");
}

Projectile* ProjectilePool::acquire() {
    void* raw = nullptr;
    if (!free_list_.empty()) {
        raw = free_list_.back();
        free_list_.pop_back();
    } else {
        if (slabs_.empty() || slabs_.back()->bump == kSlabSlots) {
            slabs_.push_back(std::make_unique<Slab>());
        }
        Slab& slab = *slabs_.back();
        raw = slab.slots[slab.bump++].storage;
    }
    Projectile* p = nullptr;
    try {
        p = ::new (raw) Projectile();
    } catch (...) {
        free_list_.push_back(raw);
        throw;
    }
    ++live_count_;
    return p;
}

void ProjectilePool::release(Projectile* p) noexcept {
    if (!p) return;
    p->~Projectile();
    free_list_.push_back(static_cast<void*>(p));
    --live_count_;
}

void EntityDeleter::operator()(Entity* e) const noexcept {
    if (!e) return;
    if (pool) {
        pool->release(static_cast<Projectile*>(e));
    } else {
        delete e;
    }
}

void EntityDeleter::operator()(Projectile* p) const noexcept {
    if (!p) return;
    if (pool) {
        pool->release(p);
    } else {
        delete p;
    }
}

EntityRegistry::PooledEntityTable::PooledEntityTable() = default;
EntityRegistry::PooledEntityTable::~PooledEntityTable() = default;

void EntityRegistry::PooledEntityTable::insert(EntityId id, EntityPtr entity) {
    assert(id);
    const u64 key = id.key();
    if (!slots_.empty()) {
        for (size_t i = home(key);; i = (i + 1) & mask_) {
            Slot& slot = slots_[i];
            if (slot.key == key) {
                const EntityPtr first = std::exchange(slot.entity, std::move(entity));
                return;
            }
            if (slot.key == kEmpty) break;
        }
    }
    if (open_table_full(used_, slots_.size())) {
        rebuild(open_table_slots(live_));
    }
    size_t i = home(key);
    while (slots_[i].key != kEmpty && slots_[i].key != kTombstone) i = (i + 1) & mask_;
    if (slots_[i].key == kEmpty) ++used_;
    slots_[i].key = key;
    slots_[i].entity = std::move(entity);
    ++live_;
}

EntityPtr EntityRegistry::PooledEntityTable::take(EntityId id) {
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

void EntityRegistry::PooledEntityTable::clear() {
    std::vector<Slot> gone = std::exchange(slots_, {});
    mask_ = 0;
    shift_ = 64;
    used_ = 0;
    live_ = 0;
    gone.clear();
}

void EntityRegistry::PooledEntityTable::rebuild(size_t capacity) {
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

EntityRegistry::EntityRegistry() : static_prop_gen_(next_static_prop_gen()) {}
EntityRegistry::~EntityRegistry() {
    graveyard_.clear();
    entities_.clear();
}

ProjectilePtr EntityRegistry::create_projectile() {
    return ProjectilePtr(projectile_pool_.acquire(), EntityDeleter{&projectile_pool_});
}

void EntityRegistry::bump_static_prop_gen() const {
    static_prop_gen_ = next_static_prop_gen();
}

void EntityRegistry::insert_static_prop_tombstone(EntityId id) const {
    const auto it =
        std::lower_bound(static_prop_tombstones_.begin(), static_prop_tombstones_.end(), id);
    if (it == static_prop_tombstones_.end() || *it != id) {
        static_prop_tombstones_.insert(it, id);
    }
}

void EntityRegistry::add_prop_checksum_entry(const Entity& e) {
    const size_t bucket = static_cast<size_t>((e.entity_id().moho() & 0xFFFFFu) >> 8u);
    if (bucket >= prop_checksum_buckets_.size()) {
        prop_checksum_buckets_.resize(bucket + 1);
    }
    prop_checksum_buckets_[bucket].props.push_back(&e);
    prop_checksum_buckets_[bucket].dirty = true;
}

void EntityRegistry::remove_prop_checksum_entry(const Entity& e) {
    const size_t bucket = static_cast<size_t>((e.entity_id().moho() & 0xFFFFFu) >> 8u);
    if (bucket >= prop_checksum_buckets_.size()) return;
    auto& b = prop_checksum_buckets_[bucket];
    std::erase(b.props, &e);
    b.dirty = true;
}

void EntityRegistry::mark_prop_checksum_dirty(const Entity& e) const {
    const size_t bucket = static_cast<size_t>((e.entity_id().moho() & 0xFFFFFu) >> 8u);
    if (bucket < prop_checksum_buckets_.size()) {
        prop_checksum_buckets_[bucket].dirty = true;
    }
}

void EntityRegistry::mark_all_prop_checksums_dirty() const {
    for (auto& b : prop_checksum_buckets_) {
        b.dirty = true;
    }
}

void EntityRegistry::note_prop_mutated(const Prop& prop) const {
    mark_prop_checksum_dirty(prop);
    if (!static_props_cache_) {
        bump_static_prop_gen();
        return;
    }
    if (prop.in_static_snapshot()) {
        prop.set_in_static_snapshot(false);
        insert_static_prop_tombstone(prop.entity_id());
        if (!prop.in_dynamic_props() && !prop.destroyed()) {
            prop.set_in_dynamic_props(true);
            dynamic_prop_ids_.push_back(prop.entity_id());
        }
    } else if (!prop.in_dynamic_props() && !prop.destroyed()) {
        prop.set_in_dynamic_props(true);
        dynamic_prop_ids_.push_back(prop.entity_id());
    }
}

void EntityRegistry::note_prop_removed(const Prop& prop) const {
    mark_prop_checksum_dirty(prop);
    if (!static_props_cache_) {
        bump_static_prop_gen();
        return;
    }
    if (prop.in_static_snapshot()) {
        prop.set_in_static_snapshot(false);
        insert_static_prop_tombstone(prop.entity_id());
    }
}

std::shared_ptr<const StaticPropTable> EntityRegistry::cached_static_props() const {
    return static_props_cache_;
}

void EntityRegistry::set_cached_static_props(std::shared_ptr<const StaticPropTable> table,
                                             std::vector<EntityId> dynamic_prop_ids) const {
    static_props_cache_ = std::move(table);
    dynamic_prop_ids_ = std::move(dynamic_prop_ids);
    static_prop_tombstones_.clear();
}

size_t EntityRegistry::collect_live_dynamic_props(std::vector<const Entity*>& out,
                                                  bool (*is_dynamic_fn)(const Prop&)) const {
    size_t stationary = 0;
    size_t i = 0;
    while (i < dynamic_prop_ids_.size()) {
        const Entity* e = find(dynamic_prop_ids_[i]);
        if (!e || e->destroyed() || !e->is_prop()) {
            if (e && e->is_prop()) {
                static_cast<const Prop*>(e)->set_in_dynamic_props(false);
            }
            dynamic_prop_ids_[i] = dynamic_prop_ids_.back();
            dynamic_prop_ids_.pop_back();
            continue;
        }
        const auto& prop = static_cast<const Prop&>(*e);
        if (!is_dynamic_fn(prop)) {
            ++stationary;
        }
        out.push_back(e);
        ++i;
    }
    return stationary;
}

EntityId EntityRegistry::reserve_id(const Entity& e) {
    const u32 source = e.army() >= 0 ? static_cast<u32>(e.army()) & 0xFFu : 0xFFu;
    u32 bits = source << 20;
    if (e.is_projectile()) bits = (source | 0x100u) << 20;
    else if (e.is_prop()) bits = 0x2FFu << 20;
    else if (e.is_shield()) bits = (source | 0x400u) << 20;
    else if (!e.is_unit()) bits = (source | 0x500u) << 20;
    return reserve_id(bits);
}

EntityId EntityRegistry::reserve_id(u32 bits) {
    IdPool& pool = id_pools_[bits];
    for (;;) {
        const u32 moho = bits | pool.take();
        // Past 2^20 serials Moho's id runs into another pool's, whose entity may be alive.
        if (live_by_moho_.contains(moho)) {
            continue;
        }
        std::vector<u32>& generations = id_pools_[moho & 0xFFF00000u].generations;
        const u32 index = moho & 0xFFFFFu;
        if (index >= generations.size()) {
            generations.resize(index + 1);
        }
        u32& generation = generations[index];
        generation = generation % EntityId::kMaxGeneration + 1;
        return EntityId::of(moho, generation);
    }
}

EntityId EntityRegistry::live_id(u32 moho) const {
    return live_by_moho_.find_id(moho);
}

EntityId EntityRegistry::reserve_blip_id(i32 army) {
    const u32 source = army >= 0 ? static_cast<u32>(army) & 0xFFu : 0xFFu;
    const EntityId id = reserve_id((source | 0x300u) << 20);
    live_by_moho_[id.moho()] = id;
    return id;
}

void EntityRegistry::release_blip_id(EntityId id) {
    const u32 moho = id.moho();
    if (live_by_moho_.find_id(moho) != id) {
        return;
    }
    live_by_moho_.erase(moho);
    id_pools_[moho & 0xFFF00000u].give_back(moho & 0xFFFFFu);
}

void EntityRegistry::update_id_pools() {
    for (auto& [bits, pool] : id_pools_) {
        pool.update();
    }
}

void EntityRegistry::fingerprint(Fnv& f) const {
    // The links made: the next one's order
    f.mix(0x43454c4c00000000ull); // "CELL"
    f.mix(cells_.link_count());
    // The walk's order, filtered as a snapshot saves it
    f.mix(0x57414c4b00000000ull); // "WALK"
    for (const EntityId id : walk_) {
        if (const Entity* e = find(id); e && e->walk() == Entity::Walk::Stepping) {
            f.mix(id);
        }
    }
    f.mix(0x4f52445200000000ull); // "ORDR"
    for (size_t i = 0; i < orders_.size(); ++i) {
        if (orders_unit(i)) {
            f.mix(orders_[i]);
        }
    }
    // Destroyed entities waiting for their OnDestroy: none between beats
    if (!deletion_queue_.empty()) {
        f.mix(0x44454c5100000000ull | deletion_queue_.size()); // "DELQ"
        for (const EntityId id : deletion_queue_) f.mix(id);
    }
    for (const auto& [bits, pool] : id_pools_) {
        f.mix(0x504f4f4c00000000ull | bits); // "POOL"
        f.mix(pool.next);
        f.mix(pool.released.size());
        for (const u32 serial : pool.released) f.mix(serial);
        // Held by beat, oldest first: when each comes free
        f.mix(pool.held.size());
        for (const std::vector<u32>& beat : pool.held) {
            f.mix(beat.size());
            for (const u32 serial : beat) f.mix(serial);
        }
        f.mix(pool.generations.size());
        for (const u32 generation : pool.generations) f.mix(generation);
    }
}

std::array<u32, 16> EntityRegistry::family_counts() const {
    std::array<u32, 16> counts{};
    for (const Slot& slot : order_)
        if (slot.entity) ++counts[slot.entity->entity_id().moho() >> 28];
    return counts;
}

EntityRegistry::Slot* EntityRegistry::find_slot(std::vector<Slot>& slots, u64 seq) {
    const auto it = std::lower_bound(slots.begin(), slots.end(), seq,
                                     [](const Slot& s, u64 v) { return s.seq < v; });
    return it != slots.end() && it->seq == seq ? &*it : nullptr;
}

EntityId EntityRegistry::register_entity(std::unique_ptr<Entity> entity) {
    return register_entity(EntityPtr(entity.release(), EntityDeleter{nullptr}));
}

EntityId EntityRegistry::register_entity(EntityPtr entity) {
    const EntityId id = reserve_id(*entity);
    entity->set_entity_id(id);
    entity->place_now();
    entity->set_registry(this);
    const u64 seq = next_seq_++;
    entity->set_registry_seq(seq);
    entity->set_coord_place(next_coord_seq_++, coord_beat_);
    order_.push_back({entity.get(), seq});
    if (entity->is_unit()) unit_order_.push_back({entity.get(), seq});
    if (entity->is_prop()) {
        prop_order_.push_back({entity.get(), seq});
        add_prop_checksum_entry(*entity);
        auto& prop = static_cast<Prop&>(*entity);
        prop.set_in_static_snapshot(false);
        if (static_props_cache_) {
            prop.set_in_dynamic_props(true);
            dynamic_prop_ids_.push_back(id);
        } else {
            prop.set_in_dynamic_props(false);
            bump_static_prop_gen();
        }
    } else {
        non_prop_order_.push_back({entity.get(), seq});
    }
    live_.insert(entity.get());
    walk_.push_back(id);
    if (entity->is_unit()) {
        static_cast<Unit&>(*entity).set_orders_at(static_cast<u32>(orders_.size()));
        orders_.push_back(id);
    }
    Entity* const made = entity.get();
    entities_.insert(id, std::move(entity));
    live_by_moho_[id.moho()] = id;
    ++live_count_;

    notify_collision_shape_changed(*made, true);
    if (made->is_unit()) {
        auto& u = static_cast<Unit&>(*made);
        if (!command_holders_dirty_ && !u.destroyed()) {
            for (const UnitCommand& c : u.command_queue()) {
                index_add_command(u, c.command_id, c.type);
            }
        }
        if (!live_queue_command_refs_dirty_ && !u.destroyed() && !u.is_dying()) {
            for (const UnitCommand& c : u.command_queue()) {
                index_add_live_command_ref(c.command_id);
            }
        }
        if (!captors_dirty_ && u.capture_target_id()) {
            index_add_captor(u, u.capture_target_id());
        }
        for (const UnitCommand& c : u.command_queue()) {
            if (c.type == CommandType::Guard) {
                note_guard_order(u, c.target_id);
            }
        }
        static const CategoryName kStaging{"AIRSTAGINGPLATFORM"};
        if (!staging_platforms_dirty_ && u.has_category(kStaging)) {
            staging_platforms_.push_back(&u);
        }
        if (!raised_platform_structures_dirty_ && !u.is_mobile() && u.has_raised_platforms()) {
            raised_platform_structures_.push_back(&u);
        }
        if (!max_skirt_reach_dirty_ &&
            (u.reserves_skirt() || u.skirt_size_x() != 0 || u.skirt_size_z() != 0)) {
            max_skirt_reach_ = std::max(max_skirt_reach_, u.skirt_reach());
        }
        if (!army_units_dirty_) {
            const i32 a = u.army();
            if (a >= 0 && static_cast<size_t>(a) < kIndexedArmies) {
                army_units_[static_cast<size_t>(a)].push_back(&u);
                if (!u.weapons().empty()) armed_army_units_[static_cast<size_t>(a)].push_back(&u);
                if (u.has_economy()) {
                    econ_units_.push_back(&u);
                    econ_army_units_[static_cast<size_t>(a)].push_back(&u);
                }
            } else {
                overflow_army_units_.push_back(&u);
                if (!u.weapons().empty()) armed_overflow_army_units_.push_back(&u);
                if (u.has_economy()) {
                    econ_units_.push_back(&u);
                    econ_overflow_army_units_.push_back(&u);
                }
            }
        }
        note_army_unit_cost_dirty(u.army());
        if (!rally_units_dirty_ && (u.keeps_rally_orders() || !u.rally_orders().empty())) {
            rally_units_.push_back(&u);
        }
        if (!pending_kill_cleanup_dirty_ && u.needs_kill_cleanup()) {
            pending_kill_cleanup_.push_back(id);
        }
        if (!storage_units_dirty_) {
            const bool want_storage =
                u.holds_storage() && u.has_economy() &&
                (u.economy_ro().storage_mass != 0.0 || u.economy_ro().storage_energy != 0.0);
            u.set_in_storage_index(want_storage);
            if (want_storage) {
                storage_units_.push_back(&u);
            }
        }
        if (!jammer_units_dirty_ && u.jammer_blips() > 0) {
            jammer_units_.push_back(&u);
        }
    }
    if (made->needs_coord_advance()) {
        mark_coord_dirty(*made);
    }
    if (grid_initialized_) {
        auto* e = made;
        i32 cx, cz;
        world_to_cell(e->position().x, e->position().z, cx, cz);
        grid_insert(*e, cx, cz);
        e->set_grid_cell(cx, cz);
        if (e->is_prop()) {
            prop_cell_update(*e);
        } else if (e->is_unit() && !target_grid_dirty_) {
            target_grid_insert(static_cast<const Unit&>(*e));
        }
    }

    return id;
}

void EntityRegistry::unregister_entity(EntityId id) {
    // Take the entity out before the hook: the hook runs scripts (OnDestroy),
    // which may create or remove entities and so grow the table.
    EntityPtr entity = entities_.take(id);
    if (!entity) return;
    --live_count_;
    const u32 moho = id.moho();
    live_by_moho_.erase(moho);
    id_pools_[moho & 0xFFF00000u].give_back(moho & 0xFFFFFu);
    const u64 seq = entity->registry_seq();
    if (Slot* slot = find_slot(order_, seq); slot && slot->entity == entity.get()) {
        slot->entity = nullptr;
        ++removed_slots_;
    }
    if (entity->is_prop()) {
        if (Slot* slot = find_slot(prop_order_, seq); slot && slot->entity == entity.get())
            slot->entity = nullptr;
        props_removed_ = true;
        remove_prop_checksum_entry(*entity);
        note_prop_removed(static_cast<const Prop&>(*entity));
    } else {
        if (Slot* slot = find_slot(non_prop_order_, seq); slot && slot->entity == entity.get())
            slot->entity = nullptr;
        non_props_removed_ = true;
    }
    if (entity->is_unit()) {
        if (Slot* slot = find_slot(unit_order_, seq); slot && slot->entity == entity.get())
            slot->entity = nullptr;
        units_removed_ = true;
        auto& u = static_cast<Unit&>(*entity);
        if (!command_holders_dirty_ && !u.destroyed()) {
            for (const UnitCommand& c : u.command_queue()) {
                index_remove_command(u, c.command_id, c.type);
            }
        }
        if (!live_queue_command_refs_dirty_ && !u.destroyed() && !u.is_dying()) {
            for (const UnitCommand& c : u.command_queue()) {
                index_remove_live_command_ref(c.command_id);
            }
        }
        if (!captors_dirty_ && u.capture_target_id()) {
            index_remove_captor(u, u.capture_target_id());
        }
        if (!staging_platforms_dirty_ && !staging_platforms_.empty()) {
            const auto it =
                std::lower_bound(staging_platforms_.begin(), staging_platforms_.end(), seq,
                                 [](const Unit* p, u64 s) { return p->registry_seq() < s; });
            if (it != staging_platforms_.end() && *it == &u) {
                staging_platforms_.erase(it);
            }
        }
        if (!raised_platform_structures_dirty_ && !raised_platform_structures_.empty()) {
            const auto it = std::lower_bound(
                raised_platform_structures_.begin(), raised_platform_structures_.end(), seq,
                [](const Unit* p, u64 s) { return p->registry_seq() < s; });
            if (it != raised_platform_structures_.end() && *it == &u) {
                raised_platform_structures_.erase(it);
            }
        }
        if (!army_units_dirty_) {
            const i32 a = u.army();
            auto& bucket = (a >= 0 && static_cast<size_t>(a) < kIndexedArmies)
                               ? army_units_[static_cast<size_t>(a)]
                               : overflow_army_units_;
            const auto it =
                std::lower_bound(bucket.begin(), bucket.end(), seq,
                                 [](const Unit* p, u64 s) { return p->registry_seq() < s; });
            if (it != bucket.end() && *it == &u) {
                bucket.erase(it);
            }
            auto& armed_bucket = (a >= 0 && static_cast<size_t>(a) < kIndexedArmies)
                                     ? armed_army_units_[static_cast<size_t>(a)]
                                     : armed_overflow_army_units_;
            const auto ait =
                std::lower_bound(armed_bucket.begin(), armed_bucket.end(), seq,
                                 [](const Unit* p, u64 s) { return p->registry_seq() < s; });
            if (ait != armed_bucket.end() && *ait == &u) {
                armed_bucket.erase(ait);
            }
            if (u.has_economy()) {
                const auto eit =
                    std::lower_bound(econ_units_.begin(), econ_units_.end(), seq,
                                     [](const Unit* p, u64 s) { return p->registry_seq() < s; });
                if (eit != econ_units_.end() && *eit == &u) {
                    econ_units_.erase(eit);
                }
                auto& econ_bucket = (a >= 0 && static_cast<size_t>(a) < kIndexedArmies)
                                        ? econ_army_units_[static_cast<size_t>(a)]
                                        : econ_overflow_army_units_;
                const auto ebit =
                    std::lower_bound(econ_bucket.begin(), econ_bucket.end(), seq,
                                     [](const Unit* p, u64 s) { return p->registry_seq() < s; });
                if (ebit != econ_bucket.end() && *ebit == &u) {
                    econ_bucket.erase(ebit);
                }
            }
        }
        note_army_unit_cost_dirty(u.army());
        if (!rally_units_dirty_ && !rally_units_.empty()) {
            const auto it =
                std::lower_bound(rally_units_.begin(), rally_units_.end(), seq,
                                 [](const Unit* p, u64 s) { return p->registry_seq() < s; });
            if (it != rally_units_.end() && *it == &u) {
                rally_units_.erase(it);
            }
        }
        if (!storage_units_dirty_ && u.in_storage_index()) {
            const auto it =
                std::lower_bound(storage_units_.begin(), storage_units_.end(), seq,
                                 [](const Unit* p, u64 s) { return p->registry_seq() < s; });
            if (it != storage_units_.end() && *it == &u) {
                storage_units_.erase(it);
            }
            u.set_in_storage_index(false);
        }
        if (!jammer_units_dirty_ && !jammer_units_.empty() && u.jammer_blips() > 0) {
            const auto it =
                std::lower_bound(jammer_units_.begin(), jammer_units_.end(), seq,
                                 [](const Unit* p, u64 s) { return p->registry_seq() < s; });
            if (it != jammer_units_.end() && *it == &u) {
                jammer_units_.erase(it);
            }
        }
    }
    ++favors_water_epoch_;
    large_colliders_.erase(id);
    if (grid_initialized_) {
        i32 cx = entity->grid_cell_x();
        i32 cz = entity->grid_cell_z();
        if (cx >= 0) grid_remove(*entity, cx, cz);
        prop_cell_remove(*entity);
        if (entity->is_unit()) {
            const auto& u = static_cast<const Unit&>(*entity);
            if (!target_grid_dirty_) {
                target_grid_remove(u);
            } else {
                u.set_target_grid_handle(-1, 0, 0);
            }
        }
        if (!entity->is_prop()) {
            line_colliders_.remove(id);
        }
    }
    if (entity->has_recon_entry() && !entity->recon_gone_queued()) {
        entity->set_recon_gone_queued(true);
        note_recon_entity_gone(id);
    }
    if (entity->in_dirty_coords()) {
        entity->set_in_dirty_coords(false);
        dirty_coords_has_dead_ = true;
    }
    entity->set_registry(nullptr);
    destroyed_this_tick_.push_back(id);
    ++destroy_epoch_;
    Entity& ref = *entity;
    graveyard_.push_back(std::move(entity)); // freed by collect_garbage()
    if (unregister_hook_) unregister_hook_(ref);
    // Held until its OnDestroy (in the hook) has run, as a script's own
    // Destroy() runs it: a handle to it still resolves there (per review).
    live_.erase(&ref);
}

void EntityRegistry::destroy(Entity& entity) {
    if (entity.destroyed() || find(entity.entity_id()) != &entity) {
        return;
    }
    entity.mark_destroyed();
    deletion_queue_.push_back(entity.entity_id());
    destroyed_this_tick_.push_back(entity.entity_id());
    coords_to_tail(entity);
}

void EntityRegistry::note_entity_marked_destroyed(Entity& entity) const {
    destroyed_this_tick_.push_back(entity.entity_id());
    if (entity.is_prop()) {
        note_prop_removed(static_cast<const Prop&>(entity));
        return;
    }
    if (!entity.is_unit()) return;
    auto& u = static_cast<Unit&>(entity);
    note_army_unit_cost_dirty(u.army());
    if (!command_holders_dirty_) {
        for (const UnitCommand& c : u.command_queue()) {
            index_remove_command(u, c.command_id, c.type);
        }
    }
    if (!live_queue_command_refs_dirty_ && !u.is_dying()) {
        for (const UnitCommand& c : u.command_queue()) {
            index_remove_live_command_ref(c.command_id);
        }
    }
}

void EntityRegistry::wake(Entity& entity) {
    if (entity.walk() != Entity::Walk::Parked || find(entity.entity_id()) != &entity) {
        return;
    }
    entity.set_walk(Entity::Walk::Stepping);
    walk_.push_back(entity.entity_id());
}

void EntityRegistry::prefetch_unit_state(const Entity* unit) noexcept {
    if (unit) static_cast<const Unit*>(unit)->prefetch_state();
}

void EntityRegistry::prefetch_orders(size_t at) const noexcept {
    constexpr size_t kFindAhead = 12;
    constexpr size_t kUnitAhead = 6;
    constexpr size_t kOrderAhead = 3;
    if (at + kFindAhead < orders_.size()) prefetch_find(orders_[at + kFindAhead]);
    if (at + kUnitAhead < orders_.size()) {
        // Only units have orders: an id whose unit is gone finds nothing.
        if (const Entity* e = find(orders_[at + kUnitAhead])) {
            static_cast<const Unit*>(e)->prefetch_orders();
        }
    }
    if (at + kOrderAhead < orders_.size()) {
        if (const Entity* e = find(orders_[at + kOrderAhead])) {
            static_cast<const Unit*>(e)->prefetch_first_order();
        }
    }
}

Unit* EntityRegistry::orders_unit(size_t at) const {
    Entity* e = find(orders_[at]);
    if (!e || !e->is_unit()) {
        return nullptr;
    }
    auto* unit = static_cast<Unit*>(e);
    return unit->orders_at() == at ? unit : nullptr;
}

void EntityRegistry::wake_orders(Unit& unit) {
    if (!unit.orders_staged()) {
        return;
    }
    unit.set_orders_staged(false);
    if (orders_running_ == &unit || find(unit.entity_id()) != &unit) {
        return;
    }
    unit.set_orders_at(static_cast<u32>(orders_.size()));
    orders_.push_back(unit.entity_id());
}

void EntityRegistry::compact_orders() {
    size_t kept = 0;
    for (size_t i = 0; i < orders_.size(); ++i) {
        if (Unit* unit = orders_unit(i)) {
            unit->set_orders_at(static_cast<u32>(kept));
            orders_[kept++] = orders_[i];
        }
    }
    orders_.resize(kept);
}

EntityId EntityRegistry::take_destroyed() {
    if (deletion_queue_.empty()) {
        return EntityId();
    }
    const EntityId id = deletion_queue_.front();
    deletion_queue_.pop_front();
    return id;
}

void EntityRegistry::purge_destroyed() {
    while (const EntityId id = take_destroyed()) {
        unregister_entity(id);
    }
}

Entity* EntityRegistry::find(EntityId id) const {
    return entities_.find(id);
}

void EntityRegistry::collect_garbage(const std::function<void(Entity&)>& release) {
    std::vector<EntityPtr> dead;
    dead.swap(graveyard_);
    for (const auto& e : dead) cells_.unlink(*e);
    for (const auto& e : dead) {
        guards_by_target_.erase(e->entity_id());
    }
    if (release)
        for (const auto& e : dead) release(*e);
    if (dirty_coords_has_dead_) {
        std::erase_if(dirty_coords_,
                      [](const DirtyCoordEntry& d) { return !d.entity->in_registry(); });
        dirty_coords_has_dead_ = false;
    }
    dead.clear();
    compact();
}

void EntityRegistry::compact() {
    // Not under a walk: it holds its place by index.
    if (walking_ > 0 || removed_slots_ == 0) return;
    // The slots left keep their seqs, still rising, by which find_slot
    // finds them where they move to.
    const auto empty = [](const Slot& s) { return s.entity == nullptr; };
    std::erase_if(order_, empty);
    if (std::exchange(units_removed_, false)) {
        std::erase_if(unit_order_, empty);
    }
    if (std::exchange(non_props_removed_, false)) {
        std::erase_if(non_prop_order_, empty);
    }
    if (std::exchange(props_removed_, false)) {
        std::erase_if(prop_order_, empty);
    }
    removed_slots_ = 0;
}

// --- Spatial hash grid ---

void EntityRegistry::init_spatial_grid(u32 map_width, u32 map_height) {
    // Reset all entity grid cells so stale coordinates are not reused on re-init
    for_each([](Entity& e) { e.set_grid_cell(-1, -1); });
    grid_cells_.clear();
    unit_cells_.clear();
    proj_cells_.clear();
    live_by_moho_.clear_grid_slots();

    grid_width_ = (map_width + CELL_SIZE - 1) / CELL_SIZE;
    grid_height_ = (map_height + CELL_SIZE - 1) / CELL_SIZE;
    if (grid_width_ == 0) grid_width_ = 1;
    if (grid_height_ == 0) grid_height_ = 1;
    grid_cells_.resize(static_cast<size_t>(grid_width_) * grid_height_);
    unit_cells_.resize(grid_cells_.size());
    proj_cells_.resize(grid_cells_.size());
    prop_cells_.clear();
    prop_grid_width_ = std::max(1u, (map_width + PROP_CELL_SIZE - 1) / PROP_CELL_SIZE);
    prop_grid_height_ = std::max(1u, (map_height + PROP_CELL_SIZE - 1) / PROP_CELL_SIZE);
    prop_cells_.resize(static_cast<size_t>(prop_grid_width_) * prop_grid_height_);
    target_grid_width_ = std::max(1u, (map_width + TARGET_CELL_SIZE - 1) / TARGET_CELL_SIZE);
    target_grid_height_ = std::max(1u, (map_height + TARGET_CELL_SIZE - 1) / TARGET_CELL_SIZE);
    for (auto& g : target_cells_) g.clear();
    target_army_counts_.fill(0);
    active_target_armies_mask_ = 0;
    target_grid_dirty_ = true;
    for_each_unit([](Entity& e) { static_cast<const Unit&>(e).set_target_grid_handle(-1, 0, 0); });
    grid_initialized_ = true;
    // The collision cells start empty: what exists links below, in id order
    // (the order it was made, as Moho links each as it is made).
    for_each([](Entity& e) { e.cell_link() = CellLink{}; });
    mark_all_prop_checksums_dirty();
    cells_.init(map_width, map_height);
    line_colliders_.init(map_width, map_height);

    // Retroactively insert all existing entities (e.g. props created before grid init)
    for_each([this](Entity& e) {
        i32 cx, cz;
        world_to_cell(e.position().x, e.position().z, cx, cz);
        grid_insert(e, cx, cz);
        e.set_grid_cell(cx, cz);
        if (e.is_prop()) {
            e.set_prop_cell(-1);
            prop_cell_update(e);
        } else {
            line_colliders_.add_or_update(e);
        }
        cells_.link(e);
    });

    spdlog::info("Spatial hash grid: {}x{} cells (cell_size={}u, {} entities indexed)", grid_width_,
                 grid_height_, CELL_SIZE, live_count_);
}

void EntityRegistry::world_to_cell(f32 wx, f32 wz, i32& cx, i32& cz) const {
    cx = static_cast<i32>(std::floor(wx / static_cast<f32>(CELL_SIZE)));
    cz = static_cast<i32>(std::floor(wz / static_cast<f32>(CELL_SIZE)));
    cx = std::clamp(cx, 0, static_cast<i32>(grid_width_) - 1);
    cz = std::clamp(cz, 0, static_cast<i32>(grid_height_) - 1);
}

size_t EntityRegistry::cell_index(i32 cx, i32 cz) const {
    return static_cast<size_t>(cz) * grid_width_ + static_cast<size_t>(cx);
}

void EntityRegistry::grid_insert(Entity& entity, i32 cx, i32 cz) {
    const size_t i = cell_index(cx, cz);
    const EntityId id = entity.entity_id();
    const u32 grid_slot = static_cast<u32>(grid_cells_[i].size());
    grid_cells_[i].push_back(id);
    u32 unit_slot = MohoIdTable::kNoSlot;
    if (entity.is_unit()) {
        unit_slot = static_cast<u32>(unit_cells_[i].size());
        unit_cells_[i].push_back({id, &entity});
    } else if (entity.is_projectile()) {
        unit_slot = static_cast<u32>(proj_cells_[i].size());
        proj_cells_[i].push_back({id, &entity});
    }
    live_by_moho_.set_grid_slots(id.moho(), grid_slot, unit_slot);
}

void EntityRegistry::grid_remove(const Entity& entity, i32 cx, i32 cz) {
    const size_t i = cell_index(cx, cz);
    const EntityId id = entity.entity_id();
    MohoIdTable::GridSlots* gs = live_by_moho_.find_grid_slots(id.moho());
    auto& cell = grid_cells_[i];
    if (gs && gs->grid < cell.size() && cell[gs->grid] == id) {
        const u32 idx = gs->grid;
        gs->grid = MohoIdTable::kNoSlot;
        const EntityId moved = cell.back();
        cell[idx] = moved;
        cell.pop_back();
        if (idx < cell.size()) {
            if (auto* ms = live_by_moho_.find_grid_slots(moved.moho())) ms->grid = idx;
        }
    } else {
        auto it = std::find(cell.begin(), cell.end(), id);
        if (it != cell.end()) {
            const u32 idx = static_cast<u32>(it - cell.begin());
            const EntityId moved = cell.back();
            *it = moved; // swap-and-pop for O(1) removal
            cell.pop_back();
            if (idx < cell.size()) {
                if (auto* ms = live_by_moho_.find_grid_slots(moved.moho())) ms->grid = idx;
            }
        }
        if (gs) gs->grid = MohoIdTable::kNoSlot;
    }
    const bool is_u = entity.is_unit();
    const bool is_p = !is_u && entity.is_projectile();
    if (!is_u && !is_p) return;
    auto& typed_cells = is_u ? unit_cells_[i] : proj_cells_[i];
    if (gs && gs->unit < typed_cells.size() && typed_cells[gs->unit].id == id) {
        const u32 idx = gs->unit;
        gs->unit = MohoIdTable::kNoSlot;
        const UnitRef moved = typed_cells.back();
        typed_cells[idx] = moved;
        typed_cells.pop_back();
        if (idx < typed_cells.size()) {
            if (auto* ms = live_by_moho_.find_grid_slots(moved.id.moho())) ms->unit = idx;
        }
    } else {
        auto u = std::find_if(typed_cells.begin(), typed_cells.end(),
                              [&](const UnitRef& r) { return r.id == id; });
        if (u != typed_cells.end()) {
            const u32 idx = static_cast<u32>(u - typed_cells.begin());
            const UnitRef moved = typed_cells.back();
            *u = moved;
            typed_cells.pop_back();
            if (idx < typed_cells.size()) {
                if (auto* ms = live_by_moho_.find_grid_slots(moved.id.moho())) ms->unit = idx;
            }
        }
        if (gs) gs->unit = MohoIdTable::kNoSlot;
    }
}

void EntityRegistry::mark_coord_dirty(Entity& entity) {
    if (dirty_coords_all_ || entity.in_dirty_coords()) {
        return;
    }
    entity.set_in_dirty_coords(true);
    dirty_coords_.push_back({entity.coord_seq(), &entity});
}

void EntityRegistry::coords_to_tail(Entity& e) {
    e.set_coord_place(next_coord_seq_++, coord_beat_);
}

void EntityRegistry::coords_join(Entity& e) {
    if (coords_listed(e)) {
        e.set_coord_place(e.coord_seq(), coord_beat_);
    } else {
        coords_to_tail(e);
    }
}

bool EntityRegistry::coords_listed(const Entity& e) const {
    if (e.is_unit() || e.coord_beat() >= coord_beat_) {
        return true;
    }
    if (!e.is_prop()) {
        return false;
    }
    const Vector3& p = e.position();
    const Vector3& was = e.last_position();
    const Quaternion& o = e.orientation();
    const Quaternion& wo = e.last_orientation();
    return !(p.x == was.x && p.y == was.y && p.z == was.z && o.x == wo.x && o.y == wo.y &&
             o.z == wo.z && o.w == wo.w);
}

void EntityRegistry::coords_army_to_tail(i32 army) {
    std::vector<Entity*> owned;
    for_each([&](Entity& e) {
        if (e.army() == army) {
            owned.push_back(&e);
        }
    });
    std::sort(owned.begin(), owned.end(), [](const Entity* a, const Entity* b) {
        return a->entity_id().moho() < b->entity_id().moho();
    });
    for (Entity* e : owned) {
        coords_to_tail(*e);
    }
}

void EntityRegistry::advance_coords() {
    dirty_coords_batch_.clear();
    if (dirty_coords_all_) {
        dirty_coords_all_ = false;
        dirty_coords_.clear();
        for_each([this](Entity& e) { dirty_coords_batch_.push_back({e.coord_seq(), &e}); });
    } else {
        if (dirty_coords_.empty()) {
            return;
        }
        dirty_coords_batch_.swap(dirty_coords_);
        for (DirtyCoordEntry& d : dirty_coords_batch_) {
            if (d.entity) {
                d.seq = d.entity->coord_seq();
            }
        }
    }
    dirty_coords_has_dead_ = false;
    if (dirty_coords_batch_.size() > 1) {
        std::sort(dirty_coords_batch_.begin(), dirty_coords_batch_.end(),
                  [](const DirtyCoordEntry& a, const DirtyCoordEntry& b) { return a.seq < b.seq; });
    }
    for (size_t i = 0; i < dirty_coords_batch_.size(); ++i) {
        if (i + kPassAhead < dirty_coords_batch_.size()) {
            if (const Entity* ahead = dirty_coords_batch_[i + kPassAhead].entity) {
                ahead->prefetch_head();
                ahead->prefetch_move();
            }
        }
        if (i + 4 < dirty_coords_batch_.size()) {
            if (const Entity* ahead = dirty_coords_batch_[i + 4].entity;
                ahead && ahead->is_unit()) {
                static_cast<const Unit*>(ahead)->prefetch_motion();
            }
        }
        const DirtyCoordEntry& entry = dirty_coords_batch_[i];
        Entity* e = entry.entity;
        if (!e || !e->in_registry()) {
            continue;
        }
        e->set_in_dirty_coords(false);
        if (e->is_prop() && coords_listed(*e)) {
            e->set_coord_place(e->coord_seq(), coord_beat_);
        }
        e->advance_coords();
        if (e->needs_coord_advance()) {
            mark_coord_dirty(*e);
        }
    }
    dirty_coords_batch_.clear();
}

void EntityRegistry::notify_moved(Entity& entity, bool moved) {
    if (moved) {
        ++favors_water_epoch_;
    }
    if (!grid_initialized_) {
        return;
    }
    cells_.link(entity);
    if (entity.is_prop()) {
        mark_prop_checksum_dirty(entity);
    }
    if (!moved) {
        return;
    }
    if (entity.is_prop()) {
        prop_cell_update(entity);
    } else {
        if (entity.is_unit() && !target_grid_dirty_) {
            target_grid_update_pos(static_cast<const Unit&>(entity));
        }
        line_colliders_.update_position(entity);
    }

    i32 new_cx, new_cz;
    world_to_cell(entity.position().x, entity.position().z, new_cx, new_cz);

    i32 old_cx = entity.grid_cell_x();
    i32 old_cz = entity.grid_cell_z();

    if (old_cx == new_cx && old_cz == new_cz) return; // same cell, no update

    if (old_cx >= 0) grid_remove(entity, old_cx, old_cz);
    grid_insert(entity, new_cx, new_cz);
    entity.set_grid_cell(new_cx, new_cz);
}

void EntityRegistry::notify_army_changed(Entity& entity, i32 old_army, i32 new_army) {
    if (old_army == new_army || !entity.is_unit()) return;
    auto& u = static_cast<Unit&>(entity);
    if (grid_initialized_ && !target_grid_dirty_) {
        if (u.target_grid_cell() >= 0) {
            target_grid_remove(u);
        }
        target_grid_insert(u);
    }
    if (!army_units_dirty_) {
        const u64 seq = u.registry_seq();
        auto& old_bucket = (old_army >= 0 && static_cast<size_t>(old_army) < kIndexedArmies)
                               ? army_units_[static_cast<size_t>(old_army)]
                               : overflow_army_units_;
        auto& new_bucket = (new_army >= 0 && static_cast<size_t>(new_army) < kIndexedArmies)
                               ? army_units_[static_cast<size_t>(new_army)]
                               : overflow_army_units_;
        if (&old_bucket != &new_bucket) {
            const auto old_it =
                std::lower_bound(old_bucket.begin(), old_bucket.end(), seq,
                                 [](const Unit* p, u64 s) { return p->registry_seq() < s; });
            if (old_it != old_bucket.end() && *old_it == &u) {
                old_bucket.erase(old_it);
            }
            const auto new_it =
                std::lower_bound(new_bucket.begin(), new_bucket.end(), seq,
                                 [](const Unit* p, u64 s) { return p->registry_seq() < s; });
            if (new_it == new_bucket.end() || *new_it != &u) {
                new_bucket.insert(new_it, &u);
            }
            if (!u.weapons().empty()) {
                auto& old_ab = (old_army >= 0 && static_cast<size_t>(old_army) < kIndexedArmies)
                                   ? armed_army_units_[static_cast<size_t>(old_army)]
                                   : armed_overflow_army_units_;
                auto& new_ab = (new_army >= 0 && static_cast<size_t>(new_army) < kIndexedArmies)
                                   ? armed_army_units_[static_cast<size_t>(new_army)]
                                   : armed_overflow_army_units_;
                const auto oit =
                    std::lower_bound(old_ab.begin(), old_ab.end(), seq,
                                     [](const Unit* p, u64 s) { return p->registry_seq() < s; });
                if (oit != old_ab.end() && *oit == &u) {
                    old_ab.erase(oit);
                }
                const auto nit =
                    std::lower_bound(new_ab.begin(), new_ab.end(), seq,
                                     [](const Unit* p, u64 s) { return p->registry_seq() < s; });
                if (nit == new_ab.end() || *nit != &u) {
                    new_ab.insert(nit, &u);
                }
            }
            if (u.has_economy()) {
                auto& old_eb = (old_army >= 0 && static_cast<size_t>(old_army) < kIndexedArmies)
                                   ? econ_army_units_[static_cast<size_t>(old_army)]
                                   : econ_overflow_army_units_;
                auto& new_eb = (new_army >= 0 && static_cast<size_t>(new_army) < kIndexedArmies)
                                   ? econ_army_units_[static_cast<size_t>(new_army)]
                                   : econ_overflow_army_units_;
                const auto oit =
                    std::lower_bound(old_eb.begin(), old_eb.end(), seq,
                                     [](const Unit* p, u64 s) { return p->registry_seq() < s; });
                if (oit != old_eb.end() && *oit == &u) {
                    old_eb.erase(oit);
                }
                const auto nit =
                    std::lower_bound(new_eb.begin(), new_eb.end(), seq,
                                     [](const Unit* p, u64 s) { return p->registry_seq() < s; });
                if (nit == new_eb.end() || *nit != &u) {
                    new_eb.insert(nit, &u);
                }
            }
        }
    }
    note_army_unit_cost_dirty(old_army);
    note_army_unit_cost_dirty(new_army);
}

u8 EntityRegistry::target_army_slot(i32 army) {
    return (army >= 0 && static_cast<u32>(army) < kTargetArmySlots)
               ? static_cast<u8>(army)
               : static_cast<u8>(kTargetOverflowSlot);
}

void EntityRegistry::target_world_to_cell(f32 wx, f32 wz, i32& cx, i32& cz) const {
    cx = static_cast<i32>(std::floor(wx / static_cast<f32>(TARGET_CELL_SIZE)));
    cz = static_cast<i32>(std::floor(wz / static_cast<f32>(TARGET_CELL_SIZE)));
    cx = std::clamp(cx, 0, static_cast<i32>(target_grid_width_) - 1);
    cz = std::clamp(cz, 0, static_cast<i32>(target_grid_height_) - 1);
}

void EntityRegistry::target_grid_insert(const Unit& unit) const {
    if (unit.target_grid_cell() >= 0) return;
    const u8 slot = target_army_slot(unit.army());
    auto& grid = target_cells_[slot];
    if (grid.empty()) {
        grid.resize(static_cast<size_t>(target_grid_width_) * target_grid_height_);
    }
    if (target_army_counts_[slot]++ == 0 && slot < kTargetArmySlots) {
        active_target_armies_mask_ |= (u32{1} << slot);
    }
    i32 cx = 0;
    i32 cz = 0;
    const f32 px = unit.position().x;
    const f32 pz = unit.position().z;
    target_world_to_cell(px, pz, cx, cz);
    const i32 cell =
        static_cast<i32>(static_cast<size_t>(cz) * target_grid_width_ + static_cast<size_t>(cx));
    auto& bucket = grid[static_cast<size_t>(cell)];
    unit.set_target_grid_handle(cell, static_cast<u32>(bucket.size()), slot);
    bucket.push_back({const_cast<Unit*>(&unit), unit.entity_id(), px, pz});
}

void EntityRegistry::target_grid_remove(const Unit& unit) const {
    const i32 cell = unit.target_grid_cell();
    if (cell < 0) return;
    const u8 slot = unit.target_grid_army_slot();
    auto& grid = target_cells_[slot];
    auto& bucket = grid[static_cast<size_t>(cell)];
    const u32 idx = unit.target_grid_slot();
    const u32 last = static_cast<u32>(bucket.size() - 1);
    if (idx != last) {
        bucket[idx] = bucket[last];
        bucket[idx].unit->set_target_grid_slot(idx);
    }
    bucket.pop_back();
    unit.set_target_grid_handle(-1, 0, 0);
    if (target_army_counts_[slot] > 0) {
        --target_army_counts_[slot];
        if (target_army_counts_[slot] == 0 && slot < kTargetArmySlots) {
            active_target_armies_mask_ &= ~(u32{1} << slot);
        }
    }
}

void EntityRegistry::target_grid_update_pos(const Unit& unit) const {
    const i32 old_cell = unit.target_grid_cell();
    if (old_cell < 0) {
        target_grid_insert(unit);
        return;
    }
    i32 cx = 0;
    i32 cz = 0;
    const f32 px = unit.position().x;
    const f32 pz = unit.position().z;
    target_world_to_cell(px, pz, cx, cz);
    const i32 new_cell =
        static_cast<i32>(static_cast<size_t>(cz) * target_grid_width_ + static_cast<size_t>(cx));
    if (new_cell == old_cell) {
        auto& entry = target_cells_[unit.target_grid_army_slot()][static_cast<size_t>(old_cell)]
                                   [unit.target_grid_slot()];
        entry.x = px;
        entry.z = pz;
        return;
    }
    target_grid_remove(unit);
    target_grid_insert(unit);
}

void EntityRegistry::ensure_target_grid() const {
    if (!grid_initialized_ || !target_grid_dirty_) return;
    for (auto& g : target_cells_) g.clear();
    target_army_counts_.fill(0);
    active_target_armies_mask_ = 0;
    target_grid_dirty_ = false;
    for (const Slot& slot : unit_order_) {
        if (!slot.entity) continue;
        const auto& u = static_cast<const Unit&>(*slot.entity);
        u.set_target_grid_handle(-1, 0, 0);
        target_grid_insert(u);
    }
}

std::vector<EntityId> EntityRegistry::collect_in_radius(f32 x, f32 z, f32 radius) const {
    std::vector<EntityId> result;
    f32 r2 = radius * radius;

    if (!grid_initialized_) {
        // Fallback to O(N) scan (in the order made, which Moho's ids aren't)
        for_each([&](const Entity& e) {
            if (e.destroyed()) return;
            f32 dx = e.position().x - x;
            f32 dz = e.position().z - z;
            if (dx * dx + dz * dz <= r2) result.push_back(e.entity_id());
        });
        std::sort(result.begin(), result.end());
        return result;
    }

    // Compute cell range covering the bounding box of the circle
    i32 cx_min, cz_min, cx_max, cz_max;
    world_to_cell(x - radius, z - radius, cx_min, cz_min);
    world_to_cell(x + radius, z + radius, cx_max, cz_max);

    for (i32 cz = cz_min; cz <= cz_max; ++cz) {
        for (i32 cx = cx_min; cx <= cx_max; ++cx) {
            const auto& cell = grid_cells_[cell_index(cx, cz)];
            for (EntityId id : cell) {
                auto* e = find(id);
                if (!e || e->destroyed()) continue;
                f32 dx = e->position().x - x;
                f32 dz = e->position().z - z;
                if (dx * dx + dz * dz <= r2)
                    result.push_back(id);
            }
        }
    }
    // A cell lists ids in the order they moved in; callers get a canonical order.
    std::sort(result.begin(), result.end());
    return result;
}

std::vector<Entity*> EntityRegistry::units_in_radius(f32 x, f32 z, f32 radius) const {
    std::vector<Entity*> result;
    units_in_radius_impl(x, z, radius, result, nullptr, nullptr);
    return result;
}

void EntityRegistry::units_in_radius_into(f32 x, f32 z, f32 radius,
                                          std::vector<Entity*>& out) const {
    units_in_radius_impl(x, z, radius, out, nullptr, nullptr);
}

void EntityRegistry::units_in_radius_impl(f32 x, f32 z, f32 radius, std::vector<Entity*>& out,
                                          bool (*keep)(const Entity&, void*), void* ctx) const {
    out.clear();
    const f32 r2 = radius * radius;
    const auto within = [&](const Entity& e) {
        const f32 dx = e.position().x - x;
        const f32 dz = e.position().z - z;
        return dx * dx + dz * dz <= r2 && (!keep || keep(e, ctx));
    };
    if (!grid_initialized_) {
        for_each_unit([&](Entity& e) {
            if (!e.destroyed() && within(e)) out.push_back(&e);
        });
    } else {
        i32 cx_min, cz_min, cx_max, cz_max;
        world_to_cell(x - radius, z - radius, cx_min, cz_min);
        world_to_cell(x + radius, z + radius, cx_max, cz_max);
        for (i32 cz = cz_min; cz <= cz_max; ++cz) {
            for (i32 cx = cx_min; cx <= cx_max; ++cx) {
                for (const UnitRef& unit : unit_cells_[cell_index(cx, cz)])
                    if (!unit.entity->destroyed() && within(*unit.entity))
                        out.push_back(unit.entity);
            }
        }
    }
    if (out.size() > 1) {
        std::sort(out.begin(), out.end(),
                  [](const Entity* a, const Entity* b) { return a->entity_id() < b->entity_id(); });
    }
}

void EntityRegistry::units_in_radius_for_armies_impl(f32 x, f32 z, f32 radius, u32 army_mask,
                                                     bool include_overflow,
                                                     std::vector<Entity*>& out,
                                                     bool (*keep)(const Entity&, void*),
                                                     void* ctx) const {
    out.clear();
    const f32 r2 = radius * radius;
    if (!grid_initialized_) {
        for_each_unit([&](Entity& e) {
            if (e.destroyed()) return;
            const i32 a = e.army();
            const bool in_mask = (static_cast<u32>(a) < kTargetArmySlots)
                                     ? (((army_mask >> static_cast<u32>(a)) & 1u) != 0)
                                     : include_overflow;
            if (!in_mask) return;
            const f32 dx = e.position().x - x;
            const f32 dz = e.position().z - z;
            if (dx * dx + dz * dz <= r2 && (!keep || keep(e, ctx))) {
                out.push_back(&e);
            }
        });
    } else {
        ensure_target_grid();
        u32 mask = army_mask & active_target_armies_mask_;
        const bool check_overflow =
            include_overflow && target_army_counts_[kTargetOverflowSlot] > 0;
        if (mask == 0 && !check_overflow) {
            return;
        }
        i32 cx_min = 0;
        i32 cz_min = 0;
        i32 cx_max = 0;
        i32 cz_max = 0;
        target_world_to_cell(x - radius, z - radius, cx_min, cz_min);
        target_world_to_cell(x + radius, z + radius, cx_max, cz_max);
        const auto scan_slot = [&](u32 slot) {
            const auto& grid = target_cells_[slot];
            for (i32 cz = cz_min; cz <= cz_max; ++cz) {
                const size_t row = static_cast<size_t>(cz) * target_grid_width_;
                for (i32 cx = cx_min; cx <= cx_max; ++cx) {
                    const auto& bucket = grid[row + static_cast<size_t>(cx)];
                    for (const TargetEntry& entry : bucket) {
                        const f32 dx = entry.x - x;
                        const f32 dz = entry.z - z;
                        if (dx * dx + dz * dz <= r2) {
                            Unit& u = *entry.unit;
                            if (!u.destroyed() && (!keep || keep(u, ctx))) {
                                out.push_back(&u);
                            }
                        }
                    }
                }
            }
        };
        while (mask != 0) {
            const u32 slot = static_cast<u32>(std::countr_zero(mask));
            mask &= mask - 1;
            scan_slot(slot);
        }
        if (check_overflow) {
            scan_slot(static_cast<u32>(kTargetOverflowSlot));
        }
    }
    if (out.size() > 1) {
        std::sort(out.begin(), out.end(),
                  [](const Entity* a, const Entity* b) { return a->entity_id() < b->entity_id(); });
    }
}

void EntityRegistry::for_each_unit_in_radius_for_armies_impl(f32 x, f32 z, f32 radius,
                                                             u32 army_mask, bool include_overflow,
                                                             bool (*visit)(const Unit&, void*),
                                                             void* ctx) const {
    const f32 r2 = radius * radius;
    if (!grid_initialized_) {
        const Walking guard(walking_);
        const size_t n = unit_order_.size();
        for (size_t i = 0; i < n; ++i) {
            Entity* e = unit_order_[i].entity;
            if (!e || e->destroyed()) continue;
            const i32 a = e->army();
            const bool in_mask = (static_cast<u32>(a) < kTargetArmySlots)
                                     ? (((army_mask >> static_cast<u32>(a)) & 1u) != 0)
                                     : include_overflow;
            if (!in_mask) continue;
            const f32 dx = e->position().x - x;
            const f32 dz = e->position().z - z;
            if (dx * dx + dz * dz <= r2 && !visit(static_cast<const Unit&>(*e), ctx)) {
                return;
            }
        }
        return;
    }
    ensure_target_grid();
    u32 mask = army_mask & active_target_armies_mask_;
    const bool check_overflow = include_overflow && target_army_counts_[kTargetOverflowSlot] > 0;
    if (mask == 0 && !check_overflow) {
        return;
    }
    i32 cx_min = 0;
    i32 cz_min = 0;
    i32 cx_max = 0;
    i32 cz_max = 0;
    target_world_to_cell(x - radius, z - radius, cx_min, cz_min);
    target_world_to_cell(x + radius, z + radius, cx_max, cz_max);
    const size_t rect_cells =
        static_cast<size_t>(cx_max - cx_min + 1) * static_cast<size_t>(cz_max - cz_min + 1);
    const auto scan_slot = [&](u32 slot) -> bool {
        // When an army has far fewer live units than cells in the query rectangle (e.g.
        // large-radius GetNumUnitsAroundPoint across 16 allied AI bases), scan its compact
        // per-army unit list directly instead of walking thousands of empty grid buckets.
        if (!army_units_dirty_ && slot < kIndexedArmies &&
            static_cast<size_t>(target_army_counts_[slot]) * 2 < rect_cells) {
            const auto& list = army_units_[slot];
            for (const Unit* u : list) {
                if (!u || u->destroyed()) continue;
                const f32 dx = u->position().x - x;
                const f32 dz = u->position().z - z;
                if (dx * dx + dz * dz <= r2 && !visit(*u, ctx)) {
                    return false;
                }
            }
            return true;
        }
        const auto& grid = target_cells_[slot];
        for (i32 cz = cz_min; cz <= cz_max; ++cz) {
            const size_t row = static_cast<size_t>(cz) * target_grid_width_;
            for (i32 cx = cx_min; cx <= cx_max; ++cx) {
                const auto& bucket = grid[row + static_cast<size_t>(cx)];
                for (const TargetEntry& entry : bucket) {
                    const f32 dx = entry.x - x;
                    const f32 dz = entry.z - z;
                    if (dx * dx + dz * dz <= r2) {
                        const Unit& u = *entry.unit;
                        if (!u.destroyed() && !visit(u, ctx)) {
                            return false;
                        }
                    }
                }
            }
        }
        return true;
    };
    while (mask != 0) {
        const u32 slot = static_cast<u32>(std::countr_zero(mask));
        mask &= mask - 1;
        if (!scan_slot(slot)) return;
    }
    if (check_overflow) {
        (void)scan_slot(static_cast<u32>(kTargetOverflowSlot));
    }
}

std::vector<EntityId> EntityRegistry::collect_in_rect(f32 x0, f32 z0, f32 x1, f32 z1) const {
    std::vector<EntityId> result;
    if (x0 > x1) std::swap(x0, x1);
    if (z0 > z1) std::swap(z0, z1);

    if (!grid_initialized_) {
        // Fallback to O(N) scan (in the order made, which Moho's ids aren't)
        for_each([&](const Entity& e) {
            if (e.destroyed()) return;
            f32 ex = e.position().x;
            f32 ez = e.position().z;
            if (ex >= x0 && ex <= x1 && ez >= z0 && ez <= z1) result.push_back(e.entity_id());
        });
        std::sort(result.begin(), result.end());
        return result;
    }

    i32 cx_min, cz_min, cx_max, cz_max;
    world_to_cell(x0, z0, cx_min, cz_min);
    world_to_cell(x1, z1, cx_max, cz_max);

    for (i32 cz = cz_min; cz <= cz_max; ++cz) {
        for (i32 cx = cx_min; cx <= cx_max; ++cx) {
            const auto& cell = grid_cells_[cell_index(cx, cz)];
            for (EntityId id : cell) {
                auto* e = find(id);
                if (!e || e->destroyed()) continue;
                f32 ex = e->position().x;
                f32 ez = e->position().z;
                if (ex >= x0 && ex <= x1 && ez >= z0 && ez <= z1)
                    result.push_back(id);
            }
        }
    }
    std::sort(result.begin(), result.end());
    return result;
}

bool EntityRegistry::live_within(const Entity& e, f32 x0, f32 z0, f32 x1, f32 z1) {
    const f32 ex = e.position().x;
    const f32 ez = e.position().z;
    return !e.destroyed() && ex >= x0 && ex <= x1 && ez >= z0 && ez <= z1;
}

std::vector<Entity*> EntityRegistry::units_in_rect(f32 x0, f32 z0, f32 x1, f32 z1) const {
    std::vector<Entity*> result;
    if (x0 > x1) std::swap(x0, x1);
    if (z0 > z1) std::swap(z0, z1);
    const auto within = [&](const Entity& e) {
        const f32 ex = e.position().x;
        const f32 ez = e.position().z;
        return ex >= x0 && ex <= x1 && ez >= z0 && ez <= z1;
    };
    if (!grid_initialized_) {
        for_each_unit([&](Entity& e) {
            if (!e.destroyed() && within(e)) result.push_back(&e);
        });
        std::sort(result.begin(), result.end(),
                  [](const Entity* a, const Entity* b) { return a->entity_id() < b->entity_id(); });
        return result;
    }
    i32 cx_min, cz_min, cx_max, cz_max;
    world_to_cell(x0, z0, cx_min, cz_min);
    world_to_cell(x1, z1, cx_max, cz_max);
    std::vector<UnitRef> found;
    for (i32 cz = cz_min; cz <= cz_max; ++cz) {
        for (i32 cx = cx_min; cx <= cx_max; ++cx) {
            for (const UnitRef& unit : unit_cells_[cell_index(cx, cz)])
                if (!unit.entity->destroyed() && within(*unit.entity)) found.push_back(unit);
        }
    }
    std::sort(found.begin(), found.end(),
              [](const UnitRef& a, const UnitRef& b) { return a.id < b.id; });
    result.reserve(found.size());
    for (const UnitRef& unit : found) result.push_back(unit.entity);
    return result;
}

i32 EntityRegistry::prop_cell_index(f32 wx, f32 wz) const {
    const auto size = static_cast<f32>(PROP_CELL_SIZE);
    const i32 cx = std::clamp(static_cast<i32>(std::floor(wx / size)), 0,
                              static_cast<i32>(prop_grid_width_) - 1);
    const i32 cz = std::clamp(static_cast<i32>(std::floor(wz / size)), 0,
                              static_cast<i32>(prop_grid_height_) - 1);
    return cz * static_cast<i32>(prop_grid_width_) + cx;
}

void EntityRegistry::prop_cell_update(Entity& entity) {
    const i32 cell = prop_cell_index(entity.position().x, entity.position().z);
    if (cell == entity.prop_cell()) {
        return;
    }
    prop_cell_remove(entity);
    prop_cells_[static_cast<size_t>(cell)].push_back({entity.entity_id(), &entity});
    entity.set_prop_cell(cell);
}

void EntityRegistry::prop_cell_remove(Entity& entity) {
    if (entity.prop_cell() < 0) {
        return;
    }
    auto& props = prop_cells_[static_cast<size_t>(entity.prop_cell())];
    auto p = std::find_if(props.begin(), props.end(),
                          [&](const UnitRef& r) { return r.id == entity.entity_id(); });
    if (p != props.end()) {
        *p = props.back();
        props.pop_back();
    }
    entity.set_prop_cell(-1);
}

void EntityRegistry::props_touching(f32 x0, f32 z0, f32 x1, f32 z1,
                                    std::vector<Entity*>& out) const {
    out.clear();
    const auto consider = [&](Entity& e, f32 reach) {
        if (e.destroyed() || e.collision_shape().type == CollisionShapeType::NONE) {
            return;
        }
        const Vector3& p = e.position();
        if (p.x >= x0 - reach && p.x <= x1 + reach && p.z >= z0 - reach && p.z <= z1 + reach) {
            out.push_back(&e);
        }
    };
    if (!grid_initialized_) {
        for_each([&](Entity& e) {
            if (e.is_prop()) {
                consider(e, e.shape_reach());
            }
        });
        return;
    }
    const i32 lo = prop_cell_index(x0 - COLLIDER_REACH, z0 - COLLIDER_REACH);
    const i32 hi = prop_cell_index(x1 + COLLIDER_REACH, z1 + COLLIDER_REACH);
    const i32 w = static_cast<i32>(prop_grid_width_);
    for (i32 cz = lo / w; cz <= hi / w; ++cz) {
        for (i32 cx = lo % w; cx <= hi % w; ++cx) {
            for (const UnitRef& prop : prop_cells_[static_cast<size_t>(cz) * prop_grid_width_ +
                                                   static_cast<size_t>(cx)]) {
                consider(*prop.entity, prop.entity->shape_reach());
            }
        }
    }
    for (const EntityId id : large_colliders_) {
        if (Entity* e = find(id); e && e->is_prop()) {
            consider(*e, e->shape_reach());
        }
    }
    if (out.size() > 1) {
        std::sort(out.begin(), out.end(),
                  [](const Entity* a, const Entity* b) { return a->entity_id() < b->entity_id(); });
        out.erase(std::unique(out.begin(), out.end()), out.end());
    }
}

void EntityRegistry::notify_collision_shape_changed(Entity& entity, bool made) {
    if (entity.shape_reach() > COLLIDER_REACH) large_colliders_.insert(entity.entity_id());
    else large_colliders_.erase(entity.entity_id());
    // As Moho installs a new collision primitive: relinked at once.
    if (grid_initialized_) {
        cells_.link(entity, !made);
        if (entity.is_prop()) {
            mark_prop_checksum_dirty(entity);
        }
        line_colliders_.add_or_update(entity);
    }
}

bool EntityRegistry::any_unit_collider_impl(f32 x0, f32 z0, f32 x1, f32 z1,
                                            bool (*visit)(const Entity&, void*), void* ctx) const {
    if (x0 > x1) std::swap(x0, x1);
    if (z0 > z1) std::swap(z0, z1);
    const auto near = [&](const Entity& e, f32 reach) {
        if (e.destroyed() || e.collision_shape().type == CollisionShapeType::NONE) return false;
        const Vector3& p = e.position();
        return p.x >= x0 - reach && p.x <= x1 + reach && p.z >= z0 - reach && p.z <= z1 + reach;
    };
    // Within COLLIDER_REACH, then within the unit's own reach: what a
    // visit turns into the world (a box, four rotations) is mostly too far
    // to touch, as the path searches' blocking test asks of every cell.
    // collision_reach bounds the box turned by a unit quaternion; one off
    // by |q|^2 = 1 + e stretches it by at most 1 + 2e, which the slack
    // covers (with the rounding at map coordinates). Farther off unit
    // length, or a NaN in a script's quaternion or shape (which fails
    // every comparison, so the tests are written to keep it), only
    // COLLIDER_REACH filters, as before.
    const auto may_reach = [&](const Entity& e) {
        if (!near(e, COLLIDER_REACH)) return false;
        const Quaternion& q = e.orientation();
        const f32 norm = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
        const f32 reach = e.shape_reach() * 1.01f + 0.01f;
        if (!(std::abs(norm - 1.0f) <= 1e-3f) || !(reach < COLLIDER_REACH)) return true;
        return near(e, reach);
    };
    if (!grid_initialized_) {
        bool hit = false;
        for_each_unit_readonly([&](const Entity& e) {
            if (!hit && may_reach(e) && visit(e, ctx)) hit = true;
        });
        if (hit) return true;
    } else {
        i32 cx_min, cz_min, cx_max, cz_max;
        world_to_cell(x0 - COLLIDER_REACH, z0 - COLLIDER_REACH, cx_min, cz_min);
        world_to_cell(x1 + COLLIDER_REACH, z1 + COLLIDER_REACH, cx_max, cz_max);
        for (i32 cz = cz_min; cz <= cz_max; ++cz)
            for (i32 cx = cx_min; cx <= cx_max; ++cx)
                for (const UnitRef& unit : unit_cells_[cell_index(cx, cz)])
                    if (may_reach(*unit.entity) && visit(*unit.entity, ctx)) return true;
    }
    for (const EntityId id : large_colliders_) {
        const Entity* e = find(id);
        if (e && e->is_unit() && near(*e, e->shape_reach()) && visit(*e, ctx)) return true;
    }
    return false;
}

void EntityRegistry::collect_colliders(f32 x0, f32 z0, f32 x1, f32 z1,
                                       std::vector<EntityId>& out) const {
    gather_colliders(x0, z0, x1, z1, true, out);
}

void EntityRegistry::collect_line_colliders(f32 x0, f32 z0, f32 x1, f32 z1,
                                            std::vector<EntityId>& out) const {
    if (grid_initialized_) {
        line_colliders_.collect_along_segment_ids(x0, z0, x1, z1, out, true);
        return;
    }
    gather_colliders(x0, z0, x1, z1, false, out);
}

void EntityRegistry::gather_colliders(f32 x0, f32 z0, f32 x1, f32 z1, bool props,
                                      std::vector<EntityId>& out) const {
    out.clear();
    if (x0 > x1) std::swap(x0, x1);
    if (z0 > z1) std::swap(z0, z1);
    const auto consider = [&](const Entity& e, f32 reach) {
        if (e.collision_shape().type == CollisionShapeType::NONE) {
            return;
        }
        if (!props && e.is_prop()) return;
        const Vector3& p = e.position();
        if (p.x >= x0 - reach && p.x <= x1 + reach && p.z >= z0 - reach && p.z <= z1 + reach)
            out.push_back(e.entity_id());
    };
    if (!grid_initialized_) {
        for_each([&](const Entity& e) { consider(e, COLLIDER_REACH); });
    } else {
        i32 cx_min, cz_min, cx_max, cz_max;
        world_to_cell(x0 - COLLIDER_REACH, z0 - COLLIDER_REACH, cx_min, cz_min);
        world_to_cell(x1 + COLLIDER_REACH, z1 + COLLIDER_REACH, cx_max, cz_max);
        for (i32 cz = cz_min; cz <= cz_max; ++cz)
            for (i32 cx = cx_min; cx <= cx_max; ++cx)
                for (EntityId id : grid_cells_[cell_index(cx, cz)])
                    if (const Entity* e = find(id)) consider(*e, COLLIDER_REACH);
    }
    for (EntityId id : large_colliders_)
        if (const Entity* e = find(id)) consider(*e, e->shape_reach());
    // A cell lists ids in the order they moved in, and a large shape may be
    // in a cell too: one canonical list.
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
}

// --- Derived unit indexes ---

namespace {

void classify_assist_unit(const Unit& u, bool& is_transport, bool& is_mobile_land) {
    static const CategoryName kTransportation{"TRANSPORTATION"};
    static const CategoryName kMobile{"MOBILE"};
    static const CategoryName kLand{"LAND"};
    is_transport = u.has_category(kTransportation);
    is_mobile_land = !is_transport && u.has_category(kMobile) && u.has_category(kLand);
}

} // namespace

void EntityRegistry::invalidate_unit_indexes() const {
    command_holders_.clear();
    command_holders_dirty_ = true;
    ++next_command_holder_version_;
    ++favors_water_epoch_;
    captors_by_target_.clear();
    captors_dirty_ = true;
    guards_by_target_.clear();
    guards_dirty_ = true;
    staging_platforms_.clear();
    staging_platforms_dirty_ = true;
    raised_platform_structures_.clear();
    raised_platform_structures_dirty_ = true;
    max_skirt_reach_ = 0.0f;
    max_skirt_reach_dirty_ = true;
    for (auto& g : target_cells_) g.clear();
    target_army_counts_.fill(0);
    active_target_armies_mask_ = 0;
    target_grid_dirty_ = true;
    for (auto& v : army_units_) v.clear();
    overflow_army_units_.clear();
    for (auto& v : armed_army_units_) v.clear();
    armed_overflow_army_units_.clear();
    econ_units_.clear();
    for (auto& v : econ_army_units_) v.clear();
    econ_overflow_army_units_.clear();
    army_units_dirty_ = true;
    army_unit_cost_dirty_.fill(true);
    destroyed_this_tick_.clear();
    live_queue_command_refs_.clear();
    released_command_ids_.clear();
    live_queue_command_refs_dirty_ = true;
    rally_units_.clear();
    rally_units_dirty_ = true;
    pending_kill_cleanup_.clear();
    pending_kill_cleanup_dirty_ = true;
    storage_units_.clear();
    storage_units_dirty_ = true;
    jammer_units_.clear();
    jammer_units_dirty_ = true;
    for (auto& g : gone_recon_entities_) g.clear();
    dirty_coords_.clear();
    dirty_coords_batch_.clear();
    dirty_coords_has_dead_ = false;
    dirty_coords_all_ = true;
    static_props_cache_.reset();
    dynamic_prop_ids_.clear();
    static_prop_tombstones_.clear();
    mark_all_prop_checksums_dirty();
    bump_static_prop_gen();
}

void EntityRegistry::invalidate_command_holders() const {
    command_holders_.clear();
    command_holders_dirty_ = true;
    ++next_command_holder_version_;
}

void EntityRegistry::ensure_command_holders() const {
    if (!command_holders_dirty_) return;
    command_holders_.clear();
    command_holders_dirty_ = false;
    for (const Slot& slot : unit_order_) {
        if (!slot.entity || slot.entity->destroyed()) continue;
        auto& u = static_cast<Unit&>(*slot.entity);
        for (const UnitCommand& c : u.command_queue()) {
            index_add_command(u, c.command_id, c.type);
        }
    }
}

void EntityRegistry::index_add_command(Unit& unit, u32 command_id, CommandType type) const {
    CommandHolderSet& set = command_holders_[command_id];
    size_t pos = set.entries.size();
    if (!set.index.empty()) {
        if (const auto it = set.index.find(&unit); it != set.index.end()) {
            pos = it->second;
        }
    } else {
        for (size_t i = 0; i < set.entries.size(); ++i) {
            if (set.entries[i].unit == &unit) {
                pos = i;
                break;
            }
        }
    }
    if (pos < set.entries.size()) {
        ++set.entries[pos].count;
    } else {
        set.entries.push_back({&unit, 1});
        if (!set.index.empty()) {
            set.index.emplace(&unit, pos);
        } else if (set.entries.size() > CommandHolderSet::kLinearLimit) {
            set.index.reserve(set.entries.size() * 2);
            for (size_t i = 0; i < set.entries.size(); ++i) {
                set.index.emplace(set.entries[i].unit, i);
            }
        }
    }
    if (type == CommandType::AssistMove) {
        bool is_transport = false;
        bool is_mobile_land = false;
        classify_assist_unit(unit, is_transport, is_mobile_land);
        if (is_transport) {
            ++set.assist_transports;
        } else if (is_mobile_land) {
            ++set.assist_land;
        }
    }
    set.version = ++next_command_holder_version_;
}

void EntityRegistry::index_remove_command(Unit& unit, u32 command_id, CommandType type) const {
    const auto map_it = command_holders_.find(command_id);
    if (map_it == command_holders_.end()) return;
    CommandHolderSet& set = map_it->second;
    size_t pos = set.entries.size();
    if (!set.index.empty()) {
        if (const auto it = set.index.find(&unit); it != set.index.end()) {
            pos = it->second;
        }
    } else {
        for (size_t i = 0; i < set.entries.size(); ++i) {
            if (set.entries[i].unit == &unit) {
                pos = i;
                break;
            }
        }
    }
    if (pos == set.entries.size()) return;
    if (type == CommandType::AssistMove) {
        bool is_transport = false;
        bool is_mobile_land = false;
        classify_assist_unit(unit, is_transport, is_mobile_land);
        if (is_transport && set.assist_transports > 0) {
            --set.assist_transports;
        } else if (is_mobile_land && set.assist_land > 0) {
            --set.assist_land;
        }
    }
    if (--set.entries[pos].count == 0) {
        const size_t last = set.entries.size() - 1;
        if (pos != last) {
            set.entries[pos] = set.entries[last];
            if (!set.index.empty()) {
                set.index[set.entries[pos].unit] = pos;
            }
        }
        set.entries.pop_back();
        if (!set.index.empty()) {
            set.index.erase(&unit);
        }
        if (set.entries.empty()) {
            command_holders_.erase(map_it);
            return;
        }
    }
    set.version = ++next_command_holder_version_;
}

const EntityRegistry::CommandHolderSet* EntityRegistry::command_holders(u32 command_id) const {
    ensure_command_holders();
    const auto it = command_holders_.find(command_id);
    return it == command_holders_.end() ? nullptr : &it->second;
}

void EntityRegistry::note_command_added(Unit& unit, u32 command_id, CommandType type) const {
    if (!command_holders_dirty_) {
        index_add_command(unit, command_id, type);
    }
    if (!live_queue_command_refs_dirty_ && !unit.destroyed() && !unit.is_dying()) {
        index_add_live_command_ref(command_id);
    }
}

void EntityRegistry::note_command_removed(Unit& unit, u32 command_id, CommandType type) const {
    if (!command_holders_dirty_) {
        index_remove_command(unit, command_id, type);
    }
    if (!live_queue_command_refs_dirty_ && !unit.destroyed() && !unit.is_dying()) {
        index_remove_live_command_ref(command_id);
    }
}

void EntityRegistry::bump_command_version(u32 command_id) const {
    if (command_holders_dirty_) return;
    if (const auto it = command_holders_.find(command_id); it != command_holders_.end()) {
        it->second.version = ++next_command_holder_version_;
    }
}

void EntityRegistry::note_guard_order(const Unit& unit, EntityId target) const {
    if (guards_dirty_ || !target) {
        return;
    }
    auto& list = guards_by_target_[target];
    if (std::find(list.begin(), list.end(), unit.entity_id()) == list.end()) {
        list.push_back(unit.entity_id());
    }
}

void EntityRegistry::ensure_guards() const {
    if (!guards_dirty_) {
        return;
    }
    guards_by_target_.clear();
    guards_dirty_ = false;
    for (const Slot& slot : unit_order_) {
        if (!slot.entity) {
            continue;
        }
        const auto& u = static_cast<const Unit&>(*slot.entity);
        for (const UnitCommand& c : u.command_queue()) {
            if (c.type == CommandType::Guard) {
                note_guard_order(u, c.target_id);
            }
        }
    }
}

std::vector<Unit*> EntityRegistry::guards_of(EntityId target) const {
    ensure_guards();
    std::vector<Unit*> guards;
    const auto it = guards_by_target_.find(target);
    if (it == guards_by_target_.end()) {
        return guards;
    }
    std::erase_if(it->second, [&](EntityId id) {
        Entity* e = find(id);
        if (!e || e->destroyed()) {
            return true;
        }
        auto* u = static_cast<Unit*>(e);
        const bool orders = std::any_of(
            u->command_queue().begin(), u->command_queue().end(), [target](const UnitCommand& c) {
                return c.type == CommandType::Guard && c.target_id == target;
            });
        if (orders) {
            guards.push_back(u);
        }
        return !orders;
    });
    if (it->second.empty()) {
        guards_by_target_.erase(it);
    }
    std::sort(guards.begin(), guards.end(),
              [](const Unit* a, const Unit* b) { return a->registry_seq() < b->registry_seq(); });
    return guards;
}

void EntityRegistry::ensure_captors() const {
    if (!captors_dirty_) return;
    captors_by_target_.clear();
    captors_dirty_ = false;
    for (const Slot& slot : unit_order_) {
        if (!slot.entity) continue;
        auto& u = static_cast<Unit&>(*slot.entity);
        if (const EntityId tid = u.capture_target_id()) {
            index_add_captor(u, tid);
        }
    }
}

void EntityRegistry::index_add_captor(Unit& unit, EntityId target_id) const {
    auto& list = captors_by_target_[target_id];
    if (std::find(list.begin(), list.end(), &unit) == list.end()) {
        list.push_back(&unit);
    }
}

void EntityRegistry::index_remove_captor(Unit& unit, EntityId target_id) const {
    const auto it = captors_by_target_.find(target_id);
    if (it == captors_by_target_.end()) return;
    auto& list = it->second;
    if (const auto found = std::find(list.begin(), list.end(), &unit); found != list.end()) {
        *found = list.back();
        list.pop_back();
    }
    if (list.empty()) {
        captors_by_target_.erase(it);
    }
}

const std::vector<Unit*>& EntityRegistry::captors_of(EntityId target_id) const {
    ensure_captors();
    static const std::vector<Unit*> kEmpty;
    const auto it = captors_by_target_.find(target_id);
    return it == captors_by_target_.end() ? kEmpty : it->second;
}

void EntityRegistry::note_capture_target_changed(Unit& unit, EntityId old_target,
                                                 EntityId new_target) const {
    if (old_target == new_target || captors_dirty_) return;
    if (old_target) index_remove_captor(unit, old_target);
    if (new_target) index_add_captor(unit, new_target);
}

void EntityRegistry::ensure_staging_platforms() const {
    if (!staging_platforms_dirty_) return;
    staging_platforms_.clear();
    staging_platforms_dirty_ = false;
    static const CategoryName kStaging{"AIRSTAGINGPLATFORM"};
    for (const Slot& slot : unit_order_) {
        if (!slot.entity) continue;
        auto& u = static_cast<Unit&>(*slot.entity);
        if (u.has_category(kStaging)) {
            staging_platforms_.push_back(&u);
        }
    }
}

const std::vector<Unit*>& EntityRegistry::staging_platforms() const {
    ensure_staging_platforms();
    return staging_platforms_;
}

void EntityRegistry::note_staging_platform(Unit& unit) const {
    if (staging_platforms_dirty_) return;
    const u64 seq = unit.registry_seq();
    const auto it = std::lower_bound(staging_platforms_.begin(), staging_platforms_.end(), seq,
                                     [](const Unit* p, u64 s) { return p->registry_seq() < s; });
    if (it == staging_platforms_.end() || *it != &unit) {
        staging_platforms_.insert(it, &unit);
    }
}

void EntityRegistry::ensure_raised_platform_structures() const {
    if (!raised_platform_structures_dirty_) return;
    raised_platform_structures_.clear();
    raised_platform_structures_dirty_ = false;
    for (const Slot& slot : unit_order_) {
        if (!slot.entity) continue;
        auto& u = static_cast<Unit&>(*slot.entity);
        if (!u.is_mobile() && u.has_raised_platforms()) {
            raised_platform_structures_.push_back(&u);
        }
    }
}

const std::vector<Unit*>& EntityRegistry::raised_platform_structures() const {
    ensure_raised_platform_structures();
    return raised_platform_structures_;
}

void EntityRegistry::note_raised_platform_changed(Unit& unit) const {
    if (raised_platform_structures_dirty_) return;
    const bool eligible = !unit.is_mobile() && unit.has_raised_platforms();
    const u64 seq = unit.registry_seq();
    const auto it =
        std::lower_bound(raised_platform_structures_.begin(), raised_platform_structures_.end(),
                         seq, [](const Unit* p, u64 s) { return p->registry_seq() < s; });
    const bool present = it != raised_platform_structures_.end() && *it == &unit;
    if (eligible && !present) {
        raised_platform_structures_.insert(it, &unit);
    } else if (!eligible && present) {
        raised_platform_structures_.erase(it);
    }
}

void EntityRegistry::ensure_max_skirt_reach() const {
    if (!max_skirt_reach_dirty_) return;
    max_skirt_reach_ = 0.0f;
    max_skirt_reach_dirty_ = false;
    for (const Slot& slot : unit_order_) {
        if (!slot.entity) continue;
        const auto& u = static_cast<const Unit&>(*slot.entity);
        if (u.reserves_skirt() || u.skirt_size_x() != 0 || u.skirt_size_z() != 0) {
            max_skirt_reach_ = std::max(max_skirt_reach_, u.skirt_reach());
        }
    }
}

f32 EntityRegistry::max_skirt_reach() const {
    ensure_max_skirt_reach();
    return max_skirt_reach_;
}

void EntityRegistry::note_skirt_reach(f32 reach) const {
    if (max_skirt_reach_dirty_) return;
    max_skirt_reach_ = std::max(max_skirt_reach_, reach);
}

void EntityRegistry::ensure_army_units() const {
    if (!army_units_dirty_) return;
    for (auto& v : army_units_) v.clear();
    overflow_army_units_.clear();
    for (auto& v : armed_army_units_) v.clear();
    armed_overflow_army_units_.clear();
    econ_units_.clear();
    for (auto& v : econ_army_units_) v.clear();
    econ_overflow_army_units_.clear();
    army_units_dirty_ = false;
    for (const Slot& slot : unit_order_) {
        if (!slot.entity) continue;
        auto& u = static_cast<Unit&>(*slot.entity);
        const i32 a = u.army();
        const bool has_econ = u.has_economy();
        if (has_econ) econ_units_.push_back(&u);
        if (a >= 0 && static_cast<size_t>(a) < kIndexedArmies) {
            army_units_[static_cast<size_t>(a)].push_back(&u);
            if (!u.weapons().empty()) armed_army_units_[static_cast<size_t>(a)].push_back(&u);
            if (has_econ) econ_army_units_[static_cast<size_t>(a)].push_back(&u);
        } else {
            overflow_army_units_.push_back(&u);
            if (!u.weapons().empty()) armed_overflow_army_units_.push_back(&u);
            if (has_econ) econ_overflow_army_units_.push_back(&u);
        }
    }
}

const std::vector<Unit*>& EntityRegistry::army_units(i32 army) const {
    ensure_army_units();
    static const std::vector<Unit*> kEmpty;
    if (army >= 0 && static_cast<size_t>(army) < kIndexedArmies) {
        return army_units_[static_cast<size_t>(army)];
    }
    return kEmpty;
}

const std::vector<Unit*>& EntityRegistry::armed_army_units(i32 army) const {
    ensure_army_units();
    static const std::vector<Unit*> kEmpty;
    if (army >= 0 && static_cast<size_t>(army) < kIndexedArmies) {
        return armed_army_units_[static_cast<size_t>(army)];
    }
    return kEmpty;
}

const std::vector<Unit*>& EntityRegistry::armed_overflow_army_units() const {
    ensure_army_units();
    return armed_overflow_army_units_;
}

void EntityRegistry::note_unit_armed(Unit& unit) const {
    if (army_units_dirty_ || !unit.in_registry()) return;
    const i32 a = unit.army();
    auto& bucket = (a >= 0 && static_cast<size_t>(a) < kIndexedArmies)
                       ? armed_army_units_[static_cast<size_t>(a)]
                       : armed_overflow_army_units_;
    const u64 seq = unit.registry_seq();
    const auto it = std::lower_bound(bucket.begin(), bucket.end(), seq,
                                     [](const Unit* p, u64 s) { return p->registry_seq() < s; });
    if (it == bucket.end() || *it != &unit) {
        bucket.insert(it, &unit);
    }
}

const std::vector<Unit*>& EntityRegistry::econ_units() const {
    ensure_army_units();
    return econ_units_;
}

const std::vector<Unit*>& EntityRegistry::econ_army_units(i32 army) const {
    ensure_army_units();
    if (army >= 0 && static_cast<size_t>(army) < kIndexedArmies) {
        return econ_army_units_[static_cast<size_t>(army)];
    }
    static thread_local std::vector<Unit*> overflow_filtered;
    overflow_filtered.clear();
    for (Unit* u : econ_overflow_army_units_) {
        if (u->army() == army) overflow_filtered.push_back(u);
    }
    return overflow_filtered;
}

void EntityRegistry::note_unit_has_economy(Unit& unit) const {
    if (army_units_dirty_ || !unit.in_registry()) return;
    const u64 seq = unit.registry_seq();
    const auto eit = std::lower_bound(econ_units_.begin(), econ_units_.end(), seq,
                                      [](const Unit* p, u64 s) { return p->registry_seq() < s; });
    if (eit == econ_units_.end() || *eit != &unit) {
        econ_units_.insert(eit, &unit);
    }
    const i32 a = unit.army();
    auto& bucket = (a >= 0 && static_cast<size_t>(a) < kIndexedArmies)
                       ? econ_army_units_[static_cast<size_t>(a)]
                       : econ_overflow_army_units_;
    const auto bit = std::lower_bound(bucket.begin(), bucket.end(), seq,
                                      [](const Unit* p, u64 s) { return p->registry_seq() < s; });
    if (bit == bucket.end() || *bit != &unit) {
        bucket.insert(bit, &unit);
    }
}

f32 EntityRegistry::army_unit_cost_total(i32 army) const {
    if (army >= 0 && static_cast<size_t>(army) < kIndexedArmies) {
        const auto idx = static_cast<size_t>(army);
        if (!army_unit_cost_dirty_[idx]) {
            return army_unit_cost_total_[idx];
        }
        f32 total = 0.0f;
        for (const Unit* u : army_units(army)) {
            if (!u->destroyed() && !u->is_dying()) total += u->cap_cost();
        }
        army_unit_cost_total_[idx] = total;
        army_unit_cost_dirty_[idx] = false;
        return total;
    }
    f32 total = 0.0f;
    for_each_army_unit(army, [&](const Unit& unit) {
        if (!unit.destroyed() && !unit.is_dying()) total += unit.cap_cost();
    });
    return total;
}

void EntityRegistry::note_army_unit_cost_dirty(i32 army) const noexcept {
    if (army >= 0 && static_cast<size_t>(army) < kIndexedArmies) {
        army_unit_cost_dirty_[static_cast<size_t>(army)] = true;
    }
}

void EntityRegistry::projectiles_in_radius_into(f32 x, f32 z, f32 radius,
                                                std::vector<Projectile*>& out) const {
    out.clear();
    const f32 r2 = radius * radius;
    if (!grid_initialized_) {
        for_each_non_prop([&](Entity& e) {
            if (!e.is_projectile() || e.destroyed()) return;
            const f32 dx = e.position().x - x;
            const f32 dz = e.position().z - z;
            if (dx * dx + dz * dz <= r2) {
                out.push_back(static_cast<Projectile*>(&e));
            }
        });
        std::sort(out.begin(), out.end(), [](const Projectile* a, const Projectile* b) {
            return a->entity_id() < b->entity_id();
        });
        return;
    }
    i32 cx_min, cz_min, cx_max, cz_max;
    world_to_cell(x - radius, z - radius, cx_min, cz_min);
    world_to_cell(x + radius, z + radius, cx_max, cz_max);
    for (i32 cz = cz_min; cz <= cz_max; ++cz) {
        for (i32 cx = cx_min; cx <= cx_max; ++cx) {
            for (const UnitRef& ref : proj_cells_[cell_index(cx, cz)]) {
                Entity* e = ref.entity;
                if (e->destroyed()) continue;
                const f32 dx = e->position().x - x;
                const f32 dz = e->position().z - z;
                if (dx * dx + dz * dz <= r2) {
                    out.push_back(static_cast<Projectile*>(e));
                }
            }
        }
    }
    if (out.size() > 1) {
        std::sort(out.begin(), out.end(), [](const Projectile* a, const Projectile* b) {
            return a->entity_id() < b->entity_id();
        });
    }
}

i32 EntityRegistry::unit_army(const Unit& u) {
    return u.army();
}

const std::vector<Unit*>& EntityRegistry::overflow_army_units() const {
    ensure_army_units();
    return overflow_army_units_;
}

void EntityRegistry::ensure_live_queue_command_refs() const {
    if (!live_queue_command_refs_dirty_) return;
    live_queue_command_refs_.clear();
    released_command_ids_.clear();
    live_queue_command_refs_dirty_ = false;
    for (const Slot& slot : unit_order_) {
        if (!slot.entity || slot.entity->destroyed()) continue;
        const auto& u = static_cast<const Unit&>(*slot.entity);
        if (u.is_dying()) continue;
        for (const UnitCommand& c : u.command_queue()) {
            index_add_live_command_ref(c.command_id);
        }
    }
}

void EntityRegistry::index_add_live_command_ref(u32 command_id) const {
    ++live_queue_command_refs_[command_id];
}

void EntityRegistry::index_remove_live_command_ref(u32 command_id) const {
    const auto it = live_queue_command_refs_.find(command_id);
    if (it == live_queue_command_refs_.end()) return;
    if (--it->second == 0) {
        live_queue_command_refs_.erase(it);
        released_command_ids_.push_back(command_id);
    }
}

bool EntityRegistry::has_live_queue_command(u32 command_id) const {
    ensure_live_queue_command_refs();
    return live_queue_command_refs_.contains(command_id);
}

void EntityRegistry::ensure_rally_units() const {
    if (!rally_units_dirty_) return;
    rally_units_.clear();
    rally_units_dirty_ = false;
    for (const Slot& slot : unit_order_) {
        if (!slot.entity) continue;
        auto& u = static_cast<Unit&>(*slot.entity);
        if (u.keeps_rally_orders() || !u.rally_orders().empty()) {
            rally_units_.push_back(&u);
        }
    }
}

const std::vector<Unit*>& EntityRegistry::rally_units() const {
    ensure_rally_units();
    return rally_units_;
}

void EntityRegistry::note_rally_unit_changed(Unit& unit) const {
    if (rally_units_dirty_) return;
    const bool eligible = unit.keeps_rally_orders() || !unit.rally_orders().empty();
    const u64 seq = unit.registry_seq();
    const auto it = std::lower_bound(rally_units_.begin(), rally_units_.end(), seq,
                                     [](const Unit* p, u64 s) { return p->registry_seq() < s; });
    const bool present = it != rally_units_.end() && *it == &unit;
    if (eligible && !present) {
        rally_units_.insert(it, &unit);
    } else if (!eligible && present) {
        rally_units_.erase(it);
    }
}

void EntityRegistry::note_unit_began_dying(Unit& unit) const {
    note_army_unit_cost_dirty(unit.army());
    if (!live_queue_command_refs_dirty_ && !unit.destroyed()) {
        for (const UnitCommand& c : unit.command_queue()) {
            index_remove_live_command_ref(c.command_id);
        }
    }
    if (!pending_kill_cleanup_dirty_) {
        pending_kill_cleanup_.push_back(unit.entity_id());
    }
}

std::vector<EntityId> EntityRegistry::take_pending_kill_cleanup() const {
    if (pending_kill_cleanup_dirty_) {
        pending_kill_cleanup_.clear();
        pending_kill_cleanup_dirty_ = false;
        for (const Slot& slot : unit_order_) {
            if (!slot.entity) continue;
            if (static_cast<const Unit&>(*slot.entity).needs_kill_cleanup()) {
                pending_kill_cleanup_.push_back(slot.entity->entity_id());
            }
        }
    }
    std::vector<EntityId> out;
    out.swap(pending_kill_cleanup_);
    return out;
}

void EntityRegistry::ensure_storage_units() const {
    if (!storage_units_dirty_) return;
    storage_units_.clear();
    storage_units_dirty_ = false;
    for (const Slot& slot : unit_order_) {
        if (!slot.entity) continue;
        auto& u = static_cast<Unit&>(*slot.entity);
        const bool want =
            u.holds_storage() && u.has_economy() &&
            (u.economy_ro().storage_mass != 0.0 || u.economy_ro().storage_energy != 0.0);
        u.set_in_storage_index(want);
        if (want) {
            storage_units_.push_back(&u);
        }
    }
}

const std::vector<Unit*>& EntityRegistry::storage_units() const {
    ensure_storage_units();
    return storage_units_;
}

void EntityRegistry::note_storage_unit_changed(Unit& unit, bool holds_nonzero_storage) const {
    if (storage_units_dirty_) return;
    const u64 seq = unit.registry_seq();
    const auto it = std::lower_bound(storage_units_.begin(), storage_units_.end(), seq,
                                     [](const Unit* p, u64 s) { return p->registry_seq() < s; });
    const bool present = it != storage_units_.end() && *it == &unit;
    if (holds_nonzero_storage && !present) {
        storage_units_.insert(it, &unit);
    } else if (!holds_nonzero_storage && present) {
        storage_units_.erase(it);
    }
}

void EntityRegistry::ensure_jammer_units() const {
    if (!jammer_units_dirty_) return;
    jammer_units_.clear();
    jammer_units_dirty_ = false;
    for (const Slot& slot : unit_order_) {
        if (!slot.entity) continue;
        auto& u = static_cast<Unit&>(*slot.entity);
        if (u.jammer_blips() > 0) {
            jammer_units_.push_back(&u);
        }
    }
}

const std::vector<Unit*>& EntityRegistry::jammer_units() const {
    ensure_jammer_units();
    return jammer_units_;
}

void EntityRegistry::note_jammer_unit_changed(Unit& unit) const {
    if (jammer_units_dirty_) return;
    const bool eligible = unit.jammer_blips() > 0;
    const u64 seq = unit.registry_seq();
    const auto it = std::lower_bound(jammer_units_.begin(), jammer_units_.end(), seq,
                                     [](const Unit* p, u64 s) { return p->registry_seq() < s; });
    const bool present = it != jammer_units_.end() && *it == &unit;
    if (eligible && !present) {
        jammer_units_.insert(it, &unit);
    } else if (!eligible && present) {
        jammer_units_.erase(it);
    }
}

void EntityRegistry::note_recon_entity_gone(EntityId id) const {
    for (u32 a = 0; a < active_recon_armies_; ++a) {
        gone_recon_entities_[a].push_back(id);
    }
}

std::vector<EntityId> EntityRegistry::take_gone_recon_entities(u32 army) const {
    std::vector<EntityId> out;
    if (army < kReconVisArmies) {
        out.swap(gone_recon_entities_[army]);
    }
    return out;
}

void EntityRegistry::clear_gone_recon_entities(u32 army) const {
    if (army < kReconVisArmies) {
        gone_recon_entities_[army].clear();
    }
}

} // namespace osc::sim
