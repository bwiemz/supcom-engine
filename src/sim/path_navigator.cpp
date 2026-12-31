#include "sim/path_navigator.hpp"

#include "map/terrain.hpp"
#include "sim/occupancy.hpp"
#include "sim/path_tables.hpp"
#include "sim/path_walk.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <limits>

namespace osc::sim::path {

namespace {

constexpr f32 kInfinity = std::numeric_limits<f32>::infinity();
constexpr i32 kMaxInstantWork = 500; // path_MaxInstantWorkUnits

f32 cell_distance(Cell a, Cell b) {
    const auto dx = static_cast<f32>(a.x - b.x);
    const auto dz = static_cast<f32>(a.z - b.z);
    return std::sqrt(dx * dx + dz * dz);
}

i32 manhattan(Cell a, Cell b) {
    return std::abs(a.x - b.x) + std::abs(a.z - b.z);
}

NavGoal single_cell_goal(Cell c) {
    return {{c.x, c.z, c.x + 1, c.z + 1}, {}};
}

Cell goal_centre(const NavGoal& g) {
    return {static_cast<i16>((g.outer.x0 + g.outer.x1) / 2),
            static_cast<i16>((g.outer.z0 + g.outer.z1) / 2)};
}

/// The binary's 0x005B4C40: the cell `dist` along the way from `from` to
/// `to`, each axis truncated toward zero, the cells read as 16 bits
/// unsigned (so a cell past the map's low edge wraps, as Moho's does).
/// (Its x87 runs at double precision, as MSVC sets it.)
Cell cell_toward(Cell from, Cell to, f32 dist) {
    const auto fx = static_cast<i32>(static_cast<u16>(from.x));
    const auto fz = static_cast<i32>(static_cast<u16>(from.z));
    auto dx = static_cast<f32>(static_cast<i32>(static_cast<u16>(to.x)) - fx);
    auto dz = static_cast<f32>(static_cast<i32>(static_cast<u16>(to.z)) - fz);
    const f32 length_sq = dx * dx + dz * dz;
    if (length_sq != 0.0f) {
        const double scale = static_cast<double>(dist) / std::sqrt(static_cast<double>(length_sq));
        dx = static_cast<f32>(static_cast<double>(dx) * scale);
        dz = static_cast<f32>(static_cast<double>(dz) * scale);
    }
    return {static_cast<i16>(static_cast<u16>(fx + static_cast<i32>(dx))),
            static_cast<i16>(static_cast<u16>(fz + static_cast<i32>(dz)))};
}

SearchType search_type(i32 mode) {
    switch (mode) {
    case 1: return SearchType::Initial;
    case 2: return SearchType::Repath;
    case 3: return SearchType::Leader;
    default: return SearchType::None;
    }
}

} // namespace

void PathNavigator::set_unit(const blueprints::Footprint& fp, i32 footprint_class, bool on_water) {
    footprint_ = fp;
    on_water_ = on_water;
    finder_.set_unit(fp, footprint_class, on_water);
}

void PathNavigator::set_goal(const NavGoal& goal, f32 x, f32 z) {
    reset();
    // Moho's ConfigureGoal (formation and leader state aside).
    goal_ = goal;
    extended_probe_ = false;
    target_within_one_cell_ = false;
    set_current(x, z);
    // BeginThinking: the search is asked on the next update.
    state_ = State::Thinking;
    request_mode_ = 0;
    request_countdown_ = 1;
}

PathNavigator::Probe PathNavigator::can_path_to(const blueprints::Footprint& fp,
                                                i32 footprint_class, bool on_water,
                                                const PathWorld& world, PathTables& tables,
                                                const NavGoal& goal, f32 x, f32 z) {
    const OccupancyRect at = footprint_rect(fp, x, z);
    PathFinder finder;
    finder.set_unit(fp, footprint_class, on_water);
    finder.prepare_probe(world, {static_cast<i16>(at.x0), static_cast<i16>(at.z0)}, x, z);
    finder.set_goal(goal);
    if (!finder.goal_fits()) {
        return {};
    }
    PathSearch search;
    search.begin(finder);
    i32 budget = kMaxInstantWork;
    const PathSearch::Step step = search.run(tables, budget);
    search.finish(step == PathSearch::Step::GoalReached);
    return {finder.reached(), finder.path().empty() ? Cell{} : finder.path().back()};
}

void PathNavigator::reset() {
    target_ = current_;
    if (finder_.listener() == this) finder_.listen(nullptr);
    finder_.leave_queue();
    finder_.clear_history();
    if (owner_) {
        owner_->on_path_reset();
    }
    state_ = State::Idle;
    retry_delay_ = 0;
    search_fail_count_ = 0;
    no_forward_fail_count_ = 0;
    repath_requested_ = false;
    extended_probe_ = false;
    target_within_one_cell_ = false;
    pathfinding_ = false;
    goal_problem_ = false;
}

f32 PathNavigator::target_x() const {
    return static_cast<f32>(target_.x) + static_cast<f32>(footprint_.size_x) * 0.5f;
}

f32 PathNavigator::target_y() const {
    return ground_at(target_x(), target_z());
}

f32 PathNavigator::target_z() const {
    return static_cast<f32>(target_.z) + static_cast<f32>(footprint_.size_z) * 0.5f;
}

f32 PathNavigator::ground_at(f32 x, f32 z) const {
    if (!world_.terrain) {
        return 0.0f;
    }
    const map::Terrain& t = *world_.terrain;
    const f32 ground = t.get_terrain_height(x, z);
    const bool seabed = (footprint_.caps & blueprints::occupancy::kSeabed) != 0;
    return seabed || !t.has_water() ? ground : std::max(t.water_elevation(), ground);
}

bool PathNavigator::cell_in_goal(Cell c) const {
    const OccupancyRect& o = goal_.outer;
    return o.x0 <= c.x && c.x < o.x1 && o.z0 <= c.z && c.z < o.z1;
}

void PathNavigator::set_current(f32 x, f32 z) {
    const OccupancyRect at = footprint_rect(footprint_, x, z);
    current_ = {static_cast<i16>(at.x0), static_cast<i16>(at.z0)};
}

const BlockerOwner* PathNavigator::resolve_blocker_owner(NavQueryCtx* ctx) const {
    if (!ctx || !world_.blockers) return nullptr;
    if (!ctx->blocker_tried) {
        ctx->blocker_tried = true;
        ctx->has_blocker_owner = world_.blockers->prepare_owner(world_.owner, ctx->blocker_owner);
    }
    return ctx->has_blocker_owner ? &ctx->blocker_owner : nullptr;
}

bool PathNavigator::can_occupy(Cell from, Cell to, const NavQueryCtx* ctx) const {
    if (!world_.terrain || !world_.grid) return false;
    // A longer step can't be answered by one cell: sweep it.
    if (manhattan(from, to) > 1)
        return cell_step_clear(footprint_, on_water_, *world_.terrain, *world_.grid, from, to,
                               world_.caps_cache);
    u8 caps = (ctx && ctx->caps_entry)
                  ? static_cast<const TerrainCapsCache::Entry*>(ctx->caps_entry)->get(to.x, to.z)
                  : (world_.caps_cache
                         ? world_.caps_cache->lookup(footprint_, *world_.terrain, to.x, to.z)
                         : map_caps(footprint_, *world_.terrain, to.x, to.z));
    caps = mobile_caps(footprint_, *world_.terrain, to.x, to.z, caps);
    if (on_water_) caps = static_cast<u8>(caps & ~blueprints::occupancy::kSub);
    return footprint_fits(footprint_, *world_.terrain, *world_.grid, to.x, to.z, caps) != 0;
}

bool PathNavigator::can_transition(Cell from, Cell to, NavQueryCtx* ctx) const {
    if (!world_.grid) return false;
    // Moho's CanPathCellTransition, which asks only about mobile units
    // (PathTransitionBlocked; the extended probe minds them all): on the
    // spot, whether one stands there; across, whether one stands between
    // the two cells' centres.
    if (!world_.blockers) return true;
    const i32 mode = extended_probe_ ? 2 : 1;
    const BlockerOwner* owner = resolve_blocker_owner(ctx);
    if (from == to) {
        return owner ? !world_.blockers->unit_blocked_prepared(*owner, from, mode)
                     : !world_.blockers->unit_blocked(world_.owner, from, mode);
    }
    const f32 hx = static_cast<f32>(footprint_.size_x) * 0.5f;
    const f32 hz = static_cast<f32>(footprint_.size_z) * 0.5f;
    const WorldPoint a{static_cast<f32>(from.x) + hx, 0.0f, static_cast<f32>(from.z) + hz};
    const WorldPoint b{static_cast<f32>(to.x) + hx, 0.0f, static_cast<f32>(to.z) + hz};
    return owner ? !world_.blockers->swept_blocked_prepared(*owner, a, b, mode)
                 : !world_.blockers->swept_blocked(world_.owner, a, b, mode);
}

bool PathNavigator::can_reach_from_current(Cell to, NavQueryCtx* ctx) const {
    // Moho's CanReachCellFromCurrent: no mobile unit across the way from
    // where the unit stands to the cell's centre on the ground there, then
    // the cell's own transition.
    if (world_.blockers && world_.terrain) {
        const f32 x = static_cast<f32>(to.x) + static_cast<f32>(footprint_.size_x) * 0.5f;
        const f32 z = static_cast<f32>(to.z) + static_cast<f32>(footprint_.size_z) * 0.5f;
        const f32 y = ground_at(x, z);
        const i32 mode = extended_probe_ ? 2 : 1;
        const WorldPoint from{unit_.x, unit_.y, unit_.z};
        const WorldPoint dest{x, y, z};
        const BlockerOwner* owner = resolve_blocker_owner(ctx);
        const bool blocked = owner
                                 ? world_.blockers->swept_blocked_prepared(*owner, from, dest, mode)
                                 : world_.blockers->swept_blocked(world_.owner, from, dest, mode);
        if (blocked) return false;
    }
    return can_transition(to, to, ctx);
}

bool PathNavigator::update_forward_probe(NavQueryCtx* ctx) {
    forward_probe_ = can_occupy(current_, current_, ctx) && can_reach_from_current(current_, ctx);
    return forward_probe_;
}

void PathNavigator::prepend_cells(const Cell* data, size_t count) {
    if (count == 0) return;
    if (count <= path_head_) {
        path_head_ -= count;
        std::copy_n(data, count, path_.data() + path_head_);
        return;
    }
    const size_t tail = path_.size() - path_head_;
    if (tail == 0) {
        path_.assign(data, data + count);
        path_head_ = 0;
        return;
    }
    const size_t total = count + tail;
    if (total <= path_.capacity()) {
        path_.resize(total);
        std::move_backward(path_.begin() + static_cast<std::ptrdiff_t>(path_head_),
                           path_.begin() + static_cast<std::ptrdiff_t>(path_head_ + tail),
                           path_.end());
        std::copy_n(data, count, path_.data());
    } else {
        std::vector<Cell> merged;
        merged.reserve(total);
        merged.insert(merged.end(), data, data + count);
        merged.insert(merged.end(), path_.begin() + static_cast<std::ptrdiff_t>(path_head_),
                      path_.end());
        path_ = std::move(merged);
    }
    path_head_ = 0;
}

i32 PathNavigator::consume_prefix(i32 count) {
    const auto size = static_cast<i32>(path_size());
    const i32 n = std::clamp(count, 0, size);
    path_head_ += static_cast<size_t>(n);
    if (path_head_ >= path_.size()) {
        clear_path();
        retry_delay_ = 0;
    }
    const i32 updated = last_node_index_ - n;
    last_node_index_ = updated <= -1 ? -1 : updated;
    return updated;
}

i32 PathNavigator::direct_prefix_span(NavQueryCtx* ctx) {
    if (path_empty()) return 0;
    if (current_ == path_at(0) && path_size() > 1) consume_prefix(1);
    if (path_empty()) return 0;
    const Cell first = path_at(0);
    if (std::abs(first.x - current_.x) > 1 || std::abs(first.z - current_.z) > 1 ||
        !can_occupy(current_, first, ctx) || !can_reach_from_current(first, ctx))
        return 0;
    // The run of cells on, in the first step's direction, it can reach.
    const i32 hx = first.x - current_.x;
    const i32 hz = first.z - current_.z;
    i32 best = 0;
    const size_t count = path_size();
    for (size_t i = 1; i < count; ++i) {
        const Cell prev = path_at(i - 1);
        const Cell cell = path_at(i);
        if (cell.x - prev.x != hx || cell.z - prev.z != hz) break;
        if (!can_occupy(current_, cell, ctx) || !can_reach_from_current(cell, ctx)) break;
        best = static_cast<i32>(i);
    }
    return best;
}

void PathNavigator::set_target_point(i32 index) {
    consume_prefix(index);
    if (path_empty()) return;
    target_ = path_at(0);
    state_ = State::HasPath;
    retry_delay_ = 0;
    target_within_one_cell_ = manhattan(current_, target_) <= 1;
}

bool PathNavigator::try_advance_target_point(NavQueryCtx* ctx) {
    const i32 first = forward_probe_ ? std::max(0, direct_prefix_span(ctx)) : 0;
    const auto size = static_cast<i32>(path_size());
    if (size <= 0) return false;
    // The farthest of the next ten (or the straight run) under 50 cells off
    // it can slide straight to (FAF's exe makes the 50 a setting); with no
    // forward probe, only the next one.
    const i32 furthest =
        forward_probe_ ? std::min(size - 1, std::max(10, first)) : std::min(size - 1, 1);
    i32 selected = -1;
    for (i32 i = furthest; i >= first; --i) {
        const Cell cand = path_at(static_cast<size_t>(i));
        if (i != first && cell_distance(current_, cand) >= world_.personal_pos_max_distance)
            continue;
        const bool occupy = can_occupy(current_, cand, ctx);
        const bool clear = manhattan(current_, cand) > 1 ? can_reach_from_current(cand, ctx)
                                                         : can_transition(cand, cand, ctx);
        if (occupy && clear) {
            forward_probe_ = true;
            selected = i;
            break;
        }
        if (!forward_probe_ && !repath_requested_) {
            selected = i;
            break;
        }
    }
    if (selected < first) {
        if (extended_probe_ && furthest > 0) {
            set_target_point(0);
            extended_probe_ = false;
            return true;
        }
        if (first > 0) consume_prefix(first - 1);
        return false;
    }
    // (The binary measures to the path's first cell here, and on success
    // clears the extended probe, 0x005B6512; faf-re's text has the target
    // cell, and clears the within-one-cell flag SetTargetPoint just set.)
    if (selected == 0 && furthest > first && path_size() > 1 &&
        !can_transition(path_at(0), path_at(1), ctx) &&
        cell_distance(current_, path_at(0)) < 10.0f) {
        consume_prefix(1);
        return false;
    }
    if (no_progress_ticks_ <= 30 || selected > 0) {
        set_target_point(selected);
        extended_probe_ = false;
        return true;
    }
    return false;
}

bool PathNavigator::way_ahead_blocked(f32 dist, NavQueryCtx* ctx) const {
    // Only from ground it fits now (OCCUPY_FootprintFits, its map caps).
    if (!world_.terrain || !world_.grid) return false;
    const u8 caps =
        (ctx && ctx->caps_entry)
            ? static_cast<const TerrainCapsCache::Entry*>(ctx->caps_entry)
                  ->get(current_.x, current_.z)
            : (world_.caps_cache
                   ? world_.caps_cache->lookup(footprint_, *world_.terrain, current_.x, current_.z)
                   : map_caps(footprint_, *world_.terrain, current_.x, current_.z));
    if (footprint_fits(footprint_, *world_.terrain, *world_.grid, current_.x, current_.z, caps) ==
        0)
        return false;
    // As far as four times its top speed in cells, or its footprint's span.
    const auto span = static_cast<f32>(std::max(footprint_.size_x, footprint_.size_z));
    const f32 reach = std::max(span * 4.0f, unit_.max_speed * 4.0f);
    const Cell ahead = dist > reach ? cell_toward(current_, target_, reach) : target_;
    // Ground it won't fit on the way, or a unit there: it asks again. One
    // that turns wider than it turns fast asks again every 10 ticks anyway.
    if (!can_occupy(current_, ahead, ctx) || !can_transition(current_, ahead, ctx)) return true;
    return unit_.turns_wide && unit_.tick > last_repath_tick_ + 10;
}

void PathNavigator::queue_search(SearchType type, const NavGoal& goal, bool* deferred_queue) {
    finder_.prepare(world_, type, current_, unit_.x, unit_.z);
    finder_.set_goal(goal);
    if (deferred_queue) {
        *deferred_queue = true;
    } else if (queue_) {
        queue_->queue(finder_);
    }
    finder_.listen(this);
}

void PathNavigator::request_path(i32 mode, bool* deferred_queue, NavQueryCtx* ctx) {
    request_mode_ = mode;
    last_blocked_cell_ = 0;
    retry_delay_ = 0;
    repath_requested_ = false;
    if (owner_) {
        owner_->on_path_request(*this);
        if (ctx) {
            *ctx = query_ctx();
        }
    }
    pathfinding_ = true;
    queue_search(search_type(mode), goal_, deferred_queue);
    state_ = State::Searching;
    target_within_one_cell_ = false;
    update_forward_probe(ctx);
}

void PathNavigator::request_continuation(i32 mode, bool* deferred_queue, NavQueryCtx* ctx) {
    if (path_empty()) {
        reset();
        return;
    }
    if (current_ == path_at(0)) {
        consume_prefix(1);
        if (path_empty()) {
            reset();
            return;
        }
    }
    // The cells it is on or beside go, and so do those it can't stand on:
    // ground it won't fit, or a unit there. It asks the way to the first
    // it can. (The binary, 0x005B5781; faf-re's text stops at a unit.)
    while (path_size() > 1) {
        const Cell first = path_at(0);
        if (can_occupy(first, first, ctx) && can_transition(first, first, ctx) &&
            manhattan(first, current_) > 1)
            break;
        consume_prefix(1);
    }
    update_forward_probe(ctx);
    if (unit_.attacking) mode = 3;
    if (mode == 3) extended_probe_ = true;
    target_within_one_cell_ = false;
    if (path_empty()) return;
    // The way from here to its next cell.
    queue_search(search_type(mode), single_cell_goal(path_at(0)), deferred_queue);
    state_ = State::Continuing;
    retry_delay_ = 0;
}

bool PathNavigator::may_stop(f32 x, f32 z, bool moved, bool immobile) const {
    if (state_ == State::Idle || state_ == State::Failed) return true;
    if (request_countdown_ > 0) return false;
    const OccupancyRect at = footprint_rect(footprint_, x, z);
    const Cell cur{static_cast<i16>(at.x0), static_cast<i16>(at.z0)};
    if (retry_delay_ > 0) {
        if (retry_delay_ > 1) return false;
        return path_empty() || (path_size() == 1 && cur == path_at(0));
    }
    if (state_ != State::HasPath && state_ != State::FollowingLeader) return false;
    // update_impl's stop on no progress needs the count past 30 after this tick's step, which
    // resets it to 0 for a unit that moved or is immobile. Also guard paths with <= 2 cells left
    // where try_advance_target_point() + request_continuation() can consume to empty -> Idle.
    const bool no_progress_stop = no_progress_ticks_ >= 30 && !moved && !immobile;
    return path_size() <= 2 || cur == path_back() || no_progress_stop;
}

PathNavigator::NavQueryCtx PathNavigator::query_ctx() const {
    NavQueryCtx ctx{};
    if (world_.caps_cache && world_.terrain) {
        ctx.caps_entry = world_.caps_cache->find_entry(footprint_, *world_.terrain);
    }
    return ctx;
}

bool PathNavigator::update_deferred(const NavUnit& unit, const PathWorld& world, PathQueue& queue) {
    bool queued = false;
    update_impl(unit, world, queue, &queued);
    return queued;
}

void PathNavigator::update(const NavUnit& unit, const PathWorld& world, PathQueue& queue) {
    update_impl(unit, world, queue, nullptr);
}

void PathNavigator::update_impl(const NavUnit& unit, const PathWorld& world, PathQueue& queue,
                                bool* deferred_queue) {
    unit_ = unit;
    world_ = world;
    queue_ = &queue;
    set_current(unit.x, unit.z);
    NavQueryCtx qctx = query_ctx();
    if (request_countdown_ > 0) {
        if (--request_countdown_ == 0) request_path(request_mode_, deferred_queue, &qctx);
        target_ = current_;
        return;
    }
    if (retry_delay_ > 0) {
        if (--retry_delay_ == 0) request_continuation(2, deferred_queue, &qctx);
        return;
    }
    // Cells behind it go.
    while (path_size() > 1) {
        const Cell first = path_at(0);
        const Cell second = path_at(1);
        if (cell_distance(current_, first) < cell_distance(current_, second) ||
            !can_reach_from_current(second, &qctx))
            break;
        consume_prefix(1);
    }
    if (state_ != State::HasPath && state_ != State::FollowingLeader) {
        target_ = current_;
        return;
    }
    if (path_empty()) {
        state_ = State::Failed;
        retry_delay_ = 0;
        target_ = current_;
        return;
    }
    if (current_ == path_back()) {
        clear_path();
        state_ = State::Idle;
        retry_delay_ = 0;
        target_ = current_;
        return;
    }
    // From here the binary (0x005B4F76 on) and faf-re's text part ways: the
    // text advances the target every tick and repaths when the target is
    // more than the threshold away; the binary advances it only in the
    // branch below, entered once the unit is within the threshold.
    //
    // A submarine on a new layer asks the way on again (the binary asks only
    // of a MotionType RULEUMT_SurfacingSub; a new goal keeps the layer it
    // last pathed on).
    if (unit.surfacing_sub && unit.layer != last_layer_) {
        last_layer_ = unit.layer;
        request_continuation(2, deferred_queue, &qctx);
        return;
    }
    // Once every 7 ticks (its id's turn) it looks down the way to its
    // target; blocked, it asks again before it gets there, not at the wall.
    bool repath = repath_requested_;
    const f32 dist = cell_distance(current_, target_);
    if (current_ != target_ && !target_within_one_cell_ && !repath &&
        unit.tick % 7 == unit.probe_bucket && way_ahead_blocked(dist, &qctx))
        repath = true;
    if (!unit.moved && !unit.immobile) ++no_progress_ticks_;
    else no_progress_ticks_ = 0;
    // Halfway to its target cell (the threshold is half the way it had; a
    // new path's is infinite), it looks for the next one.
    if (repath_threshold_ >= dist || repath || no_progress_ticks_ > 30) {
        last_repath_tick_ = unit.tick;
        const Cell aimed = target_; // as it was before the advance
        if (try_advance_target_point(&qctx)) {
            repath_threshold_ = cell_distance(current_, target_) * 0.5f;
            repath_requested_ = false;
            return;
        }
        // Stuck a second and a half: it stops there, as arrived.
        if (no_progress_ticks_ > 30) {
            clear_path();
            state_ = State::Idle;
            retry_delay_ = 0;
            target_ = current_;
            return;
        }
        if (repath_requested_) {
            repath_requested_ = false;
            request_continuation(3, deferred_queue, &qctx);
            return;
        }
        // Making for its last cell with a unit standing there, it waits 10
        // ticks rather than ask each tick. FAF's exe reads the target cell
        // here (0x005AEB48, mTargetPos before TryAdvanceTargetPoint; faf-re's
        // text has the unit's own cell, which never gets this far), and
        // passes it as a world point, as is.
        if (!path_empty() && aimed == path_back() && !unit.waiting_for_transport &&
            world_.blockers) {
            const f32 ax = static_cast<f32>(static_cast<u16>(aimed.x));
            const f32 az = static_cast<f32>(static_cast<u16>(aimed.z));
            const BlockerOwner* owner = resolve_blocker_owner(&qctx);
            const bool blocked = owner
                                     ? world_.blockers->unit_blocked_at_prepared(*owner, ax, az, 1)
                                     : world_.blockers->unit_blocked_at(world_.owner, ax, az, 1);
            if (blocked) {
                retry_delay_ = 10;
                return;
            }
        }
        request_continuation(2, deferred_queue, &qctx);
    }
}

void PathNavigator::on_path_event(bool /*reached*/, const std::vector<Cell>& cells) {
    if (state_ == State::Searching) {
        path_ = cells;
        path_head_ = 0;
        pathfinding_ = false;
        if (path_empty()) {
            state_ = State::Failed;
            retry_delay_ = 0;
            goal_problem_ = true;
            return;
        }
        // Moho's CanOccupyTargetCell.
        if (!cell_in_goal(path_back())) {
            goal_problem_ = true;
            const Cell centre = goal_centre(goal_);
            if (can_occupy(centre, centre)) {
                path_.push_back(centre);
            }
        }
        search_fail_count_ = 0;
        retry_delay_ = 0;
        repath_threshold_ = kInfinity;
        state_ = State::HasPath;
        finder_.set_type(SearchType::None);
        return;
    }
    if (state_ != State::Continuing) return;

    const auto incoming = static_cast<i32>(cells.size());
    if (incoming == 0) {
        if (search_fail_count_ >= 3) {
            ++no_forward_fail_count_;
            if (no_forward_fail_count_ >= 3) {
                state_ = State::Failed;
                retry_delay_ = 0;
            } else {
                search_fail_count_ = 0;
                request_path(1);
            }
            return;
        }
        ++search_fail_count_;
        retry_delay_ = 10;
        return;
    }
    // It ends on the path's next cell: the way there goes in front.
    bool merged = false;
    if (!path_empty() && cells.back() == path_at(0)) {
        last_blocked_cell_ = 0;
        search_fail_count_ = 0;
        if (incoming > 1) prepend_cells(cells.data(), static_cast<size_t>(incoming - 1));
        merged = true;
    }
    if (!merged) {
        if (!path_empty() && incoming <= 2) {
            const Cell first = path_at(0);
            if (can_occupy(first, first) && can_transition(first, first)) {
                // Short of a cell it could stand on twice running: give up.
                const u32 packed = pack_cell(first);
                if (last_blocked_cell_ == packed) {
                    state_ = State::Failed;
                    retry_delay_ = 0;
                    search_fail_count_ = 0;
                    return;
                }
                last_blocked_cell_ = packed;
            } else {
                if (search_fail_count_ < 3) {
                    ++search_fail_count_;
                    retry_delay_ = 10;
                    return;
                }
                state_ = State::Failed;
                retry_delay_ = 0;
                search_fail_count_ = 0;
                return;
            }
        }
        prepend_cells(cells.data(), static_cast<size_t>(incoming));
    }
    // (Its count of searches that found no way on runs on: only a reset
    // clears it, in the binary as in faf-re's ResetPathState.)
    retry_delay_ = 0;
    repath_threshold_ = kInfinity;
    finder_.set_type(SearchType::None);
    const i32 added = incoming - (merged ? 1 : 0);
    last_node_index_ = last_node_index_ < 0 ? added : last_node_index_ + added;
    state_ = State::HasPath;
}

void PathNavigator::fingerprint(Fnv& f) const {
    finder_.fingerprint(f);
    mix_footprint(f, footprint_);
    f.mix(on_water_ ? 1 : 0);
    // The unit as it last saw it: what an answer arriving between updates
    // searches from.
    f.mix_f32(unit_.x);
    f.mix_f32(unit_.y);
    f.mix_f32(unit_.z);
    f.mix(static_cast<u64>(unit_.layer) << 8 | static_cast<u64>(unit_.moved ? 1 : 0) |
          static_cast<u64>(unit_.immobile ? 1 : 0) << 1 |
          static_cast<u64>(unit_.attacking ? 1 : 0) << 2 |
          static_cast<u64>(unit_.waiting_for_transport ? 1 : 0) << 3);
    f.mix(static_cast<u8>(state_));
    mix_rect(f, goal_.outer);
    mix_rect(f, goal_.inner);
    f.mix(path_size());
    for (const Cell c : path()) f.mix(pack_cell(c));
    f.mix(pack_cell(current_));
    f.mix(pack_cell(target_));
    f.mix(last_blocked_cell_);
    f.mix(last_layer_);
    f.mix(static_cast<u32>(last_node_index_));
    f.mix(static_cast<u32>(search_fail_count_));
    f.mix(static_cast<u32>(retry_delay_));
    f.mix(static_cast<u32>(no_forward_fail_count_));
    f.mix_f32(repath_threshold_);
    f.mix(last_repath_tick_);
    f.mix(static_cast<u32>(no_progress_ticks_));
    f.mix(static_cast<u64>(forward_probe_ ? 1 : 0) |
          static_cast<u64>(repath_requested_ ? 1 : 0) << 1 |
          static_cast<u64>(extended_probe_ ? 1 : 0) << 2 |
          static_cast<u64>(target_within_one_cell_ ? 1 : 0) << 3 |
          static_cast<u64>(pathfinding_ ? 1 : 0) << 4 |
          static_cast<u64>(goal_problem_ ? 1 : 0) << 5);
    f.mix(static_cast<u32>(request_mode_));
    f.mix(static_cast<u32>(request_countdown_));
}

} // namespace osc::sim::path
