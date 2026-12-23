#include "sim/category_expr.hpp"
#include "sim/category_holds.hpp"

extern "C" {
#include <lua.h>
}

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <functional>
#include <iterator>
#include <mutex>
#include <unordered_map>
#include <utility>

namespace osc::sim {

const std::vector<CategoryExpr::Term>& CategoryExpr::no_terms() {
    static const std::vector<Term> none;
    return none;
}

std::vector<CategoryExpr::Term>& CategoryExpr::own_terms() {
    if (!terms_) terms_ = std::make_shared<std::vector<Term>>();
    else if (terms_.use_count() > 1) terms_ = std::make_shared<std::vector<Term>>(*terms_);
    return *terms_;
}

size_t CategoryExpr::hash() const {
    size_t hash = terms().size();
    for (const Term& term : terms()) {
        hash = hash * 0x100000001B3ull ^ (static_cast<size_t>(term.op) << 32u | term.id);
    }
    return hash;
}

namespace {

/// The one copy kept of each distinct `Value` given it. Scripts can make them without end, so
/// it holds only so many: those it lets go live on in whoever has them.
template <class Value> class Shared {
public:
    template <class Same> Value of(size_t hash, Value value, const Same& same) {
        const std::lock_guard<std::mutex> lock(mutex_);
        const auto [first, last] = values_.equal_range(hash);
        for (auto it = first; it != last; ++it) {
            if (same(it->second, value)) return it->second;
        }
        constexpr size_t kMost = 4096;
        if (values_.size() >= kMost) values_.clear();
        values_.emplace(hash, value);
        return value;
    }

private:
    std::mutex mutex_;
    std::unordered_multimap<size_t, Value> values_;
};

} // namespace

CategoryExpr CategoryExpr::shared() && {
    if (empty()) return {};
    static Shared<CategoryExpr> pool;
    own_terms().shrink_to_fit();
    return pool.of(hash(), std::move(*this), std::equal_to<>());
}

CategoryList::CategoryList(std::vector<CategoryExpr> rules) {
    if (rules.empty()) return;
    size_t hash = rules.size();
    for (CategoryExpr& rule : rules) {
        rule = std::move(rule).shared();
        hash = hash * 0x100000001B3ull ^ rule.hash();
    }
    rules.shrink_to_fit();
    using Rules = std::shared_ptr<const std::vector<CategoryExpr>>;
    static Shared<Rules> pool;
    rules_ = pool.of(hash, std::make_shared<const std::vector<CategoryExpr>>(std::move(rules)),
                     [](const Rules& a, const Rules& b) { return *a == *b; });
}

CategoryExpr CategoryExpr::all() {
    CategoryExpr e;
    e.own_terms().push_back({Op::All, 0, {}});
    return e;
}

CategoryExpr CategoryExpr::name(std::string category) {
    if (category == "ALLUNITS") return all();
    const u32 id = CategoryIds::intern(category);
    CategoryExpr e;
    e.own_terms().push_back({Op::Name, id, std::move(category)});
    return e;
}

CategoryExpr CategoryExpr::combine(Op op, CategoryExpr left, CategoryExpr right) {
    if (!combines(op)) return {};
    std::vector<Term>& terms = left.own_terms();
    if (terms.empty()) terms.emplace_back(); // an operand that matches nothing
    std::vector<Term>& others = right.own_terms();
    if (others.empty()) others.emplace_back();
    terms.insert(terms.end(), std::make_move_iterator(others.begin()),
                 std::make_move_iterator(others.end()));
    terms.push_back({op, 0, {}});
    return left;
}

std::optional<CategoryExpr> CategoryExpr::from_terms(std::vector<Term> terms) {
    size_t operands = 0;
    for (const Term& term : terms) {
        if (!combines(term.op)) ++operands;
        else if (operands < 2) return std::nullopt;
        else --operands;
    }
    if (operands != 1) return std::nullopt;
    CategoryExpr e;
    if (terms.size() > 1 || terms.front().op != Op::None) e.own_terms() = std::move(terms);
    return e;
}

bool CategoryExpr::matches(const std::unordered_set<std::string>& categories) const {
    return category_holds(terms(), [&](const Term& term) {
        // ALLUNITS: anything but a projectile (whose set holds ALLPROJECTILES).
        return term.op == Op::All ? categories.count("ALLPROJECTILES") == 0
                                  : categories.count(term.name) > 0;
    });
}

bool CategoryExpr::matches(const CategoryBits& categories) const {
    static const CategoryName kAllProjectiles{"ALLPROJECTILES"};
    return category_holds(terms(), [&](const Term& term) {
        return term.op == Op::All ? !categories.test(kAllProjectiles.id) : categories.test(term.id);
    });
}

namespace {

CategoryExpr compile(lua_State* L, int index, int depth) {
    if (depth > 16 || !lua_istable(L, index)) return {};
    lua_pushstring(L, "__name");
    lua_rawget(L, index);
    if (lua_type(L, -1) == LUA_TSTRING) {
        std::string category = lua_tostring(L, -1);
        lua_pop(L, 1);
        return CategoryExpr::name(std::move(category));
    }
    lua_pop(L, 1);

    lua_pushstring(L, "__op");
    lua_rawget(L, index);
    const std::string op = lua_type(L, -1) == LUA_TSTRING ? lua_tostring(L, -1) : "";
    lua_pop(L, 1);
    CategoryExpr::Op kind = CategoryExpr::Op::None;
    if (op == "union") kind = CategoryExpr::Op::Union;
    else if (op == "intersection") kind = CategoryExpr::Op::Intersection;
    else if (op == "difference") kind = CategoryExpr::Op::Difference;
    else return {};

    lua_pushstring(L, "__left");
    lua_rawget(L, index);
    CategoryExpr left = compile(L, lua_gettop(L), depth + 1);
    lua_pop(L, 1);
    lua_pushstring(L, "__right");
    lua_rawget(L, index);
    CategoryExpr right = compile(L, lua_gettop(L), depth + 1);
    lua_pop(L, 1);
    return CategoryExpr::combine(kind, std::move(left), std::move(right));
}

} // namespace

namespace {

void encode_expr_bytes(const CategoryExpr& expr, std::vector<u8>& out) {
    using Op = CategoryExpr::Op;
    if (expr.empty()) out.push_back(static_cast<u8>(Op::None));
    for (const CategoryExpr::Term& term : expr.terms()) {
        out.push_back(static_cast<u8>(term.op));
        if (term.op != Op::Name) continue;
        const u16 len = static_cast<u16>(std::min<size_t>(term.name.size(), 65535u));
        out.push_back(static_cast<u8>(len & 0xFFu));
        out.push_back(static_cast<u8>((len >> 8u) & 0xFFu));
        out.insert(out.end(), term.name.begin(), term.name.begin() + len);
    }
}

/// Nothing when the bytes are not an expression's.
std::optional<CategoryExpr> decode_expr_bytes(const u8* data, size_t size) {
    using Op = CategoryExpr::Op;
    std::vector<CategoryExpr::Term> terms;
    size_t pos = 0;
    while (pos < size) {
        CategoryExpr::Term term;
        if (data[pos] > static_cast<u8>(Op::Difference)) return std::nullopt;
        term.op = static_cast<Op>(data[pos++]);
        if (term.op == Op::Name) {
            if (size - pos < 2) return std::nullopt;
            const u16 len = static_cast<u16>(data[pos] | (static_cast<u16>(data[pos + 1]) << 8u));
            pos += 2;
            if (size - pos < len) return std::nullopt;
            term.name.assign(reinterpret_cast<const char*>(data + pos), len);
            term.id = CategoryIds::intern(term.name);
            pos += len;
        }
        terms.push_back(std::move(term));
    }
    return CategoryExpr::from_terms(std::move(terms));
}

} // namespace

const CategoryUserdataHeader* category_userdata_at(lua_State* L, int index) {
    if (!L || lua_type(L, index) != LUA_TUSERDATA) return nullptr;
    if (index < 0 && index > LUA_REGISTRYINDEX) index = lua_gettop(L) + index + 1;
    if (!lua_getmetatable(L, index)) return nullptr;
    lua_pushstring(L, "osc_category_mt");
    lua_rawget(L, LUA_REGISTRYINDEX);
    const bool is_cat_mt = lua_rawequal(L, -1, -2) != 0;
    lua_pop(L, 2);
    if (!is_cat_mt) return nullptr;
    const auto* hdr = static_cast<const CategoryUserdataHeader*>(lua_touserdata(L, index));
    if (!hdr || hdr->magic != CategoryUserdataHeader::kMagic) return nullptr;
    return hdr;
}

CategoryExpr decode_category_userdata(const CategoryUserdataHeader& hdr) {
    std::optional<CategoryExpr> expr = decode_expr_bytes(hdr.payload(), hdr.payload_size);
    if (!expr) {
        spdlog::error("[category] a category's {} bytes are damaged: it matches nothing",
                      hdr.payload_size);
        return {};
    }
    return std::move(*expr);
}

void push_category_userdata(lua_State* L, const CategoryExpr& expr) {
    thread_local std::vector<u8> buf;
    buf.clear();
    encode_expr_bytes(expr, buf);
    void* mem = lua_newuserdata(L, sizeof(CategoryUserdataHeader) + buf.size());
    auto* hdr = static_cast<CategoryUserdataHeader*>(mem);
    hdr->magic = CategoryUserdataHeader::kMagic;
    hdr->payload_size = static_cast<u32>(buf.size());
    if (!buf.empty()) {
        std::memcpy(hdr + 1, buf.data(), buf.size());
    }
    lua_pushstring(L, "osc_category_mt");
    lua_rawget(L, LUA_REGISTRYINDEX);
    lua_setmetatable(L, -2);
}

CategoryExpr compile_category(lua_State* L, int index) {
    if (index < 0 && index > LUA_REGISTRYINDEX) index = lua_gettop(L) + index + 1;
    if (const auto* hdr = category_userdata_at(L, index)) return decode_category_userdata(*hdr);
    return compile(L, index, 0);
}

CategoryExpr parse_category_list(std::string_view text) {
    CategoryExpr result;
    CategoryExpr term;
    std::string word;
    const auto end_word = [&] {
        if (word.empty()) return;
        CategoryExpr named = CategoryExpr::name(std::move(word));
        word.clear();
        term = term.empty() ? std::move(named)
                            : CategoryExpr::combine(CategoryExpr::Op::Intersection, std::move(term),
                                                    std::move(named));
    };
    const auto end_term = [&] {
        end_word();
        if (term.empty()) return;
        result = result.empty() ? std::move(term)
                                : CategoryExpr::combine(CategoryExpr::Op::Union, std::move(result),
                                                        std::move(term));
        term = {};
    };
    for (const char c : text) {
        if (c == ',') end_term();
        else if (std::isspace(static_cast<unsigned char>(c))) end_word();
        else word += static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    end_term();
    return result;
}

} // namespace osc::sim
