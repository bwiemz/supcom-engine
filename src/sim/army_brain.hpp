#pragma once

#include "core/types.hpp"
#include "sim/econ_request.hpp"
#include "sim/entity.hpp"
#include "sim/influence_map.hpp"
#include "sim/path_search.hpp"
#include "sim/platoon.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <memory>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace osc::sim {

class EntityRegistry;
class Unit;

enum class Alliance : i32 {
    Enemy = 0,
    Neutral = 1,
    Ally = 2,
};

enum class BrainState : i32 {
    InProgress = 0,
    Victory = 1,
    Defeat = 2,
    Draw = 3,
    Recalled = 4,
};

/// What an army's economy grants this tick, as Moho's ProcessArmyEconomy
/// shares it out: a request that wants the resource that ran short (the
/// limiting one) gets `dual` of what it asks, of each resource it wants;
/// a request wanting only the other gets `single`, its share of what the
/// first class left. Requests wanting both resources set `dual`, bounded by
/// the scarcer one, so a build starved of energy takes as little mass.
struct GrantRatios {
    f32 dual = 1.0f;
    f32 single = 1.0f;
    bool mass_limits = false; ///< mass ran short (else energy, Moho's first lane)
    /// The share granted a request of `mass` and `energy`. One asking
    /// nothing is taken to want both.
    f32 of(f64 mass, f64 energy) const {
        if (mass <= 0.0 && energy <= 0.0) {
            return dual;
        }
        return (mass_limits ? mass : energy) > 0.0 ? dual : single;
    }
};

struct ResourceState {
    f64 income = 0.0;
    f64 requested = 0.0;
    f32 stored = 0.0f;   ///< a float, as Moho's mTotals.mStored
    f32 reclaimed = 0.0f; ///< a float, as Moho's mTotals.mReclaimed
    f32 max_storage = 200.0f;
};

/// Moho's CEconStorage::Chng adds int64(float).
inline i64 add_storage(i64 held, f64 amount) {
    return held + static_cast<i64>(static_cast<f32>(amount));
}

struct EconomyState {
    ResourceState mass;
    ResourceState energy;
};

/// The C++ backing object for moho.aibrain_methods.
/// Each army in the game has one ArmyBrain.
/// One condition of a named army stats trigger
struct StatTrigger {
    std::string stat;
    std::string name;
    std::string compare; ///< LessThan, LessThanOrEqual, GreaterThan, GreaterThanOrEqual, Equal
    f64 value = 0.0;
    /// Its category's unit blueprints, if it has one: then it holds the stat summed over them
    std::optional<std::set<std::string>> blueprints;
};

struct BuildReservation {
    EntityId builder{};
    u32 command = 0;
};

class ArmyBrain {
    friend struct StateIO; // snapshots (state_io.hpp)
public:
    // --- Identity ---
    i32 index() const { return index_; }
    void set_index(i32 i) {
        if (index_ != i) {
            index_ = i;
            rebuild_alliance_masks();
        }
    }

    const std::string& name() const { return name_; }
    void set_name(const std::string& n) { name_ = n; }

    const std::string& nickname() const { return nickname_; }
    void set_nickname(const std::string& n) { nickname_ = n; }

    i32 faction() const { return faction_; }
    void set_faction(i32 f) { faction_ = f; }
    /// The AI personality the lobby gave this army ("rush", "adaptive"...),
    /// or empty for a person: for the match record
    const std::string& ai_personality() const { return ai_personality_; }
    void set_ai_personality(std::string p) { ai_personality_ = std::move(p); }
    /// Whether the army's units may go anywhere on the map, not only in the
    /// playable area (SetIgnorePlayableRect; Moho's CArmyImpl::UseWholeMap):
    /// a campaign's reinforcements come in from off the playable area.
    bool use_whole_map() const { return use_whole_map_; }

