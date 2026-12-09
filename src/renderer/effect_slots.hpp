#pragma once

#include "core/types.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <utility>
#include <vector>

namespace osc::renderer {

/// An open-addressed map from effect id to a small trivially copyable value:
/// linear probing over a power-of-two table kept at most half full, erase by
/// backward shift (no tombstones). The renderer's per-effect bookkeeping
/// (particles, trails, runtime decals) looks ids up here every tick in place
/// of node-based hash containers.
template <typename V>
class FlatIdMap {
public:
    struct Entry {
        u32 id = 0;
        bool used = false;
        V value{};
    };

    V* find(u32 id) {
        if (size_ == 0) return nullptr;
        const u32 mask = (1u << bits_) - 1u;
        for (u32 i = home(id);; i = (i + 1) & mask) {
            Entry& e = slots_[i];
            if (!e.used) return nullptr;
            if (e.id == id) return &e.value;
        }
    }
    const V* find(u32 id) const { return const_cast<FlatIdMap*>(this)->find(id); }
    bool contains(u32 id) const { return find(id) != nullptr; }

    /// The value for `id`, and whether it is new (then `init`).
    std::pair<V*, bool> try_emplace(u32 id, const V& init = V{}) {
        if ((size_ + 1) * 2 > slots_.size()) rehash(bits_ == 0 ? 6u : bits_ + 1u);
        const u32 mask = (1u << bits_) - 1u;
        for (u32 i = home(id);; i = (i + 1) & mask) {
            Entry& e = slots_[i];
            if (!e.used) {
                e.id = id;
                e.used = true;
                e.value = init;
                ++size_;
                return {&e.value, true};
            }
            if (e.id == id) return {&e.value, false};
        }
    }

    /// Removes `id`; its value, or none when it was not there.
    std::optional<V> erase(u32 id) {
        if (size_ == 0) return std::nullopt;
        const u32 mask = (1u << bits_) - 1u;
        u32 i = home(id);
        while (true) {
            if (!slots_[i].used) return std::nullopt;
            if (slots_[i].id == id) break;
            i = (i + 1) & mask;
        }
        const V value = slots_[i].value;
        // Pull later entries of the run back over the hole, unless their
        // home lies cyclically within (hole, j].
        u32 j = i;
        while (true) {
            j = (j + 1) & mask;
            if (!slots_[j].used) break;
            const u32 h = home(slots_[j].id);
            const bool stays = i <= j ? (i < h && h <= j) : (i < h || h <= j);
            if (stays) continue;
            slots_[i] = slots_[j];
            i = j;
        }
        slots_[i] = Entry{};
        --size_;
        return value;
    }

    /// Keeps only the entries `keep(id, value&)` returns true for (one pass
    /// over the table, then the survivors placed afresh).
    template <typename F>
    void retain(F&& keep) {
        scratch_.clear();
        for (Entry& e : slots_)
            if (e.used && keep(e.id, e.value)) scratch_.push_back(e);
        std::fill(slots_.begin(), slots_.end(), Entry{});
        size_ = 0;
        for (const Entry& e : scratch_) place(e);
        scratch_.clear();
    }

    void clear() {
        slots_.clear();
        scratch_.clear();
        size_ = 0;
        bits_ = 0;
    }
    size_t size() const { return size_; }
    bool empty() const { return size_ == 0; }

private:
    u32 home(u32 id) const { return (id * 0x9E3779B1u) >> (32u - bits_); }
    void place(const Entry& e) {
        const u32 mask = (1u << bits_) - 1u;
        u32 i = home(e.id);
        while (slots_[i].used) i = (i + 1) & mask;
        slots_[i] = e;
        ++size_;
    }
    void rehash(u32 bits) {
        scratch_.swap(slots_);
        slots_.assign(size_t{1} << bits, Entry{});
        bits_ = bits;
        size_ = 0;
        for (const Entry& e : scratch_)
            if (e.used) place(e);
        scratch_.clear();
    }

