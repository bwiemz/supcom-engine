#include "sim/army_brain.hpp"
#include "sim/entity_registry.hpp"
#include "sim/shield.hpp"
#include "sim/unit.hpp"

#include <algorithm>
#include <cctype>
#include <utility>
#include <vector>

namespace osc::sim {

namespace {

bool disable_maintenance_intel(Unit& unit) {
    return unit.disable_maintenance_intel();
}

bool turn_off_maintained_shield(Unit& unit, const EntityRegistry& registry) {
    if (!unit.shield_entity_id()) {
        return false;
    }

    auto* entity = registry.find(unit.shield_entity_id());
    if (!entity || entity->destroyed() || !entity->is_shield()) return false;

    auto* shield = static_cast<Shield*>(entity);
    if (!shield->is_on) return false;
    shield->is_on = false;
    return true;
}

// The share loop of Moho's ProcessArmyEconomy (sim/CEconomy.cpp), in floats: each ally
// is offered an equal cut of what is still unplaced, up to its room. Returns what was
// shared; `excess` keeps what no ally took.
EconValue share_overflow(const std::vector<ArmyBrain*>& allies, f64 dt, EconValue& excess) {
    if (excess.mass <= 0.0f && excess.energy <= 0.0f) {
        return {};
    }
    std::vector<ArmyBrain*> takers;
    for (ArmyBrain* ally : allies) {
        const EconomyState& e = ally->economy();
        if (e.mass.stored < e.mass.max_storage || e.energy.stored < e.energy.max_storage) {
            takers.push_back(ally);
        }
    }
    const auto cut = [](f32 offer, const ResourceState& r) {
        const f32 room = r.max_storage - r.stored;
        return room < 0.0f ? 0.0f : std::min(offer, room);
    };
    EconValue shared;
    for (size_t i = 0; i < takers.size(); ++i) {
        const f32 fraction = 1.0f / static_cast<f32>(takers.size() - i);
        const EconomyState& e = takers[i]->economy();
        const EconValue share{cut(excess.mass * fraction, e.mass),
                              cut(excess.energy * fraction, e.energy)};
        takers[i]->bank_pending(share.mass / dt, share.energy / dt);
        excess.mass = std::max(0.0f, excess.mass - share.mass);
        excess.energy = std::max(0.0f, excess.energy - share.energy);
        shared.mass += share.mass;
        shared.energy += share.energy;
    }
    return shared;
}

} // namespace

bool ArmyBrain::is_defeated() const {
    return state_ == BrainState::Defeat || state_ == BrainState::Recalled;
}

void ArmyBrain::set_stored_resources(f64 mass, f64 energy) {
    economy_.mass.stored = static_cast<f32>(mass);
    economy_.energy.stored = static_cast<f32>(energy);
}

f64 ArmyBrain::get_economy_income(const std::string& resource_type) const {
    if (resource_type == "MASS") return economy_.mass.income;
    if (resource_type == "ENERGY") return economy_.energy.income;
    return 0.0;
}

f64 ArmyBrain::get_economy_requested(const std::string& resource_type) const {
    if (resource_type == "MASS") return economy_.mass.requested;
    if (resource_type == "ENERGY") return economy_.energy.requested;
    return 0.0;
}

f64 ArmyBrain::get_economy_stored(const std::string& resource_type) const {
    if (resource_type == "MASS") return economy_.mass.stored;
    if (resource_type == "ENERGY") return economy_.energy.stored;
    return 0.0;
}

bool ArmyBrain::add_stat_trigger(StatTrigger t) {
    if (!stats_.contains(t.stat)) {
        return false;
    }
    stat_triggers_.push_back(std::move(t));
    return true;
}

void ArmyBrain::remove_stat_trigger(const std::string& stat, const std::string& name) {
    std::erase_if(stat_triggers_,
                  [&](const StatTrigger& t) { return t.stat == stat && t.name == name; });
}

std::vector<std::string> ArmyBrain::take_fired_triggers() {
    const auto holds = [&](const StatTrigger& t) {
        const f64 v = t.blueprints ? blueprint_stat(t.stat, *t.blueprints) : get_stat(t.stat);
        if (t.compare == "LessThan") {
            return v < t.value;
        }
        if (t.compare == "LessThanOrEqual") {
            return v <= t.value;
        }
        if (t.compare == "GreaterThan") {
            return v > t.value;
        }
        if (t.compare == "GreaterThanOrEqual") {
            return v >= t.value;
        }
        return t.compare == "Equal" && v == t.value;
    };
    std::vector<std::string> fired;
    for (const auto& t : stat_triggers_) {
        if (std::find(fired.begin(), fired.end(), t.name) != fired.end()) {
            continue;
        }
        const bool all =
            std::all_of(stat_triggers_.begin(), stat_triggers_.end(),
                        [&](const StatTrigger& o) { return o.name != t.name || holds(o); });
        if (all) {
            fired.push_back(t.name);
        }
    }
    std::erase_if(stat_triggers_, [&](const StatTrigger& t) {
        return std::find(fired.begin(), fired.end(), t.name) != fired.end();
    });
    return fired;
}

f64 ArmyBrain::get_economy_stored_ratio(const std::string& resource_type) const {
    if (resource_type == "MASS") {
        return economy_.mass.max_storage > 0
            ? economy_.mass.stored / economy_.mass.max_storage : 0.0;
    }
    if (resource_type == "ENERGY") {
        return economy_.energy.max_storage > 0
            ? economy_.energy.stored / economy_.energy.max_storage : 0.0;
    }
    return 0.0;
}

f64 ArmyBrain::get_economy_usage(const std::string& resource_type) const {
    if (resource_type == "MASS") return economy_.mass.requested * mass_efficiency_;
    if (resource_type == "ENERGY") return economy_.energy.requested * energy_efficiency_;
    return 0.0;
}

f64 ArmyBrain::get_economy_trend(const std::string& resource_type) const {
    if (resource_type != "MASS" && resource_type != "ENERGY") return 0.0;
    return get_economy_income(resource_type) - get_economy_usage(resource_type);
}

f32 ArmyBrain::get_unit_cost_total(const EntityRegistry& registry) const {
    return registry.army_unit_cost_total(index_);
}

bool ArmyBrain::is_build_restricted(std::string blueprint_id) const {
    std::transform(blueprint_id.begin(), blueprint_id.end(), blueprint_id.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return restricted_blueprints_.count(blueprint_id) > 0;
}

std::vector<Entity*> ArmyBrain::get_units(EntityRegistry& registry) const {
    std::vector<Entity*> result;
    registry.for_each_army_unit(index_, [&](Unit& unit) {
        if (!unit.destroyed()) result.push_back(&unit);
    });
    return result;
}

void ArmyBrain::rebuild_alliance_masks() {
    ally_mask_ = 0;
    enemy_mask_ = 0;
    neutral_mask_ = 0;
    for (i32 j = 0; j < kDenseAlliances; ++j) {
        const u32 bit = u32{1} << static_cast<u32>(j);
        const Alliance a = (dense_alliance_set_mask_ & bit) != 0
                               ? dense_alliances_[static_cast<size_t>(j)]
                               : (j == index_ ? Alliance::Ally : Alliance::Enemy);
        if (a == Alliance::Ally) ally_mask_ |= bit;
        else if (a == Alliance::Neutral) neutral_mask_ |= bit;
        else enemy_mask_ |= bit;
    }
}

void ArmyBrain::sync_dense_alliances() {
    dense_alliances_.fill(Alliance::Enemy);
    dense_alliance_set_mask_ = 0;
    for (const auto& [other, alliance] : alliances_) {
        if (other >= 0 && other < kDenseAlliances) {
            dense_alliances_[static_cast<size_t>(other)] = alliance;
            dense_alliance_set_mask_ |= (u32{1} << static_cast<u32>(other));
        }
    }
    rebuild_alliance_masks();
}

void ArmyBrain::set_alliance(i32 other_army, Alliance alliance) {
    const Alliance prev = get_alliance(other_army);
    alliances_[other_army] = alliance;
    if (other_army >= 0 && other_army < kDenseAlliances) {
        const u32 bit = u32{1} << static_cast<u32>(other_army);
        dense_alliances_[static_cast<size_t>(other_army)] = alliance;
        dense_alliance_set_mask_ |= bit;
        ally_mask_ &= ~bit;
        enemy_mask_ &= ~bit;
        neutral_mask_ &= ~bit;
        if (alliance == Alliance::Ally) ally_mask_ |= bit;
        else if (alliance == Alliance::Neutral) neutral_mask_ |= bit;
        else enemy_mask_ |= bit;
    }
    if (prev != alliance) {
        if (alliance_epoch_ptr_) ++(*alliance_epoch_ptr_);
        if (target_world_epoch_ptr_) ++(*target_world_epoch_ptr_);
        if (proj_world_epoch_ptr_) ++(*proj_world_epoch_ptr_);
        if (intel_world_epoch_ptr_) ++(*intel_world_epoch_ptr_);
    }
}

Alliance ArmyBrain::get_alliance(i32 other_army) const {
    if (static_cast<u32>(other_army) < static_cast<u32>(kDenseAlliances)) {
        const u32 bit = u32{1} << static_cast<u32>(other_army);
        if ((dense_alliance_set_mask_ & bit) != 0) {
            return dense_alliances_[static_cast<size_t>(other_army)];
        }
        return other_army == index_ ? Alliance::Ally : Alliance::Enemy;
    }
    auto it = alliances_.find(other_army);
    if (it != alliances_.end()) return it->second;
    if (other_army == index_) return Alliance::Ally;
    return Alliance::Enemy;
}

void ArmyBrain::ensure_cached_stats() {
    if (cached_stats_valid_) return;
    cached_stats_.unitcap_current = &stats_["UnitCap_Current"];
    cached_stats_.unitcap_maxcap = &stats_["UnitCap_MaxCap"];
    cached_stats_.total_produced_mass = &stats_["Economy_TotalProduced_Mass"];
    cached_stats_.total_produced_energy = &stats_["Economy_TotalProduced_Energy"];
    cached_stats_.total_consumed_mass = &stats_["Economy_TotalConsumed_Mass"];
    cached_stats_.total_consumed_energy = &stats_["Economy_TotalConsumed_Energy"];
    cached_stats_.income_mass = &stats_["Economy_Income_Mass"];
    cached_stats_.income_energy = &stats_["Economy_Income_Energy"];
    cached_stats_.output_mass = &stats_["Economy_Output_Mass"];
    cached_stats_.output_energy = &stats_["Economy_Output_Energy"];
    cached_stats_.shared_mass = &stats_["Economy_Shared_Mass"];
    cached_stats_.shared_energy = &stats_["Economy_Shared_Energy"];
    cached_stats_.accum_excess_mass = &stats_["Economy_AccumExcess_Mass"];
    cached_stats_.accum_excess_energy = &stats_["Economy_AccumExcess_Energy"];
    cached_stats_.ratio_mass = &stats_["Economy_Ratio_Mass"];
    cached_stats_.ratio_energy = &stats_["Economy_Ratio_Energy"];
    cached_stats_.stored_mass = &stats_["Economy_Stored_Mass"];
    cached_stats_.stored_energy = &stats_["Economy_Stored_Energy"];
    cached_stats_.max_storage_mass = &stats_["Economy_MaxStorage_Mass"];
    cached_stats_.max_storage_energy = &stats_["Economy_MaxStorage_Energy"];
    cached_stats_.peak_storage_mass = &stats_["Economy_PeakStorage_Mass"];
    cached_stats_.peak_storage_energy = &stats_["Economy_PeakStorage_Energy"];
    cached_stats_.reclaimed_mass = &stats_["Economy_Reclaimed_Mass"];
    cached_stats_.reclaimed_energy = &stats_["Economy_Reclaimed_Energy"];
    cached_stats_.trend_mass = &stats_["Economy_Trend_Mass"];
    cached_stats_.trend_energy = &stats_["Economy_Trend_Energy"];
    cached_stats_valid_ = true;
}

void ArmyBrain::update_unit_cap_stats(const EntityRegistry& registry) {
    ensure_cached_stats();
    *cached_stats_.unitcap_current = static_cast<f64>(get_unit_cost_total(registry));
    *cached_stats_.unitcap_maxcap = static_cast<f64>(unit_cap_);
}

void ArmyBrain::update_economy(EntityRegistry& registry, f64 dt,
                               const std::vector<ArmyBrain*>& allies) {
    f64 mass_income = std::exchange(bank_mass_, 0.0);
    f64 energy_income = std::exchange(bank_energy_, 0.0);
    const f64 pending_mass = std::exchange(pending_mass_, 0.0);
    const f64 pending_energy = std::exchange(pending_energy_, 0.0);
    // The units' storage and GiveStorage's pair: an army has none of its
    // own (the original's starts with its commander's 4000 and 650)
    f64 held_mass = 0.0;
    f64 held_energy = 0.0;

    // Moho's two classes of request (ProcessArmyEconomy), by what each is
    // still short of, in floats: those that want both resources, and those
    // that want one
    EconValue dual;
    EconValue single;
    auto& requests = econ_requests_scratch_;
    requests.clear();
    const auto pool = [&](EconRequest& r) {
        const EconValue short_of = r.outstanding();
        if (short_of.mass == 0.0f && short_of.energy == 0.0f) {
            return;
        }
        EconValue& pooled = short_of.mass != 0.0f && short_of.energy != 0.0f ? dual : single;
        pooled.mass += short_of.mass;
        pooled.energy += short_of.energy;
        requests.push_back(&r);
    };
    const auto& units = registry.econ_army_units(index_);
    for (size_t i = 0; i < units.size(); ++i) {
        if (i + 8 < units.size()) units[i + 8]->prefetch_economy_quiet();
        if (i + 4 < units.size()) units[i + 4]->prefetch_economy();
        Unit& unit = *units[i];
        if (unit.economy_quiet() || unit.destroyed() || !unit.has_economy()) continue;
        auto& econ = unit.economy();
        econ.ask_consumption(dt);

        if (unit.holds_storage()) {
            held_mass += econ.storage_mass;
            held_energy += econ.storage_energy;
        }

        // Each its own request, as Moho's tasks each hold one: its
        // consumption, a silo's missile under way (M206), a repair on a
        // staging platform (M206r), a capture
        pool(econ.consumption_request);
        econ.dock_repair_request.ask(econ.dock_repair_mass * dt, econ.dock_repair_energy * dt);
        econ.capture_request.ask(econ.capture_mass * dt, econ.capture_energy * dt);
        pool(econ.silo_request);
        pool(econ.dock_repair_request);
        pool(econ.capture_request);
    }

    // Its economy events' requests (M206d).
    for (EconRequest* r : std::exchange(requests_, {})) {
        pool(*r);
    }
    const EconValue demand{dual.mass + single.mass, dual.energy + single.energy};

    // Lobby handicap reduces this army's resource income.
    if (handicap_ > 0.0) {
        const f64 factor = 1.0 - handicap_;
        mass_income *= factor;
        energy_income *= factor;
    }

    economy_.mass.income = mass_income;
    economy_.energy.income = energy_income;
    economy_.mass.requested = demand.mass / dt;
    economy_.energy.requested = demand.energy / dt;
    count_storage(held_mass, held_energy);

    // ProcessArmyEconomy: what the army holds this tick against what is
    // asked, in floats. Both classes' demand bounds the pooled ratio, energy
    // first; the resource that bounds it last is the limiting one.
    const EconValue avail{economy_.mass.stored + static_cast<f32>(mass_income * dt),
                          economy_.energy.stored + static_cast<f32>(energy_income * dt)};
    GrantRatios g;
    if (demand.energy * g.dual > avail.energy) {
        g.dual = avail.energy / demand.energy;
        g.mass_limits = false;
    }
    if (demand.mass * g.dual > avail.mass) {
        g.dual = avail.mass / demand.mass;
        g.mass_limits = true;
    }
    // Single-resource requests of the other resource share what the pooled
    // grants left of it
    const f32 single_needed = g.mass_limits ? single.energy : single.mass;
    const f32 left = std::max(0.0f, g.mass_limits ? avail.energy - dual.energy * g.dual
                                                  : avail.mass - dual.mass * g.dual);
    if (single_needed * g.single > left) {
        g.single = left / single_needed;
    }
    grant_ratios_ = g;
    // Each grant comes off what is left in turn, never below 0
    EconValue consumed;
    EconValue left_over = avail;
    for (EconRequest* r : requests) {
        const EconValue short_of = r->outstanding();
        const EconValue given = r->grant(g.of(short_of.mass, short_of.energy));
        consumed.mass += given.mass;
        consumed.energy += given.energy;
        left_over.mass = std::max(0.0f, left_over.mass - given.mass);
        left_over.energy = std::max(0.0f, left_over.energy - given.energy);
    }
    EconValue excess{std::max(0.0f, left_over.mass - economy_.mass.max_storage),
                     std::max(0.0f, left_over.energy - economy_.energy.max_storage)};
    const EconValue shared = resource_sharing_ ? share_overflow(allies, dt, excess) : EconValue{};
    economy_.mass.stored = std::max(0.0f, std::min(left_over.mass, economy_.mass.max_storage));
    economy_.energy.stored =
        std::max(0.0f, std::min(left_over.energy, economy_.energy.max_storage));
    // What Moho reports used (mLastUseActual): each class at its own ratio
    const f32 mass_used = dual.mass * g.dual + single.mass * g.single;
    const f32 energy_used = dual.energy * g.dual + single.energy * g.single;
    mass_efficiency_ = demand.mass > 0.0f ? mass_used / demand.mass : 1.0;
    energy_efficiency_ = demand.energy > 0.0f ? energy_used / demand.energy : 1.0;

    // An upkeep stops when its own request isn't granted in full (which
    // Moho's report of usage can hide): an energy stall's, never a mass
    // stall's, which grants energy-only requests from what is left
    if (g.dual < 1.0 || g.single < 1.0) {
        for (Unit* up : registry.econ_army_units(index_)) {
            Unit& unit = *up;
            if (unit.economy_quiet() || unit.destroyed() || !unit.has_economy()) continue;
            auto& econ = unit.economy();
            if (!econ.maintenance_active || econ.energy_maintenance_override <= 0.0) continue;
            if (g.of(0.0, econ.energy_maintenance_override) >= 1.0) continue;

            bool stopped = disable_maintenance_intel(unit);
            stopped = turn_off_maintained_shield(unit, registry) || stopped;
            if (stopped) econ.maintenance_active = false;
        }
    }

    // Moho's economy stats (the score reads them): totals produced and spent,
    // this tick's income and spending (Moho's are a tick's amounts, like its
    // other economy figures), and what full storage wasted.
    ensure_cached_stats();
    *cached_stats_.total_produced_mass += economy_.mass.income * dt;
    *cached_stats_.total_produced_energy += economy_.energy.income * dt;
    *cached_stats_.total_consumed_mass += consumed.mass;
    *cached_stats_.total_consumed_energy += consumed.energy;
    *cached_stats_.income_mass = mass_income * dt;
    *cached_stats_.income_energy = energy_income * dt;
    *cached_stats_.output_mass = consumed.mass;
    *cached_stats_.output_energy = consumed.energy;
    *cached_stats_.shared_mass += shared.mass;
    *cached_stats_.shared_energy += shared.energy;
    *cached_stats_.accum_excess_mass += excess.mass;
    *cached_stats_.accum_excess_energy += excess.energy;
    *cached_stats_.ratio_mass = get_economy_stored_ratio("MASS");
    *cached_stats_.ratio_energy = get_economy_stored_ratio("ENERGY");
    *cached_stats_.stored_mass = economy_.mass.stored;
    *cached_stats_.stored_energy = economy_.energy.stored;
    *cached_stats_.max_storage_mass = economy_.mass.max_storage;
    *cached_stats_.max_storage_energy = economy_.energy.max_storage;
    f64& peak_mass = *cached_stats_.peak_storage_mass;
    peak_mass = std::max(peak_mass, static_cast<f64>(economy_.mass.max_storage));
    f64& peak_energy = *cached_stats_.peak_storage_energy;
    peak_energy = std::max(peak_energy, static_cast<f64>(economy_.energy.max_storage));
    *cached_stats_.reclaimed_mass = economy_.mass.reclaimed;
    *cached_stats_.reclaimed_energy = economy_.energy.reclaimed;
    *cached_stats_.trend_mass = pending_mass - economy_.mass.requested;
    *cached_stats_.trend_energy = pending_energy - economy_.energy.requested;
}

void ArmyBrain::add_blueprint_stat(const std::string& stat, const std::string& bp_id, f64 delta) {
    stats_.try_emplace(stat, 0.0);
    blueprint_stats_[stat][bp_id] += delta;
}

void ArmyBrain::count_ready(const std::string& bp_id) {
    for (const char* stat : {"Units_Active", "Units_History"}) {
        stats_[stat] += 1.0;
        add_blueprint_stat(stat, bp_id, 1.0);
    }
}

f64 ArmyBrain::blueprint_stat(const std::string& stat,
                              const std::set<std::string>& blueprints) const {
    f64 total = 0.0;
    if (const auto* lanes = blueprint_stats(stat)) {
        for (const auto& [bp_id, value] : *lanes) {
            if (blueprints.contains(bp_id)) {
                total += value;
            }
        }
    }
    return total;
}

void ArmyBrain::record_unit_made(const Unit& unit) {
    if (unit.is_being_built()) {
        add_blueprint_stat("Units_BeingBuilt", unit.blueprint_id(), 1.0);
    } else if (unit.cap_cost() > 0.0f) {
        count_ready(unit.blueprint_id());
    }
}

void ArmyBrain::record_unit_built(const Unit& unit, f64 mass, f64 energy) {
    if (unit.cap_cost() <= 0.0f) {
        return;
    }
    count_ready(unit.blueprint_id());
    stats_["Units_MassValue_Built"] += mass;
    stats_["Units_EnergyValue_Built"] += energy;
    add_blueprint_stat("Units_BeingBuilt", unit.blueprint_id(), -1.0);
}

void ArmyBrain::record_unit_removed(const Unit& unit) {
    if (unit.is_being_built()) {
        add_blueprint_stat("Units_BeingBuilt", unit.blueprint_id(), -1.0);
    } else if (unit.cap_cost() > 0.0f) {
        stats_["Units_Active"] -= 1.0;
        add_blueprint_stat("Units_Active", unit.blueprint_id(), -1.0);
    }
}

void ArmyBrain::record_unit_lost(const std::string& bp_id, f64 mass, f64 energy) {
    stats_["Units_Killed"] += 1.0;
    blueprint_stats_["Units_Killed"][bp_id] += 1.0;
    stats_["Units_MassValue_Lost"] += mass;
    stats_["Units_EnergyValue_Lost"] += energy;
}

void ArmyBrain::record_enemy_killed(const std::string& bp_id, f64 mass, f64 energy,
                                    bool commander) {
    stats_["Enemies_Killed"] += 1.0;
    blueprint_stats_["Enemies_Killed"][bp_id] += 1.0;
    stats_["Enemies_MassValue_Destroyed"] += mass;
    stats_["Enemies_EnergyValue_Destroyed"] += energy;
    if (commander) stats_["Enemies_Commanders_Destroyed"] += 1.0;
}

namespace {

inline size_t platoon_index_hash(u64 key, size_t mask) {
    const u64 h = key * 11400714819323198485ull;
    return static_cast<size_t>(h ^ (h >> 32)) & mask;
}

inline size_t platoon_index_pow2(size_t n) {
    size_t cap = 64;
    while (cap < n) cap <<= 1;
    return cap;
}

bool eq_ci(std::string_view a, std::string_view b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
               return std::tolower(static_cast<unsigned char>(x)) ==
                      std::tolower(static_cast<unsigned char>(y));
           });
}

} // namespace

