#include "sim/formation.hpp"

#include "core/dmath.hpp"
#include "core/moho_sort.hpp"
#include "core/test_status.hpp"
#include "sim/decal.hpp"
#include "sim/pose.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace osc::sim {

namespace {

struct Slot {
    f32 x = 0, z = 0;
    f32 script_x = 0, script_z = 0;
    f32 order = 0; ///< squared distance from the point ahead of the script's first slot
    size_t cat_idx = 0;
    f32 weight = 0;
};

struct SpatialCell {
    f32 min_x = std::numeric_limits<f32>::infinity();
    f32 max_x = -std::numeric_limits<f32>::infinity();
    f32 min_z = std::numeric_limits<f32>::infinity();
    f32 max_z = -std::numeric_limits<f32>::infinity();
    std::vector<u32> members;
};

struct BlueprintBucket {
    size_t rep_unit = 0;
    size_t remaining = 0;
    bool use_grid = false;
    std::vector<u32> flat; ///< all members when !use_grid, else non-finite overflow only

    // Grid acceleration (used when remaining finite members >= kGridThreshold).
    i32 gw = 0;
    i32 gh = 0;
    f64 origin_x = 0.0;
    f64 origin_z = 0.0;
    f64 inv_cell_x = 0.0;
    f64 inv_cell_z = 0.0;
    f32 min_x = std::numeric_limits<f32>::infinity();
    f32 max_x = -std::numeric_limits<f32>::infinity();
    f32 min_z = std::numeric_limits<f32>::infinity();
    f32 max_z = -std::numeric_limits<f32>::infinity();
    std::vector<SpatialCell> cells;
    // Exact monotonic column/row bounds across all initially inserted members for
    // mathematically conservative ring pruning (strictly <= true IEEE-754 f32 d2).
    std::vector<f32> prefix_max_x; ///< max x in columns [0..cx]
    std::vector<f32> suffix_min_x; ///< min x in columns [cx..gw-1]
    std::vector<f32> prefix_max_z; ///< max z in rows [0..cz]
    std::vector<f32> suffix_min_z; ///< min z in rows [cz..gh-1]
};

constexpr size_t kGridThreshold = 32;
constexpr i32 kMaxGridDim = 64;

inline f32 axis_gap(f32 p, f32 lo, f32 hi) {
    if (p < lo) return lo - p;
    if (p > hi) return p - hi;
    return 0.0f;
}

/// Push /lua/formations.lua's module, or nothing (false).
bool push_formations_module(lua_State* L) {
    const int top = lua_gettop(L);
    lua_pushstring(L, "import");
    lua_rawget(L, LUA_GLOBALSINDEX);
    if (!lua_isfunction(L, -1)) {
        lua_settop(L, top);
        return false;
    }
    lua_pushstring(L, "/lua/formations.lua");
    if (lua_pcall(L, 1, 1, 0) != 0 || !lua_istable(L, -1)) {
        lua_settop(L, top);
        return false;
    }
    return true;
}

/// Push /lua/formations.lua's function `name`, or nothing (false). Read raw:
/// the module's metatable errors on a name it lacks, and retail's AI asks for
/// formations it has none of ('NoFormation'), which Moho takes as none. The
/// sim reads it outside any protected call, where an error ends the process.
bool push_formation_function(lua_State* L, const std::string& name) {
    const int top = lua_gettop(L);
    if (!push_formations_module(L)) {
        return false;
    }
    lua_pushstring(L, name.c_str());
    lua_rawget(L, -2);
    if (!lua_isfunction(L, -1)) {
        lua_settop(L, top);
        return false;
    }
    lua_remove(L, -2); // the module
    return true;
}

} // namespace

std::vector<std::string> formation_scripts(lua_State* L, bool air) {
    std::vector<std::string> out;
    const int top = lua_gettop(L);
    if (!push_formations_module(L)) {
        return out;
    }
    lua_pushstring(L, air ? "AirFormations" : "SurfaceFormations");
    lua_rawget(L, -2);
    if (lua_istable(L, -1)) {
        const int n = luaL_getn(L, -1);
        for (int i = 1; i <= n; ++i) {
            lua_rawgeti(L, -1, i);
            if (lua_type(L, -1) == LUA_TSTRING) {
                out.emplace_back(lua_tostring(L, -1));
            }
            lua_pop(L, 1);
        }
    }
    lua_settop(L, top);
    return out;
}

