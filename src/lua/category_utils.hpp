#pragma once
#include "core/types.hpp"
#include "sim/category_set.hpp"

#include <memory>
#include <string>
#include <unordered_set>
#include <vector>

struct lua_State;

namespace osc::sim {
class BlueprintCategoryIndex;
}

namespace osc::lua {

/// A Lua category expression, compiled once for a query that tests many
/// units. The table at `cat_idx` may be a simple {__name="FOO"} or a
/// compound tree with {__op="union|intersection|difference", __left,
/// __right}; testing a unit then costs a few bit tests, not a walk over Lua
/// tables and a string hash per name.
///
/// Tables carrying `osc_category_mt` are cached per Lua global state by table
/// pointer; plain tables (e.g. unit-test literals without `osc_category_mt`)
/// bypass the cache.
class CategoryMatcher {
public:
    CategoryMatcher(lua_State* L, int cat_idx);

    /// A unit's or blueprint's categories (sim::Unit::category_bits).
    /// ALLUNITS holds unit blueprints alone: `unit` false for props/projectiles.
    bool matches(const sim::CategoryBits& cats, bool unit = true) const;

    /// A set of category names (a blueprint's, see
    /// sim::collect_blueprint_categories, or a projectile's). ALLUNITS holds
    /// unit blueprints alone: `unit` false for another's (a prop's).
    bool matches(const std::unordered_set<std::string>& cats, bool unit = true) const;

    /// Whether no entity blueprint (unit, prop, or projectile with non-empty
    /// categories, with projectiles implicitly holding ALLPROJECTILES) matches
    /// this category. Memoized per `(compiled matcher, index.version())`.
    bool is_empty_for_blueprints(const sim::BlueprintCategoryIndex& index) const;

    /// Compact bitset over `[0 .. index.unit_count())` of unit blueprints with
    /// non-empty categories matching this category. Memoized per
    /// `(compiled matcher, index.version())`.
    const std::vector<u64>& matching_unit_blueprints(const sim::BlueprintCategoryIndex& index,
                                                     size_t* out_count = nullptr) const;

    struct Compiled;

private:
    const Compiled* ptr_ = nullptr;
    std::shared_ptr<const Compiled> owned_;
};

/// Register `osc_category_mt` at `mt_idx` for `L`'s global Lua state and clear
/// its compiled matcher cache.
void register_category_metatable(lua_State* L, int mt_idx);

/// Evict any cached `CategoryMatcher` keyed by `table_ptr` in `L`'s global Lua
/// state (called when constructing a fresh `osc_category_mt` table).
void evict_cached_category_matcher(lua_State* L, const void* table_ptr);

/// Clear all cached compiled `CategoryMatcher` entries for `L`'s global Lua state.
void invalidate_category_matcher_cache(lua_State* L);

/// Returns true if the Lua value at `idx` is an EntityCategory userdata.
bool is_category_userdata(lua_State* L, int idx);

/// Returns true if the Lua value at `idx` is an EntityCategory userdata or a
/// legacy category expression table (e.g. unit-test `{__name = "LAND"}` literals).
bool is_category_arg(lua_State* L, int idx);

/// Check whether a unit's categories match a Lua category value (compiled
/// for this one test: in a loop over units, compile a CategoryMatcher once).
bool unit_matches_category(lua_State* L, int cat_idx,
                           const std::unordered_set<std::string>& unit_cats);
/// Check whether a set of category strings (see sim::collect_blueprint_categories)
/// matches a Lua category table.  Same logic as above but takes a raw set.
/// This overload is for blueprint-level queries where no C++ Unit exists.
bool categories_match(lua_State* L, int cat_idx,
                      const std::unordered_set<std::string>& cats);

} // namespace osc::lua