Platoon* ArmyBrain::UnitPlatoonIndex::find(EntityId id) const {
    if (slots.empty()) return nullptr;
    const u64 key = id.key();
    const size_t mask = slots.size() - 1;
    size_t idx = platoon_index_hash(key, mask);
    for (;;) {
        const Slot& s = slots[idx];
        if (s.key == key) {
            if (s.platoon) return !s.platoon->destroyed() ? s.platoon : nullptr;
            if (const auto it = overflow.find(key); it != overflow.end()) {
                for (Platoon* p : it->second) {
                    if (p && !p->destroyed()) return p;
                }
            }
            return nullptr;
        }
        if (s.key == kEmptyKey) return nullptr;
        idx = (idx + 1) & mask;
    }
}

std::span<Platoon* const> ArmyBrain::UnitPlatoonIndex::owners(EntityId id) const {
    if (slots.empty()) {
        return {};
    }
    const u64 key = id.key();
    const size_t mask = slots.size() - 1;
    for (size_t idx = platoon_index_hash(key, mask);; idx = (idx + 1) & mask) {
        const Slot& s = slots[idx];
        if (s.key == key) {
            if (s.platoon) {
                return {&s.platoon, 1};
            }
            const auto it = overflow.find(key);
            if (it == overflow.end()) {
                return {};
            }
            return it->second;
        }
        if (s.key == kEmptyKey) {
            return {};
        }
    }
}