bool has_formation_script(lua_State* L, const std::string& script) {
    if (!L) {
        return false;
    }
    const int top = lua_gettop(L);
    const bool has = push_formation_function(L, script);
    lua_settop(L, top);
    return has;
}

i32 formation_size(const blueprints::Footprint& footprint, bool air) {
    return air ? (footprint.size_x + footprint.size_z) / 2
               : std::max(footprint.size_x, footprint.size_z);
}

namespace {

f32 wrap_angle(f32 angle) {
    constexpr f32 kPi = 3.1415927f;
    if (angle > kPi) {
        return angle - 2.0f * kPi;
    }
    return angle < -kPi ? angle + 2.0f * kPi : angle;
}

/// mOrientationChange: from the way the units face to the formation's, none at 108 degrees or more
std::optional<Quaternion> turn_to(const Quaternion& facing,
                                  const std::vector<const FormationMember*>& units) {
    f32 fx = 0;
    f32 fz = 0;
    for (const FormationMember* u : units) {
        const Quaternion& q = u->orientation;
        fx += (q.x * q.z + q.w * q.y) * 2.0f;
        fz += 1.0f - (q.x * q.x + q.y * q.y) * 2.0f;
    }
    const f32 inverse = 1.0f / static_cast<f32>(units.size());
    fx = inverse * fx;
    fz = fz * inverse;
    const f32 yaw = dmath::atan2((facing.z * facing.x + facing.y * facing.w) * 2.0f,
                                 1.0f - (facing.y * facing.y + facing.x * facing.x) * 2.0f);
    const f32 turn = wrap_angle(static_cast<f32>(
        static_cast<f64>(yaw) - dmath::atan2(static_cast<f64>(fx), static_cast<f64>(fz))));
    if (!(std::abs(turn) < 1.8849558f)) {
        return std::nullopt;
    }
    return heading_quaternion(turn);
}

/// Moho's CFormationInstance::RunScript, for the fliers or the rest
void run_formation_script(lua_State* L, const std::vector<const FormationMember*>& units,
                          const PushFormationMember& push, const std::string& script,
                          const std::optional<Quaternion>& facing,
                          const std::optional<Quaternion>& turn, i32 max_size, FormationPlan& out) {
    const int top = lua_gettop(L);
    if (!push_formation_function(L, script)) {
        return;
    }
    // Moho fills the table with table.insert from 0; FAF's formation cache reads it so.
    const size_t num_units = units.size();
    lua_newtable(L);
    for (size_t i = 0; i < num_units; ++i) {
        push(L, *units[i]);
        lua_rawseti(L, -2, static_cast<int>(i));
    }
    luaL_setn(L, -1, static_cast<int>(num_units));
    if (lua_pcall(L, 1, 1, 0) != 0 || !lua_istable(L, -1)) {
        if (lua_isstring(L, -1)) {
            const std::string message = "Formation " + script + " error: " + lua_tostring(L, -1);
            spdlog::warn("{}", message);
            if (test_status::count_lua_failures()) test_status::record_failure(message);
        }
        lua_settop(L, top);
        return;
    }
    const int slots_table = lua_gettop(L);

    std::vector<Slot> slots;
    bool turns = false;
    const int n = luaL_getn(L, slots_table);
    if (n > 0) slots.reserve(static_cast<size_t>(n));
    std::unordered_map<const void*, size_t> cat_to_idx;
    std::vector<int> cat_rep_slot; // 1-based slots_table index of first slot per category
    const f32 spread = static_cast<f32>(max_size + 2);
    for (int i = 1; i <= n; ++i) {
        lua_rawgeti(L, slots_table, i);
        const int entry = lua_gettop(L);
        bool whole = lua_istable(L, entry);
        for (int field = 1; whole && field <= 5; ++field) {
            lua_rawgeti(L, entry, field);
            whole = !lua_isnil(L, -1);
        }
        if (whole) {
            Slot slot;
            slot.script_x = static_cast<f32>(lua_tonumber(L, entry + 1));
            slot.script_z = static_cast<f32>(lua_tonumber(L, entry + 2));
            slot.weight = static_cast<f32>(lua_tonumber(L, entry + 4));
            const auto [it, inserted] =
                cat_to_idx.emplace(lua_topointer(L, entry + 3), cat_rep_slot.size());
            if (inserted) {
                cat_rep_slot.push_back(i);
            }
            slot.cat_idx = it->second;
            turns = lua_toboolean(L, entry + 5) != 0;
            Vector3 at{slot.script_x, 0.0f, slot.script_z};
            if (facing) {
                at = mult_quad_vec(*facing, at);
            }
            slot.x = spread * at.x;
            slot.z = at.z * spread;
            slots.push_back(slot);
        } else {
            spdlog::warn("Formation {}: slot {} is not {{x, z, category, weight, rotate}}", script,
                         i);
        }
        lua_settop(L, slots_table);
    }
    if (slots.empty()) {
        lua_settop(L, top);
        return;
    }

    f32 mean_x = 0;
    f32 mean_z = 0;
    for (const FormationMember* u : units) {
        mean_x += u->position.x;
        mean_z += u->position.z;
    }
    const f32 inverse_units = 1.0f / static_cast<f32>(num_units);
    mean_x *= inverse_units;
    mean_z *= inverse_units;
    std::vector<f32> unit_x(num_units);
    std::vector<f32> unit_z(num_units);
    for (size_t i = 0; i < num_units; ++i) {
        Vector3 from{units[i]->position.x - mean_x, 0.0f, units[i]->position.z - mean_z};
        if (turns && turn) {
            from = mult_quad_vec(*turn, from);
        }
        unit_x[i] = mean_x + from.x;
        unit_z[i] = from.z + mean_z;
    }
    constexpr f32 kInfinity = std::numeric_limits<f32>::infinity();
    f32 low_x = kInfinity, high_x = -kInfinity, low_z = kInfinity, high_z = -kInfinity;
    f32 sum_x = 0;
    f32 sum_z = 0;
    for (const Slot& slot : slots) {
        sum_x += slot.x;
        sum_z += slot.z;
        low_x = std::min(low_x, slot.x);
        high_x = std::max(high_x, slot.x);
        low_z = std::min(low_z, slot.z);
        high_z = std::max(high_z, slot.z);
    }
    const f32 inverse_slots = 1.0f / static_cast<f32>(slots.size());
    const f32 centre_x = sum_x * inverse_slots;
    const f32 centre_z = sum_z * inverse_slots;
    FormationGroup group;
    group.air = units.front()->air;
    group.x = mean_x;
    group.z = mean_z;
    group.extent_x = std::max(2.0f, high_x - low_x);
    group.extent_z = std::max(2.0f, high_z - low_z);
    const f32 extent = std::max(group.extent_x, group.extent_z);
    const f32 ahead_x = slots.front().script_x;
    const f32 ahead_z = extent + slots.front().script_z;
    for (Slot& slot : slots) {
        const f32 dx = slot.script_x - ahead_x;
        const f32 dz = slot.script_z - ahead_z;
        slot.order = dx * dx + dz * dz;
    }
    moho_sort::sort(slots.data(), slots.data() + slots.size(),
                    [](const Slot& a, const Slot& b) { return a.order > b.order; });

    // Group units by blueprint_id so compatibility is evaluated at most once per
    // (category, blueprint) pair and spatial lookups run only on matching buckets.
    std::unordered_map<std::string_view, u32> bp_to_idx;
    std::vector<BlueprintBucket> buckets;
    std::vector<u32> unit_bp(num_units, 0);
    for (size_t i = 0; i < num_units; ++i) {
        const auto [it, inserted] =
            bp_to_idx.emplace(units[i]->blueprint_id, static_cast<u32>(buckets.size()));
        if (inserted) {
            BlueprintBucket b;
            b.rep_unit = i;
            buckets.push_back(std::move(b));
        }
        const u32 bp = it->second;
        unit_bp[i] = bp;
        buckets[bp].flat.push_back(static_cast<u32>(i));
        ++buckets[bp].remaining;
    }

    // For O(1) swap-removal when a unit is assigned.
    constexpr i32 kFlatList = -1;
    std::vector<i32> unit_cell(num_units, kFlatList);
    std::vector<u32> unit_pos(num_units, 0);

    for (BlueprintBucket& b : buckets) {
        std::vector<u32> finite_members;
        std::vector<u32> overflow;
        if (b.flat.size() >= kGridThreshold) {
            finite_members.reserve(b.flat.size());
            for (const u32 idx : b.flat) {
                const f32 ux = unit_x[idx];
                const f32 uz = unit_z[idx];
                if (std::isfinite(ux) && std::isfinite(uz)) {
                    b.min_x = std::min(b.min_x, ux);
                    b.max_x = std::max(b.max_x, ux);
                    b.min_z = std::min(b.min_z, uz);
                    b.max_z = std::max(b.max_z, uz);
                    finite_members.push_back(idx);
                } else {
                    overflow.push_back(idx);
                }
            }
        }
        const f32 span_x = b.max_x - b.min_x;
        const f32 span_z = b.max_z - b.min_z;
        const bool build_grid = finite_members.size() >= kGridThreshold && std::isfinite(span_x) &&
                                std::isfinite(span_z) && (span_x > 1e-3f || span_z > 1e-3f);
        if (!build_grid) {
            for (u32 pos = 0; pos < b.flat.size(); ++pos) {
                unit_cell[b.flat[pos]] = kFlatList;
                unit_pos[b.flat[pos]] = pos;
            }
            continue;
        }
        b.use_grid = true;
        b.flat = std::move(overflow);
        for (u32 pos = 0; pos < b.flat.size(); ++pos) {
            unit_cell[b.flat[pos]] = kFlatList;
            unit_pos[b.flat[pos]] = pos;
        }

        const f32 target_cells = std::max(1.0f, static_cast<f32>(finite_members.size()) / 6.0f);
        const f32 area = std::max(span_x, 1.0f) * std::max(span_z, 1.0f);
        const f32 cell_size = std::max(1.0f, std::sqrt(area / target_cells));
        b.gw = span_x > 1e-3f
                   ? std::clamp(static_cast<i32>(std::ceil(span_x / cell_size)), 1, kMaxGridDim)
                   : 1;
        b.gh = span_z > 1e-3f
                   ? std::clamp(static_cast<i32>(std::ceil(span_z / cell_size)), 1, kMaxGridDim)
                   : 1;
        b.origin_x = static_cast<f64>(b.min_x);
        b.origin_z = static_cast<f64>(b.min_z);
        b.inv_cell_x = b.gw > 1 ? static_cast<f64>(b.gw) / static_cast<f64>(span_x) : 0.0;
        b.inv_cell_z = b.gh > 1 ? static_cast<f64>(b.gh) / static_cast<f64>(span_z) : 0.0;
        b.cells.resize(static_cast<size_t>(b.gw) * static_cast<size_t>(b.gh));

        std::vector<f32> col_min_x(static_cast<size_t>(b.gw), std::numeric_limits<f32>::infinity());
        std::vector<f32> col_max_x(static_cast<size_t>(b.gw),
                                   -std::numeric_limits<f32>::infinity());
        std::vector<f32> row_min_z(static_cast<size_t>(b.gh), std::numeric_limits<f32>::infinity());
        std::vector<f32> row_max_z(static_cast<size_t>(b.gh),
                                   -std::numeric_limits<f32>::infinity());

        for (const u32 idx : finite_members) {
            const f32 ux = unit_x[idx];
            const f32 uz = unit_z[idx];
            const i32 cx =
                b.gw > 1 ? std::clamp(
                               static_cast<i32>((static_cast<f64>(ux) - b.origin_x) * b.inv_cell_x),
                               0, b.gw - 1)
                         : 0;
            const i32 cz =
                b.gh > 1 ? std::clamp(
                               static_cast<i32>((static_cast<f64>(uz) - b.origin_z) * b.inv_cell_z),
                               0, b.gh - 1)
                         : 0;
            const i32 cidx = cz * b.gw + cx;
            SpatialCell& cell = b.cells[static_cast<size_t>(cidx)];
            cell.min_x = std::min(cell.min_x, ux);
            cell.max_x = std::max(cell.max_x, ux);
            cell.min_z = std::min(cell.min_z, uz);
            cell.max_z = std::max(cell.max_z, uz);
            unit_cell[idx] = cidx;
            unit_pos[idx] = static_cast<u32>(cell.members.size());
            cell.members.push_back(idx);
            col_min_x[static_cast<size_t>(cx)] = std::min(col_min_x[static_cast<size_t>(cx)], ux);
            col_max_x[static_cast<size_t>(cx)] = std::max(col_max_x[static_cast<size_t>(cx)], ux);
            row_min_z[static_cast<size_t>(cz)] = std::min(row_min_z[static_cast<size_t>(cz)], uz);
            row_max_z[static_cast<size_t>(cz)] = std::max(row_max_z[static_cast<size_t>(cz)], uz);
        }

        b.prefix_max_x.resize(static_cast<size_t>(b.gw));
        b.suffix_min_x.resize(static_cast<size_t>(b.gw));
        f32 run_max = -std::numeric_limits<f32>::infinity();
        for (i32 cx = 0; cx < b.gw; ++cx) {
            run_max = std::max(run_max, col_max_x[static_cast<size_t>(cx)]);
            b.prefix_max_x[static_cast<size_t>(cx)] = run_max;
        }
        f32 run_min = std::numeric_limits<f32>::infinity();
        for (i32 cx = b.gw - 1; cx >= 0; --cx) {
            run_min = std::min(run_min, col_min_x[static_cast<size_t>(cx)]);
            b.suffix_min_x[static_cast<size_t>(cx)] = run_min;
        }

        b.prefix_max_z.resize(static_cast<size_t>(b.gh));
        b.suffix_min_z.resize(static_cast<size_t>(b.gh));
        run_max = -std::numeric_limits<f32>::infinity();
        for (i32 cz = 0; cz < b.gh; ++cz) {
            run_max = std::max(run_max, row_max_z[static_cast<size_t>(cz)]);
            b.prefix_max_z[static_cast<size_t>(cz)] = run_max;
        }
        run_min = std::numeric_limits<f32>::infinity();
        for (i32 cz = b.gh - 1; cz >= 0; --cz) {
            run_min = std::min(run_min, row_min_z[static_cast<size_t>(cz)]);
            b.suffix_min_z[static_cast<size_t>(cz)] = run_min;
        }
    }

    // Lazy (category, blueprint) compatibility cache: -1 unknown, 0 false, 1 true.
    const size_t num_cats = cat_rep_slot.size();
    const size_t num_bps = buckets.size();
    std::vector<i8> cat_bp_fit(num_cats * num_bps, -1);
    const auto bp_matches = [&](size_t cat_idx, size_t bp) -> bool {
        i8& cached = cat_bp_fit[cat_idx * num_bps + bp];
        if (cached >= 0) return cached != 0;
        lua_rawgeti(L, slots_table, cat_rep_slot[cat_idx]);
        lua_rawgeti(L, -1, 3);
        lua_pushstring(L, "EntityCategoryContains");
        lua_rawget(L, LUA_GLOBALSINDEX);
        lua_pushvalue(L, -2);
        push(L, *units[buckets[bp].rep_unit]);
        const bool fit = lua_pcall(L, 2, 1, 0) == 0 && lua_toboolean(L, -1) != 0;
        lua_pop(L, 3); // result, category, slot table
        cached = fit ? 1 : 0;
        return fit;
    };

    const auto remove_unit = [&](size_t idx) {
        BlueprintBucket& b = buckets[unit_bp[idx]];
        const i32 cidx = unit_cell[idx];
        std::vector<u32>& list =
            cidx == kFlatList ? b.flat : b.cells[static_cast<size_t>(cidx)].members;
        const u32 pos = unit_pos[idx];
        const u32 last = list.back();
        list[pos] = last;
        unit_pos[last] = pos;
        list.pop_back();
        --b.remaining;
    };

    // Each slot in turn takes the nearest unassigned unit of its category (ties
    // to the lower index in `units`, matching Moho's linear scan).
    std::vector<bool> taken(num_units, false);
    for (const Slot& slot : slots) {
        const f32 x = (mean_x + slot.x) - centre_x;
        const f32 z = (mean_z + slot.z) - centre_z;
        size_t best = num_units;
        f32 best_dist = kInfinity;
        const bool slot_finite = std::isfinite(x) && std::isfinite(z);

        const auto consider = [&](u32 idx) {
            const f32 dx = x - unit_x[idx];
            const f32 dz = z - unit_z[idx];
            const f32 dist = std::sqrt(dz * dz + dx * dx);
            if (dist < best_dist || (best < num_units && dist == best_dist && idx < best)) {
                best = idx;
                best_dist = dist;
            }
        };

        for (size_t bp = 0; bp < num_bps; ++bp) {
            const BlueprintBucket& b = buckets[bp];
            if (b.remaining == 0 || !bp_matches(slot.cat_idx, bp)) continue;

            // Always check flat/overflow members.
            for (const u32 idx : b.flat) consider(idx);
            if (!b.use_grid) continue;

            if (!slot_finite) {
                for (const SpatialCell& cell : b.cells)
                    for (const u32 idx : cell.members) consider(idx);
                continue;
            }

            // Conservative bucket-wide lower bound in IEEE-754 f32 arithmetic.
            const f32 base_dx = axis_gap(x, b.min_x, b.max_x);
            const f32 base_dz = axis_gap(z, b.min_z, b.max_z);
            const f32 base_dx2 = base_dx * base_dx;
            const f32 base_dz2 = base_dz * base_dz;
            if (std::sqrt(base_dx2 + base_dz2) > best_dist) {
                continue;
            }

            const i32 scx =
                b.gw > 1 ? std::clamp(
                               static_cast<i32>((static_cast<f64>(x) - b.origin_x) * b.inv_cell_x),
                               0, b.gw - 1)
                         : 0;
            const i32 scz =
                b.gh > 1 ? std::clamp(
                               static_cast<i32>((static_cast<f64>(z) - b.origin_z) * b.inv_cell_z),
                               0, b.gh - 1)
                         : 0;
            const i32 max_r = std::max({scx, b.gw - 1 - scx, scz, b.gh - 1 - scz});

            const auto scan_cell = [&](i32 cx, i32 cz) {
                const SpatialCell& cell =
                    b.cells[static_cast<size_t>(cz) * static_cast<size_t>(b.gw) +
                            static_cast<size_t>(cx)];
                if (cell.members.empty()) return;
                const f32 cdx = axis_gap(x, cell.min_x, cell.max_x);
                const f32 cdz = axis_gap(z, cell.min_z, cell.max_z);
                if (std::sqrt(cdx * cdx + cdz * cdz) > best_dist) {
                    return;
                }
                for (const u32 idx : cell.members) consider(idx);
            };

            scan_cell(scx, scz);
            for (i32 r = 1; r <= max_r; ++r) {
                // Exact conservative lower bound on d2 for all cells at Chebyshev distance >= r.
                constexpr f32 kInf = std::numeric_limits<f32>::infinity();
                f32 ring_min_d2 = kInf;
                if (scx - r >= 0) {
                    const f32 lim = b.prefix_max_x[static_cast<size_t>(scx - r)];
                    if (std::isfinite(lim)) {
                        const f32 d = x > lim ? x - lim : 0.0f;
                        ring_min_d2 = std::min(ring_min_d2, d * d + base_dz2);
                    }
                }
                if (scx + r < b.gw) {
                    const f32 lim =
                        b.suffix_min_x[static_cast<size_t>(scx) + static_cast<size_t>(r)];
                    if (std::isfinite(lim)) {
                        const f32 d = x < lim ? lim - x : 0.0f;
                        ring_min_d2 = std::min(ring_min_d2, d * d + base_dz2);
                    }
                }
                if (scz - r >= 0) {
                    const f32 lim = b.prefix_max_z[static_cast<size_t>(scz - r)];
                    if (std::isfinite(lim)) {
                        const f32 d = z > lim ? z - lim : 0.0f;
                        ring_min_d2 = std::min(ring_min_d2, base_dx2 + d * d);
                    }
                }
                if (scz + r < b.gh) {
                    const f32 lim =
                        b.suffix_min_z[static_cast<size_t>(scz) + static_cast<size_t>(r)];
                    if (std::isfinite(lim)) {
                        const f32 d = z < lim ? lim - z : 0.0f;
                        ring_min_d2 = std::min(ring_min_d2, base_dx2 + d * d);
                    }
                }
                if (std::sqrt(ring_min_d2) > best_dist) {
                    break;
                }

                const i32 x0 = std::max(scx - r, 0);
                const i32 x1 = std::min(scx + r, b.gw - 1);
                const i32 z0 = std::max(scz - r, 0);
                const i32 z1 = std::min(scz + r, b.gh - 1);
                if (scz - r >= 0) {
                    for (i32 cx = x0; cx <= x1; ++cx) scan_cell(cx, scz - r);
                }
                if (scz + r < b.gh) {
                    for (i32 cx = x0; cx <= x1; ++cx) scan_cell(cx, scz + r);
                }
                const i32 inner_z0 = scz - r >= 0 ? z0 + 1 : z0;
                const i32 inner_z1 = scz + r < b.gh ? z1 - 1 : z1;
                if (scx - r >= 0) {
                    for (i32 cz = inner_z0; cz <= inner_z1; ++cz) scan_cell(scx - r, cz);
                }
                if (scx + r < b.gw) {
                    for (i32 cz = inner_z0; cz <= inner_z1; ++cz) scan_cell(scx + r, cz);
                }
            }
        }

        if (best == num_units) continue;
        taken[best] = true;
        remove_unit(best);
        out.slots.push_back({units[best]->id, slot.x, slot.z, slot.weight});
        group.units.push_back(units[best]->id);
    }
    out.groups.push_back(std::move(group));
    for (size_t i = 0; i < num_units; ++i) {
        if (!taken[i]) {
            out.left_over.push_back(units[i]->id);
        }
    }
    lua_settop(L, top);
}

} // namespace