    /// Moho's CAiBrain::mBuildStructureMap.
    std::map<std::pair<i32, i32>, BuildReservation>& build_reservations() {
        return build_reservations_;
    }
    const std::map<std::pair<i32, i32>, BuildReservation>& build_reservations() const {
        return build_reservations_;
    }

    /// Its units' path searches (Moho's CArmyImpl PathQueue, roadmap item
    /// 4c), served kArmyPathBudget a tick.
    path::PathQueue& path_queue() { return path_queue_; }
    const path::PathQueue& path_queue() const { return path_queue_; }
    void set_use_whole_map(bool on) { use_whole_map_ = on; }

    bool is_human() const { return is_human_; }
    void set_human(bool h) { is_human_ = h; }

    bool is_civilian() const { return is_civilian_; }
    void set_civilian(bool c) { is_civilian_ = c; }

    // --- Brain state ---
    BrainState state() const { return state_; }
    void set_state(BrainState s) { state_ = s; }
    bool is_defeated() const;

    /// True once this army has fielded at least one unit. Victory detection
    /// uses this to avoid declaring an army defeated before it has spawned
    /// its starting units (e.g. during the initial load grace period).
    bool has_ever_had_units() const { return ever_had_units_; }
    void note_has_units() { ever_had_units_ = true; }

    // --- Lua table reference ---
    int lua_table_ref() const { return lua_table_ref_; }
    void set_lua_table_ref(int ref) { lua_table_ref_ = ref; }

    // --- Economy ---
    EconomyState& economy() { return economy_; }
    const EconomyState& economy() const { return economy_; }

    void set_stored_resources(f64 mass, f64 energy);
    /// The economy's rates, per second: its income, what it asked for, and
    /// what it could spend. Scripts see a tick's worth (Moho's economy
    /// reports each tick's amounts; retail's UI and AI multiply by the tick
    /// rate), converted at the bindings.
    f64 get_economy_income(const std::string& resource_type) const;
    f64 get_economy_requested(const std::string& resource_type) const;
    f64 get_economy_stored(const std::string& resource_type) const;
    f64 get_economy_stored_ratio(const std::string& resource_type) const;
    f64 get_economy_usage(const std::string& resource_type) const;

    /// Per-tick economy update: grant the units' requests, take in the bank, update stored.
    void update_economy(EntityRegistry& registry, f64 dt,
                        const std::vector<ArmyBrain*>& allies = {});
    /// Moho's CEconomy::mResources: what its units produced and reclaimed and its scripts gave
    /// since its last economy, which the next one takes in.
    void bank(const EconValue& tick) {
        bank_.mass += tick.mass;
        bank_.energy += tick.energy;
    }
    void count_storage(i64 held_mass, i64 held_energy) {
        economy_.mass.max_storage =
            static_cast<f32>(std::max(i64{0}, add_storage(held_mass, extra_storage_mass_)));
        economy_.energy.max_storage =
            static_cast<f32>(std::max(i64{0}, add_storage(held_energy, extra_storage_energy_)));
    }
    /// Units' production and an ally's overflow: also Moho's mPendingResources (Economy_Trend_*).
    void bank_pending(const EconValue& tick) {
        bank(tick);
        pending_.mass += tick.mass;
        pending_.energy += tick.energy;
    }
    void bank_reclaim(const EconValue& tick) {
        bank(tick);
        economy_.mass.reclaimed += tick.mass;
        economy_.energy.reclaimed += tick.energy;
    }
    void update_unit_cap_stats(const EntityRegistry& registry);
    /// A request beyond its units' own, for the next update_economy only: an
    /// economy event's (M206d).
    void add_request(EconRequest& request) { requests_.push_back(&request); }

