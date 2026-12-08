#include "sim/blueprint_categories.hpp"

#include "blueprints/blueprint_store.hpp"
#include "sim/lua_sim.hpp"
#include "sim/sim_state.hpp"

extern "C" {
#include <lua.h>
}

#include <atomic>
#include <cctype>
#include <memory>
#include <mutex>
#include <string_view>
#include <unordered_map>

namespace osc::sim {

void collect_blueprint_categories(lua_State* L, int bp_index,
                                  std::unordered_set<std::string>& out) {
    if (bp_index < 0 && bp_index > LUA_REGISTRYINDEX) {
        bp_index = lua_gettop(L) + bp_index + 1;
    }
    if (!lua_istable(L, bp_index)) return;

    // FAF: CategoriesHash = { COMMAND = true, ... }
    lua_pushstring(L, "CategoriesHash");
    lua_gettable(L, bp_index);
    if (lua_istable(L, -1)) {
        const int hash = lua_gettop(L);
        lua_pushnil(L);
        while (lua_next(L, hash) != 0) {
            if (lua_type(L, -2) == LUA_TSTRING) out.insert(lua_tostring(L, -2));
            lua_pop(L, 1);
        }
    }
    lua_pop(L, 1);

    // Retail: Categories = { 'COMMAND', ... }
    lua_pushstring(L, "Categories");
    lua_gettable(L, bp_index);
    if (lua_istable(L, -1)) {
        const int list = lua_gettop(L);
        for (int i = 1;; ++i) {
            lua_rawgeti(L, list, i);
            const int type = lua_type(L, -1);
            if (type == LUA_TNIL) {
                lua_pop(L, 1);
                break;
            }
            if (type == LUA_TSTRING) out.insert(lua_tostring(L, -1));
            lua_pop(L, 1);
        }
    }
    lua_pop(L, 1);

    // Its own id (Moho's RegisterBlueprintCategoryMembership): categories.uel0201.
    lua_pushstring(L, "BlueprintId");
    lua_gettable(L, bp_index);
    if (lua_type(L, -1) == LUA_TSTRING) out.insert(lua_tostring(L, -1));
    lua_pop(L, 1);
}

bool collect_blueprint_category_bits(lua_State* L, int bp_index, CategoryBits& out) {
    if (bp_index < 0 && bp_index > LUA_REGISTRYINDEX) {
        bp_index = lua_gettop(L) + bp_index + 1;
    }
    if (!lua_istable(L, bp_index)) return false;

    bool any = false;

    // FAF: CategoriesHash = { COMMAND = true, ... }
    lua_pushstring(L, "CategoriesHash");
    lua_gettable(L, bp_index);
    if (lua_istable(L, -1)) {
        const int hash = lua_gettop(L);
        lua_pushnil(L);
        while (lua_next(L, hash) != 0) {
            if (lua_type(L, -2) == LUA_TSTRING) {
                const char* s = lua_tostring(L, -2);
                if (s) {
                    out.set(CategoryIds::intern(std::string_view(s, lua_strlen(L, -2))));
                    any = true;
                }
            }
            lua_pop(L, 1);
        }
    }
    lua_pop(L, 1);

    // Retail: Categories = { 'COMMAND', ... }
    lua_pushstring(L, "Categories");
    lua_gettable(L, bp_index);
    if (lua_istable(L, -1)) {
        const int list = lua_gettop(L);
        for (int i = 1;; ++i) {
            lua_rawgeti(L, list, i);
            const int type = lua_type(L, -1);
            if (type == LUA_TNIL) {
                lua_pop(L, 1);
                break;
            }
            if (type == LUA_TSTRING) {
                const char* s = lua_tostring(L, -1);
                if (s) {
                    out.set(CategoryIds::intern(std::string_view(s, lua_strlen(L, -1))));
                    any = true;
                }
            }
            lua_pop(L, 1);
        }
    }
    lua_pop(L, 1);

    // Its own id (Moho's RegisterBlueprintCategoryMembership): categories.uel0201.
    lua_pushstring(L, "BlueprintId");
    lua_gettable(L, bp_index);
    if (lua_type(L, -1) == LUA_TSTRING) {
        const char* s = lua_tostring(L, -1);
        if (s) {
            out.set(CategoryIds::intern(std::string_view(s, lua_strlen(L, -1))));
            any = true;
        }
    }
    lua_pop(L, 1);
    return any;
}

namespace {

bool is_ascii_space(char c) noexcept {
    return std::isspace(static_cast<unsigned char>(c)) != 0;
}

BlueprintBuildRule parse_build_rule(std::string_view entry) {
    BlueprintBuildRule rule;
    rule.exact_id.assign(entry);
    size_t pos = 0;
    while (pos < entry.size()) {
        while (pos < entry.size() && is_ascii_space(entry[pos])) ++pos;
        const size_t start = pos;
        while (pos < entry.size() && !is_ascii_space(entry[pos])) ++pos;
        if (pos > start) {
            rule.cat_ids.push_back(CategoryIds::intern(entry.substr(start, pos - start)));
            rule.valid_tokens = true;
        }
    }
    return rule;
}

bool all_bits_set(const CategoryBits& bits, const std::vector<u32>& ids) noexcept {
    for (const u32 id : ids) {
        if (!bits.test(id)) return false;
    }
    return true;
}

/// Zero-allocation whitespace tokenizer matching std::istringstream::operator>>.
bool entry_allows_bits(std::string_view entry, std::string_view target_bp,
                       const CategoryBits& target_bits, bool allow_exact_id,
                       bool empty_matches) noexcept {
    if (allow_exact_id && entry == target_bp) return true;
    size_t pos = 0;
    bool any = false;
    while (pos < entry.size()) {
        while (pos < entry.size() && is_ascii_space(entry[pos])) ++pos;
        const size_t start = pos;
        while (pos < entry.size() && !is_ascii_space(entry[pos])) ++pos;
        if (pos > start) {
            const auto id = CategoryIds::find(entry.substr(start, pos - start));
            if (!id || !target_bits.test(*id)) return false;
            any = true;
        }
    }
    return any || empty_matches;
}

} // namespace

class BlueprintCategoryCache {
public:
    struct StateSlot {
        const blueprints::BlueprintStore* store = nullptr;
        const lua_State* store_L = nullptr;
        size_t total_count = 0;
        u32 sim_gen = 0;
        bool has_sim = false;
        bool any_unregistered = false;
        BlueprintCategoryIndex index;
    };

