#include "lua/category_utils.hpp"

#include "sim/blueprint_categories.hpp"
#include "sim/category_expr.hpp"
#include "sim/lua_keys.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace osc::lua {

struct CategoryMatcher::Compiled {
    enum class Kind : u8 { Never, Name, AllUnits, Union, Intersection, Difference };
    struct Node {
        Kind kind = Kind::Never;
        std::string name;      // Name: the category; AllUnits: ALLPROJECTILES
        std::optional<u32> id; // its CategoryIds id, if anyone has it
        int left = -1;
        int right = -1;
    };

    mutable std::vector<Node> nodes;
    int root = 0;
    mutable u32 resolved_cat_count = 0;
    mutable bool has_unresolved_ids = false;

    // Memoized blueprint bitset for EntityCategoryEmpty / EntityCategoryGetUnitList.
    mutable u64 bp_version = 0;
    mutable bool bp_empty = true;
    mutable size_t bp_unit_match_count = 0;
    mutable std::vector<u64> bp_unit_bits;

    int add(Kind kind, std::string name = {}) {
        Node node;
        node.kind = kind;
        if (kind == Kind::Name || kind == Kind::AllUnits) {
            node.id = sim::CategoryIds::find(name);
            if (!node.id) has_unresolved_ids = true;
            node.name = std::move(name);
        }
        nodes.push_back(std::move(node));
        return static_cast<int>(nodes.size()) - 1;
    }

    void resolve_missing_ids() const {
        const u32 current_count = sim::CategoryIds::count();
        if (!has_unresolved_ids || current_count == resolved_cat_count) return;
        bool still_missing = false;
        for (Node& n : nodes) {
            if ((n.kind == Kind::Name || n.kind == Kind::AllUnits) && !n.id) {
                n.id = sim::CategoryIds::find(n.name);
                if (!n.id) still_missing = true;
            }
        }
        has_unresolved_ids = still_missing;
        resolved_cat_count = current_count;
    }

    template <typename Has> bool test(int node, const Has& has) const {
        const Node& n = nodes[static_cast<size_t>(node)];
        switch (n.kind) {
        case Kind::Never: return false;
        case Kind::Name: return has(n);
        case Kind::AllUnits: return !has(n);
        case Kind::Union: return test(n.left, has) || test(n.right, has);
        case Kind::Intersection: return test(n.left, has) && test(n.right, has);
        case Kind::Difference: return test(n.left, has) && !test(n.right, has);
        }
        return false;
    }

    bool matches_bits(const sim::CategoryBits& cats, bool unit) const {
        resolve_missing_ids();
        return test(root, [&](const Node& n) {
            if (n.kind == Kind::AllUnits && !unit) return true;
            return n.id && cats.test(*n.id);
        });
    }

    bool matches_projectile_empty(const sim::CategoryBits& cats) const {
        resolve_missing_ids();
        return test(root, [&](const Node& n) {
            if (n.kind == Kind::AllUnits) return true;
            if (n.name == "ALLPROJECTILES") return true;
            return n.id && cats.test(*n.id);
        });
    }

    void ensure_blueprint_bitset(const sim::BlueprintCategoryIndex& index) const {
        if (bp_version == index.version()) return;
        resolve_missing_ids();
        const size_t unit_count = index.unit_count();
        bp_unit_bits.assign((unit_count + 63) / 64, 0);
        bp_empty = true;
        bp_unit_match_count = 0;

        for (const auto& entry : index.entries()) {
            if (!entry.has_categories) continue;
            if (entry.is_unit) {
                if (matches_bits(entry.bits, true)) {
                    const size_t idx = entry.bp_bit_index;
                    bp_unit_bits[idx / 64] |= u64{1} << (idx % 64);
                    ++bp_unit_match_count;
                    bp_empty = false;
                }
            } else if (bp_empty) {
                const bool hit = entry.is_projectile ? matches_projectile_empty(entry.bits)
                                                     : matches_bits(entry.bits, false);
                if (hit) bp_empty = false;
            }
        }
        bp_version = index.version();
    }
};

namespace {

u64 current_gc_epoch(lua_State* L) noexcept {
    return osc_lua_gc_epoch(L);
}
u64 current_cat_write_epoch(lua_State* L) noexcept {
    return osc_lua_category_write_epoch(L);
}

struct StateCategoryCache {
    struct FastSlot {
        const void* ptr = nullptr;
        const CategoryMatcher::Compiled* compiled = nullptr;
    };
    static constexpr size_t kFastMask = 63;

    const void* category_mt_ptr = nullptr;
    u64 gc_epoch = 0;
    u64 cat_write_epoch = 0;
    std::array<FastSlot, 64> fast{};
    std::unordered_map<const void*, std::shared_ptr<const CategoryMatcher::Compiled>> entries;

