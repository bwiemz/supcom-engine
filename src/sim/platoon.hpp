#pragma once

#include "core/types.hpp"
#include "sim/entity.hpp"

#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace osc::sim {

class ArmyBrain;
class EntityRegistry;

class Platoon {
    friend struct StateIO; // snapshots (state_io.hpp)
public:
    Platoon();
    ~Platoon();
    Platoon(const Platoon&) = delete;
    Platoon& operator=(const Platoon&) = delete;
    Platoon(Platoon&&) = delete;
    Platoon& operator=(Platoon&&) = delete;

    /// Whether `ptr` points to a currently alive C++ Platoon instance.
    static bool is_live_instance(const void* ptr);

    static constexpr size_t kSquadClasses = 6;
    /// Compact open-addressed EntityId set for O(1) membership checks on large
    /// platoons (e.g. ArmyPool with thousands of units) while keeping unit_ids_
    /// in exact insertion/removal order.
    struct FlatUnitSet {
        static constexpr u64 kEmptyKey = ~u64{0};
        static constexpr u64 kTombstoneKey = ~u64{1};
        static_assert(EntityId::kGenerationBits + 32 < 64,
                      "53-bit EntityId keys never collide with ~0/~1 sentinels");

        std::vector<u64> slots;
        size_t count = 0;
        size_t used = 0;

        bool empty() const { return slots.empty(); }
        bool contains(EntityId id) const;
        bool insert(EntityId id);
        bool erase(EntityId id);
        void clear() {
            slots.clear();
            count = 0;
            used = 0;
        }
        void reserve_for(size_t n);
        void rehash(size_t new_cap);
    };

    /// Squad name + precomputed Moho squad class (0..5 or -1) stored together so
    /// hot per-tick loops avoid repeated case-insensitive string comparisons.
    struct SquadEntry {
        std::string name;
        i16 cls = 0;
    };

    u32 platoon_id() const { return platoon_id_; }
    void set_platoon_id(u32 id) { platoon_id_ = id; }

    i32 army_index() const { return army_index_; }
    void set_army_index(i32 a) { army_index_ = a; }

    /// Non-owning back-pointer to the owning ArmyBrain so Platoon mutations keep
    /// ArmyBrain's O(1) unit->platoon and named-platoon indexes synchronized.
    void set_owner_brain(ArmyBrain* brain) { owner_brain_ = brain; }

    /// MakePlatoon's name (Moho's mName): a label alone.
    const std::string& name() const { return name_; }
    void set_name(const std::string& n) { name_ = n; }
    /// UniquelyNamePlatoon's name (Moho's mUniqueName), which
    /// GetPlatoonUniquelyNamed finds: the army pool's is "ArmyPool". A
    /// platoon without one is destroyed once it holds no unit.
    const std::string& unique_name() const { return unique_name_; }
    void set_unique_name(const std::string& n);
    bool is_army_pool() const;

    /// DisbandOnIdle: destroyed once its squads are idle, its units back
    /// in the pool (Moho's CleanUpPlatoons).
    bool disband_on_idle() const { return disband_on_idle_; }
    void set_disband_on_idle() { disband_on_idle_ = true; }

    int lua_table_ref() const { return lua_table_ref_; }
    void set_lua_table_ref(int ref) { lua_table_ref_ = ref; }

    bool destroyed() const { return destroyed_; }
    void mark_destroyed();

    // Unit membership (unit_ids_ stays in exact insertion/removal order)
    void add_unit(EntityId entity_id);
    void remove_unit(EntityId entity_id);
    /// Remove a batch of units in a single order-preserving pass (O(U + K)
    /// instead of O(K * U) shifts on ArmyPool).
    void remove_units(const std::vector<EntityId>& ids);
    /// Remove every unit from this platoon in O(U).
    void clear_units();
    bool has_unit(EntityId entity_id) const;
    const std::vector<EntityId>& unit_ids() const { return unit_ids_; }

    /// Compute centroid position of all living units (nullopt when none are alive).
    std::optional<Vector3> try_get_position(const EntityRegistry& registry) const;
    // Compute centroid position of all living units
    Vector3 get_position(const EntityRegistry& registry) const;

    // Plan name
    const std::string& plan_name() const { return plan_name_; }
    void set_plan_name(const std::string& p) { plan_name_ = p; }

    // Squad tracking (stores squad name + precomputed squad class per unit)
    void set_unit_squad(EntityId entity_id, const std::string& squad);
    const std::string& get_unit_squad(EntityId entity_id) const;
    /// Precomputed Moho squad class for `entity_id` (0 = Unassigned if absent).
    int unit_squad_class(EntityId entity_id) const;
    /// Moho's squad class of a squad name: 0 Unassigned (also no name), 1
    /// Attack, 2 Artillery, 3 Guard, 4 Support, 5 Scout, or -1 for another
    /// name. Moho reads the names in any case (retail asks for 'scout').
    static int squad_class(std::string_view squad);
    /// Whether `entity_id` is in squad `squad`: same class, in any case, or
    /// the same name when it is no class.
    bool in_squad(EntityId entity_id, std::string_view squad) const;
    /// Same as in_squad(), with `target_class = squad_class(squad)` hoisted out of loops.
    bool in_squad_precomputed(EntityId entity_id, int target_class, std::string_view squad) const;

    // The formation each unit was assigned with (AssignUnitsToPlatoon, a
    // template's fifth field); the override, if set, stands for all.
    void set_unit_formation(EntityId entity_id, const std::string& formation);
    /// The formation `entity_id` moves in: the override, else its own ("" for
    /// none).
    std::string unit_formation(EntityId entity_id) const;

    // Formation override
    const std::string& formation_override() const { return formation_override_; }
    void set_formation_override(const std::string& f) { formation_override_ = f; }

    // Priority targets (Lua table refs per Moho squad class 0..5)
    int priority_targets_ref(int squad_cls = 0) const {
        const size_t idx = (squad_cls >= 0 && static_cast<size_t>(squad_cls) < kSquadClasses)
                               ? static_cast<size_t>(squad_cls)
                               : 0u;
        return squad_priority_refs_[idx];
    }
    void set_priority_targets_ref(int squad_cls, int ref) {
        const size_t idx = (squad_cls >= 0 && static_cast<size_t>(squad_cls) < kSquadClasses)
                               ? static_cast<size_t>(squad_cls)
                               : 0u;
        squad_priority_refs_[idx] = ref;
    }
    void set_priority_targets_ref(int ref) { set_priority_targets_ref(0, ref); }

    /// Rebuild transient unit_set_ after StateIO::load.
    void rebuild_caches();

private:
    static constexpr size_t kInlineSetThreshold = 16;

    void activate_unit_set();

    u32 platoon_id_ = 0;
    i32 army_index_ = -1;
    std::string name_;
    std::string unique_name_;
    int lua_table_ref_ = -2; // LUA_NOREF
    bool destroyed_ = false;
    bool disband_on_idle_ = false;
    std::string plan_name_;
    std::vector<EntityId> unit_ids_;
    FlatUnitSet unit_set_; // transient O(1) lookup when unit_ids_.size() > kInlineSetThreshold
    std::unordered_map<EntityId, SquadEntry> squad_map_;
    std::unordered_map<EntityId, std::string> formation_map_; // lookup only
    std::string formation_override_;
    std::array<int, kSquadClasses> squad_priority_refs_{-2, -2, -2, -2, -2, -2}; // LUA_NOREF
    ArmyBrain* owner_brain_ = nullptr; // transient non-owning back-pointer
};

} // namespace osc::sim
