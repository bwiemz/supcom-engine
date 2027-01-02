#pragma once

#include "sim/entity_id.hpp"
#include "sim/saved_game.hpp"

#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

struct lua_State;

namespace osc::sim {
class EntityRegistry;
}

namespace osc::lua {

/// The selection sets each unit is in, by name: Moho's UserUnit::mSelectionSets. A network
/// save reads them on the sim's thread.
class SelectionSets {
public:
    void add(sim::EntityId unit, const std::string& name);
    void remove(sim::EntityId unit, const std::string& name);
    bool has(sim::EntityId unit, const std::string& name) const;
    std::vector<std::string> names(sim::EntityId unit) const;
    /// Those of the units `registry` holds: Moho's CWldSession::GetSaveData.
    sim::SelectionSetLabels saved(const sim::EntityRegistry& registry) const;

private:
    mutable std::mutex mutex_;
    std::map<sim::EntityId, std::set<std::string>> names_;
};

std::shared_ptr<SelectionSets> selection_sets(lua_State* L);

/// A loaded game's sets, on the units the session holds, then to selection.lua's
/// ResetSelectionSets: Moho's CWldSession::ApplyPendingSaveData.
void restore_selection_sets(lua_State* L, const sim::SelectionSetLabels& labels);

/// UserUnit::FinishUnitDataLinks and ~UserUnit.
void link_selection_sets(lua_State* L);

} // namespace osc::lua