    /// aibrain:GiveStorage: the army's one extra storage pair, on top of what
    /// its units provide (Moho's CSimArmyEconomyInfo storageDelta). Each call
    /// replaces it whole, its amount in one resource and none in the other
    /// (cfunc_CAiBrainGiveStorageL), so GiveStorage('MASS', a) then
    /// GiveStorage('ENERGY', b) leaves b energy and no extra mass, as the
    /// original game does. Kept apart because update_economy recounts the
    /// units' part every tick; applied to max_storage at once too, so a
    /// GiveResource in the same script call can fill it.
    f64 extra_storage_mass() const { return extra_storage_mass_; }
    f64 extra_storage_energy() const { return extra_storage_energy_; }
    void set_extra_storage(f64 mass, f64 energy) {
        const i64 held_mass =
            add_storage(add_storage(0, economy_.mass.max_storage), -extra_storage_mass_);
        const i64 held_energy =
            add_storage(add_storage(0, economy_.energy.max_storage), -extra_storage_energy_);
        extra_storage_mass_ = mass;
        extra_storage_energy_ = energy;
        count_storage(held_mass, held_energy);
    }
    /// The share of what it asked the economy's last tick granted each
    /// resource, as Moho reports it (mLastUseActual over the requests).
    f64 mass_efficiency() const { return mass_efficiency_; }
    f64 energy_efficiency() const { return energy_efficiency_; }
    /// The shares its requests are granted (see GrantRatios).
    const GrantRatios& grant_ratios() const { return grant_ratios_; }

    // --- Unit tracking ---
    i32 unit_cap() const { return unit_cap_; }
    void set_unit_cap(i32 cap) { unit_cap_ = cap; }
    /// SetIgnoreArmyUnitCap: the army makes units past its cap (campaign
    /// scripts set it around a big spawn).
    bool ignores_unit_cap() const { return ignore_unit_cap_; }
    void set_ignore_unit_cap(bool ignore) { ignore_unit_cap_ = ignore; }

    // --- Handicap ---
    // Fraction (0..1) by which this army's resource income is reduced. 0 = full
    // strength (default); e.g. 0.25 = 25% weaker economy. Set from the lobby.
    f64 handicap() const { return handicap_; }
    void set_handicap(f64 h) {
        handicap_ = h < 0.0 ? 0.0 : (h > 0.95 ? 0.95 : h);
    }

    /// Invalidate cached `stats_` pointers (called after `StateIO::load` replaces `stats_`).
    void invalidate_cached_stats() noexcept {
        cached_stats_valid_ = false;
        cached_stats_ = {};
    }
    /// Moho's GetArmyUnitCostTotal: the CapCost of every unit the army has,
    /// unfinished ones too, but those already dying.
    f32 get_unit_cost_total(const EntityRegistry& registry) const;
    std::vector<Entity*> get_units(EntityRegistry& registry) const;

    // --- Alliance ---
    static constexpr i32 kDenseAlliances = 32;
    void set_alliance(i32 other_army, Alliance alliance);
    /// Bind SimState epoch pointers so every alliance change (including one-way Lua bindings)
    /// increments them in O(1) without scanning all armies.
    void bind_alliance_epochs(u64* alliance_epoch, std::atomic<u64>* target_world_epoch,
                              u64* proj_world_epoch, u64* intel_world_epoch) noexcept {
        alliance_epoch_ptr_ = alliance_epoch;
        target_world_epoch_ptr_ = target_world_epoch;
        proj_world_epoch_ptr_ = proj_world_epoch;
        intel_world_epoch_ptr_ = intel_world_epoch;
    }
    Alliance get_alliance(i32 other_army) const;
    bool is_ally(i32 other_army) const {
        if (static_cast<u32>(other_army) < static_cast<u32>(kDenseAlliances)) {
            return ((ally_mask_ >> static_cast<u32>(other_army)) & 1u) != 0;
        }
        return get_alliance(other_army) == Alliance::Ally;
    }
    bool is_enemy(i32 other_army) const {
        if (static_cast<u32>(other_army) < static_cast<u32>(kDenseAlliances)) {
            return ((enemy_mask_ >> static_cast<u32>(other_army)) & 1u) != 0;
        }
        return get_alliance(other_army) == Alliance::Enemy;
    }
    bool is_neutral(i32 other_army) const {
        if (static_cast<u32>(other_army) < static_cast<u32>(kDenseAlliances)) {
            return ((neutral_mask_ >> static_cast<u32>(other_army)) & 1u) != 0;
        }
        return get_alliance(other_army) == Alliance::Neutral;
    }
    /// Bitmasks over armies 0..31 for this army's alliances.
    u32 ally_mask() const { return ally_mask_; }
    u32 enemy_mask() const { return enemy_mask_; }
    u32 neutral_mask() const { return neutral_mask_; }