    static BlueprintCategoryIndex* get(lua_State* L, const blueprints::BlueprintStore* store,
                                       bool ensure_build) {
        if (!L || !store) return nullptr;
        StateSlot& slot = state_slot(L);
        const SimState* sim = get_sim(L);
        const bool has_sim = sim != nullptr;
        const u32 sim_gen = has_sim ? SimState::sim_generation() : 0;
        const size_t total = store->total_count();
        const lua_State* store_L = store->lua_state();

        const bool valid = slot.store == store && slot.store_L == store_L &&
                           slot.total_count == total && slot.has_sim == has_sim &&
                           slot.sim_gen == sim_gen && !slot.any_unregistered;
        if (!valid) {
            rebuild(slot, L, *store, has_sim, sim_gen);
        }
        if (ensure_build && !slot.index.build_info_ready_) {
            populate_build_info(slot.index, L);
        }
        return &slot.index;
    }

    static void invalidate(lua_State* L) {
        if (!L) return;
        const void* key = lua_topointer(L, LUA_REGISTRYINDEX);
        auto& g = global();
        const std::lock_guard lock(g.mutex);
        if (const auto it = g.states.find(key); it != g.states.end()) {
            it->second->store = nullptr;
            it->second->index.entries_.clear();
            it->second->index.id_to_index_.clear();
            it->second->index.build_info_.clear();
            it->second->index.build_info_ready_ = false;
            it->second->index.unit_count_ = 0;
            it->second->index.version_ = ++g.next_version;
        }
    }

private:
    struct Global {
        std::mutex mutex;
        std::atomic<u64> map_epoch{1};
        u64 next_version = 1;
        std::unordered_map<const void*, std::unique_ptr<StateSlot>> states;
    };

    static Global& global() {
        static Global g;
        return g;
    }

    struct TlsSlot {
        u64 epoch = 0;
        const void* key = nullptr;
        StateSlot* slot = nullptr;
    };

