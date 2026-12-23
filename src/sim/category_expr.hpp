#pragma once

#include "core/types.hpp"
#include "sim/category_set.hpp"

#include <initializer_list>
#include <memory>
#include <optional>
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
/// Kept flat, each operand before its operator, so a category of any length
/// is built, copied, saved and tested without recursion: scripts add to one
/// in a loop, a term at a time, and Moho's (a bit per blueprint) has no
/// limit on how many.
///
/// Copies share their terms: every unit of a type has the same rules, some
/// thirty of them a unit (its weapons' priorities), so a crowd's were tens of
/// thousands of lists of strings.
///
/// Moho copies categories when a script hands them over (FAF's
/// SetWeaponPriorities reuses and clears its table right after calling
/// SetTargetingPriorities), so compiling at that moment matches it.
class CategoryExpr {
    friend struct StateIO; // snapshots (state_io.hpp)
public:
    enum class Op : unsigned char { None, All, Name, Union, Intersection, Difference };
    static constexpr bool combines(Op op) {
        return op == Op::Union || op == Op::Intersection || op == Op::Difference;
    }

    struct Term {
        Op op = Op::None;
        u32 id = 0;       ///< a Name's category, interned (CategoryIds): kept with name
        std::string name; ///< a Name's category
        bool operator==(const Term& other) const { return op == other.op && name == other.name; }
    };

    CategoryExpr() = default;
    static CategoryExpr all();
    static CategoryExpr name(std::string category);
    /// `left` and `right` joined by a set operation.
    static CategoryExpr combine(Op op, CategoryExpr left, CategoryExpr right);
    /// The expression `terms` spell in postfix order; nothing if they are
    /// not one expression.
    static std::optional<CategoryExpr> from_terms(std::vector<Term> terms);

    bool empty() const { return terms().empty(); }
    bool matches(const std::unordered_set<std::string>& categories) const;
    /// The same test against a unit's categories as ids (Unit::category_bits): a bit test per
    /// name rather than a string hash, for the hot paths (a weapon's target priorities).
    bool matches(const CategoryBits& categories) const;

    /// Its terms, each operand before its operator: A + B - C is A, B, +, C, -
    const std::vector<Term>& terms() const { return terms_ ? *terms_ : no_terms(); }
    bool operator==(const CategoryExpr& other) const {
        return terms_ == other.terms_ || terms() == other.terms();
    }

    /// This expression, on the one copy of its terms kept for all that spell
    /// the same: for the rules many units hold.
    CategoryExpr shared() &&;
    /// Equal for equal terms.
    size_t hash() const;

private:
    static const std::vector<Term>& no_terms();
    /// Its terms to change, its own from now on.
    std::vector<Term>& own_terms();

    std::shared_ptr<std::vector<Term>> terms_; ///< null: none; changed only through own_terms
};

/// A weapon's target priorities, first to last: one list for all the weapons
/// that have the same, never changed in place.
class CategoryList {
public:
    CategoryList() = default;
    CategoryList(std::initializer_list<CategoryExpr> rules) : CategoryList(std::vector(rules)) {}
    explicit CategoryList(std::vector<CategoryExpr> rules);

    size_t size() const { return rules_ ? rules_->size() : 0; }
    bool empty() const { return size() == 0; }
    const CategoryExpr& operator[](size_t i) const { return (*rules_)[i]; }
    const CategoryExpr* begin() const { return rules_ ? rules_->data() : nullptr; }
    const CategoryExpr* end() const { return begin() + size(); }

private:
    std::shared_ptr<const std::vector<CategoryExpr>> rules_; ///< null: none
};

/// Pure-POD header at the start of an EntityCategory Lua full userdata.
/// Immediately followed inline by `payload_size` bytes of self-contained
/// bytecode encoding the `CategoryExpr`'s terms (zero heap pointers, zero __gc,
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