    static size_t fast_slot(const void* ptr) noexcept {
        const auto h = reinterpret_cast<std::uintptr_t>(ptr);
        return ((h >> 6u) ^ (h >> 12u)) & kFastMask;
    }

    void clear_entries() {
        entries.clear();
        fast.fill({});
    }
};

struct GlobalCategoryCaches {
    std::mutex mutex;
    std::atomic<u64> map_epoch{1};
    std::unordered_map<const void*, std::unique_ptr<StateCategoryCache>> states;
};

GlobalCategoryCaches& global_caches() {
    static GlobalCategoryCaches g;
    return g;
}

struct TlsCacheSlot {
    u64 epoch = 0;
    const void* key = nullptr;
    StateCategoryCache* cache = nullptr;
};

StateCategoryCache* find_state_cache(lua_State* L, bool create) {
    if (!L) return nullptr;
    const void* key = lua_topointer(L, LUA_REGISTRYINDEX);
    auto& g = global_caches();
    thread_local TlsCacheSlot tls;
    const u64 ep = g.map_epoch.load(std::memory_order_acquire);
    if (tls.epoch == ep && tls.key == key) {
        if (tls.cache || !create) return tls.cache;
    }
    const std::lock_guard lock(g.mutex);
    auto it = g.states.find(key);
    if (it == g.states.end()) {
        if (!create) {
            tls.epoch = g.map_epoch.load(std::memory_order_acquire);
            tls.key = key;
            tls.cache = nullptr;
            return nullptr;
        }
        if (g.states.size() >= 64) {
            g.states.clear();
            g.map_epoch.fetch_add(1, std::memory_order_release);
        }
        it = g.states.emplace(key, std::make_unique<StateCategoryCache>()).first;
    }
    tls.epoch = g.map_epoch.load(std::memory_order_acquire);
    tls.key = key;
    tls.cache = it->second.get();
    return tls.cache;
}

bool has_category_mt(lua_State* L, int idx, const void* mt_ptr) {
    if (!mt_ptr || !lua_getmetatable(L, idx)) return false;
    const void* got = lua_topointer(L, -1);
    lua_pop(L, 1);
    return got == mt_ptr;
}

int compile_node(CategoryMatcher::Compiled& out, lua_State* L, int idx, int depth,
                 const void* expected_mt, bool& all_category_mt) {
    using Kind = CategoryMatcher::Compiled::Kind;
    if (depth > 16) return out.add(Kind::Never); // guard against pathological nesting

    // Normalise to absolute index before any stack manipulation
    if (idx < 0 && idx > LUA_REGISTRYINDEX) idx = lua_gettop(L) + idx + 1;

    if (!lua_istable(L, idx)) return out.add(Kind::Never);
    if (all_category_mt && !has_category_mt(L, idx, expected_mt)) {
        all_category_mt = false;
    }

    // 1. Simple category: { __name = "COMMAND" }
    sim::rawget_key(L, idx, sim::LuaKey::Name);
    if (lua_isstring(L, -1)) {
        const char* raw = lua_tostring(L, -1);
        std::string name(raw ? raw : "", raw ? lua_strlen(L, -1) : 0);
        lua_pop(L, 1);
        // Every entity with categories but a projectile (whose set holds
        // ALLPROJECTILES).
        if (name == "ALLUNITS") return out.add(Kind::AllUnits, "ALLPROJECTILES");
        return out.add(Kind::Name, std::move(name));
    }
    lua_pop(L, 1);

    // 2. Compound category: { __op, __left, __right }
    sim::rawget_key(L, idx, sim::LuaKey::Op);
    if (!lua_isstring(L, -1)) {
        lua_pop(L, 1);
        return out.add(Kind::Never);
    }
    const char* raw_op = lua_tostring(L, -1);
    const std::string_view op(raw_op ? raw_op : "", raw_op ? lua_strlen(L, -1) : 0);
    const Kind kind = op == "union"          ? Kind::Union
                      : op == "intersection" ? Kind::Intersection
                      : op == "difference"   ? Kind::Difference
                                             : Kind::Never;
    lua_pop(L, 1);
    if (kind == Kind::Never) return out.add(Kind::Never);

    sim::rawget_key(L, idx, sim::LuaKey::Left);
    const int left_idx = lua_gettop(L);
    sim::rawget_key(L, idx, sim::LuaKey::Right);
    const int right_idx = lua_gettop(L);

    const int self = out.add(kind);
    const int left = compile_node(out, L, left_idx, depth + 1, expected_mt, all_category_mt);
    const int right = compile_node(out, L, right_idx, depth + 1, expected_mt, all_category_mt);
    out.nodes[static_cast<size_t>(self)].left = left; // compile grew nodes
    out.nodes[static_cast<size_t>(self)].right = right;
    lua_pop(L, 2); // pop left + right
    return self;
}

int compile_expr_node(CategoryMatcher::Compiled& out, const sim::CategoryExpr& expr) {
    using Kind = CategoryMatcher::Compiled::Kind;
    using Op = sim::CategoryExpr::Op;
    switch (expr.op()) {
    case Op::None: return out.add(Kind::Never);
    case Op::All: return out.add(Kind::AllUnits, "ALLPROJECTILES");
    case Op::Name: return out.add(Kind::Name, expr.category_name());
    case Op::Union:
    case Op::Intersection:
    case Op::Difference: {
        const Kind k = expr.op() == Op::Union          ? Kind::Union
                       : expr.op() == Op::Intersection ? Kind::Intersection
                                                       : Kind::Difference;
        const int self = out.add(k);
        const auto& ops = expr.operands();
        const int left = ops.size() > 0 ? compile_expr_node(out, ops[0]) : out.add(Kind::Never);
        const int right = ops.size() > 1 ? compile_expr_node(out, ops[1]) : out.add(Kind::Never);
        out.nodes[static_cast<size_t>(self)].left = left;
        out.nodes[static_cast<size_t>(self)].right = right;
        return self;
    }
    }
    return out.add(Kind::Never);
}

std::shared_ptr<const CategoryMatcher::Compiled>
compile_from_expr(const sim::CategoryExpr& expr) {
    auto compiled = std::make_shared<CategoryMatcher::Compiled>();
    compiled->resolved_cat_count = sim::CategoryIds::count();
    compiled->root = compile_expr_node(*compiled, expr);
    return compiled;
}

std::shared_ptr<const CategoryMatcher::Compiled>
compile_fresh(lua_State* L, int idx, const void* expected_mt, bool& all_category_mt) {
    auto compiled = std::make_shared<CategoryMatcher::Compiled>();
    compiled->resolved_cat_count = sim::CategoryIds::count();
    compiled->root = compile_node(*compiled, L, idx, 0, expected_mt, all_category_mt);
    return compiled;
}

const void* lookup_registry_category_mt(lua_State* L) {
    lua_pushstring(L, "osc_category_mt");
    lua_rawget(L, LUA_REGISTRYINDEX);
    const void* ptr = lua_istable(L, -1) ? lua_topointer(L, -1) : nullptr;
    lua_pop(L, 1);
    return ptr;
}

} // namespace