    std::vector<Entry> slots_;
    std::vector<Entry> scratch_;
    size_t size_ = 0;
    u32 bits_ = 0;
};

/// A fixed ring of the last N values pushed, oldest first: an emitter's
/// recent frames without a deque's allocations.
template <typename T, size_t N>
class RecentRing {
    static_assert(N > 0 && N < 256);

public:
    void push_back(const T& v) {
        if (count_ < N) {
            items_[(head_ + count_) % N] = v;
            ++count_;
        } else {
            items_[head_] = v;
            head_ = static_cast<u8>((head_ + 1) % N);
        }
    }
    size_t size() const { return count_; }
    bool empty() const { return count_ == 0; }
    /// The `i`th oldest kept.
    const T& operator[](size_t i) const { return items_[(head_ + i) % N]; }
    const T& back() const { return (*this)[count_ - 1]; }

private:
    std::array<T, N> items_{};
    u8 head_ = 0;
    u8 count_ = 0;
};

/// A renderer system's per-effect state, keyed by effect id: a flat id ->
/// slot table over a dense list of slots, each stamped with the pass that
/// last saw its effect live, and a dense pool of the payloads of
/// the slots that have one. Both lists are swap-removed, so a sweep of the
/// effects gone from the world costs only them; nothing here is ordered (a
/// caller that needs an order sorts by id).
template <typename Payload>
class EffectSlots {
public:
    /// What the system made of an effect.
    enum class Kind : u8 {
        Pooled,  ///< made, its state in the pool
        Light,   ///< a light particle, made once
        Unknown, ///< no readable blueprint
        Unmade,  ///< never made (unseen CreateIfVisible, or not at this fidelity)
    };
    static constexpr u32 kNoPool = ~0u;
    struct Slot {
        u32 id = 0;
        u32 live_stamp = 0;
        u32 pool = kNoPool;
        Kind kind = Kind::Unknown;
    };

    Slot* find(u32 id) {
        const u32* index = index_.find(id);
        return index ? &slots_[*index] : nullptr;
    }
    const Slot* find(u32 id) const {
        const u32* index = index_.find(id);
        return index ? &slots_[*index] : nullptr;
    }
    bool is(u32 id, Kind kind) const {
        const Slot* s = find(id);
        return s && s->kind == kind;
    }

    /// A new slot for `id` (not there), live this pass.
    Slot& add(u32 id, Kind kind) {
        const u32 index = static_cast<u32>(slots_.size());
        slots_.push_back({id, stamp_, kNoPool, kind});
        index_.try_emplace(id, index);
        return slots_.back();
    }
    /// A new pooled slot for `id` (not there), live this pass.
    Payload& add_pooled(u32 id, const Payload& payload) {
        Slot& s = add(id, Kind::Pooled);
        s.pool = static_cast<u32>(pool_.size());
        pool_slot_.push_back(static_cast<u32>(slots_.size() - 1));
        pool_.push_back(payload);
        return pool_.back();
    }
    Payload& add_pooled(u32 id, Payload&& payload) {
        Slot& s = add(id, Kind::Pooled);
        s.pool = static_cast<u32>(pool_.size());
        pool_slot_.push_back(static_cast<u32>(slots_.size() - 1));
        pool_.push_back(std::move(payload));
        return pool_.back();
    }
    Payload& pooled(const Slot& s) { return pool_[s.pool]; }

    /// A pass over the world's effects begins: each one seen is touch()ed
    /// (or added); sweep() then drops the rest.
    void begin_pass() {
        if (++stamp_ == 0) stamp_ = 1;
    }
    void touch(Slot& s) const { s.live_stamp = stamp_; }
    /// Drops every slot (and its payload) the pass didn't see.
    void sweep() {
        for (size_t i = 0; i < slots_.size();) {
            if (slots_[i].live_stamp == stamp_) {
                ++i;
                continue;
            }
            remove_at(i);
        }
    }

    /// The pooled payloads, and each one's effect id, in no order.
    const std::vector<Payload>& pool() const { return pool_; }
    u32 pool_id(size_t pool_index) const { return slots_[pool_slot_[pool_index]].id; }
    size_t size() const { return slots_.size(); }

    void clear() {
        index_.clear();
        slots_.clear();
        pool_.clear();
        pool_slot_.clear();
    }

private:
    void remove_at(size_t i) {
        const Slot gone = slots_[i];
        if (gone.pool != kNoPool) {
            const size_t last = pool_.size() - 1;
            if (gone.pool != last) {
                pool_[gone.pool] = std::move(pool_[last]);
                pool_slot_[gone.pool] = pool_slot_[last];
                slots_[pool_slot_[gone.pool]].pool = gone.pool;
            }
            pool_.pop_back();
            pool_slot_.pop_back();
        }
        index_.erase(gone.id);
        const size_t last = slots_.size() - 1;
        if (i != last) {
            slots_[i] = slots_[last];
            *index_.find(slots_[i].id) = static_cast<u32>(i);
            if (slots_[i].pool != kNoPool) pool_slot_[slots_[i].pool] = static_cast<u32>(i);
        }
        slots_.pop_back();
    }

    FlatIdMap<u32> index_;
    std::vector<Slot> slots_;
    std::vector<Payload> pool_;
    std::vector<u32> pool_slot_; ///< each payload's slot
    u32 stamp_ = 1;
};

} // namespace osc::renderer
