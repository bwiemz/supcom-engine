#include "lua/sim_sync.hpp"

#include "blueprints/blueprint_store.hpp"
#include "core/console_output.hpp"
#include "core/lua_copy.hpp"
#include "core/test_status.hpp"
#include "lua/engine_stats.hpp"
#include "sim/army_brain.hpp"
#include "sim/blueprint_categories.hpp"
#include "sim/lua_sim.hpp"
#include "sim/script_class.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"

#include <fmt/format.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

namespace osc::lua {

namespace {

/// pcall global `name` with the nargs arguments on top of the stack
/// (consumed). A missing function is not an error.
void call_global(lua_State* L, const char* name, int nargs) {
    const int base = lua_gettop(L) - nargs;
    lua_pushstring(L, name);
    lua_rawget(L, LUA_GLOBALSINDEX);
    if (!lua_isfunction(L, -1)) {
        lua_settop(L, base);
        return;
    }
    lua_insert(L, base + 1);
    if (lua_pcall(L, nargs, 0, 0) != 0) {
        const char* raw = lua_tostring(L, -1);
        std::string err = std::string(name) + " error: " + (raw ? raw : "(unknown)");
        spdlog::warn("{}", err);
        if (test_status::count_lua_failures())
            test_status::record_failure("Lua sync error: " + err);
    }
    lua_settop(L, base);
}

int registry_int(lua_State* L, const char* key, int fallback) {
    lua_pushstring(L, key);
    lua_rawget(L, LUA_REGISTRYINDEX);
    const int v = lua_isnumber(L, -1) ? static_cast<int>(lua_tonumber(L, -1)) : fallback;
    lua_pop(L, 1);
    return v;
}

void set_registry_int(lua_State* L, const char* key, int v) {
    lua_pushstring(L, key);
    lua_pushnumber(L, v);
    lua_rawset(L, LUA_REGISTRYINDEX);
}

/// 0-based army (-1 observer) -> Lua's 1-based (-1 stays).
lua_Number to_lua_army(int army) {
    return army >= 0 ? army + 1 : -1;
}

/// Take (and clear) a focus request pending in `L`'s registry.
bool take_focus_request(lua_State* L, int& requested, const char* key = kFocusArmyRequestKey) {
    lua_pushstring(L, key);
    lua_rawget(L, LUA_REGISTRYINDEX);
    const bool pending = lua_isnumber(L, -1) != 0;
    if (pending) requested = static_cast<int>(lua_tonumber(L, -1));
    lua_pop(L, 1);
    if (pending) {
        lua_pushstring(L, key);
        lua_pushnil(L);
        lua_rawset(L, LUA_REGISTRYINDEX);
    }
    return pending;
}

void apply_focus_request(lua_State* sim_L, lua_State* ui_L, std::optional<int>& ui_request) {
    // The sim's (FAF's SetFocusArmy), then the UI's: both set the driver's
    // pending focus in Moho, the later winning
    int requested = 0;
    const bool from_sim = take_focus_request(sim_L, requested);
    bool from_ui = false;
    if (ui_L) {
        from_ui = take_focus_request(ui_L, requested);
    } else if (ui_request) {
        requested = *ui_request;
        ui_request.reset();
        from_ui = true;
    }
    if (!from_sim && !from_ui) return;

    const int old = registry_int(ui_L ? ui_L : sim_L, "__osc_focus_army", 0);
    if (requested == old) return;
    if (ui_L) set_registry_int(ui_L, "__osc_focus_army", requested);
    set_registry_int(sim_L, "__osc_focus_army", requested);

    lua_pushnumber(sim_L, to_lua_army(requested));
    lua_pushnumber(sim_L, to_lua_army(old));
    call_global(sim_L, "NoteFocusArmyChanged", 2);

    lua_pushstring(sim_L, "Sync");
    lua_rawget(sim_L, LUA_GLOBALSINDEX);
    if (lua_istable(sim_L, -1)) {
        lua_pushstring(sim_L, "FocusArmyChanged");
        lua_newtable(sim_L);
        lua_pushstring(sim_L, "new");
        lua_pushnumber(sim_L, to_lua_army(requested));
        lua_rawset(sim_L, -3);
        lua_pushstring(sim_L, "old");
        lua_pushnumber(sim_L, to_lua_army(old));
        lua_rawset(sim_L, -3);
        lua_rawset(sim_L, -3);
    }
    lua_pop(sim_L, 1);
}

/// Take (and clear) a selection pending in the UI state's registry.
bool take_debug_selection(lua_State* ui_L, std::vector<sim::EntityId>& out) {
    lua_pushstring(ui_L, kDebugSelectionKey);
    lua_rawget(ui_L, LUA_REGISTRYINDEX);
    if (!lua_istable(ui_L, -1)) {
        lua_pop(ui_L, 1);
        return false;
    }
    const int ids = lua_gettop(ui_L);
    out.clear();
    for (int i = 1;; ++i) {
        lua_rawgeti(ui_L, ids, i);
        if (lua_isnil(ui_L, -1)) {
            lua_pop(ui_L, 1);
            break;
        }
        if (const sim::EntityId id = sim::to_entity_key(ui_L, -1)) out.push_back(id);
        lua_pop(ui_L, 1);
    }
    lua_pop(ui_L, 1);
    lua_pushstring(ui_L, kDebugSelectionKey);
    lua_pushnil(ui_L);
    lua_rawset(ui_L, LUA_REGISTRYINDEX);
    return true;
}

/// Moho's Sim::Sync copying in the driver's filter: a selection pending since the last
/// Sync becomes the sim's (Sim::mSyncFilter.maskB). Taken from ui_L, or, on the sim's
/// thread, from what prepare_threaded took.
void apply_debug_selection(lua_State* sim_L, lua_State* ui_L,
                           std::optional<std::vector<sim::EntityId>>& ui_selection) {
    std::vector<sim::EntityId> ids;
    if (ui_L) {
        if (!take_debug_selection(ui_L, ids)) return;
    } else if (ui_selection) {
        ids = std::move(*ui_selection);
        ui_selection.reset();
    } else {
        return;
    }
    if (sim::SimState* sim = sim::get_sim(sim_L)) sim->set_debug_selection(std::move(ids));
}

std::optional<std::vector<UserArmyData>> capture_armies(lua_State* sim_L) {
    const sim::SimState* sim = sim::get_sim(sim_L);
    if (!sim) {
        return std::nullopt;
    }
    std::vector<UserArmyData> armies(sim->army_count());
    for (size_t i = 0; i < armies.size(); ++i) {
        const sim::ArmyBrain& brain = *sim->army_at(i);
        UserArmyData& army = armies[i];
        army.faction = brain.faction();
        army.color = {brain.color_r(), brain.color_g(), brain.color_b()};
        army.human = brain.is_human();
        army.out_of_game = brain.is_defeated();
        army.show_score = brain.show_score();
        army.resource_sharing = brain.resource_sharing();
        if (sim->command_sources_known()) {
            army.command_sources = sim->army_command_sources(static_cast<i32>(i));
        }
    }
    return armies;
}

constexpr const char* kUserArmiesKey = "__osc_user_armies";

struct UserArmies {
    std::optional<u32> generation;
    std::vector<UserArmyData> armies;

