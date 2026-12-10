#pragma once

#include "core/types.hpp"
#include "sim/category_set.hpp"

#include <memory>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

struct lua_State;

namespace osc::sim {

/// An entity category expression, compiled so the sim can test units
/// against it without Lua: a name, ALLUNITS, or a union, intersection or
/// difference of two expressions. An empty expression matches nothing.
/// ALLUNITS matches every set but a projectile's (which holds
/// ALLPROJECTILES).
///
/// Moho copies categories when a script hands them over (FAF's
/// SetWeaponPriorities reuses and clears its table right after calling
/// SetTargetingPriorities), so compiling at that moment matches it.
class CategoryExpr {
    friend struct StateIO; // snapshots (state_io.hpp)
public:
    enum class Op : unsigned char { None, All, Name, Union, Intersection, Difference };

    CategoryExpr() = default;
    static CategoryExpr all();
    static CategoryExpr name(std::string category);
    static CategoryExpr combine(Op op, CategoryExpr left, CategoryExpr right);

    bool empty() const { return op_ == Op::None; }
    bool matches(const std::unordered_set<std::string>& categories) const;
    /// The same test against a unit's categories as ids (Unit::category_bits): a bit test per
    /// name rather than a string hash, for the hot paths (a weapon's target priorities).
    bool matches(const CategoryBits& categories) const;

    Op op() const { return op_; }
    /// A Name's category
    const std::string& category_name() const { return name_; }
    /// A set operation's two operands
    const std::vector<CategoryExpr>& operands() const { return operands_; }

private:
    Op op_ = Op::None;
    std::string name_;
    u32 id_ = 0; ///< a Name's category, interned (CategoryIds): kept with name_
    std::vector<CategoryExpr> operands_; // two, for the set operations
};

/// Pure-POD header at the start of an EntityCategory Lua full userdata.
/// Immediately followed inline by `payload_size` bytes of self-contained prefix
/// bytecode encoding the `CategoryExpr` tree (zero heap pointers, zero __gc,
/// 100% bitwise-copyable across Lua state snapshots and processes).
/// Making EntityCategory a real userdata (instead of a table) matches Moho's
/// `type(categories.LAND) == 'userdata'` contract required by FAF's
/// `ScenarioFramework.AddRestriction`, `Game.AddRestriction`, and `table.deepcopy`.
struct CategoryUserdataHeader {
    static constexpr u32 kMagic = 0x4F534343u; // "OSCC"
    u32 magic = kMagic;
    u32 payload_size = 0;

    const u8* payload() const { return reinterpret_cast<const u8*>(this + 1); }
};

/// Returns the `CategoryUserdataHeader*` at `index` if it is an EntityCategory
/// userdata, or `nullptr` otherwise. Safe for any Lua value type; leaves the
/// Lua stack unchanged.
const CategoryUserdataHeader* category_userdata_at(lua_State* L, int index);

/// Decode an EntityCategory userdata's inline bytecode into a `CategoryExpr`.
CategoryExpr decode_category_userdata(const CategoryUserdataHeader& hdr);

/// Push a new EntityCategory userdata carrying `expr` with `osc_category_mt`.
void push_category_userdata(lua_State* L, const CategoryExpr& expr);

/// Compile the Lua category at `index` (EntityCategory userdata, or legacy
/// {__name = ...} / {__op, __left, __right} table). Anything else compiles
/// to an empty expression. The stack is unchanged.
CategoryExpr compile_category(lua_State* L, int index);

/// A blueprint's category list, as in TargetRestrictDisallow:
/// "UNTARGETABLE, AIR" or "TACTICAL MISSILE". Commas separate alternatives,
/// spaces join the words of one (an intersection); case is ignored.
CategoryExpr parse_category_list(std::string_view text);

} // namespace osc::sim