void ArmyBrain::UnitPlatoonIndex::rehash(size_t new_cap) {
    std::vector<Slot> old = std::move(slots);
    slots.assign(new_cap, Slot{});
    count = 0;
    used = 0;
    const size_t mask = new_cap - 1;
    for (const Slot& s : old) {
        if (s.key == kEmptyKey || s.key == kTombstoneKey) continue;
        size_t idx = platoon_index_hash(s.key, mask);
        while (slots[idx].key != kEmptyKey) idx = (idx + 1) & mask;
        slots[idx] = s;
        ++count;
        ++used;
    }
}

void ArmyBrain::UnitPlatoonIndex::reserve_for(size_t n) {
    const size_t want = platoon_index_pow2(n * 2 + 1);
    if (slots.size() < want) {
        rehash(want);
    }
}

void ArmyBrain::UnitPlatoonIndex::add(EntityId id, Platoon* platoon) {
    if (!platoon || platoon->destroyed()) return;
    if (slots.empty() || (used + 1) * 2 > slots.size()) {
        rehash(platoon_index_pow2(std::max<size_t>(count * 4, 64)));
    }
    const u64 key = id.key();
    const size_t mask = slots.size() - 1;
    size_t idx = platoon_index_hash(key, mask);
    size_t first_tomb = slots.size();
    for (;;) {
        Slot& s = slots[idx];
        if (s.key == key) {
            if (s.platoon == platoon) return;
            if (s.platoon) {
                auto& vec = overflow[key];
                if (s.platoon->platoon_id() < platoon->platoon_id()) {
                    vec = {s.platoon, platoon};
                } else {
                    vec = {platoon, s.platoon};
                }
                s.platoon = nullptr;
            } else {
                auto& vec = overflow[key];
                if (std::find(vec.begin(), vec.end(), platoon) == vec.end()) {
                    const auto pos = std::lower_bound(vec.begin(), vec.end(), platoon,
                                                      [](const Platoon* a, const Platoon* b) {
                                                          return a->platoon_id() < b->platoon_id();
                                                      });
                    vec.insert(pos, platoon);
                }
            }
            return;
        }
        if (s.key == kEmptyKey) {
            if (first_tomb < slots.size()) {
                slots[first_tomb] = {key, platoon};
            } else {
                s = {key, platoon};
                ++used;
            }
            ++count;
            return;
        }
        if (s.key == kTombstoneKey && first_tomb == slots.size()) {
            first_tomb = idx;
        }
        idx = (idx + 1) & mask;
    }
}