    // --- Start position ---
    const Vector3& start_position() const { return start_position_; }

    /// The army's influence map (M207b; Moho's CInfluenceMap): the threat
    /// its intel has reported, which the brain's threat queries read. Null
    /// until SimState makes it, once the map's size is known.
    InfluenceMap* influence_map() { return influence_map_.get(); }
    const InfluenceMap* influence_map() const { return influence_map_.get(); }
    void set_influence_map(std::unique_ptr<InfluenceMap> map) { influence_map_ = std::move(map); }
    void set_start_position(const Vector3& pos) { start_position_ = pos; }
    /// Its No Rush zone's centre off its start (Moho's mNoRushOffset).
    const Vector3& no_rush_offset() const { return no_rush_offset_; }
    void set_no_rush_offset(const Vector3& offset) { no_rush_offset_ = offset; }
    /// Moho's PathCapacityLand/Sea/Both (ScenarioInfo.pathcap_land, _sea, _both), else the map's.
    enum class PathLayer : u8 { Land, Sea, Both };
    std::optional<i32> pathcap(PathLayer layer) const {
        return pathcaps_[static_cast<size_t>(layer)];
    }
    void set_pathcap(PathLayer layer, std::optional<i32> cap) {
        pathcaps_[static_cast<size_t>(layer)] = cap;
    }

    // --- Current enemy ---
    i32 current_enemy_index() const { return current_enemy_index_; }
    void set_current_enemy_index(i32 idx) { current_enemy_index_ = idx; }

    /// SetUpAttackVectorsToArmy's result, which GetAttackVectors returns:
    /// Moho's SPointVector, an arrow from the middle of a map cell without
    /// the enemy (`position`) to one beside it with (`direction`, the offset
    /// from one middle to the other).
    struct AttackVector {
        Vector3 position;
        Vector3 direction;
    };
    const std::vector<AttackVector>& attack_vectors() const { return attack_vectors_; }
    void set_attack_vectors(std::vector<AttackVector> v) { attack_vectors_ = std::move(v); }

    // --- Platoons ---
    /// Flat open-addressed EntityId -> Platoon* ownership index for O(1) platoon
    /// lookup without scanning every platoon in the army. When a unit briefly
    /// belongs to >1 live platoon simultaneously (e.g., Unit::finish_build adds
    /// a completed unit to ArmyPool after OnStopBeingBuilt already assigned it),
    /// the slot stores nullptr and `overflow` holds all live owners in ascending
    /// platoon_id() order.
    struct UnitPlatoonIndex {
        static constexpr u64 kEmptyKey = ~u64{0};
        static constexpr u64 kTombstoneKey = ~u64{1};
        static_assert(EntityId::kGenerationBits + 32 < 64,
                      "53-bit EntityId keys never collide with ~0/~1 sentinels");

        struct Slot {
            u64 key = kEmptyKey;
            Platoon* platoon = nullptr; // nullptr when multi-owned (see `overflow`)
        };

        std::vector<Slot> slots;
        std::unordered_map<u64, std::vector<Platoon*>> overflow;
        size_t count = 0;
        size_t used = 0;

