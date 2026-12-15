// Compiled category matching (M224a) answers exactly as the tree walk it
// replaced: the old walk is kept here as the reference, and random
// expressions over random category sets must agree on every one.

#include <catch2/catch_test_macros.hpp>

#include "lua/category_utils.hpp"
#include "lua/lua_state.hpp"
#include "lua/sim_bindings.hpp"
#include "sim/category_set.hpp"
#include "sim/manipulator.hpp"
#include "sim/sim_random.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"

extern "C" {
#include <lua.h>
}

#include <array>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <vector>

namespace {

struct LuaGuard {
    lua_State* L = lua_open();
    ~LuaGuard() { lua_close(L); }
};

/// The walk the matcher replaced, as it was.
bool reference_match(lua_State* L, int cat_idx, const std::unordered_set<std::string>& cats,
                     int depth) {
    if (depth > 16) return false;
    if (cat_idx < 0) cat_idx = lua_gettop(L) + cat_idx + 1;
    if (!lua_istable(L, cat_idx)) return false;
    lua_pushstring(L, "__name");
    lua_rawget(L, cat_idx);
    if (lua_isstring(L, -1)) {
        std::string name = lua_tostring(L, -1);
        lua_pop(L, 1);
        if (name == "ALLUNITS") return cats.count("ALLPROJECTILES") == 0;
        return cats.count(name) > 0;
    }
    lua_pop(L, 1);
    lua_pushstring(L, "__op");
    lua_rawget(L, cat_idx);
    if (!lua_isstring(L, -1)) {
        lua_pop(L, 1);
        return false;
    }
    std::string op = lua_tostring(L, -1);
    lua_pop(L, 1);
    lua_pushstring(L, "__left");
    lua_rawget(L, cat_idx);
    const int left_idx = lua_gettop(L);
    lua_pushstring(L, "__right");
    lua_rawget(L, cat_idx);
    const int right_idx = lua_gettop(L);
    bool result = false;
    if (op == "union") {
        result = reference_match(L, left_idx, cats, depth + 1) ||
                 reference_match(L, right_idx, cats, depth + 1);
    } else if (op == "intersection") {
        result = reference_match(L, left_idx, cats, depth + 1) &&
                 reference_match(L, right_idx, cats, depth + 1);
    } else if (op == "difference") {
        result = reference_match(L, left_idx, cats, depth + 1) &&
                 !reference_match(L, right_idx, cats, depth + 1);
    }
    lua_pop(L, 2);
    return result;
}

constexpr std::array<std::string_view, 7> kNames = {
    "LAND", "AIR", "TECH2", "MOBILE", "ALLUNITS", "ALLPROJECTILES", "NEVER_SEEN_M224A"};

void push_name(lua_State* L, std::string_view name) {
    lua_newtable(L);
    lua_pushstring(L, "__name");
    lua_pushlstring(L, name.data(), name.size());
    lua_rawset(L, -3);
}

/// Push a random category expression, as FA's category operators build them
/// (`*` intersection, `+` union, `-` difference), with the odd malformed
/// node: an unknown operator, a missing or non-table operand, a number.
void push_random(lua_State* L, osc::sim::SimRandom& rng, int depth) {
    const auto pick = [&] { return static_cast<int>(rng.next_int(0, 99)); };
    const int roll = pick();
    if (depth >= 5 || roll < 35) {
        push_name(L, kNames[static_cast<size_t>(pick()) % kNames.size()]);
        return;
    }
    if (roll < 38) { // a numeric name: lua_isstring accepts it
        lua_newtable(L);
        lua_pushstring(L, "__name");
        lua_pushnumber(L, 7);
        lua_rawset(L, -3);
        return;
    }
    if (roll < 40) {
        lua_pushnumber(L, 3); // not a table
        return;
    }
    static const char* kOps[] = {"union", "intersection", "difference", "xor"};
    lua_newtable(L);
    lua_pushstring(L, "__op");
    lua_pushstring(L, kOps[roll < 42 ? 3 : pick() % 3]);
    lua_rawset(L, -3);
    lua_pushstring(L, "__left");
    push_random(L, rng, depth + 1);
    lua_rawset(L, -3);
    if (roll != 50) { // a missing right operand now and then
        lua_pushstring(L, "__right");
        push_random(L, rng, depth + 1);
        lua_rawset(L, -3);
    }
}

} // namespace