    bool delivered() const { return generation == sim::SimState::sim_generation(); }
};

int user_armies_gc(lua_State* L) {
    static_cast<UserArmies*>(lua_touserdata(L, 1))->~UserArmies();
    return 0;
}

UserArmies& user_armies_holder(lua_State* L) {
    lua_pushstring(L, kUserArmiesKey);
    lua_rawget(L, LUA_REGISTRYINDEX);
    auto* held = static_cast<UserArmies*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    if (held) {
        return *held;
    }
    held = new (lua_newuserdata(L, sizeof(UserArmies))) UserArmies();
    lua_newtable(L);
    lua_pushstring(L, "__gc");
    lua_pushcfunction(L, user_armies_gc);
    lua_rawset(L, -3);
    lua_setmetatable(L, -2);
    lua_pushstring(L, kUserArmiesKey);
    lua_insert(L, -2);
    lua_rawset(L, LUA_REGISTRYINDEX);
    return *held;
}

void deliver_armies(lua_State* ui_L, std::optional<std::vector<UserArmyData>> armies) {
    if (!armies) {
        return;
    }
    UserArmies& held = user_armies_holder(ui_L);
    held.generation = sim::SimState::sim_generation();
    held.armies = std::move(*armies);
}

/// Capture the sync army's stats into a flat C++ snapshot (zero Lua allocations
/// in sim_L); deliver() builds Sync.__ArmyStats directly on ui_L.
std::optional<SyncPacket::ArmyStatsSnapshot> capture_army_stats(lua_State* sim_L) {
    sim::SimState* sim = sim::get_sim(sim_L);
    const sim::ArmyBrain* brain = sim ? sim->get_army(sim->sync_army()) : nullptr;
    if (!brain) return std::nullopt;

    SyncPacket::ArmyStatsSnapshot snap;
    snap.tick = sim->tick_count();
    snap.floats.reserve(brain->stats().size());
    for (const auto& [name, value] : brain->stats()) {
        snap.floats.emplace_back(name, static_cast<f32>(value));
    }
    std::sort(snap.floats.begin(), snap.floats.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });

    snap.blueprints.reserve(brain->all_blueprint_stats().size());
    for (const auto& [name, values] : brain->all_blueprint_stats()) {
        snap.blueprints.emplace_back(name, values);
    }
    std::sort(snap.blueprints.begin(), snap.blueprints.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    return snap;
}

/// Moho's Sim::Sync (0x00747B8x): build Sync.__ArmyStats directly onto the Sync
/// table at the top of `ui_L` from the captured flat snapshot.
void attach_army_stats(lua_State* ui_L, const SyncPacket::ArmyStatsSnapshot& snap) {
    if (!lua_istable(ui_L, -1)) return;
    EngineStats tree;
    for (const auto& [name, value] : snap.floats) tree.set_float(name, value);
    for (const auto& [name, values] : snap.blueprints) tree.item(name).blueprints = values;

    lua_pushstring(ui_L, "__ArmyStats");
    tree.push(ui_L);
    lua_pushstring(ui_L, "Tick");
    lua_pushnumber(ui_L, snap.tick);
    lua_rawset(ui_L, -3);
    lua_rawset(ui_L, -3);
}

/// Moho's Sim::Sync: both set while paused, the source 1-based; both nil otherwise.
void attach_pause(lua_State* ui_L, i32 paused_by, i32 timeouts) {
    if (!lua_istable(ui_L, -1)) {
        return;
    }
    for (const auto& [key, value] :
         {std::pair{"PausedBy", paused_by + 1}, std::pair{"TimeoutsRemaining", timeouts}}) {
        lua_pushstring(ui_L, key);
        if (paused_by >= 0) {
            lua_pushnumber(ui_L, value);
        } else {
            lua_pushnil(ui_L);
        }
        lua_rawset(ui_L, -3);
    }
}

/// Read Sync.FocusArmyChanged.new from the Sync table at `sync_idx` and convert
/// Lua's 1-based army (-1 observer) into internal 0-based army (-1 observer).
std::optional<i32> read_focus_army_changed(lua_State* L, int sync_idx) {
    if (sync_idx < 0) sync_idx = lua_gettop(L) + sync_idx + 1;
    if (!lua_istable(L, sync_idx)) return std::nullopt;
    std::optional<i32> result;
    lua_pushstring(L, "FocusArmyChanged");
    lua_rawget(L, sync_idx);
    if (lua_istable(L, -1)) {
        lua_pushstring(L, "new");
        lua_rawget(L, -2);
        if (lua_isnumber(L, -1)) {
            const int army = static_cast<int>(lua_tonumber(L, -1));
            result = army > 0 ? army - 1 : -1;
        }
        lua_pop(L, 1);
    }
    lua_pop(L, 1);
    return result;
}

constexpr int kMaxSyncCopyDepth = 64;

bool is_plain_sync_key(lua_State* L, int idx) {
    const int t = lua_type(L, idx);
    return t == LUA_TNUMBER || t == LUA_TSTRING || t == LUA_TBOOLEAN;
}

bool is_plain_sync_value(lua_State* L, int idx) {
    const int t = lua_type(L, idx);
    return t == LUA_TNIL || t == LUA_TNUMBER || t == LUA_TSTRING || t == LUA_TBOOLEAN ||
           t == LUA_TTABLE;
}

SyncPacket::Value pack_lua_value(lua_State* from, int idx, int depth, SyncPacket& pkt,
                                 std::unordered_map<const void*, u32>& seen,
                                 std::vector<SyncPacket::Entry>& scratch);

SyncPacket::Value pack_lua_table(lua_State* from, int idx, int depth, SyncPacket& pkt,
                                 std::unordered_map<const void*, u32>& seen,
                                 std::vector<SyncPacket::Entry>& scratch) {
    const void* ptr = lua_topointer(from, idx);
    if (auto it = seen.find(ptr); it != seen.end()) {
        pkt.tables[it->second].ref_count++;
        return SyncPacket::Value::make_table(it->second);
    }
    const u32 table_id = static_cast<u32>(pkt.tables.size());
    pkt.tables.push_back(SyncPacket::TableDesc{0u, 0u, 0u, 0u, 1u});
    seen.emplace(ptr, table_id);

    // Match core::copy_lua_value: past the depth cap, or without stack, stay empty.
    if (depth >= kMaxSyncCopyDepth || !lua_checkstack(from, 4)) {
        return SyncPacket::Value::make_table(table_id);
    }

    const size_t mark = scratch.size();
    lua_pushnil(from);
    while (lua_next(from, idx) != 0) {
        const int v_idx = lua_gettop(from);
        const int k_idx = v_idx - 1;
        if (is_plain_sync_key(from, k_idx) && is_plain_sync_value(from, v_idx)) {
            const SyncPacket::Value kv = pack_lua_value(from, k_idx, depth + 1, pkt, seen, scratch);
            const SyncPacket::Value vv = pack_lua_value(from, v_idx, depth + 1, pkt, seen, scratch);
            scratch.push_back({kv, vv});
        }
        lua_pop(from, 1); // value; key stays for lua_next
    }

    const u32 entry_count = static_cast<u32>(scratch.size() - mark);
    u32 int_keys = 0;
    u32 max_int_key = 0;
    for (size_t i = mark; i < scratch.size(); ++i) {
        const auto& k = scratch[i].key;
        if (k.tag == SyncPacket::Tag::Number && k.num >= 1.0 && k.num <= 16777216.0) {
            const auto ik = static_cast<u32>(k.num);
            if (static_cast<double>(ik) == k.num) {
                ++int_keys;
                if (ik > max_int_key) max_int_key = ik;
            }
        }
    }
    const u32 array_count = (int_keys > 0 && max_int_key <= int_keys * 2u) ? max_int_key : 0u;
    const u32 hash_count = (array_count > 0u) ? (entry_count - int_keys) : entry_count;

    const u32 entry_offset = static_cast<u32>(pkt.entries.size());
    if (entry_count > 0u) {
        pkt.entries.insert(pkt.entries.end(), scratch.begin() + static_cast<std::ptrdiff_t>(mark),
                           scratch.end());
    }
    scratch.resize(mark);

    auto& desc = pkt.tables[table_id];
    desc.entry_offset = entry_offset;
    desc.entry_count = entry_count;
    desc.array_count = array_count;
    desc.hash_count = hash_count;
    return SyncPacket::Value::make_table(table_id);
}

SyncPacket::Value pack_lua_value(lua_State* from, int idx, int depth, SyncPacket& pkt,
                                 std::unordered_map<const void*, u32>& seen,
                                 std::vector<SyncPacket::Entry>& scratch) {
    switch (lua_type(from, idx)) {
    case LUA_TNUMBER: return SyncPacket::Value::make_number(lua_tonumber(from, idx));
    case LUA_TBOOLEAN: return SyncPacket::Value::make_bool(lua_toboolean(from, idx) != 0);
    case LUA_TSTRING: {
        const size_t n = lua_strlen(from, idx);
        const char* s = lua_tostring(from, idx);
        const u32 off = static_cast<u32>(pkt.strings.size());
        if (n > 0 && s) {
            pkt.strings.insert(pkt.strings.end(), s, s + n);
        }
        return SyncPacket::Value::make_string(off, static_cast<u32>(n));
    }
    case LUA_TTABLE: return pack_lua_table(from, idx, depth, pkt, seen, scratch);
    default: return SyncPacket::Value::make_nil();
    }
}

void unpack_lua_value(const SyncPacket& pkt, const SyncPacket::Value& v, lua_State* to,
                      std::vector<int>& refs, std::vector<u32>& used_refs);

void unpack_lua_table(const SyncPacket& pkt, u32 table_id, lua_State* to, std::vector<int>& refs,
                      std::vector<u32>& used_refs) {
    const SyncPacket::TableDesc& desc = pkt.tables[table_id];
    if (desc.ref_count >= 2u && refs[table_id] != LUA_NOREF) {
        lua_rawgeti(to, LUA_REGISTRYINDEX, refs[table_id]);
        return;
    }

    lua_createtable(to, static_cast<int>(desc.array_count), static_cast<int>(desc.hash_count));
    if (desc.ref_count >= 2u) {
        lua_pushvalue(to, -1);
        refs[table_id] = luaL_ref(to, LUA_REGISTRYINDEX);
        used_refs.push_back(table_id);
    }

    if (desc.entry_count == 0u || !lua_checkstack(to, 4)) {
        return;
    }

    const int dst = lua_gettop(to);
    for (u32 i = 0; i < desc.entry_count; ++i) {
        const SyncPacket::Entry& e = pkt.entries[desc.entry_offset + i];
        if (e.key.tag == SyncPacket::Tag::Number && e.key.num >= 1.0 && e.key.num <= 2147483647.0) {
            const int ik = static_cast<int>(e.key.num);
            if (static_cast<double>(ik) == e.key.num) {
                unpack_lua_value(pkt, e.val, to, refs, used_refs);
                lua_rawseti(to, dst, ik);
                continue;
            }
        }
        unpack_lua_value(pkt, e.key, to, refs, used_refs);
        unpack_lua_value(pkt, e.val, to, refs, used_refs);
        lua_rawset(to, dst);
    }
}

void unpack_lua_value(const SyncPacket& pkt, const SyncPacket::Value& v, lua_State* to,
                      std::vector<int>& refs, std::vector<u32>& used_refs) {
    switch (v.tag) {
    case SyncPacket::Tag::Number: lua_pushdouble(to, v.num); return;
    case SyncPacket::Tag::BoolFalse: lua_pushboolean(to, 0); return;
    case SyncPacket::Tag::BoolTrue: lua_pushboolean(to, 1); return;
    case SyncPacket::Tag::String:
        lua_pushlstring(to, v.len > 0u ? (pkt.strings.data() + v.offset) : "", v.len);
        return;
    case SyncPacket::Tag::Table: unpack_lua_table(pkt, v.table_id, to, refs, used_refs); return;
    case SyncPacket::Tag::Nil:
    default: lua_pushnil(to); return;
    }
}

void push_sim_sync(lua_State* sim_L) {
    lua_pushstring(sim_L, "Sync");
    lua_rawget(sim_L, LUA_GLOBALSINDEX);
    if (!lua_istable(sim_L, -1)) {
        lua_pop(sim_L, 1);
        lua_newtable(sim_L);
    }
}

/// What CArmyStats::ArmyXmlStatsNode reads of a unit blueprint: the
/// categories it is in (its own id among them, as Moho's
/// RegisterBlueprintCategoryMembership makes it one), its Description as the
/// blueprint has it (RBlueprint::mDescription, a LOC tag and all) and its
/// costs.
struct StatsBlueprint {
    std::unordered_set<std::string> categories;
    std::string description;
    sim::BuildEconomy cost;
};

StatsBlueprint read_stats_blueprint(lua_State* L, const std::string& id) {
    StatsBlueprint bp;
    bp.categories.insert(id);
    if (!L) return bp;
    const int top = lua_gettop(L);
    if (blueprints::push_blueprint(L, id)) {
        sim::collect_blueprint_categories(L, lua_gettop(L), bp.categories);
        lua_pushstring(L, "Description");
        lua_rawget(L, -2);
        if (lua_type(L, -1) == LUA_TSTRING) bp.description = lua_tostring(L, -1);
    }
    lua_settop(L, top);
    bp.cost = sim::blueprint_build_economy(L, id);
    return bp;
}

/// `text` as an XML attribute value: & < > " ' as entities. Moho writes its
/// strings unescaped (STR_Printf, faf-re CArmyStats.cpp; the Steam exe hands
/// them straight to its sprintf), so a LOC-tagged Description already broke
/// its documents. The engine escapes every string it puts in one: a
/// nickname comes from another peer through the lobby and a blueprint from
/// any mod, and the document goes to the GPGNet client, where a stray quote
/// or tag would corrupt it or inject into it.
std::string xml_escape(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (const char c : text) {
        switch (c) {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '"': out += "&quot;"; break;
        case '\'': out += "&apos;"; break;
        default: out += c;
        }
    }
    return out;
}

using BlueprintLanes = std::map<std::string, f64>;
using StatsBlueprints = std::map<std::string, StatsBlueprint>;

/// Moho's CArmyStatItem::SumCategory: a stat's per-blueprint values summed,
/// as a float, over the blueprints in `category`; 0 for a stat without them.
f32 sum_category(const BlueprintLanes* lanes, const StatsBlueprints& bps,
                 const std::string& category) {
    f32 total = 0.0f;
    if (!lanes) return total;
    for (const auto& [id, value] : *lanes) {
        const auto it = bps.find(id);
        if (it != bps.end() && it->second.categories.contains(category)) {
            total += static_cast<f32>(value);
        }
    }
    return total;
}

/// The sum as its %d takes it: truncated (cvttss2si; past an int, INT32_MIN).
i32 sum_category_int(const BlueprintLanes* lanes, const StatsBlueprints& bps,
                     const std::string& category) {
    const f32 sum = sum_category(lanes, bps, category);
    return sum >= -2147483648.0f && sum < 2147483648.0f ? static_cast<i32>(sum)
                                                        : std::numeric_limits<i32>::min();
}

/// A float as its %.2f prints it.
double as_float(f64 value) {
    return static_cast<double>(static_cast<f32>(value));
}

/// The categories SummaryStats counts, in Moho's order.
constexpr const char* kSummaryCategories[] = {
    "AIR",
    "LAND",
    "NAVAL",
    "ENGINEER",
    "ARTILLERY",
    "ANTIAIR",
    "TRANSPORTATION",
    "STRUCTURE",
    "FACTORY",
    "ENERGYPRODUCTION",
    "MASSPRODUCTION",
    "DEFENSE",
    "TECH1",
    "TECH2",
    "TECH3",
};

/// Moho's CArmyStats::ArmyXmlStatsNode (faf-re CArmyStats.cpp; Steam exe
/// 0x7136C0): the army's <Army> element, each line after `indent`. Its
/// units are the blueprints it has a Units_Active or Enemies_Killed count
/// for, each with those counts and its Units_Killed (its losses) summed over
/// the category its id names, the damage its units dealt and took, and the
/// blueprint's costs; then the built and killed counts over fixed
/// categories, and the economy's totals. ("built" is Units_Active: the
/// units alive now.) Moho lists the units by their blueprints' addresses;
/// the engine by id. Every string goes through xml_escape, unlike Moho's.
/// The damage lanes are Moho's SIM_DoDamagePoint's, which the engine
/// doesn't keep yet: 0.
void append_army_xml(std::string& xml, lua_State* L, const sim::ArmyBrain& brain,
                     std::string_view indent, StatsBlueprints& bps) {
    const BlueprintLanes* active = brain.blueprint_stats("Units_Active");
    const BlueprintLanes* lost = brain.blueprint_stats("Units_Killed");
    const BlueprintLanes* killed = brain.blueprint_stats("Enemies_Killed");
    const BlueprintLanes* dealt = brain.blueprint_stats("Units_TotalDamageDealt");
    const BlueprintLanes* received = brain.blueprint_stats("Units_TotalDamageReceive");
    for (const BlueprintLanes* lanes : {active, lost, killed, dealt, received}) {
        if (!lanes) continue;
        for (const auto& lane : *lanes) {
            if (!bps.contains(lane.first))
                bps.emplace(lane.first, read_stats_blueprint(L, lane.first));
        }
    }
    std::set<std::string> units;
    for (const BlueprintLanes* lanes : {active, killed}) {
        if (!lanes) continue;
        for (const auto& lane : *lanes) units.insert(lane.first);
    }

    xml += fmt::format("{}<Army index=\"{}\" name=\"{}\">\n", indent, brain.index(),
                       xml_escape(brain.nickname()));
    xml += fmt::format("{}    <UnitStats>\n", indent);
    for (const std::string& id : units) {
        const StatsBlueprint& bp = bps.at(id);
        xml += fmt::format(
            "{}      <Unit id=\"{}\" type=\"{}\" built=\"{}\" lost=\"{}\" killed=\"{}\" "
            "damagedealt=\"{:.2f}\" damagereceived=\"{:.2f}\" masscost=\"{:.2f}\" "
            "energycost=\"{:.2f}\" buildtime=\"{:.2f}\"/>\n",
            indent, xml_escape(id), xml_escape(bp.description), sum_category_int(active, bps, id),
            sum_category_int(lost, bps, id), sum_category_int(killed, bps, id),
            static_cast<double>(sum_category(dealt, bps, id)),
            static_cast<double>(sum_category(received, bps, id)), as_float(bp.cost.mass),
            as_float(bp.cost.energy), as_float(bp.cost.time));
    }
    xml += fmt::format("{}    </UnitStats>\n", indent);
    xml += fmt::format("{}    <SummaryStats>\n", indent);
    for (const char* category : kSummaryCategories) {
        xml += fmt::format("{}      <Category type=\"{}\" built=\"{}\" killed=\"{}\"/>\n", indent,
                           xml_escape(category), sum_category_int(active, bps, category),
                           sum_category_int(killed, bps, category));
    }
    xml += fmt::format("{}    </SummaryStats>\n", indent);
    xml += fmt::format("{}    <EconomyStats>\n", indent);
    for (const char* resource : {"Energy", "Mass"}) {
        const std::string suffix = std::string("_") + resource;
        xml += fmt::format(
            "{}      <{} produced=\"{:.2f}\" consumed=\"{:.2f}\" storage=\"{:.2f}\"/>\n", indent,
            xml_escape(resource), as_float(brain.get_stat("Economy_TotalProduced" + suffix)),
            as_float(brain.get_stat("Economy_TotalConsumed" + suffix)),
            as_float(brain.get_stat("Economy_MaxStorage" + suffix)));
    }
    xml += fmt::format("{}    </EconomyStats>\n", indent);
    xml += fmt::format("{}</Army>\n", indent);
}

/// The beat's army stats document if SubmitXMLArmyStats asked for one (the
/// request taken), else empty.
std::string take_army_stats(lua_State* sim_L, sim::SimState* sim) {
    if (!sim || !sim->take_xml_army_stats_request()) return {};
    return army_stats_xml(sim_L, *sim);
}

} // namespace

std::string army_stats_xml(lua_State* sim_L, const sim::SimState& sim) {
    std::string xml = "<?xml version=\"1.0\" ?>\n"
                      "<GameStats xmlns:xsi=\"http://www.w3.org/2001/XMLSchema-instance\" "
                      "xmlns:xsd=\"http://www.w3.org/2001/XMLSchema\">\n";
    StatsBlueprints bps;
    for (size_t i = 0; i < sim.army_count(); ++i) {
        if (const sim::ArmyBrain* brain = sim.army_at(i)) {
            append_army_xml(xml, sim_L, *brain, "  ", bps);
        }
    }
    xml += "</GameStats>\n";
    return xml;
}

int focus_army(lua_State* ui_L) {
    return registry_int(ui_L, "__osc_focus_army", 0);
}

const std::vector<UserArmyData>& user_armies(lua_State* ui_L) {
    UserArmies& held = user_armies_holder(ui_L);
    if (!held.delivered()) {
        const sim::SimState* sim = sim::get_sim(ui_L);
        held.armies.clear();
        if (sim && !sim->ticking_elsewhere()) {
            held.armies = *capture_armies(ui_L);
        }
    }
    return held.armies;
}

void request_debug_selection(lua_State* ui_L, const std::vector<sim::EntityId>& ids) {
    if (!ui_L) return;
    lua_pushstring(ui_L, kDebugSelectionKey);
    lua_newtable(ui_L);
    int i = 0;
    for (const sim::EntityId id : ids) {
        sim::push_entity_key(ui_L, id);
        lua_rawseti(ui_L, -2, ++i);
    }
    lua_rawset(ui_L, LUA_REGISTRYINDEX);
}

void set_focus_army(lua_State* sim_L, lua_State* ui_L, int army) {
    if (sim_L) set_registry_int(sim_L, "__osc_focus_army", army);
    if (ui_L) set_registry_int(ui_L, "__osc_focus_army", army);
}

SyncQueue::SyncQueue() = default;

SyncQueue::~SyncQueue() = default;

void SyncQueue::pack_sync_table(lua_State* sim_L, int sync_idx, SyncPacket& pkt) {
    if (sync_idx < 0) sync_idx = lua_gettop(sim_L) + sync_idx + 1;
    pack_seen_.clear();
    pack_scratch_.clear();
    pkt.focus_army_changed = read_focus_army_changed(sim_L, sync_idx);
    pkt.root = pack_lua_value(sim_L, sync_idx, 0, pkt, pack_seen_, pack_scratch_);
    pack_seen_.clear();
    pack_scratch_.clear();
}

void SyncQueue::unpack_sync_table(const SyncPacket& pkt, lua_State* ui_L) {
    if (unpack_refs_.size() < pkt.tables.size()) {
        unpack_refs_.resize(pkt.tables.size(), LUA_NOREF);
    }
    struct UnrefGuard {
        lua_State* L;
        std::vector<int>& refs;
        std::vector<u32>& used;
        ~UnrefGuard() {
            for (const u32 tid : used) {
                luaL_unref(L, LUA_REGISTRYINDEX, refs[tid]);
                refs[tid] = LUA_NOREF;
            }
            used.clear();
        }
    } guard{ui_L, unpack_refs_, unpack_used_refs_};

    unpack_lua_value(pkt, pkt.root, ui_L, unpack_refs_, unpack_used_refs_);
}

void SyncQueue::queue(lua_State* sim_L, lua_State* ui_L) {
    if (!sim_L) {
        return;
    }
    apply_ui_filter(sim_L, ui_L);

    SyncPacket pkt;
    if (!free_packets_.empty()) {
        pkt = std::move(free_packets_.back());
        free_packets_.pop_back();
        pkt.clear();
    }

    pkt.army_stats_tree = capture_army_stats(sim_L);
    pkt.armies = capture_armies(sim_L);

    push_sim_sync(sim_L);
    pack_sync_table(sim_L, -1, pkt);
    lua_pop(sim_L, 1);

    sim::SimState* sim = sim::get_sim(sim_L);
    if (sim) {
        pkt.paused_by = sim->paused_by();
        pkt.pause_timeouts = sim->pause_timeouts(static_cast<u32>(pkt.paused_by));
        pkt.print_lines = sim->take_print_lines();
        pkt.xml_army_stats = take_army_stats(sim_L, sim);
    }
    packets_.push_back(std::move(pkt));
    call_global(sim_L, "ResetSyncTable", 0);
}

void SyncQueue::prepare_threaded(lua_State* sim_L, lua_State* ui_L) {
    if (!sim_L || !ui_L) {
        return;
    }
    // Replay UI starts as observer. Transfer its current focus as well as the
    // request, while both states belong to the main thread, so the first beat
    // reports the same old focus as serial Sync.
    set_registry_int(sim_L, "__osc_focus_army", registry_int(ui_L, "__osc_focus_army", 0));
    int requested = 0;
    if (take_focus_request(ui_L, requested)) {
        ui_request_ = requested;
    }
    std::vector<sim::EntityId> selection;
    if (take_debug_selection(ui_L, selection)) {
        ui_selection_ = std::move(selection);
    }
    if (!user_armies_holder(ui_L).delivered()) {
        deliver_armies(ui_L, capture_armies(sim_L));
    }
}

void SyncQueue::apply_ui_filter(lua_State* sim_L, lua_State* ui_L) {
    apply_debug_selection(sim_L, ui_L, ui_selection_);
    apply_focus_request(sim_L, ui_L, ui_request_);
}

std::string SyncQueue::deliver(lua_State* sim_L, lua_State* ui_L) {
    if (!sim_L || !ui_L) {
        return {};
    }
    const bool queued = !packets_.empty();
    std::vector<std::string> print_lines;
    std::string army_stats;

    if (queued) {
        SyncPacket pkt = std::move(packets_.front());
        packets_.pop_front();
        print_lines = std::move(pkt.print_lines);
        army_stats = std::move(pkt.xml_army_stats);

        // A worker applies focus changes in the sim only. Publish the matching
        // UI focus with this beat's Sync, after the worker has been collected.
        if (pkt.focus_army_changed) {
            set_registry_int(ui_L, "__osc_focus_army", *pkt.focus_army_changed);
        }

        deliver_armies(ui_L, std::move(pkt.armies));

        // PreviousSync = Sync; Sync = unpacked beat's arena (with deferred __ArmyStats)
        lua_pushstring(ui_L, "PreviousSync");
        lua_pushstring(ui_L, "Sync");
        lua_rawget(ui_L, LUA_GLOBALSINDEX);
        lua_rawset(ui_L, LUA_GLOBALSINDEX);

        lua_pushstring(ui_L, "Sync");
        unpack_sync_table(pkt, ui_L);
        if (pkt.army_stats_tree) {
            attach_army_stats(ui_L, *pkt.army_stats_tree);
        }
        attach_pause(ui_L, pkt.paused_by, pkt.pause_timeouts);
        lua_rawset(ui_L, LUA_GLOBALSINDEX);

        constexpr size_t kMaxPooledPackets = 8;
        constexpr size_t kMaxRetainedBytes = 4u * 1024u * 1024u;
        pkt.clear();
        if (free_packets_.size() < kMaxPooledPackets &&
            pkt.strings.capacity() <= kMaxRetainedBytes) {
            free_packets_.push_back(std::move(pkt));
        }
    } else {
        if (sim::SimState* sim = sim::get_sim(sim_L)) {
            print_lines = sim->take_print_lines();
            army_stats = take_army_stats(sim_L, sim);
        }
        apply_ui_filter(sim_L, ui_L);
        const auto stats_snap = capture_army_stats(sim_L);
        deliver_armies(ui_L, capture_armies(sim_L));
        push_sim_sync(sim_L);

        if (const auto focus = read_focus_army_changed(sim_L, -1)) {
            set_registry_int(ui_L, "__osc_focus_army", *focus);
        }

        // PreviousSync = Sync; Sync = copy of the beat's (with deferred __ArmyStats)
        lua_pushstring(ui_L, "PreviousSync");
        lua_pushstring(ui_L, "Sync");
        lua_rawget(ui_L, LUA_GLOBALSINDEX);
        lua_rawset(ui_L, LUA_GLOBALSINDEX);

        lua_pushstring(ui_L, "Sync");
        copy_lua_value(sim_L, -1, ui_L);
        if (stats_snap) {
            attach_army_stats(ui_L, *stats_snap);
        }
        if (const sim::SimState* sim = sim::get_sim(sim_L)) {
            const i32 by = sim->paused_by();
            attach_pause(ui_L, by, sim->pause_timeouts(static_cast<u32>(by)));
        }
        lua_rawset(ui_L, LUA_GLOBALSINDEX);
        lua_pop(sim_L, 1);

        call_global(sim_L, "ResetSyncTable", 0);
    }

    call_global(ui_L, "OnSync", 0);
    for (const std::string& line : print_lines) {
        core::console_print(ui_L, line);
    }
    return army_stats;
}

void SyncQueue::clear() {
    packets_.clear();
    ui_request_.reset();
    ui_selection_.reset();
}

} // namespace osc::lua