        Platoon* find(EntityId id) const;
        std::span<Platoon* const> owners(EntityId id) const;
        void add(EntityId id, Platoon* platoon);
        void erase_if_matches(EntityId id, const Platoon* platoon);
        void clear() {
            slots.clear();
            overflow.clear();
            count = 0;
            used = 0;
        }
        void reserve_for(size_t n);
        void rehash(size_t new_cap);
    };

    Platoon* create_platoon(const std::string& name);
    /// The live platoon whose unique name (UniquelyNamePlatoon's) is `name`,
    /// in any case, as Moho's GetPlatoonByName.
    Platoon* find_platoon_by_name(const std::string& name);
    /// O(1) lookup of the live platoon currently holding `id`, or nullptr.
    Platoon* find_unit_platoon(EntityId id) const;
    /// Remove `id` from whichever other live platoon in this army holds it, in O(1).
    void remove_unit_from_other_platoons(EntityId id, const Platoon* keep = nullptr);
    void remove_units_from_platoons(std::span<const EntityId> ids);
    /// O(1) cached pointer to the army's live "ArmyPool" platoon, or nullptr.
    Platoon* army_pool() const { return army_pool_; }
    /// Live (non-destroyed) platoons in exact creation order.
    const std::vector<Platoon*>& live_platoons() const { return live_platoons_; }
    void destroy_platoon(Platoon* p);
    size_t platoon_count() const { return platoons_.size(); }
    Platoon* platoon_at(size_t i) const {
        return i < platoons_.size() ? platoons_[i].get() : nullptr;
    }

    /// Synchronization hooks called by Platoon on membership / lifecycle changes.
    void on_platoon_unit_added(Platoon* p, EntityId id);
    void on_platoon_unit_removed(const Platoon* p, EntityId id);
    void on_platoon_destroyed(Platoon* p);
    void on_platoon_unique_name_changed(Platoon* p);
    /// Rebuild transient platoon indexes after StateIO::load.
    void rebuild_platoon_indices();

    // --- Current plan ---
    const std::string& current_plan() const { return current_plan_; }
    void set_current_plan(const std::string& p) { current_plan_ = p; }

    // --- Resource sharing ---
    bool resource_sharing() const { return resource_sharing_; }
    void set_resource_sharing(bool b) { resource_sharing_ = b; }

    // --- Score shown (Moho's mShowScore: on for every army, SetArmyShowScore) ---
    bool show_score() const { return show_score_; }
    void set_show_score(bool b) { show_score_ = b; }

    // --- Skin name ---
    const std::string& skin_name() const { return skin_name_; }
    void set_skin_name(const std::string& s) { skin_name_ = s; }

    // --- Army stats (score tracking) ---
    void set_stat(const std::string& key, f64 value) { stats_[key] = value; }
    f64 get_stat(const std::string& key, f64 default_val = 0.0) const {
        auto it = stats_.find(key);
        return it != stats_.end() ? it->second : default_val;
    }
    void add_stat(const std::string& key, f64 delta) { stats_[key] += delta; }
    /// SetGreaterOf's: the stat becomes `value` if that is greater than it.
    /// Moho's CArmyStats int lane (Steam exe 0x599D90): GetItem makes the
    /// stat at 0 if the army has none, whether or not it is raised.
    void set_stat_greater_of(const std::string& key, i32 value) {
        f64& stat = stats_[key];
        if (static_cast<f64>(value) > stat) stat = static_cast<f64>(value);
    }

    /// GetArmyStat's: the stat, made at 0 (whatever its default) if the army has none yet
    f64 make_stat(const std::string& key) { return stats_[key]; }
    /// Every stat the army has, by name (an unordered map: sort before
    /// anything another peer would see)
    const std::unordered_map<std::string, f64>& stats() const { return stats_; }

    /// A condition on a stat the army doesn't have is dropped (Moho's
    /// CArmyStats::SetArmyStatsTrigger): false.
    bool add_stat_trigger(StatTrigger t);
    void remove_stat_trigger(const std::string& stat, const std::string& name);
    /// The triggers whose conditions all hold, in the order first set, each
    /// taken off: Moho's fire once (retail's scripts set them again)
    std::vector<std::string> take_fired_triggers();

