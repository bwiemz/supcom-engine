#include "lua/selection_sets.hpp"
#include "core/game_state.hpp"
#include "lua/moho_bindings_internal.hpp"
#include "lua/sim_sync.hpp"
#include "sim/entity.hpp"
#include "sim/entity_registry.hpp"
#include "sim/world_snapshot.hpp"

#include <spdlog/spdlog.h>

#include <new>

extern "C" {
#include <lua.h>
}

namespace osc::lua {

namespace {

constexpr const char* kSelectionSetsKey = "__osc_ui_selection_sets";

using Holder = std::shared_ptr<SelectionSets>;

int holder_gc(lua_State* L) {
    static_cast<Holder*>(lua_touserdata(L, 1))->~Holder();
    return 0;
}

} // namespace

void SelectionSets::add(sim::EntityId unit, const std::string& name) {
    const std::lock_guard lock(mutex_);
    names_[unit].insert(name);
}

void SelectionSets::remove(sim::EntityId unit, const std::string& name) {
    const std::lock_guard lock(mutex_);
    const auto it = names_.find(unit);
    if (it == names_.end()) {
        return;
    }
    it->second.erase(name);
    if (it->second.empty()) {
        names_.erase(it);
    }
}

bool SelectionSets::has(sim::EntityId unit, const std::string& name) const {
    const std::lock_guard lock(mutex_);
    const auto it = names_.find(unit);
    return it != names_.end() && it->second.contains(name);
}

std::vector<std::string> SelectionSets::names(sim::EntityId unit) const {
    const std::lock_guard lock(mutex_);
    const auto it = names_.find(unit);
    if (it == names_.end()) {
        return {};
    }
    return {it->second.begin(), it->second.end()};
}

sim::SelectionSetLabels SelectionSets::saved(const sim::EntityRegistry& registry) const {
    const std::lock_guard lock(mutex_);
    sim::SelectionSetLabels out;
    for (const auto& [unit, set_names] : names_) {
        const sim::Entity* entity = registry.find(unit);
        if (!entity || !entity->is_unit() || entity->destroyed()) {
            continue;
        }
        for (const std::string& name : set_names) {
            out.emplace_back(unit, name);
        }
    }
    return out;
}

std::shared_ptr<SelectionSets> selection_sets(lua_State* L) {
    lua_pushstring(L, kSelectionSetsKey);
    lua_rawget(L, LUA_REGISTRYINDEX);
    if (auto* holder = static_cast<Holder*>(lua_touserdata(L, -1))) {
        lua_pop(L, 1);
        return *holder;
    }
    lua_pop(L, 1);
    auto sets = std::make_shared<SelectionSets>();
    new (lua_newuserdata(L, sizeof(Holder))) Holder(sets);
    lua_newtable(L);
    lua_pushstring(L, "__gc");
    lua_pushcfunction(L, holder_gc);
    lua_rawset(L, -3);
    lua_setmetatable(L, -2);
    lua_pushstring(L, kSelectionSetsKey);
    lua_insert(L, -2);
    lua_rawset(L, LUA_REGISTRYINDEX);
    return sets;
}

void restore_selection_sets(lua_State* L, const sim::SelectionSetLabels& labels) {
    const int top = lua_gettop(L);
    const std::shared_ptr<SelectionSets> sets = selection_sets(L);
    const sim::WorldSnapshot* world = ui_world(L);
    const int focus = focus_army(L);
    lua_newtable(L);
    const int by_name = lua_gettop(L);
    std::map<std::string, int> counts;
    for (const auto& [unit, name] : labels) {
        const sim::EntityRecord* r = world ? world->find_unit(unit) : nullptr;
        if (!r || !session_holds(*world, *r, focus)) {
            continue;
        }
        sets->add(unit, name);
        lua_pushlstring(L, name.data(), name.size());
        lua_rawget(L, by_name);
        if (!lua_istable(L, -1)) {
            lua_pop(L, 1);
            lua_newtable(L);
            lua_pushlstring(L, name.data(), name.size());
            lua_pushvalue(L, -2);
            lua_rawset(L, by_name);
        }
        push_user_unit(L, unit, r->army);
        lua_rawseti(L, -2, ++counts[name]);
        lua_pop(L, 1);
    }
    core::push_imported_function(L, "/lua/ui/game/selection.lua", "ResetSelectionSets");
    if (!lua_isfunction(L, -1)) {
        spdlog::warn("Unable to reset selection sets: /lua/ui/game/selection.lua has no "
                     "ResetSelectionSets");
    } else {
        lua_pushvalue(L, by_name);
        if (lua_pcall(L, 1, 0, 0) != 0) {
            const char* err = lua_tostring(L, -1);
            spdlog::warn("Unable to reset selection sets: {}", err ? err : "(unknown error)");
        }
    }
    lua_settop(L, top);
}

} // namespace osc::lua