void ArmyBrain::UnitPlatoonIndex::erase_if_matches(EntityId id, const Platoon* platoon) {
    if (slots.empty()) return;
    const u64 key = id.key();
    const size_t mask = slots.size() - 1;
    size_t idx = platoon_index_hash(key, mask);
    for (;;) {
        Slot& s = slots[idx];
        if (s.key == key) {
            if (s.platoon == platoon) {
                s.key = kTombstoneKey;
                s.platoon = nullptr;
                --count;
            } else if (!s.platoon) {
                if (const auto it = overflow.find(key); it != overflow.end()) {
                    auto& vec = it->second;
                    std::erase(vec, platoon);
                    if (vec.size() == 1) {
                        s.platoon = vec[0];
                        overflow.erase(it);
                    } else if (vec.empty()) {
                        overflow.erase(it);
                        s.key = kTombstoneKey;
                        --count;
                    }
                }
            }
            return;
        }
        if (s.key == kEmptyKey) return;
        idx = (idx + 1) & mask;
    }
}

Platoon* ArmyBrain::create_platoon(const std::string& name) {
    auto p = std::make_unique<Platoon>();
    p->set_platoon_id(next_platoon_id_++);
    p->set_army_index(index_);
    p->set_name(name);
    p->set_owner_brain(this);
    auto* raw = p.get();
    platoons_.push_back(std::move(p));
    live_platoons_.push_back(raw);
    return raw;
}

