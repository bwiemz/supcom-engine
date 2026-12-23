#pragma once

// An army's influence map (M207b): Moho's CInfluenceMap, the grid of threat
// its AI queries. It holds what the army's intel has reported, not every
// unit: a unit out of sight fades, a structure stays until the army sees it
// gone. See docs/plans/2026-09-25-m207b-influence-map-design.md.

#include "core/open_table.hpp"
#include "core/types.hpp"
#include "sim/entity.hpp" // Vector3

#include <algorithm>
#include <array>
#include <bit>
#include <functional>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace osc::sim {

/// Moho's EThreatType, in its order; the Lua names drop "THREATTYPE_".
enum class ThreatType : u8 {
    Overall,
    OverallNotAssigned,
    Structures,
    StructuresNotMex,
    Naval,
    Land,
    Air,
    Experimental,
    Commander,
    Artillery,
    AntiAir,
    AntiSurface,
    AntiSub,
    Economy,
    Unknown,
};

/// The type named `name` (case-sensitive, as Moho's enum lookup); false if
/// there is none.
bool threat_type_from_name(std::string_view name, ThreatType& out);

/// What an entry keeps of its unit, which it outlives: the blueprint's
/// Defense.*ThreatLevel values and what kind of unit it is.
struct ThreatSource {
    f32 air = 0;
    f32 surface = 0;
    f32 sub = 0;
    f32 economy = 0;
    bool mobile = false;         ///< Physics.MotionType isn't RULEUMT_None
    bool flies = false;          ///< an air unit (Air.CanFly)
    bool mass_extractor = false; ///< MASSEXTRACTION
    bool experimental = false;   ///< EXPERIMENTAL
    bool commander = false;      ///< COMMAND
};

/// Where a mobile unit's threat counts: Land, or Naval (Water, Seabed, Sub).
enum class ThreatLayer : u8 { None, Land, Naval };

/// Cells in the playable area (Moho clips an "on map" query to it).
struct CellRect {
    i32 x0 = 0, z0 = 0, x1 = 0, z1 = 0; ///< inclusive
};

class InfluenceMap {
    friend struct StateIO; // snapshots (state_io.hpp)
public:
    /// A map of `map_width` x `map_height` units, kept for `army_count`
    /// armies: cells of max(32, larger side / 16), as Moho's army makes it.
    InfluenceMap(u32 map_width, u32 map_height, u32 army_count);

    i32 grid_size() const { return grid_; }
    i32 width() const { return width_; }
    i32 height() const { return height_; }
    /// The cell a position falls in, clamped to the grid (VectorToCoords).
    i32 cell_of(const Vector3& pos) const;
    /// A cell's centre, as the queries report it.
    Vector3 cell_centre(i32 x, i32 z) const;
    /// The cells of a playable area given in world units.
    CellRect cells_in(f32 x0, f32 z0, f32 x1, f32 z1) const;

    /// The army's intel reports unit `id` of `source_army` at `pos`
    /// (UpdateBlipPosition): a new or moved entry starts afresh; one in the
    /// same cell is refreshed to full strength for another 10 updates.
    void report(EntityId id, i32 source_army, const Vector3& pos, const ThreatSource& source);
    /// report(), if all it does is refresh the entry unit `id` has; false, and nothing done, if
    /// not. Safe for several units at once from several threads, with no report() meanwhile.
    bool refresh(EntityId id, const Vector3& pos);
    /// Drop unit `id`'s entry (a dead structure the army has seen gone).
    void remove(EntityId id);
    bool has_entry(EntityId id) const { return entry_cells_.contains(id); }
    size_t entry_count() const { return entry_cells_.size(); }
    /// Unit `id`'s entry strength, or 0 without one.
    f32 strength(EntityId id) const;

    /// What the army knows now of an entry's unit, which the update reads for
    /// a unit of an army that is neither its own nor allied and still exists.
    struct UnitState {
        ThreatLayer layer = ThreatLayer::None;
        bool detailed = false; ///< in omni now, or ever in line of sight
        /// A jammer's fake the army can tell (RECON_KnownFake): its strength
        /// falls to 0, so it adds nothing and goes at the next update.
        bool known_fake = false;
    };
    /// Moho's Update, every 30 ticks: entries fade (and those at 0 go), the
    /// script-assigned threat fades, and each army's threat is summed again.
    void update(const std::function<bool(i32 army)>& allied_or_self,
                const std::function<std::optional<UnitState>(EntityId id)>& unit_state);