    // Moho's army stats, under retail's names (aibrain.lua reads them for
    // the score), written where Moho's Unit writes them (faf-re
    // unit/core/Unit.cpp). Units_Killed is this army's *losses* and
    // Enemies_Killed its kills; Units_History counts units made ready. The
    // *Value_* stats sum those units' blueprint costs. The counts are also
    // kept per blueprint, for GetBlueprintStat and a trigger's category.
    void record_unit_made(const Unit& unit);
    void record_unit_built(const Unit& unit, f64 mass, f64 energy);
    void record_unit_removed(const Unit& unit);
    void record_unit_lost(const std::string& bp_id, f64 mass, f64 energy);
    void record_enemy_killed(const std::string& bp_id, f64 mass, f64 energy, bool commander);
    /// Per-blueprint values of a stat, by blueprint id (a sum over them is
    /// then the same on every platform), or nullptr.
    const std::map<std::string, f64>* blueprint_stats(const std::string& stat) const {
        auto it = blueprint_stats_.find(stat);
        return it == blueprint_stats_.end() ? nullptr : &it->second;
    }
    /// Every stat kept per blueprint, as blueprint_stats gives each
    const std::unordered_map<std::string, std::map<std::string, f64>>& all_blueprint_stats() const {
        return blueprint_stats_;
    }
    /// A stat summed over these blueprints (Moho's CArmyStatItem::SumCategory)
    f64 blueprint_stat(const std::string& stat, const std::set<std::string>& blueprints) const;

    // --- Build restrictions (per-army) ---
    void add_build_restriction(const std::vector<std::string>& blueprint_ids) {
        for (const auto& id : blueprint_ids) {
            restricted_blueprints_.insert(id);
        }
    }
    void remove_build_restriction(const std::vector<std::string>& blueprint_ids) {
        for (const auto& id : blueprint_ids) {
            restricted_blueprints_.erase(id);
        }
    }
    bool is_build_restricted(std::string blueprint_id) const;
    const std::set<std::string>& restricted_blueprints() const { return restricted_blueprints_; }

    /// Free disbanded/destroyed platoons at end of tick after releasing their Lua handles.
    template <typename ReleaseFn> void collect_garbage_platoons(ReleaseFn&& release) {
        if (destroyed_platoons_ == 0) return;
        std::erase_if(platoons_, [&](const std::unique_ptr<Platoon>& p) {
            if (!p || p->destroyed()) {
                if (p) release(*p);
                return true;
            }
            return false;
        });
        destroyed_platoons_ = 0;
    }

    // --- Color ---
    void set_color(u8 r, u8 g, u8 b) {
        color_r_ = r; color_g_ = g; color_b_ = b;
        has_color_ = true;
    }
    bool has_color() const { return has_color_; }
    u8 color_r() const { return color_r_; }
    u8 color_g() const { return color_g_; }
    u8 color_b() const { return color_b_; }

private:
    i32 index_ = 0;
    std::string name_;
    std::string nickname_;
    i32 faction_ = 1;
    std::string ai_personality_;
    bool use_whole_map_ = false;
    std::map<std::pair<i32, i32>, BuildReservation> build_reservations_;
    bool is_human_ = true;
    bool is_civilian_ = false;

    BrainState state_ = BrainState::InProgress;
    bool ever_had_units_ = false;
    int lua_table_ref_ = -2; // LUA_NOREF

    EconomyState economy_;
    f64 mass_efficiency_ = 1.0;
    std::vector<EconRequest*> requests_;
    std::vector<EconRequest*> econ_requests_scratch_;
    GrantRatios grant_ratios_;
    f64 energy_efficiency_ = 1.0;
    i32 unit_cap_ = 1000;
    bool ignore_unit_cap_ = false;
    f64 handicap_ = 0.0;
    f64 extra_storage_mass_ = 0.0; // GiveStorage's pair
    f64 extra_storage_energy_ = 0.0;
    EconValue pending_;
    EconValue bank_;