Platoon* ArmyBrain::find_platoon_by_name(const std::string& name) {
    // Moho's GetPlatoonByName: the unique name, in any case.
    if (eq_ci(name, "ArmyPool")) {
        return army_pool_;
    }
    for (Platoon* p : named_platoons_) {
        if (!p->destroyed() && eq_ci(p->unique_name(), name)) return p;
    }
    return nullptr;
}

Platoon* ArmyBrain::find_unit_platoon(EntityId id) const {
    return unit_platoon_index_.find(id);
}

void ArmyBrain::remove_unit_from_other_platoons(EntityId id, const Platoon* keep) {
    if (unit_platoon_index_.slots.empty()) return;
    const u64 key = id.key();
    const size_t mask = unit_platoon_index_.slots.size() - 1;
    size_t idx = platoon_index_hash(key, mask);
    for (;;) {
        const auto& s = unit_platoon_index_.slots[idx];
        if (s.key == key) {
            if (Platoon* cur = s.platoon) {
                if (cur != keep && !cur->destroyed()) {
                    cur->remove_unit(id);
                }
            } else if (const auto it = unit_platoon_index_.overflow.find(key);
                       it != unit_platoon_index_.overflow.end()) {
                const std::vector<Platoon*> owners = it->second;
                for (Platoon* p : owners) {
                    if (p && p != keep && !p->destroyed()) {
                        p->remove_unit(id);
                    }
                }
            }
            return;
        }
        if (s.key == UnitPlatoonIndex::kEmptyKey) return;
        idx = (idx + 1) & mask;
    }
}