void register_category_metatable(lua_State* L, int mt_idx) {
    if (!L) return;
    if (mt_idx < 0 && mt_idx > LUA_REGISTRYINDEX) mt_idx = lua_gettop(L) + mt_idx + 1;
    StateCategoryCache* cache = find_state_cache(L, true);
    if (!cache) return;
    cache->category_mt_ptr = lua_topointer(L, mt_idx);
    cache->clear_entries();
    cache->gc_epoch = current_gc_epoch(L);
    cache->cat_write_epoch = current_cat_write_epoch(L);
}

void evict_cached_category_matcher(lua_State* L, const void* table_ptr) {
    if (!L || !table_ptr) return;
    StateCategoryCache* cache = find_state_cache(L, false);
    if (!cache || cache->entries.empty()) return;
    cache->entries.erase(table_ptr);
    auto& slot = cache->fast[StateCategoryCache::fast_slot(table_ptr)];
    if (slot.ptr == table_ptr) slot = {};
}

void invalidate_category_matcher_cache(lua_State* L) {
    if (!L) return;
    StateCategoryCache* cache = find_state_cache(L, false);
    if (!cache) return;
    cache->clear_entries();
    cache->gc_epoch = current_gc_epoch(L);
    cache->cat_write_epoch = current_cat_write_epoch(L);
}

bool is_category_userdata(lua_State* L, int idx) {
    return sim::category_userdata_at(L, idx) != nullptr;
}

bool is_category_arg(lua_State* L, int idx) {
    return sim::category_userdata_at(L, idx) != nullptr || lua_istable(L, idx);
}