TEST_CASE("Compiled category matching answers as the tree walk did", "[category]") {
    LuaGuard g;
    lua_State* L = g.L;
    // Some names have ids (some unit had them), one never has.
    for (const auto& name : kNames)
        if (name != "NEVER_SEEN_M224A") osc::sim::CategoryIds::intern(name);

    osc::sim::SimRandom rng(20260925);
    int matched = 0;
    int compared = 0;
    for (int expr = 0; expr < 400; ++expr) {
        const int top = lua_gettop(L);
        push_random(L, rng, 0);
        const osc::lua::CategoryMatcher matcher(L, -1);
        REQUIRE(lua_gettop(L) == top + 1); // compiling leaves the stack as it was
        for (int set = 0; set < 32; ++set) {
            std::unordered_set<std::string> cats;
            osc::sim::CategoryBits bits;
            for (const auto& name : kNames) {
                if (name == "ALLUNITS" || name == "NEVER_SEEN_M224A") continue;
                if (rng.next_int(0, 1) != 0) {
                    cats.emplace(name);
                    bits.set(osc::sim::CategoryIds::intern(name));
                }
            }
            const bool expected = reference_match(L, -1, cats, 0);
            INFO("expression " << expr << ", set " << set);
            REQUIRE(matcher.matches(cats) == expected);
            REQUIRE(matcher.matches(bits) == expected);
            ++compared;
            if (expected) ++matched;
        }
        lua_settop(L, top);
    }
    // The expressions match some sets and not others.
    CHECK(matched > compared / 10);
    CHECK(matched < compared * 9 / 10);
}

TEST_CASE("Category matching stops at 16 levels, as the tree walk did", "[category]") {
    LuaGuard g;
    lua_State* L = g.L;
    osc::sim::CategoryIds::intern("LAND");
    const std::unordered_set<std::string> cats = {"LAND"};
    osc::sim::CategoryBits bits;
    bits.set(osc::sim::CategoryIds::intern("LAND"));
    for (int levels : {15, 16, 17, 20}) {
        // LAND * LAND * ... * LAND, `levels` intersections deep
        push_name(L, "LAND");
        for (int i = 0; i < levels; ++i) {
            lua_newtable(L);
            lua_pushstring(L, "__op");
            lua_pushstring(L, "intersection");
            lua_rawset(L, -3);
            lua_pushstring(L, "__left");
            lua_pushvalue(L, -3);
            lua_rawset(L, -3);
            lua_pushstring(L, "__right");
            push_name(L, "LAND");
            lua_rawset(L, -3);
            lua_remove(L, -2);
        }
        const bool expected = reference_match(L, -1, cats, 0);
        const osc::lua::CategoryMatcher matcher(L, -1);
        INFO(levels << " levels");
        CHECK(matcher.matches(cats) == expected);
        CHECK(matcher.matches(bits) == expected);
        CHECK(expected == (levels <= 16));
        lua_pop(L, 1);
    }
}

TEST_CASE("Category ids are stable, and bits hold only what was set", "[category]") {
    const auto a = osc::sim::CategoryIds::intern("M224A_FIRST");
    CHECK(osc::sim::CategoryIds::intern("M224A_FIRST") == a);
    CHECK(osc::sim::CategoryIds::find("M224A_FIRST") == a);
    CHECK_FALSE(osc::sim::CategoryIds::find("M224A_NOBODY").has_value());
    osc::sim::CategoryBits bits;
    bits.set(200);
    CHECK(bits.test(200));
    CHECK_FALSE(bits.test(199));
    CHECK_FALSE(bits.test(5000)); // past its words
}