void ArmyBrain::remove_units_from_platoons(std::span<const EntityId> ids) {
    std::vector<std::pair<Platoon*, std::vector<EntityId>>> batches;
    for (const EntityId id : ids) {
        for (Platoon* p : unit_platoon_index_.owners(id)) {
            auto it = std::find_if(batches.begin(), batches.end(),
                                   [p](const auto& batch) { return batch.first == p; });
            if (it == batches.end()) {
                it = batches.insert(it, {p, {}});
            }
            it->second.push_back(id);
        }
    }
    for (const auto& [platoon, units] : batches) {
        platoon->remove_units(units);
    }
}

void ArmyBrain::on_platoon_unit_added(Platoon* p, EntityId id) {
    if (p && !p->destroyed()) {
        unit_platoon_index_.add(id, p);
    }
}

void ArmyBrain::on_platoon_unit_removed(const Platoon* p, EntityId id) {
    if (p) {
        unit_platoon_index_.erase_if_matches(id, p);
    }
}

void ArmyBrain::on_platoon_unique_name_changed(Platoon* p) {
    if (!p || p->destroyed()) return;
    const auto it = std::find(named_platoons_.begin(), named_platoons_.end(), p);
    if (p->unique_name().empty()) {
        if (it != named_platoons_.end()) {
            named_platoons_.erase(it);
        }
    } else if (it == named_platoons_.end()) {
        // Keep named_platoons_ in exact platoon_id() (creation) order.
        const auto pos = std::lower_bound(
            named_platoons_.begin(), named_platoons_.end(), p,
            [](const Platoon* a, const Platoon* b) { return a->platoon_id() < b->platoon_id(); });
        named_platoons_.insert(pos, p);
    }
    if (p->is_army_pool()) {
        if (!army_pool_ || p->platoon_id() < army_pool_->platoon_id()) {
            army_pool_ = p;
        }
    } else if (army_pool_ == p) {
        army_pool_ = nullptr;
        for (Platoon* cand : named_platoons_) {
            if (!cand->destroyed() && cand->is_army_pool()) {
                army_pool_ = cand;
                break;
            }
        }
    }
}