    static StateSlot& state_slot(lua_State* L) {
        const void* key = lua_topointer(L, LUA_REGISTRYINDEX);
        auto& g = global();
        thread_local TlsSlot tls;
        const u64 ep = g.map_epoch.load(std::memory_order_acquire);
        if (tls.epoch == ep && tls.key == key && tls.slot) {
            return *tls.slot;
        }
        const std::lock_guard lock(g.mutex);
        auto it = g.states.find(key);
        if (it == g.states.end()) {
            if (g.states.size() >= 64) {
                g.states.clear();
                g.map_epoch.fetch_add(1, std::memory_order_release);
            }
            it = g.states.emplace(key, std::make_unique<StateSlot>()).first;
        }
        tls.epoch = g.map_epoch.load(std::memory_order_acquire);
        tls.key = key;
        tls.slot = it->second.get();
        return *tls.slot;
    }

    static void rebuild(StateSlot& slot, lua_State* L, const blueprints::BlueprintStore& store,
                        bool has_sim, u32 sim_gen) {
        auto& idx = slot.index;
        idx.entries_.clear();
        idx.id_to_index_.clear();
        idx.build_info_.clear();
        idx.build_info_ready_ = false;
        idx.unit_count_ = 0;
        slot.any_unregistered = false;

        using blueprints::BlueprintType;
        const int top = lua_gettop(L);
        for (const BlueprintType type :
             {BlueprintType::Unit, BlueprintType::Prop, BlueprintType::Projectile}) {
            const auto all = store.get_all(type);
            if (type == BlueprintType::Unit) {
                idx.entries_.reserve(all.size());
            }
            for (const auto* entry : all) {
                if (!entry) continue;
                if (entry->lua_ref < 0) {
                    slot.any_unregistered = true;
                    continue;
                }
                if (idx.entries_.size() >= 65535) break;
                const u16 bit_idx = static_cast<u16>(idx.entries_.size());
                BlueprintCategoryEntry out;
                out.id = entry->id;
                out.lua_ref = entry->lua_ref;
                out.bp_bit_index = bit_idx;
                out.is_unit = type == BlueprintType::Unit;
                out.is_projectile = type == BlueprintType::Projectile;

                store.push_lua_table(*entry, L);
                out.has_categories = collect_blueprint_category_bits(L, lua_gettop(L), out.bits);
                lua_pop(L, 1);

                idx.id_to_index_.emplace(out.id, bit_idx);
                idx.entries_.push_back(std::move(out));
            }
            if (type == BlueprintType::Unit) {
                idx.unit_count_ = idx.entries_.size();
            }
        }
        lua_settop(L, top);

        slot.store = &store;
        slot.store_L = store.lua_state();
        slot.total_count = store.total_count();
        slot.has_sim = has_sim;
        slot.sim_gen = sim_gen;

        auto& g = global();
        const std::lock_guard lock(g.mutex);
        idx.version_ = ++g.next_version;
    }