    /// A cell's threat of `type` from `army`'s units, or every army's (-1),
    /// plus what scripts assigned (InfluenceGrid::GetThreat).
    f32 cell_threat(i32 x, i32 z, ThreatType type, i32 army) const;
    /// The cells within `radius` of (x, z), a square, clipped to the grid and
    /// to `on_map` when given (GetThreatRect).
    f32 threat_rect(i32 x, i32 z, i32 radius, const CellRect* on_map, ThreatType type,
                    i32 army) const;
    /// The cells from `a`'s to `b`'s, stepped as Bresenham's line, each
    /// summed alone.
    f32 threat_between(const Vector3& a, const Vector3& b, const CellRect* on_map, ThreatType type,
                       i32 army) const;
    struct CellThreat {
        f32 x = 0, z = 0; ///< the cell's centre
        f32 threat = 0;
    };
    /// Each cell within `radius` of `pos`'s with threat above 0, highest
    /// first.
    std::vector<CellThreat> threats_around(const Vector3& pos, i32 radius, const CellRect* on_map,
                                           ThreatType type, i32 army) const;
    /// The cell of most threat, each summed over its square when `radius` >
    /// 0; ties go to the cell nearer `start`.
    CellThreat highest_threat(i32 radius, const CellRect* on_map, ThreatType type, i32 army,
                              const Vector3& start) const;
    /// A script's threat at `pos` (AssignThreatAtPosition): it fades by
    /// `rate` of itself each update (0.01 when negative).
    void assign_threat(const Vector3& pos, ThreatType type, f32 value, f32 rate);

    /// What the sim reads of an entry.
    struct EntryView {
        EntityId id{};
        i32 source_army = -1;
        Vector3 position;
        bool mobile = false;
        f32 strength = 0;
    };
    /// Each non-mobile (structure) entry, in global ascending unit id order.
    /// Avoids scanning or sorting mobile entries in `SimState::feed_influence_map()`.
    template <typename F> void for_each_structure_entry(F&& fn) const {
        ensure_structure_entries();
        for (const auto& [id, cell_idx] : structure_entries_) {
            const Entry* e = cells_[static_cast<size_t>(cell_idx)].entries.find(id);
            if (e) {
                fn(EntryView{id, e->source_army, e->position, e->source.mobile, e->strength});
            }
        }
    }
    void invalidate_structure_entries() const noexcept { structures_dirty_ = true; }
    /// Each entry, in global ascending unit id order.
    template <typename F> void for_each_entry(F&& fn) const {
        if (entry_cells_.size() == 0) return;
        std::vector<std::pair<EntityId, const Entry*>> all;
        all.reserve(entry_cells_.size());
        for (const Cell& c : cells_) {
            for (const auto& [id, e] : c.entries) {
                all.emplace_back(id, &e);
            }
        }
        std::sort(all.begin(), all.end(),
                  [](const auto& a, const auto& b) { return a.first < b.first; });
        for (const auto& [id, e] : all) {
            fn(EntryView{id, e->source_army, e->position, e->source.mobile, e->strength});
        }
    }

private:
    /// Moho's SThreat lanes, by meaning.
    enum Lane : u8 {
        kOverall,
        kStructures,
        kStructuresNotMex,
        kNaval,
        kLand,
        kAir,
        kExperimental,
        kCommander,
        kArtillery,
        kAntiAir,
        kAntiSurface,
        kAntiSub,
        kEconomy,
        kUnknown,
        kLaneCount,
    };
    using Lanes = std::array<f32, kLaneCount>;
    static Lane lane_of(ThreatType type);

    struct Entry {
        // Every army keeps one of every unit it knows, so the small ones share a word.
        Vector3 position;
        ThreatSource source;
        f32 strength = 1.0f;
        f32 decay = 0.0f; ///< per update once decay_ticks runs out
        ThreatLayer layer = ThreatLayer::None;
        bool detailed = false;
        i8 source_army = -1;
        i8 decay_ticks = 10;
    };

    /// Contiguous sorted vector of per-cell entries (ascending EntityId order
    /// for bit-exact float summation and snapshot serialization).
    class FlatCellEntries {
    public:
        using Item = std::pair<EntityId, Entry>;
        using iterator = std::vector<Item>::iterator;
        using const_iterator = std::vector<Item>::const_iterator;

        size_t size() const { return items_.size(); }
        bool empty() const { return items_.empty(); }
        void clear() { items_.clear(); }
        iterator begin() { return items_.begin(); }
        iterator end() { return items_.end(); }
        const_iterator begin() const { return items_.begin(); }
        const_iterator end() const { return items_.end(); }
        std::vector<Item>& items() { return items_; }
        const std::vector<Item>& items() const { return items_; }

        Entry* find(EntityId id) {
            auto it = lower_bound(id);
            return (it != items_.end() && it->first == id) ? &it->second : nullptr;
        }
        const Entry* find(EntityId id) const {
            auto it = lower_bound(id);
            return (it != items_.end() && it->first == id) ? &it->second : nullptr;
        }
        Entry& operator[](EntityId id) {
            if (items_.empty() || items_.back().first < id) {
                make_room();
                return items_.emplace_back(id, Entry{}).second;
            }
            auto it = lower_bound(id);
            if (it != items_.end() && it->first == id) return it->second;
            const auto at = it - items_.begin();
            make_room();
            return items_.emplace(items_.begin() + at, id, Entry{})->second;
        }
        void erase(EntityId id) {
            auto it = lower_bound(id);
            if (it != items_.end() && it->first == id) items_.erase(it);
        }