TEST_CASE("A unit's category bits follow its categories", "[category]") {
    LuaGuard g;
    lua_State* L = g.L;
    osc::sim::Unit unit;
    unit.add_category("M224A_TANK");
    unit.add_category("LAND");
    push_name(L, "M224A_TANK");
    const osc::lua::CategoryMatcher tank(L, -1);
    push_name(L, "AIR");
    const osc::lua::CategoryMatcher air(L, -1);
    lua_pop(L, 2);
    CHECK(tank.matches(unit.category_bits()));
    CHECK(tank.matches(unit.categories()));
    CHECK_FALSE(air.matches(unit.category_bits()));
}

TEST_CASE("An interned category name tests a unit as its name does", "[category]") {
    osc::sim::Unit unit;
    unit.add_category("LAND");
    unit.add_category("TECH2");
    for (const char* name : {"LAND", "TECH2", "AIR", "NEVER_SEEN_CATEGORY_M224F"}) {
        const osc::sim::CategoryName interned{name};
        CHECK(unit.has_category(interned) == unit.has_category(std::string(name)));
    }
    CHECK(unit.has_category(osc::sim::CategoryName{"LAND"}));
    CHECK_FALSE(unit.has_category(osc::sim::CategoryName{"AIR"}));
}

TEST_CASE("ALLUNITS holds unit blueprints alone", "[category]") {
    LuaGuard g;
    lua_State* L = g.L;
    const auto simple = [&](const char* name) {
        lua_newtable(L);
        lua_pushstring(L, "__name");
        lua_pushstring(L, name);
        lua_rawset(L, -3);
    };
    // categories.ALLUNITS - categories.STRUCTURE
    lua_newtable(L);
    lua_pushstring(L, "__op");
    lua_pushstring(L, "difference");
    lua_rawset(L, -3);
    lua_pushstring(L, "__left");
    simple("ALLUNITS");
    lua_rawset(L, -3);
    lua_pushstring(L, "__right");
    simple("STRUCTURE");
    lua_rawset(L, -3);
    const osc::lua::CategoryMatcher mobile_units(L, -1);
    simple("RECLAIMABLE");
    const osc::lua::CategoryMatcher reclaimable(L, -1);

    const std::unordered_set<std::string> tank = {"LAND", "MOBILE", "RECLAIMABLE"};
    const std::unordered_set<std::string> tree = {"RECLAIMABLE", "OBSTRUCTSBUILDING"};
    const std::unordered_set<std::string> shell = {"ALLPROJECTILES"};
    CHECK(mobile_units.matches(tank));
    CHECK_FALSE(mobile_units.matches(tree, false)); // a prop's blueprint
    CHECK_FALSE(mobile_units.matches(shell));
    // Its other categories still count
    CHECK(reclaimable.matches(tree, false));
}

TEST_CASE("CategoryIds thread-local read cache observes cross-thread interning", "[category]") {
    constexpr int kCount = 64;
    std::vector<osc::u32> writer_ids(kCount, 0);
    std::thread writer([&] {
        for (int i = 0; i < kCount; ++i) {
            writer_ids[static_cast<size_t>(i)] =
                osc::sim::CategoryIds::intern("W3_THREAD_CAT_" + std::to_string(i));
        }
    });
    writer.join();

    CHECK(osc::sim::CategoryIds::count() >= static_cast<osc::u32>(kCount));
    for (int i = 0; i < kCount; ++i) {
        const std::string name = "W3_THREAD_CAT_" + std::to_string(i);
        const auto found = osc::sim::CategoryIds::find(name);
        REQUIRE(found.has_value());
        CHECK(*found == writer_ids[static_cast<size_t>(i)]);
        CHECK(osc::sim::CategoryIds::intern(name) == *found);
    }
    CHECK_FALSE(osc::sim::CategoryIds::find("W3_NEVER_INTERNED_CAT").has_value());
}

