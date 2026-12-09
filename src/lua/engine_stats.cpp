#include "lua/engine_stats.hpp"

#include "platform/system_info.hpp"
#include "sim/entity_registry.hpp"

#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <utility>

#include <fmt/format.h>

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

namespace osc::lua {

namespace {

/// The child of `parent` named `name`, made after the others if it has none
EngineStats::Item& child(EngineStats::Item& parent, std::string_view name) {
    for (auto& c : parent.children)
        if (c->name == name) return *c;
    parent.children.push_back(std::make_unique<EngineStats::Item>());
    parent.children.back()->name = std::string(name);
    return *parent.children.back();
}

const EngineStats::Item* find_child(const EngineStats::Item& parent, std::string_view name) {
    for (const auto& c : parent.children)
        if (c->name == name) return c.get();
    return nullptr;
}

/// Each part of `path` split at '_', in turn
template <class F> bool for_each_part(std::string_view path, F&& f) {
    while (true) {
        const size_t cut = path.find('_');
        if (!f(path.substr(0, cut))) return false;
        if (cut == std::string_view::npos) return true;
        path.remove_prefix(cut + 1);
    }
}

void push_item(lua_State* L, const EngineStats::Item& item) {
    lua_newtable(L);
    lua_pushstring(L, "Name");
    lua_pushlstring(L, item.name.data(), item.name.size());
    lua_rawset(L, -3);
    // StatItem::ToLua: the value, then its type
    const char* type = nullptr;
    switch (item.type) {
    case EngineStats::Item::Type::Integer:
        lua_pushstring(L, "Value");
        lua_pushnumber(L, item.integer);
        lua_rawset(L, -3);
        type = "Integer";
        break;
    case EngineStats::Item::Type::Float:
        lua_pushstring(L, "Value");
        lua_pushnumber(L, item.number);
        lua_rawset(L, -3);
        type = "Float";
        break;
    case EngineStats::Item::Type::String:
        if (!item.text.empty()) {
            lua_pushstring(L, "Value");
            lua_pushlstring(L, item.text.data(), item.text.size());
            lua_rawset(L, -3);
        }
        type = "String";
        break;
    case EngineStats::Item::Type::None: break;
    }
    if (type) {
        lua_pushstring(L, "Type");
        lua_pushstring(L, type);
        lua_rawset(L, -3);
    }
    // CArmyStatItem::ToLua (0x0070B430): the values per blueprint
    if (!item.blueprints.empty()) {
        lua_pushstring(L, "Blueprints");
        lua_newtable(L);
        for (const auto& [id, value] : item.blueprints) {
            const std::string text = fmt::format("{:.2f}", static_cast<f32>(value));
            lua_pushlstring(L, id.data(), id.size());
            lua_pushlstring(L, text.data(), text.size());
            lua_rawset(L, -3);
        }
        lua_rawset(L, -3);
    }
    if (item.children.empty()) return;
    // The children as table.insert appends them
    lua_pushstring(L, "Children");
    lua_newtable(L);
    int n = 0;
    for (const auto& c : item.children) {
        push_item(L, *c);
        lua_rawseti(L, -2, ++n);
    }
    luaL_setn(L, -1, n);
    lua_rawset(L, -3);
}

struct PublishKeys {
    int name;
    int value;
    int type;
    int children;
    int blueprints;
    int type_integer;
    int type_float;
    int type_string;
};

bool lua_string_equals(lua_State* L, int idx, std::string_view expected) {
    if (lua_type(L, idx) != LUA_TSTRING) return false;
    const size_t len = lua_strlen(L, idx);
    if (len != expected.size()) return false;
    if (len == 0) return true;
    const char* s = lua_tostring(L, idx);
    return s != nullptr && std::memcmp(s, expected.data(), len) == 0;
}

/// Update an existing __EngineStats Lua table tree in place to avoid allocating
/// ~25 tables and strings every frame on ui_L. Returns false if any script
/// replaced/clobbered a table or the shape shrank so publish() rebuilds cleanly.
bool update_item_in_place(lua_State* L, int tbl_idx, const EngineStats::Item& item, bool is_root,
                          const PublishKeys& keys) {
    lua_pushvalue(L, keys.name);
    lua_rawget(L, tbl_idx);
    const bool same_name = lua_string_equals(L, -1, item.name);
    lua_pop(L, 1);
    if (!same_name) return false;

    switch (item.type) {
    case EngineStats::Item::Type::Integer:
        lua_pushvalue(L, keys.value);
        lua_pushnumber(L, item.integer);
        lua_rawset(L, tbl_idx);
        lua_pushvalue(L, keys.type);
        lua_pushvalue(L, keys.type_integer);
        lua_rawset(L, tbl_idx);
        break;
    case EngineStats::Item::Type::Float:
        lua_pushvalue(L, keys.value);
        lua_pushnumber(L, item.number);
        lua_rawset(L, tbl_idx);
        lua_pushvalue(L, keys.type);
        lua_pushvalue(L, keys.type_float);
        lua_rawset(L, tbl_idx);
        break;
    case EngineStats::Item::Type::String:
        lua_pushvalue(L, keys.value);
        lua_rawget(L, tbl_idx);
        if (item.text.empty()) {
            const bool was_nil = lua_isnil(L, -1);
            lua_pop(L, 1);
            if (!was_nil) {
                lua_pushvalue(L, keys.value);
                lua_pushnil(L);
                lua_rawset(L, tbl_idx);
            }
        } else {
            const bool same_val = lua_string_equals(L, -1, item.text);
            lua_pop(L, 1);
            if (!same_val) {
                lua_pushvalue(L, keys.value);
                lua_pushlstring(L, item.text.data(), item.text.size());
                lua_rawset(L, tbl_idx);
            }
        }
        lua_pushvalue(L, keys.type);
        lua_pushvalue(L, keys.type_string);
        lua_rawset(L, tbl_idx);
        break;
    case EngineStats::Item::Type::None:
        lua_pushvalue(L, keys.value);
        lua_rawget(L, tbl_idx);
        if (!lua_isnil(L, -1)) {
            lua_pop(L, 1);
            lua_pushvalue(L, keys.value);
            lua_pushnil(L);
            lua_rawset(L, tbl_idx);
        } else {
            lua_pop(L, 1);
        }
        lua_pushvalue(L, keys.type);
        lua_rawget(L, tbl_idx);
        if (!lua_isnil(L, -1)) {
            lua_pop(L, 1);
            lua_pushvalue(L, keys.type);
            lua_pushnil(L);
            lua_rawset(L, tbl_idx);
        } else {
            lua_pop(L, 1);
        }
        break;
    }

    if (!item.blueprints.empty()) return false;
    lua_pushvalue(L, keys.blueprints);
    lua_rawget(L, tbl_idx);
    const bool bp_nil = lua_isnil(L, -1);
    lua_pop(L, 1);
    if (!bp_nil) return false;

    lua_pushvalue(L, keys.children);
    lua_rawget(L, tbl_idx);
    if (item.children.empty()) {
        if (is_root) {
            if (!lua_istable(L, -1)) {
                lua_pop(L, 1);
                return false;
            }
            const int existing_n = luaL_getn(L, -1);
            lua_rawgeti(L, -1, 1);
            const bool first_nil = lua_isnil(L, -1);
            lua_pop(L, 2);
            return existing_n == 0 && first_nil;
        }
        const bool ch_nil = lua_isnil(L, -1);
        lua_pop(L, 1);
        return ch_nil;
    }

    if (!lua_istable(L, -1)) {
        const bool was_nil = lua_isnil(L, -1);
        lua_pop(L, 1);
        if (is_root || !was_nil) return false;
        // A leaf gained its first dynamic child: attach a new Children table.
        lua_pushvalue(L, keys.children);
        lua_newtable(L);
        int n = 0;
        for (const auto& c : item.children) {
            push_item(L, *c);
            lua_rawseti(L, -2, ++n);
        }
        luaL_setn(L, -1, n);
        lua_rawset(L, tbl_idx);
        return true;
    }

    const int children_idx = lua_gettop(L);
    const int target_n = static_cast<int>(item.children.size());
    const int existing_n = luaL_getn(L, children_idx);
    if (existing_n > target_n) {
        lua_pop(L, 1);
        return false;
    }
    for (int i = 0; i < target_n; ++i) {
        lua_rawgeti(L, children_idx, i + 1);
        if (lua_istable(L, -1)) {
            if (!update_item_in_place(L, lua_gettop(L), *item.children[static_cast<size_t>(i)],
                                      false, keys)) {
                lua_pop(L, 2);
                return false;
            }
            lua_pop(L, 1);
        } else if (lua_isnil(L, -1)) {
            lua_pop(L, 1);
            push_item(L, *item.children[static_cast<size_t>(i)]);
            lua_rawseti(L, children_idx, i + 1);
        } else {
            lua_pop(L, 2);
            return false;
        }
    }
    if (existing_n != target_n) {
        luaL_setn(L, children_idx, target_n);
    }
    lua_pop(L, 1);
    return true;
}

} // namespace

EngineStats::Item& EngineStats::item(std::string_view path) {
    Item* at = &root_;
    for_each_part(path, [&](std::string_view part) {
        at = &child(*at, part);
        return true;
    });
    return *at;
}

const EngineStats::Item* EngineStats::find(std::string_view path) const {
    const Item* at = &root_;
    for_each_part(path, [&](std::string_view part) {
        at = find_child(*at, part);
        return at != nullptr;
    });
    return at;
}

void EngineStats::set_int(std::string_view path, i32 value) {
    Item& i = item(path);
    i.type = Item::Type::Integer;
    i.integer = value;
}

void EngineStats::set_float(std::string_view path, f32 value) {
    Item& i = item(path);
    i.type = Item::Type::Float;
    i.number = value;
}

void EngineStats::set_string(std::string_view path, std::string value) {
    Item& i = item(path);
    i.type = Item::Type::String;
    i.text = std::move(value);
}

void EngineStats::push(lua_State* L) const {
    push_item(L, root_);
    // Moho's root always has children (its instance counts are made at
    // startup); before this tree's first stat, an empty list
    if (root_.children.empty()) {
        lua_pushstring(L, "Children");
        lua_newtable(L);
        lua_rawset(L, -3);
    }
}

void EngineStats::publish(lua_State* L) const {
    const int base_top = lua_gettop(L);
    lua_pushliteral(L, "__EngineStats");
    lua_rawget(L, LUA_GLOBALSINDEX);
    if (lua_istable(L, -1)) {
        const int root_idx = lua_gettop(L);
        lua_pushliteral(L, "Name");
        lua_pushliteral(L, "Value");
        lua_pushliteral(L, "Type");
        lua_pushliteral(L, "Children");
        lua_pushliteral(L, "Blueprints");
        lua_pushliteral(L, "Integer");
        lua_pushliteral(L, "Float");
        lua_pushliteral(L, "String");
        const PublishKeys keys{root_idx + 1, root_idx + 2, root_idx + 3, root_idx + 4,
                               root_idx + 5, root_idx + 6, root_idx + 7, root_idx + 8};
        const bool updated = update_item_in_place(L, root_idx, root_, true, keys);
        lua_settop(L, base_top);
        if (updated) return;
    } else {
        lua_settop(L, base_top);
    }

    lua_pushliteral(L, "__EngineStats");
    push(L);
    lua_rawset(L, LUA_GLOBALSINDEX);
}

void EngineStats::note_frame(f32 frame_seconds) {
    weighted_frame_seconds_ = weighted_frame_seconds_ * 0.9f + frame_seconds * 0.1f;
    set_float("Frame_Time", weighted_frame_seconds_ * 1000.0f);
    set_float("Frame_FPS", 1.0f / weighted_frame_seconds_);
}

void EngineStats::note_memory() {
    using Clock = std::chrono::steady_clock;
    static const EngineStats* last_owner = nullptr;
    static Clock::time_point last_sample{};
    const Clock::time_point now = Clock::now();
    // Throttle /proc/self/statm polling to ~4 Hz once this instance has populated Heap_*.
    if (last_owner == this && find("Heap_Reserved") != nullptr &&
        (now - last_sample) < std::chrono::milliseconds(250)) {
        return;
    }
    last_owner = this;
    last_sample = now;

    const platform::MemoryUsage usage = platform::memory_usage();
    const auto reserved = static_cast<i64>(usage.address_space);
    const auto resident = static_cast<i64>(usage.resident);
    constexpr i64 kInSmallBlocks = 0;
    set_string("Heap_Reserved", format_byte_size(reserved));
    set_string("Heap_Committed", format_byte_size(resident));
    set_string("Heap_Total", format_byte_size(resident));
    set_string("Heap_InSmallBlocks", format_byte_size(kInSmallBlocks));
    set_string("Heap_InUse", format_byte_size(resident));
    set_string("Heap_TotalCheck", format_byte_size(kInSmallBlocks + resident));
}

void EngineStats::note_entities(const sim::EntityRegistry* registry) {
    constexpr std::array<const char*, 6> kFamilies{"EntityCount_Unit",   "EntityCount_Projectile",
                                                   "EntityCount_Prop",   "EntityCount_Blip",
                                                   "EntityCount_Shield", "EntityCount_Other"};
    std::array<u32, 16> counts{};
    if (registry) counts = registry->family_counts();
    u32 total = 0;
    for (const u32 c : counts) total += c;
    if (total > 0 || find("EntityCount")) set_int("EntityCount", static_cast<i32>(total));
    u32 unknown = 0;
    for (size_t f = 0; f < counts.size(); ++f) {
        if (f >= kFamilies.size()) {
            unknown += counts[f];
            continue;
        }
        if (counts[f] > 0 || find(kFamilies[f])) set_int(kFamilies[f], static_cast<i32>(counts[f]));
    }
    if (unknown > 0 || find("EntityCount_Unknown"))
        set_int("EntityCount_Unknown", static_cast<i32>(unknown));
}

EngineStats& engine_stats() {
    static EngineStats stats;
    return stats;
}

std::string format_byte_size(i64 bytes) {
    if (bytes >= -1024 && bytes <= 1024) return fmt::format("{}B", bytes);
    constexpr std::string_view kSuffixes = "KMGTPE";
    size_t suffix = 0;
    i64 shifted = bytes;
    while ((shifted >= 0x100000 || shifted <= -0x100000) && suffix + 1 < kSuffixes.size()) {
        ++suffix;
        shifted >>= 10;
    }
    const double value = static_cast<double>(shifted) / 1024.0;
    const double size = std::fabs(value);
    const char unit = kSuffixes[suffix];
    if (size < 10.0) return fmt::format("{:.3f}{}", value, unit);
    if (size < 100.0) return fmt::format("{:.2f}{}", value, unit);
    return fmt::format("{:.1f}{}", value, unit);
}

} // namespace osc::lua