void ArmyBrain::on_platoon_destroyed(Platoon* p) {
    if (!p) return;
    ++destroyed_platoons_;
    for (EntityId id : p->unit_ids()) {
        unit_platoon_index_.erase_if_matches(id, p);
    }
    std::erase(live_platoons_, p);
    std::erase(named_platoons_, p);
    if (army_pool_ == p) {
        army_pool_ = nullptr;
        for (Platoon* cand : named_platoons_) {
            if (!cand->destroyed() && cand->is_army_pool()) {
                army_pool_ = cand;
                break;
            }
        }
    }
}

void ArmyBrain::rebuild_platoon_indices() {
    unit_platoon_index_.clear();
    live_platoons_.clear();
    named_platoons_.clear();
    army_pool_ = nullptr;
    destroyed_platoons_ = 0;
    size_t total_units = 0;
    for (const auto& up : platoons_) {
        up->set_owner_brain(this);
        if (!up->destroyed()) {
            total_units += up->unit_ids().size();
        } else {
            ++destroyed_platoons_;
        }
    }
    if (total_units > 0) {
        unit_platoon_index_.reserve_for(total_units);
    }
    for (const auto& up : platoons_) {
        Platoon* p = up.get();
        if (p->destroyed()) continue;
        live_platoons_.push_back(p);
        if (!p->unique_name().empty()) {
            named_platoons_.push_back(p);
            if (!army_pool_ && p->is_army_pool()) {
                army_pool_ = p;
            }
        }
        for (EntityId id : p->unit_ids()) {
            unit_platoon_index_.add(id, p);
        }
    }
}

void ArmyBrain::destroy_platoon(Platoon* p) {
    if (p) p->mark_destroyed();
    // Don't erase from vector — pointer stability for lightuserdata
}

} // namespace osc::sim