CategoryMatcher::CategoryMatcher(lua_State* L, int cat_idx) {
    if (cat_idx < 0 && cat_idx > LUA_REGISTRYINDEX) cat_idx = lua_gettop(L) + cat_idx + 1;

    StateCategoryCache* cache = find_state_cache(L, false);
    if (!cache && L && current_cat_write_epoch(L) > 0) {
        if (const void* mt_ptr = lookup_registry_category_mt(L)) {
            cache = find_state_cache(L, true);
            if (cache) {
                cache->category_mt_ptr = mt_ptr;
                cache->clear_entries();
                cache->gc_epoch = current_gc_epoch(L);
                cache->cat_write_epoch = current_cat_write_epoch(L);
            }
        }
    }

    if (const auto* ud = sim::category_userdata_at(L, cat_idx)) {
        if (cache) {
            const u64 gc_ep = current_gc_epoch(L);
            const u64 cw_ep = current_cat_write_epoch(L);
            if (cw_ep != cache->cat_write_epoch) {
                cache->category_mt_ptr = lookup_registry_category_mt(L);
                cache->clear_entries();
                cache->gc_epoch = gc_ep;
                cache->cat_write_epoch = cw_ep;
            } else if (gc_ep != cache->gc_epoch || cache->entries.size() > 4096) {
                cache->clear_entries();
                cache->gc_epoch = gc_ep;
            }
            const void* ptr = ud;
            const size_t fidx = StateCategoryCache::fast_slot(ptr);
            auto& fslot = cache->fast[fidx];
            if (fslot.ptr == ptr && fslot.compiled != nullptr) {
                ptr_ = fslot.compiled;
                return;
            }
            if (const auto it = cache->entries.find(ptr); it != cache->entries.end()) {
                fslot = {ptr, it->second.get()};
                ptr_ = it->second.get();
                return;
            }
            auto compiled = compile_from_expr(sim::decode_category_userdata(*ud));
            const Compiled* raw = compiled.get();
            cache->entries.emplace(ptr, std::move(compiled));
            fslot = {ptr, raw};
            ptr_ = raw;
            return;
        }
        owned_ = compile_from_expr(sim::decode_category_userdata(*ud));
        ptr_ = owned_.get();
        return;
    }

    if (cache) {
        const void* ptr = lua_category_table_ptr(L, cat_idx);
        if (ptr) {
            const u64 gc_ep = current_gc_epoch(L);
            const u64 cw_ep = current_cat_write_epoch(L);
            if (cw_ep != cache->cat_write_epoch) {
                cache->category_mt_ptr = lookup_registry_category_mt(L);
                cache->clear_entries();
                cache->gc_epoch = gc_ep;
                cache->cat_write_epoch = cw_ep;
            } else if (gc_ep != cache->gc_epoch || cache->entries.size() > 4096) {
                cache->clear_entries();
                cache->gc_epoch = gc_ep;
            }
            const size_t fidx = StateCategoryCache::fast_slot(ptr);
            auto& fslot = cache->fast[fidx];
            if (fslot.ptr == ptr && fslot.compiled != nullptr) {
                ptr_ = fslot.compiled;
                return;
            }
            if (const auto it = cache->entries.find(ptr); it != cache->entries.end()) {
                fslot = {ptr, it->second.get()};
                ptr_ = it->second.get();
                return;
            }
            bool all_category_mt = true;
            auto compiled = compile_fresh(L, cat_idx, cache->category_mt_ptr, all_category_mt);
            if (all_category_mt) {
                const Compiled* raw = compiled.get();
                cache->entries.emplace(ptr, std::move(compiled));
                fslot = {ptr, raw};
                ptr_ = raw;
                return;
            }
            ptr_ = compiled.get();
            owned_ = std::move(compiled);
            return;
        }
    }

    bool all_category_mt = false;
    owned_ = compile_fresh(L, cat_idx, nullptr, all_category_mt);
    ptr_ = owned_.get();
}

bool CategoryMatcher::matches(const sim::CategoryBits& cats, bool unit) const {
    return ptr_->matches_bits(cats, unit);
}

bool CategoryMatcher::matches(const std::unordered_set<std::string>& cats, bool unit) const {
    return ptr_->test(ptr_->root, [&](const Compiled::Node& n) {
        // AllUnits tests that ALLPROJECTILES is absent: no other blueprint
        // than a unit's is in it.
        if (n.kind == Compiled::Kind::AllUnits && !unit) return true;
        return cats.count(n.name) > 0;
    });
}

bool CategoryMatcher::is_empty_for_blueprints(const sim::BlueprintCategoryIndex& index) const {
    ptr_->ensure_blueprint_bitset(index);
    return ptr_->bp_empty;
}

const std::vector<u64>&
CategoryMatcher::matching_unit_blueprints(const sim::BlueprintCategoryIndex& index,
                                          size_t* out_count) const {
    ptr_->ensure_blueprint_bitset(index);
    if (out_count) *out_count = ptr_->bp_unit_match_count;
    return ptr_->bp_unit_bits;
}

bool unit_matches_category(lua_State* L, int cat_idx,
                           const std::unordered_set<std::string>& unit_cats) {
    return CategoryMatcher(L, cat_idx).matches(unit_cats);
}

bool categories_match(lua_State* L, int cat_idx,
                      const std::unordered_set<std::string>& cats) {
    return CategoryMatcher(L, cat_idx).matches(cats);
}

} // namespace osc::lua