    private:
        /// Grows by a quarter, not to double: every army keeps an entry of
        /// every unit it knows, megabytes of them in a crowd.
        void make_room() {
            if (items_.size() == items_.capacity()) {
                items_.reserve(items_.size() + items_.size() / 4 + 4);
            }
        }
        iterator lower_bound(EntityId id) {
            return std::lower_bound(items_.begin(), items_.end(), id,
                                    [](const Item& a, EntityId k) { return a.first < k; });
        }
        const_iterator lower_bound(EntityId id) const {
            return std::lower_bound(items_.begin(), items_.end(), id,
                                    [](const Item& a, EntityId k) { return a.first < k; });
        }

        std::vector<Item> items_;
    };

    /// Open-addressed flat EntityId -> cell index table (see core/open_table.hpp).
    class FlatEntryIndex {
    public:
        i32* find(EntityId id) {
            if (slots_.empty()) return nullptr;
            const u64 key = id.key();
            for (size_t i = home(key);; i = (i + 1) & mask_) {
                Slot& slot = slots_[i];
                if (slot.key == key) return &slot.cell;
                if (slot.key == kEmpty) return nullptr;
            }
        }
        const i32* find(EntityId id) const {
            if (slots_.empty()) return nullptr;
            const u64 key = id.key();
            for (size_t i = home(key);; i = (i + 1) & mask_) {
                const Slot& slot = slots_[i];
                if (slot.key == key) return &slot.cell;
                if (slot.key == kEmpty) return nullptr;
            }
        }
        bool contains(EntityId id) const { return find(id) != nullptr; }
        size_t size() const { return live_; }
        void clear() {
            slots_.clear();
            mask_ = 0;
            shift_ = 64;
            used_ = 0;
            live_ = 0;
        }
        i32& operator[](EntityId id) {
            if (i32* existing = find(id)) return *existing;
            if (open_table_full(used_, slots_.size())) {
                rebuild(open_table_slots(live_));
            }
            const u64 key = id.key();
            size_t target = slots_.size();
            for (size_t i = home(key);; i = (i + 1) & mask_) {
                Slot& slot = slots_[i];
                if (slot.key == kEmpty) {
                    if (target == slots_.size()) {
                        target = i;
                        ++used_;
                    }
                    break;
                }
                if (slot.key == kTombstone && target == slots_.size()) {
                    target = i;
                }
            }
            Slot& dst = slots_[target];
            dst.key = key;
            dst.cell = 0;
            ++live_;
            return dst.cell;
        }
        void erase(EntityId id) {
            if (slots_.empty()) return;
            const u64 key = id.key();
            for (size_t i = home(key);; i = (i + 1) & mask_) {
                Slot& slot = slots_[i];
                if (slot.key == key) {
                    slot.key = kTombstone;
                    --live_;
                    return;
                }
                if (slot.key == kEmpty) return;
            }
        }

    private:
        // EntityId keys are 53 bits, so these two sentinels never collide.
        static constexpr u64 kEmpty = ~u64{0};
        static constexpr u64 kTombstone = ~u64{1};
        struct Slot {
            u64 key = kEmpty;
            i32 cell = 0;
        };
        size_t home(u64 key) const {
            return static_cast<size_t>((key * 0x9E3779B97F4A7C15ull) >> shift_);
        }
        void rebuild(size_t capacity) {
            std::vector<Slot> old = std::move(slots_);
            slots_.assign(capacity, Slot{});
            mask_ = capacity - 1;
            shift_ = 64u - static_cast<u32>(std::countr_zero(capacity));
            used_ = 0;
            live_ = 0;
            for (const Slot& s : old) {
                if (s.key == kEmpty || s.key == kTombstone) continue;
                for (size_t i = home(s.key);; i = (i + 1) & mask_) {
                    if (slots_[i].key == kEmpty) {
                        slots_[i] = s;
                        ++used_;
                        ++live_;
                        break;
                    }
                }
            }
        }

        std::vector<Slot> slots_;
        size_t mask_ = 0;
        u32 shift_ = 64;
        size_t used_ = 0;
        size_t live_ = 0;
    };

    struct Cell {
        FlatCellEntries entries;    ///< by ascending unit id
        std::vector<Lanes> threats; ///< per source army, rebuilt each update
        Lanes assigned{};           ///< scripts'
        Lanes assigned_decay{};
    };

    void insert(EntityId id, i32 source_army, const Vector3& pos, const ThreatSource& source);
    void ensure_structure_entries() const;
    void track_structure_add(EntityId id, i32 cell) const;
    void track_structure_remove(EntityId id) const;
    const Cell* cell_at(i32 x, i32 z) const;

    i32 grid_ = 32;
    i32 width_ = 0;
    i32 height_ = 0;
    std::vector<Cell> cells_;
    FlatEntryIndex entry_cells_; ///< unit id -> its entry's cell
    // Transient sorted list of non-mobile entries (rebuilt lazily on StateIO::load).
    mutable std::vector<std::pair<EntityId, i32>> structure_entries_;
    mutable bool structures_dirty_ = true;
};

} // namespace osc::sim
