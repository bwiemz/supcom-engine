#include <catch2/catch_test_macros.hpp>

#include "sim/category_expr.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <initializer_list>
#include <string>
#include <unordered_set>

using osc::sim::CategoryBits;
using osc::sim::CategoryExpr;
using osc::sim::CategoryIds;
using osc::sim::compile_category;
using osc::sim::parse_category_list;

namespace {

using Cats = std::unordered_set<std::string>;

/// A unit's category bits for these names (Unit::category_bits).
CategoryBits bits(std::initializer_list<const char*> names) {
    CategoryBits out;
    for (const char* name : names) out.set(CategoryIds::intern(name));
    return out;
}

struct LuaGuard {
    lua_State* L = lua_open();
    ~LuaGuard() { lua_close(L); }
};

CategoryExpr compiled(const char* source) {
    LuaGuard g;
    const std::string chunk = std::string("return ") + source;
    REQUIRE(luaL_loadbuffer(g.L, chunk.data(), chunk.size(), "cat") == 0);
    REQUIRE(lua_pcall(g.L, 0, 1, 0) == 0);
    const int top = lua_gettop(g.L);
    CategoryExpr e = compile_category(g.L, -1);
    CHECK(lua_gettop(g.L) == top); // stack balanced
    return e;
}

} // namespace

TEST_CASE("Blueprint category lists: commas are alternatives, spaces intersect", "[category]") {
    const CategoryExpr disallow = parse_category_list("UNTARGETABLE, HOVER");
    CHECK(disallow.matches({"UNTARGETABLE"}));
    CHECK(disallow.matches({"HOVER", "LAND"}));
    CHECK_FALSE(disallow.matches({"LAND", "MOBILE"}));

    const CategoryExpr missiles = parse_category_list("TACTICAL MISSILE");
    CHECK(missiles.matches({"TACTICAL", "MISSILE", "PROJECTILE"}));
    CHECK_FALSE(missiles.matches({"TACTICAL"}));
    CHECK_FALSE(missiles.matches({"MISSILE"}));

    const CategoryExpr naval = parse_category_list("UNTARGETABLE,LAND,STRUCTURE,NAVAL");
    CHECK(naval.matches({"NAVAL"}));
    CHECK(naval.matches({"STRUCTURE"}));
    CHECK_FALSE(naval.matches({"AIR"}));

    CHECK(parse_category_list("tactical,missile").matches({"MISSILE"})); // case ignored
    CHECK(parse_category_list("ALLUNITS").matches(Cats{}));
}

TEST_CASE("An empty category list matches nothing", "[category]") {
    CHECK(parse_category_list("").empty());
    CHECK(parse_category_list(" , ,").empty());
    CHECK_FALSE(CategoryExpr{}.matches({"LAND"}));
}

TEST_CASE("Lua categories compile to the same test", "[category]") {
    const CategoryExpr air_not_high = compiled(
        "{__op = 'difference', __left = {__name = 'AIR'}, __right = {__name = 'HIGHALTAIR'}}");
    CHECK(air_not_high.matches({"AIR", "MOBILE"}));
    CHECK_FALSE(air_not_high.matches({"AIR", "HIGHALTAIR"}));

    const CategoryExpr t3_mobile =
        compiled("{__op = 'intersection', __left = {__name = 'TECH3'}, "
                 "__right = {__op = 'union', __left = {__name = 'MOBILE'}, "
                 "__right = {__name = 'NAVAL'}}}");
    CHECK(t3_mobile.matches({"TECH3", "NAVAL"}));
    CHECK_FALSE(t3_mobile.matches({"TECH2", "MOBILE"}));

    CHECK(compiled("{__name = 'ALLUNITS'}").matches(Cats{}));
    CHECK(compiled("{}").empty());
    CHECK(compiled("{__op = 'xor', __left = {__name = 'A'}, __right = {__name = 'B'}}").empty());
    CHECK(compiled("'LAND'").empty());
}

TEST_CASE("A unit's category bits match as its category names do", "[category]") {
    const CategoryExpr naval = parse_category_list("UNTARGETABLE,LAND,STRUCTURE,NAVAL");
    CHECK(naval.matches(bits({"NAVAL"})));
    CHECK(naval.matches(bits({"MOBILE", "STRUCTURE"})));
    CHECK_FALSE(naval.matches(bits({"AIR"})));
    CHECK(parse_category_list("tactical,missile").matches(bits({"MISSILE"}))); // case ignored

    const CategoryExpr air_not_high = compiled(
        "{__op = 'difference', __left = {__name = 'AIR'}, __right = {__name = 'HIGHALTAIR'}}");
    CHECK(air_not_high.matches(bits({"AIR", "MOBILE"})));
    CHECK_FALSE(air_not_high.matches(bits({"AIR", "HIGHALTAIR"})));
    const CategoryExpr t3_mobile =
        compiled("{__op = 'intersection', __left = {__name = 'TECH3'}, "
                 "__right = {__op = 'union', __left = {__name = 'MOBILE'}, "
                 "__right = {__name = 'NAVAL'}}}");
    CHECK(t3_mobile.matches(bits({"TECH3", "NAVAL"})));
    CHECK_FALSE(t3_mobile.matches(bits({"TECH2", "MOBILE"})));

    CHECK(parse_category_list("ALLUNITS").matches(CategoryBits{}));
    CHECK_FALSE(CategoryExpr{}.matches(bits({"LAND"})));
    // A name no unit has had yet still matches only a unit that has it.
    CHECK_FALSE(parse_category_list("NOBODYHASTHIS").matches(bits({"LAND"})));
    CHECK(parse_category_list("NOBODYHASTHIS2").matches(bits({"NOBODYHASTHIS2"})));
}