TEST_CASE("Cached CategoryMatcher updates on late intern, handles invalidation, and bypasses "
          "plain tables",
          "[category]") {
    osc::lua::LuaState state;
    osc::sim::SimState sim(state.raw(), nullptr);
    osc::lua::register_sim_bindings(state, sim);
    lua_State* L = state.raw();

    // 1. Cached osc_category_mt expression compiled before its name is interned.
    REQUIRE(state.do_string("cat_late = categories.W3_LATE_INTERN_CAT + categories.LAND").ok());
    lua_getglobal(L, "cat_late");
    const int cat_idx = lua_gettop(L);
    {
        const osc::lua::CategoryMatcher m1(L, cat_idx);
        osc::sim::CategoryBits empty_bits;
        CHECK_FALSE(m1.matches(empty_bits));
    }
    const osc::u32 late_id = osc::sim::CategoryIds::intern("W3_LATE_INTERN_CAT");
    osc::sim::CategoryBits late_bits;
    late_bits.set(late_id);
    {
        const osc::lua::CategoryMatcher m2(L, cat_idx); // cache hit with late-intern refresh
        CHECK(m2.matches(late_bits));
    }
    osc::lua::invalidate_category_matcher_cache(L);
    {
        const osc::lua::CategoryMatcher m3(L, cat_idx); // recompiled cleanly after invalidation
        CHECK(m3.matches(late_bits));
    }
    lua_pop(L, 1);

    // 2. Plain table without osc_category_mt bypasses cache and reflects in-place mutations.
    REQUIRE(state.do_string("plain_cat = { __name = 'LAND' }").ok());
    lua_getglobal(L, "plain_cat");
    osc::sim::CategoryBits land_bits;
    land_bits.set(osc::sim::CategoryIds::intern("LAND"));
    osc::sim::CategoryBits air_bits;
    air_bits.set(osc::sim::CategoryIds::intern("AIR"));
    CHECK(osc::lua::CategoryMatcher(L, -1).matches(land_bits));
    CHECK_FALSE(osc::lua::CategoryMatcher(L, -1).matches(air_bits));

    REQUIRE(state.do_string("plain_cat.__name = 'AIR'").ok());
    CHECK_FALSE(osc::lua::CategoryMatcher(L, -1).matches(land_bits));
    CHECK(osc::lua::CategoryMatcher(L, -1).matches(air_bits));
    lua_pop(L, 1);
}

TEST_CASE("A category matcher outlives its entry in the cache", "[category]") {
    osc::lua::LuaState state;
    osc::sim::SimState sim(state.raw(), nullptr);
    osc::lua::register_sim_bindings(state, sim);
    lua_State* L = state.raw();
    constexpr int kOthers = 5000;
    REQUIRE(state
                .do_string("held = categories.LAND others = {} for i = 1, " +
                           std::to_string(kOthers) +
                           " do others[i] = categories['OUTLIVED_' .. i] end")
                .ok());
    osc::sim::CategoryBits land;
    land.set(osc::sim::CategoryIds::intern("LAND"));
    lua_getglobal(L, "others");
    lua_getglobal(L, "held");
    const osc::lua::CategoryMatcher held(L, -1);
    REQUIRE(held.matches(land));

    SECTION("when another matcher overflows the cache") {
        for (int i = 1; i <= kOthers; ++i) {
            lua_rawgeti(L, -2, i);
            const osc::lua::CategoryMatcher other(L, -1);
            lua_pop(L, 1);
            REQUIRE(held.matches(land));
            REQUIRE_FALSE(other.matches(land));
        }
    }
    SECTION("when the cache is invalidated") {
        osc::lua::invalidate_category_matcher_cache(L);
        CHECK(held.matches(land));
    }
    SECTION("when its entry is evicted") {
        osc::lua::evict_cached_category_matcher(L, lua_topointer(L, -1));
        CHECK(held.matches(land));
    }
    lua_pop(L, 2);
}
