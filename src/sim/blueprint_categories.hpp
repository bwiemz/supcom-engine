#pragma once

#include "core/types.hpp"
#include "sim/category_set.hpp"

#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

struct lua_State;

namespace osc::blueprints {
class BlueprintStore;
}

namespace osc::sim {

/// Add the category names of the blueprint table at `bp_index` to `out`.
///
/// FAF's blueprint loader precomputes `CategoriesHash` ({NAME = true}); retail
/// FA's does not, and the engine reads the plain `Categories` list
/// ({'NAME', ...}). Both are read and unioned, so either data set works and
/// any derived hash-only entries are kept. Non-string entries are ignored.
/// The blueprint's own id (its BlueprintId) is one of its categories too, as
/// Moho registers every entity blueprint's (faf-re Sim.cpp,
/// RegisterBlueprintCategoryMembership): scripts test `categories.uel0201`.
/// The Lua stack is left balanced.
void collect_blueprint_categories(lua_State* L, int bp_index,
                                  std::unordered_set<std::string>& out);

/// Same category extraction as `collect_blueprint_categories`, interned directly
/// into `CategoryBits` with zero string/hash-set allocations. Returns true if at
/// least one category was added. The Lua stack is left balanced.
bool collect_blueprint_category_bits(lua_State* L, int bp_index, CategoryBits& out);

/// Transparent ASCII case-insensitive hash for blueprint IDs.
struct BlueprintIdHash {
    using is_transparent = void;
    size_t operator()(std::string_view id) const noexcept {
        size_t h = 14695981039346656037ull;
        for (const char ch : id) {
            auto c = static_cast<unsigned char>(ch);
            if (c >= 'A' && c <= 'Z') c = static_cast<unsigned char>(c + ('a' - 'A'));
            h ^= c;
            h *= 1099511628211ull;
        }
        return h;
    }
};

/// Transparent ASCII case-insensitive equality for blueprint IDs.
struct BlueprintIdEq {
    using is_transparent = void;
    bool operator()(std::string_view a, std::string_view b) const noexcept {
        if (a.size() != b.size()) return false;
        for (size_t i = 0; i < a.size(); ++i) {
            auto ca = static_cast<unsigned char>(a[i]);
            auto cb = static_cast<unsigned char>(b[i]);
            if (ca >= 'A' && ca <= 'Z') ca = static_cast<unsigned char>(ca + ('a' - 'A'));
            if (cb >= 'A' && cb <= 'Z') cb = static_cast<unsigned char>(cb + ('a' - 'A'));
            if (ca != cb) return false;
        }
        return true;
    }
};

struct BlueprintCategoryEntry {
    std::string id; // lowercase BlueprintStore key
    CategoryBits bits;
    int lua_ref = -1;
    u16 bp_bit_index = 0;
    bool is_unit = false;
    bool is_projectile = false;
    bool has_categories = false;
};

struct BlueprintBuildRule {
    std::string exact_id;
    std::vector<u32> cat_ids;
    bool valid_tokens = false;
};

struct BlueprintBuildInfo {
    std::vector<BlueprintBuildRule> rules;
    bool is_mobile = false;
    bool builds = false;
};

/// Precomputed per-BlueprintStore category bitsets and dense `u16 bp_bit_index`
/// table (units first in exact `store->get_all(Unit)` order, then props, then
/// projectiles). Avoids walking Lua blueprint tables and allocating string sets
/// on every category query.
class BlueprintCategoryIndex {
public:
    u64 version() const noexcept { return version_; }
    size_t unit_count() const noexcept { return unit_count_; }
    const std::vector<BlueprintCategoryEntry>& entries() const noexcept { return entries_; }

    /// Case-insensitive lookup by blueprint ID (zero-allocation).
    const BlueprintCategoryEntry* find(std::string_view id) const noexcept {
        const auto it = id_to_index_.find(id);
        return it != id_to_index_.end() ? &entries_[it->second] : nullptr;
    }

    const BlueprintBuildInfo* build_info(u16 bp_bit_index) const noexcept {
        return bp_bit_index < build_info_.size() ? &build_info_[bp_bit_index] : nullptr;
    }

    bool build_info_ready() const noexcept { return build_info_ready_; }

private:
    friend class BlueprintCategoryCache;
    u64 version_ = 0;
    size_t unit_count_ = 0;
    std::vector<BlueprintCategoryEntry> entries_;
    std::unordered_map<std::string, u16, BlueprintIdHash, BlueprintIdEq> id_to_index_;
    mutable std::vector<BlueprintBuildInfo> build_info_;
    mutable bool build_info_ready_ = false;
};

/// Return the up-to-date precomputed `BlueprintCategoryIndex` for `(L, store)`,
/// rebuilding lazily if the store or Lua state changed. Returns nullptr if `store`
/// is null.
const BlueprintCategoryIndex* get_blueprint_category_index(lua_State* L,
                                                           const blueprints::BlueprintStore* store);

/// Clear cached blueprint category data for `L`'s global Lua state.
void invalidate_blueprint_category_index(lua_State* L);

/// Whether a unit of blueprint `builder_bp` can build `target_bp`: an entry
/// of its Economy.BuildableCategory (a list, or one string) names the
/// blueprint, or all of the entry's tokens are among the target's
/// categories (unit:CanBuild; M206h's factory assist). Reads the blueprints;
/// the Lua stack is left balanced.
bool blueprint_can_build(lua_State* L, const std::string& builder_bp, const std::string& target_bp);

/// Platoon-template check (CAiBrain:CanBuildPlatoon): whether `target_bp` has
/// non-empty categories and at least one Economy.BuildableCategory entry of
/// `builder_bp` has all its whitespace-separated tokens in `target_bp`'s categories.
bool blueprint_matches_buildable_category(lua_State* L, std::string_view builder_bp,
                                          std::string_view target_bp);

/// Whether the blueprint `id` makes a unit that moves (Moho's IsMobile: a
/// Physics.MotionType other than RULEUMT_None).
bool blueprint_is_mobile(lua_State* L, const std::string& id);

bool blueprint_builds(lua_State* L, const std::string& id);

} // namespace osc::sim
