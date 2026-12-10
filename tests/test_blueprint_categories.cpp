#include <catch2/catch_test_macros.hpp>

#include "blueprints/blueprint_store.hpp"
#include "sim/blueprint_categories.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <string>
#include <unordered_set>

namespace {

struct LuaGuard {
    lua_State* L = lua_open();
    ~LuaGuard() { lua_close(L); }
};

std::unordered_set<std::string> categories_of(const char* bp_source) {
    LuaGuard g;
    const std::string chunk = std::string("return ") + bp_source;
    REQUIRE(luaL_loadbuffer(g.L, chunk.data(), chunk.size(), "bp") == 0);
    REQUIRE(lua_pcall(g.L, 0, 1, 0) == 0);
    const int top = lua_gettop(g.L);
    std::unordered_set<std::string> out;
    osc::sim::collect_blueprint_categories(g.L, top, out);
    CHECK(lua_gettop(g.L) == top); // stack balanced
    return out;
}

} // namespace

TEST_CASE("retail blueprints: categories come from the Categories list",
          "[categories]") {
    // Retail Blueprints.lua never builds CategoriesHash; the engine reads the
    // plain list itself.
    auto cats = categories_of("{ Categories = { 'COMMAND', 'LAND', 'UEF' } }");
    CHECK(cats == std::unordered_set<std::string>{"COMMAND", "LAND", "UEF"});
}

TEST_CASE("FAF blueprints: CategoriesHash keys are used", "[categories]") {
    auto cats = categories_of("{ CategoriesHash = { COMMAND = true, LAND = true } }");
    CHECK(cats == std::unordered_set<std::string>{"COMMAND", "LAND"});
}

TEST_CASE("both forms present: union, so derived hash entries survive",
          "[categories]") {
    auto cats = categories_of(
        "{ Categories = { 'COMMAND' }, CategoriesHash = { COMMAND = true, TECH1 = true } }");
    CHECK(cats == std::unordered_set<std::string>{"COMMAND", "TECH1"});
}

TEST_CASE("missing or malformed category data yields nothing", "[categories]") {
    CHECK(categories_of("{}").empty());
    CHECK(categories_of("{ Categories = 'COMMAND' }").empty());
    CHECK(categories_of("{ Categories = { 1, true, 'LAND' } }") ==
          std::unordered_set<std::string>{"LAND"});
}

TEST_CASE("the blueprint's own id is one of its categories", "[categories]") {
    // Moho's RegisterBlueprintCategoryMembership adds mBlueprintId to every
    // entity blueprint's categories (units' short id, projectiles' path).
    CHECK(categories_of("{ BlueprintId = 'uel0201', Categories = { 'LAND' } }") ==
          std::unordered_set<std::string>{"LAND", "uel0201"});
    CHECK(categories_of("{ BlueprintId = 7, Categories = { 'LAND' } }") ==
          std::unordered_set<std::string>{"LAND"});
}

TEST_CASE("BlueprintCategoryIndex stays cached when rebind leaves unregistered blueprints",
          "[categories]") {
    LuaGuard g;
    osc::blueprints::BlueprintStore store{g.L};

    const auto reg = [&](const char* src) {
        const std::string chunk = std::string("return ") + src;
        REQUIRE(luaL_loadbuffer(g.L, chunk.data(), chunk.size(), "bp") == 0);
        REQUIRE(lua_pcall(g.L, 0, 1, 0) == 0);
        store.register_blueprint(g.L, osc::blueprints::BlueprintType::Unit, lua_gettop(g.L));
        lua_pop(g.L, 1);
    };

    // Simulate lobby -> modded match reload: old front-end blueprint stays in store
    // with lua_ref == -1 after rebind, while only modded/active blueprints re-register.
    reg("{ BlueprintId = 'stale_lobby_unit', Categories = { 'LAND' } }");
    reg("{ BlueprintId = 'uel0201', Categories = { 'LAND', 'TECH1' } }");
    store.rebind(g.L);
    reg("{ BlueprintId = 'uel0201', Categories = { 'LAND', 'TECH1' } }");
    REQUIRE(store.total_count() == 2);
    REQUIRE(store.registered_count() == 1);

    const auto* first = osc::sim::get_blueprint_category_index(g.L, &store);
    REQUIRE(first != nullptr);
    const osc::u64 v1 = first->version();
    CHECK(first->find("uel0201") != nullptr);
    CHECK(first->find("stale_lobby_unit") == nullptr);

    // Repeated lookups must hit the cache rather than rebuilding every call.
    const auto* second = osc::sim::get_blueprint_category_index(g.L, &store);
    REQUIRE(second == first);
    CHECK(second->version() == v1);

    // Registering a new blueprint bumps the store epoch and refreshes the cache.
    reg("{ BlueprintId = 'uel0202', Categories = { 'LAND', 'TECH2' } }");
    const auto* third = osc::sim::get_blueprint_category_index(g.L, &store);
    REQUIRE(third != nullptr);
    CHECK(third->version() > v1);
    CHECK(third->find("uel0202") != nullptr);

    osc::sim::invalidate_blueprint_category_index(g.L);
}