    static void populate_build_info(BlueprintCategoryIndex& idx, lua_State* L) {
        const int top = lua_gettop(L);
        idx.build_info_.clear();
        idx.build_info_.resize(idx.unit_count_);
        for (size_t i = 0; i < idx.unit_count_; ++i) {
            const auto& entry = idx.entries_[i];
            if (entry.lua_ref < 0) continue;
            auto& info = idx.build_info_[i];
            lua_rawgeti(L, LUA_REGISTRYINDEX, entry.lua_ref);
            if (!lua_istable(L, -1)) {
                lua_pop(L, 1);
                continue;
            }
            const int bp_tbl = lua_gettop(L);

            // Physics.MotionType
            lua_pushstring(L, "Physics");
            lua_rawget(L, bp_tbl);
            if (lua_istable(L, -1)) {
                lua_pushstring(L, "MotionType");
                lua_rawget(L, -2);
                if (lua_type(L, -1) == LUA_TSTRING) {
                    const char* mt = lua_tostring(L, -1);
                    info.is_mobile =
                        mt && std::string_view(mt, lua_strlen(L, -1)) != "RULEUMT_None";
                }
                lua_pop(L, 1);
            }
            lua_pop(L, 1);

            // Economy.BuildableCategory
            lua_pushstring(L, "Economy");
            lua_rawget(L, bp_tbl);
            if (lua_istable(L, -1)) {
                lua_pushstring(L, "BuildableCategory");
                lua_rawget(L, -2);
                if (lua_istable(L, -1)) {
                    const int bc = lua_gettop(L);
                    for (int k = 1;; ++k) {
                        lua_rawgeti(L, bc, k);
                        if (lua_isnil(L, -1)) {
                            lua_pop(L, 1);
                            break;
                        }
                        if (k == 1) info.builds = true;
                        if (lua_type(L, -1) == LUA_TSTRING) {
                            const char* s = lua_tostring(L, -1);
                            if (s) {
                                info.rules.push_back(
                                    parse_build_rule(std::string_view(s, lua_strlen(L, -1))));
                            }
                        }
                        lua_pop(L, 1);
                    }
                } else if (lua_type(L, -1) == LUA_TSTRING) {
                    info.builds = true;
                    const char* s = lua_tostring(L, -1);
                    if (s) {
                        info.rules.push_back(
                            parse_build_rule(std::string_view(s, lua_strlen(L, -1))));
                    }
                }
                lua_pop(L, 1);
            }
            lua_pop(L, 1);

            lua_pop(L, 1); // bp_tbl
        }
        lua_settop(L, top);
        idx.build_info_ready_ = true;
    }
};

const BlueprintCategoryIndex*
get_blueprint_category_index(lua_State* L, const blueprints::BlueprintStore* store) {
    return BlueprintCategoryCache::get(L, store, false);
}

void invalidate_blueprint_category_index(lua_State* L) {
    BlueprintCategoryCache::invalidate(L);
}

bool blueprint_can_build(lua_State* L, const std::string& builder_bp,
                         const std::string& target_bp) {
    if (const SimState* sim = get_sim(L); sim && sim->beat_count() >= 1 && sim->blueprint_store()) {
        if (const auto* idx = BlueprintCategoryCache::get(L, sim->blueprint_store(), true)) {
            const auto* builder = idx->find(builder_bp);
            const auto* target = idx->find(target_bp);
            if (builder && target) {
                const auto* info = idx->build_info(builder->bp_bit_index);
                if (!info) return false;
                for (const auto& rule : info->rules) {
                    if (rule.exact_id == target_bp) return true;
                    if (rule.valid_tokens && all_bits_set(target->bits, rule.cat_ids)) return true;
                }
                return false;
            }
        }
    }

    const int top = lua_gettop(L);
    CategoryBits target_bits;
    if (blueprints::push_blueprint(L, target_bp)) {
        collect_blueprint_category_bits(L, lua_gettop(L), target_bits);
        lua_pop(L, 1);
    }

    bool can = false;
    if (blueprints::push_blueprint(L, builder_bp)) {
        lua_pushstring(L, "Economy");
        lua_rawget(L, -2);
        if (lua_istable(L, -1)) {
            lua_pushstring(L, "BuildableCategory");
            lua_rawget(L, -2);
            if (lua_istable(L, -1)) {
                const int bc = lua_gettop(L);
                for (int i = 1; !can; ++i) {
                    lua_rawgeti(L, bc, i);
                    if (lua_isnil(L, -1)) break;
                    if (lua_type(L, -1) == LUA_TSTRING) {
                        const char* s = lua_tostring(L, -1);
                        if (s) {
                            can = entry_allows_bits(std::string_view(s, lua_strlen(L, -1)),
                                                    target_bp, target_bits, true, false);
                        }
                    }
                    lua_pop(L, 1);
                }
            } else if (lua_type(L, -1) == LUA_TSTRING) {
                const char* s = lua_tostring(L, -1);
                if (s) {
                    can = entry_allows_bits(std::string_view(s, lua_strlen(L, -1)), target_bp,
                                            target_bits, true, false);
                }
            }
        }
    }
    lua_settop(L, top);
    return can;
}

bool blueprint_matches_buildable_category(lua_State* L, std::string_view builder_bp,
                                          std::string_view target_bp) {
    if (const SimState* sim = get_sim(L); sim && sim->beat_count() >= 1 && sim->blueprint_store()) {
        if (const auto* idx = BlueprintCategoryCache::get(L, sim->blueprint_store(), true)) {
            const auto* builder = idx->find(builder_bp);
            const auto* target = idx->find(target_bp);
            if (builder && target) {
                if (!target->has_categories) return false;
                const auto* info = idx->build_info(builder->bp_bit_index);
                if (!info) return false;
                for (const auto& rule : info->rules) {
                    if (all_bits_set(target->bits, rule.cat_ids)) return true;
                }
                return false;
            }
        }
    }

    const int top = lua_gettop(L);
    CategoryBits target_bits;
    bool target_has_cats = false;
    if (blueprints::push_blueprint(L, target_bp)) {
        target_has_cats = collect_blueprint_category_bits(L, lua_gettop(L), target_bits);
        lua_pop(L, 1);
    }
    if (!target_has_cats) {
        lua_settop(L, top);
        return false;
    }

    bool can = false;
    if (blueprints::push_blueprint(L, builder_bp)) {
        lua_pushstring(L, "Economy");
        lua_rawget(L, -2);
        if (lua_istable(L, -1)) {
            lua_pushstring(L, "BuildableCategory");
            lua_rawget(L, -2);
            if (lua_istable(L, -1)) {
                const int bc = lua_gettop(L);
                for (int i = 1; !can; ++i) {
                    lua_rawgeti(L, bc, i);
                    if (lua_isnil(L, -1)) break;
                    if (lua_type(L, -1) == LUA_TSTRING) {
                        const char* s = lua_tostring(L, -1);
                        if (s) {
                            can = entry_allows_bits(std::string_view(s, lua_strlen(L, -1)),
                                                    target_bp, target_bits, false, true);
                        }
                    }
                    lua_pop(L, 1);
                }
            } else if (lua_type(L, -1) == LUA_TSTRING) {
                const char* s = lua_tostring(L, -1);
                if (s) {
                    can = entry_allows_bits(std::string_view(s, lua_strlen(L, -1)), target_bp,
                                            target_bits, false, true);
                }
            }
        }
    }
    lua_settop(L, top);
    return can;
}

bool blueprint_is_mobile(lua_State* L, const std::string& id) {
    if (const SimState* sim = get_sim(L); sim && sim->beat_count() >= 1 && sim->blueprint_store()) {
        if (const auto* idx = BlueprintCategoryCache::get(L, sim->blueprint_store(), true)) {
            if (const auto* entry = idx->find(id); entry && entry->is_unit) {
                if (const auto* info = idx->build_info(entry->bp_bit_index)) {
                    return info->is_mobile;
                }
            }
        }
    }

    const int top = lua_gettop(L);
    bool mobile = false;
    if (blueprints::push_blueprint(L, id)) {
        lua_pushstring(L, "Physics");
        lua_rawget(L, -2);
        if (lua_istable(L, -1)) {
            lua_pushstring(L, "MotionType");
            lua_rawget(L, -2);
            mobile = lua_type(L, -1) == LUA_TSTRING &&
                     std::string_view(lua_tostring(L, -1)) != "RULEUMT_None";
        }
    }
    lua_settop(L, top);
    return mobile;
}

bool blueprint_builds(lua_State* L, const std::string& id) {
    if (const SimState* sim = get_sim(L); sim && sim->beat_count() >= 1 && sim->blueprint_store()) {
        if (const auto* idx = BlueprintCategoryCache::get(L, sim->blueprint_store(), true)) {
            if (const auto* entry = idx->find(id); entry && entry->is_unit) {
                if (const auto* info = idx->build_info(entry->bp_bit_index)) {
                    return info->builds;
                }
            }
        }
    }

    const int top = lua_gettop(L);
    bool builds = false;
    if (blueprints::push_blueprint(L, id)) {
        lua_pushstring(L, "Economy");
        lua_rawget(L, -2);
        if (lua_istable(L, -1)) {
            lua_pushstring(L, "BuildableCategory");
            lua_rawget(L, -2);
            if (lua_istable(L, -1)) {
                lua_rawgeti(L, -1, 1);
                builds = !lua_isnil(L, -1);
            } else {
                builds = lua_type(L, -1) == LUA_TSTRING;
            }
        }
    }
    lua_settop(L, top);
    return builds;
}

} // namespace osc::sim