    std::unordered_map<i32, Alliance> alliances_;
    std::array<Alliance, kDenseAlliances> dense_alliances_{};
    u32 dense_alliance_set_mask_ = 0;
    u32 ally_mask_ = 1u;
    u32 enemy_mask_ = ~1u;
    u32 neutral_mask_ = 0u;
    u64* alliance_epoch_ptr_ = nullptr;
    std::atomic<u64>* target_world_epoch_ptr_ = nullptr;
    u64* proj_world_epoch_ptr_ = nullptr;
    u64* intel_world_epoch_ptr_ = nullptr;
    void rebuild_alliance_masks();
    void sync_dense_alliances();
    Vector3 start_position_;
    Vector3 no_rush_offset_;
    std::array<std::optional<i32>, 3> pathcaps_{};
    std::unique_ptr<InfluenceMap> influence_map_;
    i32 current_enemy_index_ = -1; // -1 = no current enemy
    std::vector<AttackVector> attack_vectors_;
    bool has_color_ = false;
    u8 color_r_ = 255, color_g_ = 255, color_b_ = 255;

    std::string current_plan_;
    bool resource_sharing_ = true;
    bool show_score_ = true;
    std::string skin_name_;
    std::set<std::string> restricted_blueprints_;
    std::unordered_map<std::string, f64> stats_;
    std::unordered_map<std::string, std::map<std::string, f64>> blueprint_stats_;

    // Transient pointers into `stats_` (std::unordered_map guarantees reference stability
    // across inserts/rehash); avoids 26 std::string hash lookups per army per tick.
    struct CachedEconStats {
        f64* unitcap_current = nullptr;
        f64* unitcap_maxcap = nullptr;
        f64* total_produced_mass = nullptr;
        f64* total_produced_energy = nullptr;
        f64* total_consumed_mass = nullptr;
        f64* total_consumed_energy = nullptr;
        f64* income_mass = nullptr;
        f64* income_energy = nullptr;
        f64* output_mass = nullptr;
        f64* output_energy = nullptr;
        f64* shared_mass = nullptr;
        f64* shared_energy = nullptr;
        f64* accum_excess_mass = nullptr;
        f64* accum_excess_energy = nullptr;
        f64* ratio_mass = nullptr;
        f64* ratio_energy = nullptr;
        f64* stored_mass = nullptr;
        f64* stored_energy = nullptr;
        f64* max_storage_mass = nullptr;
        f64* max_storage_energy = nullptr;
        f64* peak_storage_mass = nullptr;
        f64* peak_storage_energy = nullptr;
        f64* reclaimed_mass = nullptr;
        f64* reclaimed_energy = nullptr;
        f64* trend_mass = nullptr;
        f64* trend_energy = nullptr;
    };
    CachedEconStats cached_stats_{};
    bool cached_stats_valid_ = false;
    void ensure_cached_stats();

    void add_blueprint_stat(const std::string& stat, const std::string& bp_id, f64 delta);
    void count_ready(const std::string& bp_id);

    std::vector<std::unique_ptr<Platoon>> platoons_;
    UnitPlatoonIndex unit_platoon_index_;  // transient O(1) unit -> live Platoon*
    std::vector<Platoon*> live_platoons_;  // transient live platoons in creation order
    std::vector<Platoon*> named_platoons_; // transient live uniquely-named platoons
    Platoon* army_pool_ = nullptr;         // transient cached live "ArmyPool"
    u32 destroyed_platoons_ = 0;           // transient count awaiting end-of-tick GC
    u32 next_platoon_id_ = 1;
    std::vector<StatTrigger> stat_triggers_;
    path::PathQueue path_queue_;
};

} // namespace osc::sim
