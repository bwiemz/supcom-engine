#include "sim/category_expr.hpp"

extern "C" {
#include <lua.h>
}

#include <cctype>
#include <cstring>
#include <utility>

namespace osc::sim {

CategoryExpr CategoryExpr::all() {
    CategoryExpr e;
    e.op_ = Op::All;
    return e;
}

CategoryExpr CategoryExpr::name(std::string category) {
    if (category == "ALLUNITS") return all();
    CategoryExpr e;
    e.op_ = Op::Name;
    e.id_ = CategoryIds::intern(category);
    e.name_ = std::move(category);
    return e;
}

CategoryExpr CategoryExpr::combine(Op op, CategoryExpr left, CategoryExpr right) {
    CategoryExpr e;
    e.op_ = op;
    e.operands_.push_back(std::move(left));
    e.operands_.push_back(std::move(right));
    return e;
}

bool CategoryExpr::matches(const std::unordered_set<std::string>& categories) const {
    switch (op_) {
    case Op::None: return false;
    // ALLUNITS: anything but a projectile (whose set holds ALLPROJECTILES).
    case Op::All: return categories.count("ALLPROJECTILES") == 0;
    case Op::Name: return categories.count(name_) > 0;
    case Op::Union: return operands_[0].matches(categories) || operands_[1].matches(categories);
    case Op::Intersection:
        return operands_[0].matches(categories) && operands_[1].matches(categories);
    case Op::Difference:
        return operands_[0].matches(categories) && !operands_[1].matches(categories);
    }
    return false;
}

bool CategoryExpr::matches(const CategoryBits& categories) const {
    static const CategoryName kAllProjectiles{"ALLPROJECTILES"};
    switch (op_) {
    case Op::None: return false;
    case Op::All: return !categories.test(kAllProjectiles.id);
    case Op::Name: return categories.test(id_);
    case Op::Union: return operands_[0].matches(categories) || operands_[1].matches(categories);
    case Op::Intersection:
        return operands_[0].matches(categories) && operands_[1].matches(categories);
    case Op::Difference:
        return operands_[0].matches(categories) && !operands_[1].matches(categories);
    }
    return false;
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
    out.push_back(static_cast<u8>(expr.op()));
    switch (expr.op()) {
    case Op::None:
    case Op::All: break;
    case Op::Name: {
        const std::string& name = expr.category_name();
        const u16 len = static_cast<u16>(std::min<size_t>(name.size(), 65535u));
        out.push_back(static_cast<u8>(len & 0xFFu));
        out.push_back(static_cast<u8>((len >> 8u) & 0xFFu));
        out.insert(out.end(), name.begin(), name.begin() + len);
        break;
    }
    case Op::Union:
    case Op::Intersection:
    case Op::Difference: {
        const auto& ops = expr.operands();
        if (ops.size() >= 2) {
            encode_expr_bytes(ops[0], out);
            encode_expr_bytes(ops[1], out);
        } else {
            out.push_back(static_cast<u8>(Op::None));
            out.push_back(static_cast<u8>(Op::None));
        }
        break;
    }
    }
}

CategoryExpr decode_expr_bytes(const u8* data, size_t size, size_t& pos, int depth) {
    if (depth > 32 || pos >= size) return {};
    const auto op = static_cast<CategoryExpr::Op>(data[pos++]);
    switch (op) {
    case CategoryExpr::Op::None: return {};
    case CategoryExpr::Op::All: return CategoryExpr::all();
    case CategoryExpr::Op::Name: {
        if (pos + 2 > size) return {};
        const u16 len = static_cast<u16>(data[pos] | (static_cast<u16>(data[pos + 1]) << 8u));
        pos += 2;
        if (pos + len > size) return {};
        std::string name(reinterpret_cast<const char*>(data + pos), len);
        pos += len;
        return CategoryExpr::name(std::move(name));
    }
    case CategoryExpr::Op::Union:
    case CategoryExpr::Op::Intersection:
    case CategoryExpr::Op::Difference: {
        CategoryExpr left = decode_expr_bytes(data, size, pos, depth + 1);
        CategoryExpr right = decode_expr_bytes(data, size, pos, depth + 1);
        return CategoryExpr::combine(op, std::move(left), std::move(right));
    }
    }
    return {};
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
    size_t pos = 0;
    return decode_expr_bytes(hdr.payload(), hdr.payload_size, pos, 0);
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
