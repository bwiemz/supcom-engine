#include "blueprints/blueprint_store.hpp"
#include "blueprints/moho_reflected_fields.hpp"

#include <algorithm>
#include <utility>
#include <spdlog/spdlog.h>

extern "C" {
#include <lua.h>
#include <lauxlib.h>
}

namespace osc::blueprints {

namespace {

constexpr const char* kBlueprintsGlobal = "__blueprints";

void push_fresh_copy(lua_State* L, int idx) {
    if (!lua_istable(L, idx)) {
        lua_pushvalue(L, idx);
        return;
    }
    luaL_checkstack(L, 4, "blueprint nesting");
    lua_newtable(L);
    const int copy = lua_gettop(L);
    lua_pushnil(L);
    while (lua_next(L, idx) != 0) {
        const int value = lua_gettop(L);
        push_fresh_copy(L, value - 1);
        push_fresh_copy(L, value);
        lua_rawset(L, copy);
        lua_pop(L, 1);
    }
}

// The map's own order differs between standard libraries, and scripts see it
template <typename Map> auto in_registration_order(Map& blueprints) {
    std::vector<decltype(&blueprints.begin()->second)> entries;
    entries.reserve(blueprints.size());
    for (auto& [id, entry] : blueprints) {
        entries.push_back(&entry);
    }
    std::ranges::sort(entries, {}, &BlueprintEntry::ordinal);
    return entries;
}

} // namespace

const char* blueprint_type_name(BlueprintType type) {
    switch (type) {
    case BlueprintType::Unit: return "Unit";
    case BlueprintType::Projectile: return "Projectile";
    case BlueprintType::Prop: return "Prop";
    case BlueprintType::Mesh: return "Mesh";
    case BlueprintType::Beam: return "Beam";
    case BlueprintType::Emitter: return "Emitter";
    case BlueprintType::TrailEmitter: return "TrailEmitter";
    }
    return "Unknown";
}

BlueprintStore::BlueprintStore(lua_State* L) : L_(L) {}

BlueprintStore::~BlueprintStore() {
    // Release all Lua references.
    // Skip if Lua state was already destroyed (e.g. after sim reload/teardown
    // where rebind() was not called before the old state was freed).
    if (!L_) return;
    for (auto& [id, entry] : blueprints_) {
        if (entry.lua_ref != -1) {
            luaL_unref(L_, LUA_REGISTRYINDEX, entry.lua_ref);
        }
    }
}

void BlueprintStore::register_blueprint(lua_State* L, BlueprintType type,
                                          int stack_index) {
    // Read BlueprintId from the table.
    // Copy to std::string immediately — lua_tostring pointers are only
    // valid while the value is on the stack.
    std::string id;
    lua_pushstring(L, "BlueprintId");
    lua_gettable(L, stack_index);
    if (lua_isstring(L, -1) && lua_strlen(L, -1) > 0) {
        id = lua_tostring(L, -1);
    }
    lua_pop(L, 1);

    if (id.empty()) {
        // Try to read Source field as fallback for ID derivation
        lua_pushstring(L, "Source");
        lua_gettable(L, stack_index);
        if (lua_isstring(L, -1)) {
            id = lua_tostring(L, -1);
        }
        lua_pop(L, 1);
    }

    if (id.empty()) {
        spdlog::debug("Blueprint with no BlueprintId or Source, skipping");
        return;
    }

    // Read Source for logging
    std::string source;
    lua_pushstring(L, "Source");
    lua_gettable(L, stack_index);
    if (lua_isstring(L, -1)) {
        source = lua_tostring(L, -1);
    }
    lua_pop(L, 1);
    std::transform(id.begin(), id.end(), id.begin(),
                   [](unsigned char c) { return std::tolower(c); });

    const int bp = stack_index > 0 ? stack_index : lua_gettop(L) + stack_index + 1;
    if (type == BlueprintType::Unit) {
        apply_unit_reflection(L, bp, footprint_classes_);
    } else if (type == BlueprintType::Prop) {
        apply_prop_reflection(L, bp);
    } else if (type == BlueprintType::Projectile) {
        apply_projectile_reflection(L, bp);
    } else if (type == BlueprintType::Mesh) {
        apply_mesh_reflection(L, bp, file_exists_);
    }

    // Create a Lua registry reference for the table
    lua_pushvalue(L, stack_index);
    int ref = luaL_ref(L, LUA_REGISTRYINDEX);

    BlueprintEntry entry;
    entry.type = type;
    entry.id = id;
    entry.source = std::move(source);
    entry.lua_ref = ref;

    // If duplicate, release old reference
    auto it = blueprints_.find(id);
    if (it != blueprints_.end()) {
        entry.ordinal = it->second.ordinal;
        if (it->second.lua_ref != -1) {
            luaL_unref(L_, LUA_REGISTRYINDEX, it->second.lua_ref);
        }
    } else {
        entry.ordinal = next_ordinal_++;
    }

    blueprints_[id] = std::move(entry);
    ++mutation_epoch_;
}

const BlueprintEntry* BlueprintStore::find(std::string_view id) const {
    std::string key(id);
    std::transform(key.begin(), key.end(), key.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    auto it = blueprints_.find(key);
    return (it != blueprints_.end()) ? &it->second : nullptr;
}

const BlueprintEntry* BlueprintStore::find_effect(std::string_view name, BlueprintType type) const {
    std::string key(name);
    for (char& c : key)
        c = c == '\\' ? '/' : static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    const auto it = blueprints_.find(key);
    return it != blueprints_.end() && it->second.type == type ? &it->second : nullptr;
}

std::vector<const BlueprintEntry*> BlueprintStore::get_all(
    BlueprintType type) const {
    std::vector<const BlueprintEntry*> result;
    for (const BlueprintEntry* entry : in_registration_order(blueprints_)) {
        if (entry->type == type) {
            result.push_back(entry);
        }
    }
    return result;
}

size_t BlueprintStore::count(BlueprintType type) const {
    size_t c = 0;
    for (const auto& [id, entry] : blueprints_) {
        if (entry.type == type) c++;
    }
    return c;
}

size_t BlueprintStore::registered_count() const {
    return static_cast<size_t>(
        std::count_if(blueprints_.begin(), blueprints_.end(),
                      [](const auto& kv) { return kv.second.lua_ref >= 0; }));
}

void BlueprintStore::push_lua_table(const BlueprintEntry& entry) const {
    lua_rawgeti(L_, LUA_REGISTRYINDEX, entry.lua_ref);
}

void BlueprintStore::push_lua_table(const BlueprintEntry& entry, lua_State* L) const {
    lua_rawgeti(L, LUA_REGISTRYINDEX, entry.lua_ref);
}

std::optional<std::string> BlueprintStore::get_string_field(
    const BlueprintEntry& entry, const char* field) const {
    return get_string_field(entry, field, L_);
}

std::optional<std::string> BlueprintStore::get_string_field(
    const BlueprintEntry& entry, const char* field, lua_State* L) const {
    push_lua_table(entry, L);
    lua_pushstring(L, field);
    lua_gettable(L, -2);
    std::optional<std::string> result;
    if (lua_isstring(L, -1)) {
        result = lua_tostring(L, -1);
    }
    lua_pop(L, 2); // pop value and table
    return result;
}

std::optional<double> BlueprintStore::get_number_field(
    const BlueprintEntry& entry, const char* field) const {
    return get_number_field(entry, field, L_);
}

std::optional<double> BlueprintStore::get_number_field(
    const BlueprintEntry& entry, const char* field, lua_State* L) const {
    push_lua_table(entry, L);
    lua_pushstring(L, field);
    lua_gettable(L, -2);
    std::optional<double> result;
    if (lua_isnumber(L, -1)) {
        result = lua_tonumber(L, -1);
    }
    lua_pop(L, 2);
    return result;
}

void BlueprintStore::log_statistics() const {
    spdlog::info("Blueprint loading complete:");
    spdlog::info("  Units:        {}",
                 count(BlueprintType::Unit));
    spdlog::info("  Projectiles:  {}",
                 count(BlueprintType::Projectile));
    spdlog::info("  Meshes:       {}",
                 count(BlueprintType::Mesh));
    spdlog::info("  Props:        {}",
                 count(BlueprintType::Prop));
    spdlog::info("  Emitters:     {}",
                 count(BlueprintType::Emitter));
    spdlog::info("  Beams:        {}",
                 count(BlueprintType::Beam));
    spdlog::info("  Trails:       {}",
                 count(BlueprintType::TrailEmitter));
    spdlog::info("  Total:        {}", total_count());
}

void BlueprintStore::copy_lua_tables(lua_State* L) {
    for (BlueprintEntry* entry : in_registration_order(blueprints_)) {
        lua_rawgeti(L, LUA_REGISTRYINDEX, entry->lua_ref);
        push_fresh_copy(L, lua_gettop(L));
        luaL_unref(L, LUA_REGISTRYINDEX, entry->lua_ref);
        entry->lua_ref = luaL_ref(L, LUA_REGISTRYINDEX);
        lua_pop(L, 1);
    }
    ++mutation_epoch_;
}

void BlueprintStore::expose_to_lua(lua_State* L) const {
    // Build a Lua table: __blueprints[bp_id] = bp_table
    lua_newtable(L);
    for (const BlueprintEntry* entry : in_registration_order(blueprints_)) {
        lua_pushstring(L, entry->id.c_str());
        lua_rawgeti(L, LUA_REGISTRYINDEX, entry->lua_ref);
        lua_settable(L, -3);
    }
    // Set as global __blueprints (use rawset to bypass strict mode)
    lua_pushstring(L, kBlueprintsGlobal);
    lua_pushvalue(L, -2);
    lua_rawset(L, LUA_GLOBALSINDEX);
    lua_pop(L, 1); // pop table
    spdlog::info("Exposed {} blueprints as __blueprints global", blueprints_.size());
}

void BlueprintStore::rebind(lua_State* new_L) {
    L_ = new_L;
    // Clear all lua refs — the old Lua state is destroyed, so we must NOT
    // call luaL_unref. Just reset to -1 (LUA_NOREF equivalent).
    for (auto& [id, entry] : blueprints_) {
        entry.lua_ref = -1;
    }
    // The reload runs /lua/footprints.lua again: its classes come anew.
    footprint_classes_.clear();
    ++mutation_epoch_;
    if (new_L)
        spdlog::info("BlueprintStore rebound to new Lua state ({} blueprints, refs cleared)",
                     blueprints_.size());
}

bool push_blueprints(lua_State* L) {
    lua_pushstring(L, kBlueprintsGlobal);
    lua_rawget(L, LUA_GLOBALSINDEX);
    if (lua_istable(L, -1)) return true;
    lua_pop(L, 1);
    return false;
}

bool push_blueprint(lua_State* L, std::string_view id) {
    if (id.empty() || !push_blueprints(L)) return false;
    const int blueprints = lua_gettop(L);
    luaL_Buffer key;
    luaL_buffinit(L, &key);
    for (const char c : id) luaL_putchar(&key, std::tolower(static_cast<unsigned char>(c)));
    luaL_pushresult(&key);
    lua_rawget(L, blueprints);
    // A mod may give the table an __index (an alias for an old id): it is asked
    // with the id as given, as lua_gettable asked it before.
    if (!lua_istable(L, -1) && lua_getmetatable(L, blueprints)) {
        lua_pop(L, 2);
        lua_pushlstring(L, id.data(), id.size());
        lua_gettable(L, blueprints);
    }
    lua_remove(L, blueprints);
    if (lua_istable(L, -1)) return true;
    lua_pop(L, 1);
    return false;
}

} // namespace osc::blueprints