FormationPlan plan_formation(lua_State* L, const std::vector<FormationMember>& units,
                             const PushFormationMember& push, const std::string& script,
                             std::optional<f32> facing, i32& max_size) {
    FormationPlan plan;
    std::vector<const FormationMember*> all;
    for (const FormationMember& u : units) {
        if (std::isfinite(u.position.x) && std::isfinite(u.position.y) &&
            std::isfinite(u.position.z)) {
            all.push_back(&u);
            max_size = std::max(max_size, u.size);
        }
    }
    if (!L || all.empty()) {
        return plan;
    }
    std::optional<Quaternion> orientation;
    std::optional<Quaternion> turn;
    if (facing) {
        orientation = heading_quaternion(*facing);
        turn = turn_to(*orientation, all);
    }
    for (const bool air : {false, true}) {
        std::vector<const FormationMember*> layer;
        for (const FormationMember* u : all) {
            if (u->air == air) {
                layer.push_back(u);
            }
        }
        if (!layer.empty()) {
            run_formation_script(L, layer, push, script, orientation, turn, max_size, plan);
        }
    }
    std::sort(plan.slots.begin(), plan.slots.end(),
              [](const FormationSlot& a, const FormationSlot& b) { return a.unit_id < b.unit_id; });
    return plan;
}

} // namespace osc::sim