namespace {

CategoryExpr joined(CategoryExpr::Op op, int first, int count) {
    CategoryExpr all = CategoryExpr::name("MANY" + std::to_string(first));
    for (int i = 1; i < count; ++i)
        all = CategoryExpr::combine(op, std::move(all),
                                    CategoryExpr::name("MANY" + std::to_string(first + i)));
    return all;
}

/// `category` through the userdata scripts hold it in.
CategoryExpr through_lua(const CategoryExpr& category) {
    LuaGuard g;
    lua_newtable(g.L); // the categories' metatable, which says what one is
    lua_pushstring(g.L, "osc_category_mt");
    lua_pushvalue(g.L, -2);
    lua_rawset(g.L, LUA_REGISTRYINDEX);
    osc::sim::push_category_userdata(g.L, category);
    return compile_category(g.L, -1);
}

} // namespace

TEST_CASE("A category of any number of names matches each of them", "[category]") {
    using Op = CategoryExpr::Op;
    for (const int count : {2, 33, 34, 60, 65, 1000}) {
        CAPTURE(count);
        const CategoryExpr any = through_lua(joined(Op::Union, 0, count));
        int held = 0;
        for (int i = 0; i < count; ++i) {
            const std::string name = "MANY" + std::to_string(i);
            held += any.matches(bits({name.c_str()})) && any.matches(Cats{name}) ? 1 : 0;
        }
        CHECK(held == count);
        CHECK_FALSE(any.matches(bits({"LAND"})));
        CHECK_FALSE(any.matches(Cats{"LAND"}));

        // All of them, and all but one
        const CategoryExpr all = through_lua(joined(Op::Intersection, 0, count));
        CategoryBits unit;
        for (int i = 1; i < count; ++i) unit.set(CategoryIds::intern("MANY" + std::to_string(i)));
        CHECK_FALSE(all.matches(unit));
        unit.set(CategoryIds::intern("MANY0"));
        CHECK(all.matches(unit));
    }
}

TEST_CASE("A category nests to any depth, on either side", "[category]") {
    using Op = CategoryExpr::Op;
    // IN - (IN - (IN - ... LAND)), and ((LAND - IN) + LAND) - IN ...
    CategoryExpr right = CategoryExpr::name("LAND");
    CategoryExpr left = CategoryExpr::name("LAND");
    for (int i = 0; i < 200; ++i) {
        right = CategoryExpr::combine(Op::Difference, CategoryExpr::name("IN"), std::move(right));
        left = CategoryExpr::combine(i % 2 == 0 ? Op::Difference : Op::Union, std::move(left),
                                     CategoryExpr::name(i % 2 == 0 ? "IN" : "LAND"));
    }
    right = through_lua(right);
    left = through_lua(left);
    CHECK(right.matches(bits({"IN", "LAND"}))); // an even number of takings away
    CHECK_FALSE(right.matches(bits({"IN"})));
    CHECK_FALSE(right.matches(bits({"LAND"})));
    CHECK(left.matches(bits({"LAND"})));
    CHECK(left.matches(bits({"IN", "LAND"}))); // LAND joined last
    CHECK_FALSE(left.matches(bits({"IN"})));
}

TEST_CASE("Combining with a category that matches nothing keeps the rest", "[category]") {
    using Op = CategoryExpr::Op;
    const CategoryExpr land = CategoryExpr::name("LAND");
    const auto with = [&](Op op, const CategoryExpr& a, const CategoryExpr& b) {
        return through_lua(CategoryExpr::combine(op, a, b)).matches(bits({"LAND"}));
    };
    CHECK(with(Op::Union, land, {}));
    CHECK(with(Op::Union, {}, land));
    CHECK_FALSE(with(Op::Intersection, land, {}));
    CHECK_FALSE(with(Op::Intersection, {}, land));
    CHECK(with(Op::Difference, land, {}));
    CHECK_FALSE(with(Op::Difference, {}, land));
    CHECK(through_lua({}).empty());
}

TEST_CASE("Terms that aren't one category are refused", "[category]") {
    using Op = CategoryExpr::Op;
    using Term = CategoryExpr::Term;
    const Term land{Op::Name, CategoryIds::intern("LAND"), "LAND"};
    CHECK(CategoryExpr::from_terms({land}));
    CHECK(CategoryExpr::from_terms({land, land, Term{Op::Union, 0, {}}}));
    CHECK_FALSE(CategoryExpr::from_terms({}));
    CHECK_FALSE(CategoryExpr::from_terms({land, land}));
    CHECK_FALSE(CategoryExpr::from_terms({land, Term{Op::Union, 0, {}}}));
    CHECK_FALSE(CategoryExpr::from_terms({Term{Op::Union, 0, {}}, land, land}));
}
