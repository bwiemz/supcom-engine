#include "sim/navigator.hpp"
#include "core/dmath.hpp"
#include "core/prefetch.hpp"
#include "core/worker_pool.hpp"
#include "sim/air_combat.hpp"
#include "sim/army_brain.hpp"
#include "sim/entity_registry.hpp"
#include "sim/flight_math.hpp"
#include "sim/path_tables.hpp"
#include "sim/prepare_move.hpp"
#include "sim/sim_state.hpp"
#include "sim/steering.hpp"
#include "sim/unit.hpp"
#include "map/pathfinder.hpp"
#include "map/terrain.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>
#include <spdlog/spdlog.h>

namespace osc::sim {

void Navigator::set_goal(const Vector3& pos, const map::Pathfinder* pathfinder,
                         const Vector3& current_pos, const std::string& layer, f32 draft,
                         bool amphibious, const OccupancyRect* square, bool anew) {
    ended_ = false;
    // Moho pathing: the goal is taken up by navigate() in the next army phase, where its
    // footprint is to hand (Moho's SetGoal only sets it thinking).
    if (takes_moho_goals() && layer != "Air") {
        moho_regoal_ = moho_regoal_ || (anew && moho_active_ && moho_steering_);
        const bool same = moho_active_ && !moho_regoal_ && pos.x == goal_.x && pos.z == goal_.z &&
                          (square != nullptr) == moho_square_set_;
        goal_ = pos;
        moho_square_set_ = square != nullptr;
        moho_square_ = square ? *square : OccupancyRect{};
        moho_pending_ = true;
        moho_layer_ = layer;
        moho_draft_ = draft;
        moho_amphibious_ = amphibious;
        if (!same) set_status(Status::WaitingForPath);
        return;
    }
    reset_moho();
    set_goal_grid(pos, pathfinder, current_pos, layer, draft, amphibious);
}

void Navigator::set_goal_grid(const Vector3& pos, const map::Pathfinder* pathfinder,
                              const Vector3& current_pos, const std::string& layer, f32 draft,
                              bool amphibious) {
    goal_ = pos;
    reset_steering();
    waypoints_.clear();
    waypoint_index_ = 0;
    best_dist_ = 1e30f;
    stalled_ = 0;

    // Air units skip pathfinding — straight line
    if (layer == "Air" || !pathfinder) {
        air_hold_set_ = false; // CUnitMotion::SetTarget works the facing out anew
        waypoints_.push_back(pos);
        set_status(Status::Moving);
        return;
    }

    // Same unreachable question as last time? Answer from the memo.
    auto near = [](const Vector3& a, const Vector3& b) {
        const f32 dx = a.x - b.x, dz = a.z - b.z;
        return dx * dx + dz * dz < 1.0f;
    };
    if (has_failed_request_ && near(pos, failed_goal_) &&
        near(current_pos, failed_from_) &&
        ++suppressed_requests_ < FAILED_PATH_RETRY_CALLS) {
        set_status(Status::Idle);
        return;
    }
    has_failed_request_ = false;
    suppressed_requests_ = 0;

    auto result = pathfinder->find_path(
        current_pos.x, current_pos.z, pos.x, pos.z, layer, draft, amphibious);

    if (result.found && !result.waypoints.empty()) {
        waypoints_ = std::move(result.waypoints);
        spdlog::trace("Navigator: path found with {} waypoints", waypoints_.size());
    } else if (result.throttled) {
        // Budget exhausted — don't fall back to straight-line (would clip walls).
        // Keep the goal and report "busy" so the command survives; its handler
        // re-requests the path next tick because is_moving() is false. (Going
        // Idle here made Move orders pop as if arrived and spun Patrol forever.)
        spdlog::trace("Navigator: pathfinding throttled, will retry next tick");
        set_status(Status::WaitingForPath);
        return;
    } else {
        // Nowhere reachable to go (enclosed, or no passable cell near the
        // goal). Stay put: the old straight-line fallback drove units
        // through cliffs and buildings.
        spdlog::trace("Navigator: no reachable destination, not moving");
        has_failed_request_ = true;
        failed_goal_ = pos;
        failed_from_ = current_pos;
        set_status(Status::Idle);
        return;
    }

    set_status(Status::Moving);
}

void Navigator::set_goal(const Vector3& pos) {
    ended_ = false;
    reset_moho();
    goal_ = pos;
    reset_steering();
    waypoints_.clear();
    waypoint_index_ = 0;
    best_dist_ = 1e30f;
    stalled_ = 0;
    waypoints_.push_back(pos);
    set_status(Status::Moving);
}

void Navigator::set_air_target(const Vector3& at) {
    air_goal_ = at;
    if (!waypoints_.empty()) {
        waypoints_.back() = at;
    }
}

void Navigator::abort_move(bool keep_spline) {
    ended_ = false;
    air_hold_set_ = false;
    reset_moho(keep_spline);
    set_status(Status::Idle);
    waypoints_.clear();
    waypoint_index_ = 0;
    reset_steering();
}

Vector3 Navigator::goal_pos(const Unit& unit) const {
    if (status_ == Status::Idle) {
        return unit.position();
    }
    if (unit.can_fly()) {
        return air_goal_;
    }
    if (!moho_active_) {
        return goal_;
    }
    const blueprints::Footprint& fp = unit.footprint();
    const OccupancyRect& at = moho_.goal().outer;
    return {static_cast<f32>(at.x0) + static_cast<f32>(fp.size_x) * 0.5f, goal_.y,
            static_cast<f32>(at.z0) + static_cast<f32>(fp.size_z) * 0.5f};
}

void Navigator::reset_steering() {
    collision_ = {};
    next_check_ = 0;
    sidestep_ = false;
    sidestep_index_ = 0;
    hold_ticks_ = 0;
    held_for_ = EntityId();
    gear_fresh_ = true; // its next target chooses its gear again
    steer_epoch_ += 2;
}

void Navigator::path_ahead(const Vector3& from, f32 speed, f32 top_speed, f32 accel, int nodes,
                           std::vector<Vector3>& out) const {
    out.clear();
    if (status_ != Status::Moving || waypoint_index_ >= waypoints_.size() || nodes <= 0) return;
    // On Moho's spline, its nodes from the next are where it will be (CheckCollisions).
    if (moho_active_ && has_spline_ && !spline_.empty()) {
        for (size_t k = spline_.current();
             k < spline_.nodes().size() && static_cast<int>(out.size()) < nodes; ++k)
            out.push_back(spline_.nodes()[k].position);
        return;
    }
    constexpr f32 kTick = 0.1f;
    Vector3 p = from;
    f32 v = std::abs(speed);
    size_t i = waypoint_index_;
    out.push_back(p); // where it is: the path's current node
    while (static_cast<int>(out.size()) < nodes && i < waypoints_.size()) {
        v = accel > 0 ? std::min(top_speed, v + accel * kTick) : top_speed;
        f32 left = v * kTick;
        while (left > 0 && i < waypoints_.size()) {
            const f32 dx = waypoints_[i].x - p.x, dz = waypoints_[i].z - p.z;
            const f32 d = std::sqrt(dx * dx + dz * dz);
            if (d <= left) {
                p.x = waypoints_[i].x;
                p.z = waypoints_[i].z;
                left -= d;
                ++i;
            } else {
                p.x += dx / d * left;
                p.z += dz / d * left;
                left = 0;
            }
        }
        out.push_back(p);
    }
}

void Navigator::sidestep(const Vector3& point) {
    if (status_ != Status::Moving || waypoint_index_ > waypoints_.size()) return;
    waypoints_.insert(waypoints_.begin() + static_cast<std::ptrdiff_t>(waypoint_index_), point);
    sidestep_ = true;
    sidestep_index_ = waypoint_index_;
}

void Navigator::hold(int ticks, EntityId for_id) {
    hold_ticks_ = std::max(ticks, 1);
    held_for_ = for_id;
}

bool Navigator::update(Unit& unit, f32 max_speed, f64 dt, const map::Terrain* terrain) {
    drove_moho_ = false;
    if (unit.is_air_unit()) return slide(unit, max_speed, dt, terrain);
    if (moho_pending_ || moho_active_ || motion_node_set_) {
        drove_moho_ = true;
        return drive_moho(unit, max_speed, dt, terrain);
    }
    return drive(unit, max_speed, dt, terrain);
}

bool Navigator::takes_moho_goals() const {
    return sim_ && sim_->moho_pathing() && sim_->path_tables();
}

void Navigator::on_path_reset() {
    if (owner_ && owner_->is_unit() && takes_moho_goals()) {
        static_cast<Unit*>(owner_)->drop_alt_footprint();
    }
}

void Navigator::on_path_request(path::PathNavigator& nav) {
    if (!owner_ || !owner_->is_unit() || !sim_) {
        return;
    }
    auto& unit = *static_cast<Unit*>(owner_);
    unit.drop_alt_footprint();
    const blueprints::Footprint& fp = unit.footprint();
    const OccupancyRect& at = nav.goal().outer;
    const Vector3 anchor{static_cast<f32>(at.x0) + static_cast<f32>(fp.size_x) * 0.5f, goal_.y,
                         static_cast<f32>(at.z0) + static_cast<f32>(fp.size_z) * 0.5f};
    unit.choose_alt_footprint(anchor, sim_->sim_context(), true);
    nav.set_unit(unit.footprint(), unit.footprint_class(), unit.layer_enum() == UnitLayer::Water);
}

void Navigator::reset_moho(bool keep_spline) {
    if (!keep_spline) {
        spline_stop();
        through_target_ = false;
    }
    steer_dest_set_ = false;
    waypoint_refresh_ = false;
    moho_.reset();
    moho_pending_ = false;
    moho_active_ = false;
    moho_steering_ = false;
    moho_regoal_ = false;
    moho_waypoint_cell_ = {-32768, -32768};
}

namespace {

/// Moho's ELayer bits, the navigator's layer token (a ground unit's layers:
/// it never paths in orbit).
u32 layer_token(const std::string& layer) {
    if (layer == "Land") return 0x01;
    if (layer == "Seabed") return 0x02;
    if (layer == "Sub") return 0x04;
    if (layer == "Water") return 0x08;
    if (layer == "Air") return 0x10;
    return 0;
}

/// Moho's default pathcap by the map's larger side (CArmyImpl
/// ResolveDefaultPathCapacity).
i32 default_pathcap(u32 extent) {
    if (extent < 512) return 500;
    if (extent < 1024) return 1000;
    if (extent < 2048) return 2000;
    if (extent < 4096) return 10000;
    return 20000;
}

/// CAiPathFinder::GetPathcap's choice by its blueprint's motion type.
i32 unit_pathcap(const ArmyBrain& army, const Unit& unit, const map::Terrain& map) {
    using Layer = ArmyBrain::PathLayer;
    const MotionType motion = unit.motion_type_enum();
    const Layer layer = motion == MotionType::Land    ? Layer::Land
                        : motion == MotionType::Water ? Layer::Sea
                                                      : Layer::Both;
    return army.pathcap(layer).value_or(
        default_pathcap(std::max(map.map_width(), map.map_height())));
}

} // namespace

void Navigator::set_speed_through_goal(bool b) {
    speed_through_goal_ = b;
    through_target_ = force_top_speed_ ? b : top_speed_calc2_;
}

Navigator::NavTurn Navigator::nav_turn(const Unit& unit, const PathTables& tables,
                                       const map::Terrain& map, PrepareMoveCache& cache) const {
    if (!moho_pending_ && !moho_active_) return NavTurn::None;
    // One that may stop flips busy() or takes back its meetings, which others see.
    if (!busy() || !sim_->get_army(unit.army())) return NavTurn::InTurn;
    const blueprints::Footprint& fp = unit.footprint();
    if (TerrainCapsCache::cacheable(fp) && !tables.caps_cache().find_entry(fp, map)) {
        return NavTurn::InTurn; // to be prewarmed
    }
    if (moho_pending_) {
        // An order asks for its goal again each tick it is on: the move it is on already, unless
        // the place it settled on has changed (navigate()'s `same`).
        const i32 cls = unit.footprint_class();
        if (!moho_active_ || moho_regoal_ || cls < 0 || static_cast<size_t>(cls) >= tables.size()) {
            return NavTurn::InTurn;
        }
        OccupancyRect at = moho_square_;
        if (!moho_square_set_) {
            Vector3 dest = goal_;
            if (!cache.answer(unit, map, sim_->occupancy(), sim_->move_bounds(unit.army()), dest)) {
                return NavTurn::InTurn;
            }
            const OccupancyRect cell = footprint_rect(fp, dest.x, dest.z);
            at = {cell.x0, cell.z0, cell.x0 + 1, cell.z0 + 1};
        }
        if (!(moho_.goal().outer == at)) return NavTurn::InTurn;
    }
    const Vector3& pos = unit.position();
    return moho_.may_stop(pos.x, pos.z, moved_since_navigate(pos), unit.immobile())
               ? NavTurn::InTurn
               : NavTurn::Apart;
}

Navigator::ParallelNavResult Navigator::navigate_moho_deferred(Unit& unit, ArmyBrain& army,
                                                               const PathTables& tables,
                                                               const map::Terrain& map) {
    using State = path::PathNavigator::State;
    moho_pending_ = false; // at most its goal again (nav_turn())
    const Vector3 pos = unit.position();
    const bool moved = pos.x != last_pos_.x || pos.y != last_pos_.y || pos.z != last_pos_.z;
    last_pos_ = pos;
    path::NavUnit nav;
    nav.x = pos.x;
    nav.y = pos.y;
    nav.z = pos.z;
    nav.moved = moved;
    nav.immobile = unit.immobile();
    nav.attacking = unit.has_unit_state(UnitState::Attacking);
    nav.layer = layer_token(unit.layer());
    nav.waiting_for_transport = unit.has_unit_state(UnitState::WaitingForTransport);
    nav.tick = sim_->tick_count();
    nav.probe_bucket = EntityRegistry::moho_id(unit.entity_id()) % 7;
    nav.max_speed = unit.max_speed();
    constexpr f32 kRadToDeg = 180.0f / 3.14159265358979f;
    nav.turns_wide = unit.drive().turn_radius > unit.drive().turn_rate * kRadToDeg;
    nav.surfacing_sub = unit.motion_type_enum() == MotionType::SurfacingSub;
    const OccupancyRect playable = sim_->move_bounds(unit.army(), false);
    path::PathWorld world{&map, &sim_->occupancy(), playable, army.use_whole_map(),
                          unit_pathcap(army, unit, map)};
    world.blockers = &sim_->unit_blockers();
    world.owner = unit.entity_id();
    world.personal_pos_max_distance = sim_->navigator_personal_pos_max_distance();
    world.caps_cache = &tables.caps_cache();

    ParallelNavResult res{};
    res.need_queue = moho_.update_deferred(nav, world, army.path_queue());
    const State st = moho_.state();
    // Caller guarantees !may_stop(), so st is never Idle or Failed here.
    const path::Cell target = moho_.target();
    const f32 target_y = moho_.target_y();
    if (st != State::Thinking &&
        (target != moho_waypoint_cell_ || waypoints_.empty() || waypoints_.back().y != target_y)) {
        const bool first = !moho_steering_;
        moho_waypoint_cell_ = target;
        moho_steering_ = true;
        waypoint_refresh_ = true;
        waypoints_.assign(1, Vector3{moho_.target_x(), target_y, moho_.target_z()});
        waypoint_index_ = 0;
        sidestep_ = false;
        force_top_speed_ = moho_.cell_in_goal(target);
        top_speed_calc2_ = !first && moho_.last_node_index() < 0;
        through_target_ = force_top_speed_ ? speed_through_goal_ : top_speed_calc2_;
    }
    res.has_path = st == State::HasPath;
    res.new_status = status_ != (res.has_path ? Status::Moving : Status::WaitingForPath);
    return res;
}

void Navigator::navigate(Unit& unit, PrepareMoveCache* cache) {
    if (!moho_pending_ && !moho_active_) {
        return;
    }
    using State = path::PathNavigator::State;
    PathTables* tables = sim_ ? sim_->path_tables() : nullptr;
    ArmyBrain* army = sim_ ? sim_->get_army(unit.army()) : nullptr;
    const map::Terrain* map = sim_ ? sim_->terrain() : nullptr;
    const Vector3 pos = unit.position();
    if (moho_pending_) {
        moho_pending_ = false;
        const i32 cls = unit.footprint_class();
        if (!tables || !army || !map || cls < 0 || static_cast<size_t>(cls) >= tables->size()) {
            // No class to path as: the grid pathfinder, as before.
            reset_moho();
            set_goal_grid(goal_, sim_ ? sim_->pathfinder() : nullptr, pos, moho_layer_, moho_draft_,
                          moho_amphibious_);
            ended_ = !busy();
            if (ended_) {
                unit.wake_orders();
            }
            return;
        }
        // Moho's move goal: the cell the footprint would stand on there, the
        // destination first moved to a place it fits. Reservations aside: a
        // Moho task that minds them settles its goal itself (Unit::PrepareMove).
        const blueprints::Footprint& fp = unit.footprint();
        path::NavGoal goal{moho_square_, {}};
        if (!moho_square_set_) {
            Vector3 dest = goal_;
            if (cache) {
                prepare_move(unit, *map, sim_->occupancy(), sim_->move_bounds(unit.army()), dest, 0,
                             nullptr, {false}, *cache);
            } else {
                if (!prepare_memo_) prepare_memo_ = std::make_unique<PrepareMoveMemo>();
                prepare_move(unit, *map, sim_->occupancy(), sim_->move_bounds(unit.army()), dest, 0,
                             nullptr, {false}, prepare_memo_.get());
            }
            const OccupancyRect at = footprint_rect(fp, dest.x, dest.z);
            goal.outer = {at.x0, at.z0, at.x0 + 1, at.z0 + 1};
        }
        const OccupancyRect& at = goal.outer;
        // The move it is on, asked again (an order re-asserts its goal while
        // it waits for a path): it carries on, whatever its path navigator
        // says. One its army's queue failed is heard below and ends, as
        // Moho's move task ends on the navigator's Failed; taken
        // for a new goal, it would search again, round and round. A move
        // that ended has cleared moho_active_.
        const bool same = moho_active_ && !moho_regoal_ && moho_.goal().outer.x0 == at.x0 &&
                          moho_.goal().outer.z0 == at.z0 && moho_.goal().outer.x1 == at.x1 &&
                          moho_.goal().outer.z1 == at.z1;
        moho_regoal_ = false;
        if (!same) {
            moho_.set_unit(fp, cls, unit.layer_enum() == UnitLayer::Water);
            moho_.set_goal(
                goal, pos.x, pos.z,
                unit.has_unit_state(UnitState::WaitForFerry) ? 1 : sim_->formation_priority(unit));
            // ApplyGoalAndStartPathing leaves a unit's steering as it is.
            if (!moho_active_) {
                reset_steering();
                last_pos_ = pos;
            }
            best_dist_ = 1e30f;
            stalled_ = 0;
            moho_steering_ = false;
        }
        moho_active_ = true;
    }
    if (!tables || !army || !map) {
        reset_moho();
        arrive();
        ended_ = true;
        unit.wake_orders();
        return;
    }
    auto* pool = &WorkerPool::instance();
    tables->sync_caps(pool);
    tables->prewarm_caps(unit.footprint(), pool);
    // CAiNavigatorLand::Execute: the path navigator first.
    const bool moved = pos.x != last_pos_.x || pos.y != last_pos_.y || pos.z != last_pos_.z;
    last_pos_ = pos;
    path::NavUnit nav;
    nav.x = pos.x;
    nav.y = pos.y;
    nav.z = pos.z;
    nav.moved = moved;
    nav.immobile = unit.immobile();
    nav.attacking = unit.has_unit_state(UnitState::Attacking);
    nav.layer = layer_token(unit.layer());
    nav.waiting_for_transport = unit.has_unit_state(UnitState::WaitingForTransport);
    nav.tick = sim_->tick_count();
    nav.probe_bucket = EntityRegistry::moho_id(unit.entity_id()) % 7;
    nav.max_speed = unit.max_speed();
    // TurnRadius against TurnRate in its blueprint's units, degrees a second.
    constexpr f32 kRadToDeg = 180.0f / 3.14159265358979f;
    nav.turns_wide = unit.drive().turn_radius > unit.drive().turn_rate * kRadToDeg;
    nav.surfacing_sub = unit.motion_type_enum() == MotionType::SurfacingSub;
    const OccupancyRect playable = sim_->move_bounds(unit.army(), false);
    path::PathWorld world{map, &sim_->occupancy(), playable, army->use_whole_map(),
                          unit_pathcap(*army, unit, *map)};
    world.blockers = &sim_->unit_blockers();
    world.owner = unit.entity_id();
    world.personal_pos_max_distance = sim_->navigator_personal_pos_max_distance();
    world.caps_cache = &tables->caps_cache();
    moho_.update(nav, world, army->path_queue());
    const State st = moho_.state();
    if (st == State::Idle || st == State::Failed) {
        // There (or as near as it gets), or given up: CAiNavigatorLand::Execute stops its
        // steering first (Stop: off its spline, its meetings checked afresh if nodes were
        // left), then goes idle, handing the steering no waypoints, and nothing is left to
        // brake on. Undriven, it coasts.
        if (sim_->steer_log())
            *sim_->steer_log() << "STEER t=" << sim_->tick_count() << ' ' << unit.blueprint_id()
                               << " waypoints none #" << EntityRegistry::moho_id(unit.entity_id())
                               << '\n';
        steer_stop(*sim_, unit);
        reset_moho();
        arrive();
        ended_ = true;
        unit.wake_orders();
        return;
    }
    // Then the steering, at the target: a new target replaces its waypoint
    // (and any sidestep); one outside the goal it drives through.
    const path::Cell target = moho_.target();
    const f32 target_y = moho_.target_y();
    if (st != State::Thinking &&
        (target != moho_waypoint_cell_ || waypoints_.empty() || waypoints_.back().y != target_y)) {
        if (target != moho_waypoint_cell_ && sim_->steer_log()) {
            *sim_->steer_log() << "STEER t=" << sim_->tick_count() << ' ' << unit.blueprint_id()
                               << " waypoints " << moho_.target_x() << ',' << moho_.target_z()
                               << " #" << EntityRegistry::moho_id(unit.entity_id()) << '\n';
        }
        // CAiNavigatorLand::Execute's mStatus is Thinking from SetGoal till it hands a waypoint.
        const bool first = !moho_steering_;
        moho_waypoint_cell_ = target;
        moho_steering_ = true;
        // CAiSteeringImpl::DriveToNextWaypoint takes it after this tick's spline: its
        // destination, but no motion target when the unit is at it (Unit::IsAtPosition).
        waypoint_refresh_ = true;
        waypoints_.assign(1, Vector3{moho_.target_x(), target_y, moho_.target_z()});
        waypoint_index_ = 0;
        sidestep_ = false;
        // UseTopSpeed(IsCellInGoal) picks the flag GetVal reads: in the goal, the
        // order's speed through it (CalcAtTopSpeed1); short of it, none left of its
        // path and not its first waypoint (CalcAtTopSpeed2), CAiNavigatorLand::Execute.
        force_top_speed_ = moho_.cell_in_goal(target);
        top_speed_calc2_ = !first && moho_.last_node_index() < 0;
        through_target_ = force_top_speed_ ? speed_through_goal_ : top_speed_calc2_;
    }
    set_status(st == State::HasPath ? Status::Moving : Status::WaitingForPath);
}

PathAnswer can_path_to(SimState& sim, const Unit& unit, const path::NavGoal& goal) {
    if (unit.can_fly()) {
        constexpr f32 kNaN = std::numeric_limits<f32>::quiet_NaN();
        return {true, {kNaN, kNaN, kNaN}};
    }
    const Vector3& pos = unit.position();
    PathTables* tables = sim.path_tables();
    const map::Terrain* map = sim.terrain();
    const ArmyBrain* army = sim.get_army(unit.army());
    if (!unit.has_motion() || !tables || !map || !army) {
        return {false, pos};
    }
    path::PathWorld world{map, &sim.occupancy(), sim.move_bounds(unit.army(), false),
                          army->use_whole_map(), unit_pathcap(*army, unit, *map)};
    world.owner = unit.entity_id();
    world.caps_cache = &tables->caps_cache();
    const blueprints::Footprint& fp = unit.footprint();
    const path::PathNavigator::Probe probe = path::PathNavigator::can_path_to(
        fp, unit.footprint_class(), unit.layer_enum() == UnitLayer::Water, world, *tables, goal,
        pos.x, pos.z);
    // COORDS_ToWorldPos
    const f32 x = static_cast<f32>(probe.cell.x) + static_cast<f32>(fp.size_x) * 0.5f;
    const f32 z = static_cast<f32>(probe.cell.z) + static_cast<f32>(fp.size_z) * 0.5f;
    const bool seabed = (fp.caps & blueprints::occupancy::kSeabed) != 0;
    const f32 y =
        seabed || !map->has_water() ? map->get_terrain_height(x, z) : map->get_surface_height(x, z);
    return {probe.reached, {x, y, z}};
}

void navigate_units_parallel(SimState& sim, const std::vector<EntityId>& ids,
                             PrepareMoveCache& cache, WorkerPool* pool) {
    const EntityRegistry& reg = sim.entity_registry();
    thread_local std::vector<Unit*> units;
    units.clear();
    units.reserve(ids.size());
    for (const EntityId id : ids) {
        Entity* e = reg.find(id);
        if (!e || e->destroyed() || !e->is_unit()) continue;
        units.push_back(static_cast<Unit*>(e));
    }
    // Entities are freed only after the tick's army phase, so the pointers outlive the pass (the
    // parallel pre-scan always resolved them up front); destroyed ones are skipped as reached.
    navigate_units_parallel(sim, std::span<Unit* const>(units.data(), units.size()), cache, pool);
}

void navigate_units_parallel(SimState& sim, std::span<Unit* const> units, PrepareMoveCache& cache,
                             WorkerPool* pool) {
    // Runs this short still go parallel: the survey below keeps every unit that may stop out of
    // them, so the runs stay long and each parallel_for carries enough work.
    constexpr size_t kParallelThreshold = 16;
    constexpr size_t kGrain = 8;
    constexpr size_t kSurveyGrain = 16;

    PathTables* tables = sim.path_tables();
    const map::Terrain* map = sim.terrain();

    const auto eligible = [](const Unit* unit) {
        return unit && unit->in_registry() && !unit->destroyed() && !unit->is_dying() &&
               !unit->is_being_built() && !unit->is_air_unit() && !unit->transport_id();
    };

    const bool can_parallel = pool && pool->workers() > 0 && tables && map && !sim.steer_log() &&
                              units.size() >= kParallelThreshold;
    if (!can_parallel) {
        for (Unit* unit : units) {
            if (!eligible(unit)) continue;
            unit->navigator().navigate(*unit, &cache);
        }
        return;
    }

    tables->sync_caps(pool);

    // First, all of them as they stand: whose step is their own, and whose others may see (or
    // wants the sim to itself: a new goal, a stop, a footprint not met yet). Those go in turn, and
    // the runs between them in parallel. Whether it moved is read here exactly as
    // navigate_moho_deferred() will read it (nothing between moves it).
    using NavTurn = Navigator::NavTurn;
    thread_local std::vector<NavTurn> turns;
    turns.resize(units.size());
    NavTurn* const turn_of = turns.data();
    const u64 grid_stamp = sim.occupancy().stamp();
    const u64 map_stamp = map->stamp();
    pool->parallel_for(units.size(), kSurveyGrain, [&](size_t lo, size_t hi) {
        for (size_t k = lo; k < hi; ++k) {
            if (k + 4 < hi && units[k + 4]) {
                units[k + 4]->prefetch_state();
                osc::prefetch(&units[k + 4]->navigator());
            }
            turn_of[k] = eligible(units[k])
                             ? units[k]->navigator().nav_turn(*units[k], *tables, *map, cache)
                             : NavTurn::None;
        }
    });

    struct Item {
        Unit* unit = nullptr;
        bool in_turn = false;
    };
    thread_local std::vector<Item> items;
    thread_local std::vector<Navigator::ParallelNavResult> results;
    items.clear();
    items.reserve(units.size());
    for (size_t k = 0; k < units.size(); ++k) {
        if (turn_of[k] != NavTurn::None) items.push_back({units[k], turn_of[k] == NavTurn::InTurn});
    }

    const size_t n = items.size();
    size_t i = 0;
    while (i < n) {
        if (items[i].in_turn) {
            items[i].unit->navigator().navigate(*items[i].unit, &cache);
            ++i;
            continue;
        }
        // None of the units in [lo, i) can flip busy() or call steer_stop(), so
        // PathNavigator::update_deferred is independent across them.
        const size_t lo = i;
        while (i < n && !items[i].in_turn) ++i;
        const size_t count = i - lo;
        // (A goal asked again is as it was while the ground it was settled on is.)
        if (count < kParallelThreshold || sim.occupancy().stamp() != grid_stamp ||
            map->stamp() != map_stamp) {
            for (size_t k = lo; k < i; ++k) {
                items[k].unit->navigator().navigate(*items[k].unit, &cache);
            }
            continue;
        }
        results.resize(count);
        const Item* const run_items = items.data() + lo;
        Navigator::ParallelNavResult* const run_results = results.data();
        pool->parallel_for(count, kGrain, [&](size_t rlo, size_t rhi) {
            for (size_t k = rlo; k < rhi; ++k) {
                Unit& unit = *run_items[k].unit;
                run_results[k] = unit.navigator().navigate_moho_deferred(
                    unit, *sim.get_army(unit.army()), *tables, *map);
            }
        });
        for (size_t k = 0; k < count; ++k) {
            if (!run_results[k].need_queue && !run_results[k].new_status) continue;
            Unit& unit = *run_items[k].unit;
            Navigator& nav = unit.navigator();
            if (run_results[k].need_queue) {
                sim.get_army(unit.army())->path_queue().queue(nav.moho_path().finder());
            }
            nav.commit_moho_status(run_results[k].has_path);
        }
    }
}

bool Navigator::drive_moho(Unit& unit, f32 max_speed, f64 dt, const map::Terrain* terrain) {
    if ((!moho_active_ || waypoints_.empty()) && !motion_node_set_) {
        return true;
    }
    const Status was = status_;
    set_status(Status::Moving);
    drive_spline(unit, max_speed, dt, terrain);
    if (status_ != Status::Idle) {
        set_status(was);
    }
    return true;
}

void Navigator::note_busy_changed() const {
    if (sim_ && owner_) sim_->note_path_blocker_entity(*owner_);
}

void Navigator::arrive() {
    set_status(Status::Idle);
    waypoints_.clear();
    waypoint_index_ = 0;
    reset_steering();
}

namespace {

constexpr f32 kPi = 3.14159265358979f;

/// An angle brought into (-pi, pi].
f32 wrap_angle(f32 a) {
    while (a > kPi) a -= 2.0f * kPi;
    while (a <= -kPi) a += 2.0f * kPi;
    return a;
}

} // namespace

namespace {

/// What Moho's spline reads of a unit.
path::SplineUnit spline_unit(const Unit& unit) {
    const Unit::Drive& d = unit.drive();
    path::SplineUnit su;
    su.max_speed = unit.max_speed();
    su.max_speed_reverse = d.max_speed_reverse;
    su.max_accel = d.max_accel > 0 ? d.max_accel : unit.max_speed();
    su.max_brake = d.max_brake;
    su.max_steer_force = d.max_steer_force;
    su.turn_rate = d.turn_rate * 57.29578f; // the blueprint's degrees
    su.turn_radius = d.turn_radius;
    su.rotate_on_spot = d.rotate_on_spot;
    su.rotate_threshold = d.rotate_threshold;
    su.backup_distance = d.backup_distance;
    su.size_x = unit.size_x();
    su.size_z = unit.size_z();
    su.speed_mult = unit.speed_mult();
    su.accel_mult = unit.accel_mult();
    su.turn_mult = unit.turn_mult();
    su.top_speed = unit.nav_speed();
    su.amphibious_floater = unit.motion_type_enum() == MotionType::AmphibiousFloating;
    su.layer_change_offset = unit.layer_change_offset();
    return su;
}

/// Where it is: its position, heading and last tick's step.
path::Pose spline_pose(const Unit& unit) {
    // Its forward axis straight from its orientation, pitch and all, as Moho's
    // QuatForwardAxis (Generate, 0x005B30E3): a unit made side-on to its goal has a
    // forward z of float noise, whose sign picks forward or reverse.
    const Quaternion& q = unit.orientation();
    const Vector3 forward{(q.w * q.y + q.z * q.x) * 2.0f, (q.z * q.y - q.w * q.x) * 2.0f,
                          1.0f - (q.y * q.y + q.x * q.x) * 2.0f};
    // Its velocity a tick, as Unit::GetVelocity (0x006A9C90) gives it: off the ground, its
    // motion's own (CUnitMotion's mVelocity), not the step between its last two places.
    if (unit.layer() != "Air") return {unit.position(), forward, unit.motion_velocity()};
    const Vector3& v = unit.velocity();
    constexpr f32 kTick = 0.1f;
    return {unit.position(), forward, {v.x * kTick, v.y * kTick, v.z * kTick}};
}

} // namespace

bool Navigator::unit_at(const Unit& unit, const Vector3& p) {
    const f32 hx = unit.footprint().size_x * 0.5f;
    const f32 hz = unit.footprint().size_z * 0.5f;
    const Vector3& at = unit.position();
    return std::lrint(at.x - hx) == std::lrint(p.x - hx) &&
           std::lrint(at.z - hz) == std::lrint(p.z - hz);
}

namespace {

struct NavigatorSplineCtx {
    const SimState* sim = nullptr;
    const map::Terrain* terrain = nullptr;
    const Unit* unit = nullptr;
    bool clamp_water = false;
    f32 water_elevation = 0.0f;
};

f32 nav_spline_height(const void* raw, f32 x, f32 z) {
    const auto& c = *static_cast<const NavigatorSplineCtx*>(raw);
    const f32 ground = c.terrain->get_terrain_height(x, z);
    return c.clamp_water && c.water_elevation > ground ? c.water_elevation : ground;
}

f32 nav_spline_ground(const void* raw, f32 x, f32 z) {
    return static_cast<const NavigatorSplineCtx*>(raw)->terrain->get_terrain_height(x, z);
}

bool nav_spline_wont_fit(const void* raw, f32 x, f32 z) {
    const auto& c = *static_cast<const NavigatorSplineCtx*>(raw);
    return c.sim->unit_wont_fit_at(*c.unit, x, z);
}

bool nav_spline_blocked(const void* raw, f32 x, f32 z) {
    const auto& c = *static_cast<const NavigatorSplineCtx*>(raw);
    return c.sim->unit_blockers().unit_blocked_at(c.unit->entity_id(), x, z, 2);
}

/// Fill stack-allocated context and non-owning SplineWorld callbacks for Generate/Update
/// (zero heap allocations, zero std::function overhead).
void make_spline_world(NavigatorSplineCtx& ctx, path::SplineWorld& world, const SimState* sim,
                       const Unit& unit, bool with_checks) {
    if (!sim) return;
    const map::Terrain* terrain = sim->terrain();
    ctx.sim = sim;
    ctx.terrain = terrain;
    ctx.unit = &unit;
    world.ctx = &ctx;
    if (terrain) {
        const std::string& motion = unit.motion_type();
        const bool rides_water = motion == "RULEUMT_Water" ||
                                 motion == "RULEUMT_AmphibiousFloating" ||
                                 motion == "RULEUMT_Hover";
        ctx.clamp_water = rides_water && terrain->has_water();
        ctx.water_elevation = terrain->water_elevation();
        world.height = &nav_spline_height;
        world.ground = &nav_spline_ground;
        world.water_level = terrain->water_elevation();
    }
    if (with_checks) {
        world.wont_fit = &nav_spline_wont_fit;
        // A unit that turns wider than it turns fast brakes for one standing where it
        // would go (Generate's PPS_7: UnitIsBlockedAt, mode 2).
        world.blocked = &nav_spline_blocked;
    }
}

} // namespace

void Navigator::spline_generate(const Unit& unit, const Vector3& to, path::PathType type,
                                bool carry_on) {
    collision_ = {}; // UpdatePath starts its collision afresh
    NavigatorSplineCtx ctx;
    path::SplineWorld world;
    make_spline_world(ctx, world, sim_, unit, true);
    spline_.generate(spline_unit(unit), spline_pose(unit), to, type, carry_on, unit_at(unit, to),
                     world);
    has_spline_ = true;
    spline_epoch_ += 2;
    steer_epoch_ += 2;
}

path::Spline Navigator::compute_spline_readonly(const Unit& unit, const Vector3& to,
                                                path::PathType type, bool carry_on) const {
    path::Spline out = spline_;
    NavigatorSplineCtx ctx;
    path::SplineWorld world;
    make_spline_world(ctx, world, sim_, unit, true);
    out.generate(spline_unit(unit), spline_pose(unit), to, type, carry_on, unit_at(unit, to),
                 world);
    return out;
}

void Navigator::adopt_spline(path::Spline&& s) {
    collision_ = {};
    spline_ = std::move(s);
    has_spline_ = true;
    spline_epoch_ += 2;
    steer_epoch_ += 2;
}

void Navigator::spline_brake(const Unit& unit, int mode) {
    collision_ = {};
    NavigatorSplineCtx ctx;
    path::SplineWorld world;
    make_spline_world(ctx, world, sim_, unit, false);
    spline_.brake(spline_unit(unit), spline_pose(unit), mode, world);
    has_spline_ = true;
    spline_epoch_ += 2;
    steer_epoch_ += 2;
}

void Navigator::spline_stop() {
    spline_.clear();
    has_spline_ = false;
    motion_node_set_ = false;
    avoid_target_ = {};
    collision_ = {};
    spline_epoch_ += 2;
    steer_epoch_ += 2;
}

void Navigator::advance_motion_node() {
    if (!has_spline_) return; // the motion keeps what it holds
    const path::Node* node = spline_.advance();
    motion_node_set_ = node != nullptr;
    motion_node_stops_ = spline_.braking_forward() && !spline_.empty();
    if (node) motion_node_ = *node;
    ++spline_epoch_;
    ++steer_epoch_;
}

void Navigator::compute_drive_spline_prepass(const Unit& unit, f64 dt, const map::Terrain* terrain,
                                             UnitStepPrepass& out) const {
    if (!motion_node_set_ || unit.pushed() || unit.is_hover() || unit.is_air_unit() ||
        unit.can_fly() || unit.immobile() || unit.is_stunned() || unit.in_layer_transition() ||
        !terrain) {
        return;
    }
    const auto step = static_cast<f32>(dt);
    const Unit::Drive& d = unit.drive();
    Vector3 pos = unit.pending_position();
    const Vector3 from = pos;
    const f32 heading_from = quat_yaw(unit.pending_orientation());
    const path::Node* node = &motion_node_;

    pos.x = node->position.x;
    pos.z = node->position.z;
    const f32 heading = osc::dmath::atan2(node->direction.x, node->direction.z);
    const Quaternion level = coords_orient_moho(node->direction);
    const Unit::GroundStance stance = unit.ground_stance(terrain, pos.x, pos.z, level, false);
    pos.y = stance.y;
    Quaternion facing = stance.orientation;

    const f32 turn = std::abs(wrap_angle(heading - heading_from));
    f32 max_turn = d.turn_rate * unit.turn_mult() * step;
    if (d.turn_radius > 0)
        max_turn = std::max(max_turn, std::abs(unit.ground_speed()) * step * unit.turn_mult() /
                                          d.turn_radius);
    const Unit::MotionTurn turning = turn < 1e-3f               ? Unit::MotionTurn::Straight
                                     : turn >= max_turn * 0.99f ? Unit::MotionTurn::SharpTurn
                                                                : Unit::MotionTurn::Turn;

    const bool refused = sim_ && sim_->unit_wont_fit_at(unit, pos.x, pos.z) &&
                         !sim_->unit_wont_fit_at(unit, from.x, from.z);

    out.has_drive_spline = true;
    out.drive_refused = refused;
    out.drive_layer = unit.layer_enum();
    out.drive_alt_footprint = unit.uses_alt_footprint();
    out.drive_area = sim_ ? sim_->move_area(unit.army()) : MoveArea{};
    out.drive_through_target = through_target_;
    const Vector3* dest = steer_destination();
    out.drive_has_steer_dest = dest != nullptr;
    out.drive_steer_dest = dest ? *dest : Vector3{};
    out.drive_turning = turning;
    out.drive_platform = unit.active_raised_platform_id();
    out.drive_node = motion_node_;
    out.drive_ground_speed = unit.ground_speed();
    out.drive_turn_mult = unit.turn_mult();
    out.drive_eff_speed = unit.effective_speed();
    out.drive_pos = pos;
    out.drive_facing = facing;
    if (refused) {
        out.drive_refused_ori =
            unit.ground_stance(terrain, from.x, from.z, level, false).orientation;
        out.drive_speed = 0.0f;
        out.drive_near_target = false;
    } else {
        out.drive_speed = ((pos.x - from.x) * osc::dmath::sin(heading) +
                           (pos.z - from.z) * osc::dmath::cos(heading)) /
                          step;
        const f32 tx = dest ? dest->x - pos.x : 0.0f;
        const f32 tz = dest ? dest->z - pos.z : 0.0f;
        const f32 second = out.drive_eff_speed;
        out.drive_near_target = !through_target_ && second * second > tx * tx + tz * tz;
    }
}

void Navigator::drive_spline(Unit& unit, f32 max_speed, f64 dt, const map::Terrain* terrain) {
    // No node handed over, or pushed: undriven, it coasts on its velocity (CalcMoveCommon's
    // branch for no node or mIsBeingPushed; Unit::coast_moho).
    // The node stays the motion's till its steering hands over the next (mNextWaypoint).
    if (!motion_node_set_ || unit.pushed()) return;
    if (const UnitStepPrepass* pre = Unit::active_step_prepass();
        pre && pre->unit == &unit && pre->has_drive_spline && terrain && !unit.is_hover() &&
        pre->terrain_epoch && *pre->terrain_epoch == pre->snapshot_terrain_epoch &&
        pre->occupancy_epoch && *pre->occupancy_epoch == pre->snapshot_occupancy_epoch) {
        const auto same_f = [](f32 a, f32 b) {
            return std::bit_cast<u32>(a) == std::bit_cast<u32>(b);
        };
        const auto same_v = [&](const Vector3& a, const Vector3& b) {
            return same_f(a.x, b.x) && same_f(a.y, b.y) && same_f(a.z, b.z);
        };
        const auto same_q = [&](const Quaternion& a, const Quaternion& b) {
            return same_f(a.x, b.x) && same_f(a.y, b.y) && same_f(a.z, b.z) && same_f(a.w, b.w);
        };
        const EntityId rp_id = unit.active_raised_platform_id();
        const Vector3* dest = steer_destination();
        if (pre->snapshot_snaps_to_ground == unit.snaps_to_ground() &&
            rp_id == pre->drive_platform && pre->drive_layer == unit.layer_enum() &&
            pre->drive_alt_footprint == unit.uses_alt_footprint() &&
            (!sim_ || pre->drive_area == sim_->move_area(unit.army())) &&
            pre->drive_through_target == through_target_ &&
            pre->drive_has_steer_dest == (dest != nullptr) &&
            (!dest || same_v(*dest, pre->drive_steer_dest)) &&
            same_v(unit.pending_position(), pre->snapshot_pending_pos) &&
            same_q(unit.pending_orientation(), pre->snapshot_pending_ori) &&
            same_v(motion_node_.position, pre->drive_node.position) &&
            same_v(motion_node_.direction, pre->drive_node.direction) &&
            same_f(unit.ground_speed(), pre->drive_ground_speed) &&
            same_f(unit.turn_mult(), pre->drive_turn_mult) &&
            same_f(unit.effective_speed(), pre->drive_eff_speed)) {
            if (pre->drive_refused) {
                const Vector3 from = unit.pending_position();
                unit.set_motion_velocity({});
                unit.set_motion_accel({});
                unit.set_motion_pos(from);
                const f32 bx = from.x - pre->drive_pos.x;
                const f32 bz = from.z - pre->drive_pos.z;
                const f32 blen = std::sqrt(bx * bx + bz * bz);
                if (!unit.pushed() && blen > 0) {
                    const f32 scale = unit.nav_speed() * 0.010000001f / blen;
                    unit.add_impulse({bx * scale, 0, bz * scale}, true);
                }
                unit.set_orientation(pre->drive_refused_ori);
                unit.note_drive(0, 0, max_speed, pre->drive_turning);
                return;
            }
            unit.set_position(pre->drive_pos);
            unit.set_orientation(pre->drive_facing);
            const Vector3& was = unit.motion_pos();
            const Vector3 moved{motion_node_.position.x - was.x, motion_node_.position.y - was.y,
                                motion_node_.position.z - was.z};
            const Vector3& before = unit.motion_velocity();
            unit.set_motion_accel({moved.x - before.x, moved.y - before.y, moved.z - before.z});
            unit.set_motion_velocity(moved);
            unit.set_motion_pos(motion_node_.position);
            unit.note_drive(pre->drive_speed, pre->drive_near_target ? 0.0f : max_speed, max_speed,
                            pre->drive_turning);
            return;
        }
    }
    const auto step = static_cast<f32>(dt);
    const Unit::Drive& d = unit.drive();
    Vector3 pos = unit.pending_position();
    const Vector3 from = pos;
    const f32 heading_from = quat_yaw(unit.pending_orientation());
    const path::Node* node = &motion_node_;

    pos.x = node->position.x;
    pos.z = node->position.z;
    const f32 heading = osc::dmath::atan2(node->direction.x, node->direction.z);
    // Facing the node's heading as CalcMoveCommon sets it (COORDS_Orient).
    const bool hover = unit.is_hover();
    Quaternion level;
    if (hover) {
        Vector3 aim{node->position.x + node->direction.x, node->position.y + node->direction.y,
                    node->position.z + node->direction.z};
        if (sim_) {
            if (const std::optional<Vector3> target =
                    unit.hover_node_aim(sim_->entity_registry())) {
                aim = *target;
            }
        }
        level = unit.heading_toward(node->position, aim);
    } else {
        level = coords_orient_moho(node->direction);
    }
    Quaternion facing = level;
    if (terrain && !hover) {
        const Unit::GroundStance stance = unit.ground_stance(terrain, pos.x, pos.z, level, false);
        pos.y = stance.y;
        facing = stance.orientation;
    }
    const f32 turn = std::abs(wrap_angle(heading - heading_from));
    f32 max_turn = d.turn_rate * unit.turn_mult() * step;
    if (d.turn_radius > 0)
        max_turn = std::max(max_turn, std::abs(unit.ground_speed()) * step * unit.turn_mult() /
                                          d.turn_radius);
    const Unit::MotionTurn turning = turn < 1e-3f               ? Unit::MotionTurn::Straight
                                     : turn >= max_turn * 0.99f ? Unit::MotionTurn::SharpTurn
                                                                : Unit::MotionTurn::Turn;
    // A step onto ground it won't fit leaves it where it was (CalcMoveCommon), and
    // its steering asks for the way afresh.
    if (sim_ && sim_->unit_wont_fit_at(unit, pos.x, pos.z) &&
        !sim_->unit_wont_fit_at(unit, from.x, from.z)) {
        // It stays, its velocity gone, and is pushed back toward where it was
        // (CalcMoveCommon: AddImpulse at a hundredth of its top speed).
        unit.set_motion_velocity({});
        unit.set_motion_accel({});
        unit.set_motion_pos(from);
        const f32 bx = from.x - pos.x;
        const f32 bz = from.z - pos.z;
        const f32 blen = std::sqrt(bx * bx + bz * bz);
        if (!unit.pushed() && blen > 0) {
            const f32 scale = unit.nav_speed() * 0.010000001f / blen;
            unit.add_impulse({bx * scale, 0, bz * scale}, true);
        }
        unit.set_orientation(
            terrain && !hover
                ? unit.ground_stance(terrain, from.x, from.z, level, false).orientation
                : level);
        unit.note_drive(0, 0, max_speed, turning);
        return;
    }
    unit.set_position(pos);
    unit.set_orientation(facing);
    // Its step from mPos to the node, the node's own height and all (CalcMoveCommon).
    const Vector3& was = unit.motion_pos();
    const Vector3 moved{node->position.x - was.x, node->position.y - was.y,
                        node->position.z - was.z};
    const Vector3& before = unit.motion_velocity();
    unit.set_motion_accel({moved.x - before.x, moved.y - before.y, moved.z - before.z});
    unit.set_motion_velocity(moved);
    unit.set_motion_pos(node->position);
    // Its speed along its heading; it is stopping within a second's run of its target
    // (CUnitMotion::ProcessCommonMotionState).
    const f32 speed = ((pos.x - from.x) * osc::dmath::sin(heading) +
                       (pos.z - from.z) * osc::dmath::cos(heading)) /
                      step;
    const Vector3* dest = steer_destination();
    const f32 tx = dest ? dest->x - pos.x : 0.0f;
    const f32 tz = dest ? dest->z - pos.z : 0.0f;
    const f32 second = unit.effective_speed();
    const bool near_target = !through_target_ && second * second > tx * tx + tz * tz;
    unit.note_drive(speed, near_target ? 0.0f : max_speed, max_speed, turning);
}

bool Navigator::drive(Unit& unit, f32 max_speed, f64 dt, const map::Terrain* terrain) {
    if (status_ == Status::WaitingForPath) return true; // not there yet
    if (status_ == Status::Idle || max_speed <= 0) return false;
    if (waypoints_.empty() || waypoint_index_ >= waypoints_.size()) {
        arrive();
        return false;
    }
    const auto step = static_cast<f32>(dt);
    // A unit made without its blueprint's physics reaches its top speed in a
    // second and turns 90 degrees in one.
    Unit::Drive d = unit.drive();
    if (d.max_accel <= 0) d.max_accel = max_speed;
    if (d.turn_rate <= 0) d.turn_rate = kPi * 0.5f;
    Vector3 pos = unit.pending_position();
    const Vector3 from = pos;
    f32 heading = quat_yaw(unit.pending_orientation());
    f32 speed = unit.ground_speed();
    // Moho's CUnitMotion refuses a move onto ground the unit won't fit (it
    // did where it was).
    const auto refused = [&](const Vector3& to) {
        return moho_active_ && sim_ && sim_->unit_wont_fit_at(unit, to.x, to.z) &&
               !sim_->unit_wont_fit_at(unit, from.x, from.z);
    };

    // Held still (a weapon unpacking, a teleport): it keeps its orders.
    if (unit.immobile()) {
        unit.note_drive(0, 0, max_speed, Unit::MotionTurn::Straight);
        return true;
    }

    // Stopping for a unit crossing its way (M203c): it brakes at twice its
    // brake along its heading, then waits, still, before going on.
    if (hold_ticks_ > 0) {
        const f32 hard = 2.0f * (d.max_brake > 0 ? d.max_brake : d.max_accel) * unit.accel_mult();
        speed =
            speed > 0 ? std::max(0.0f, speed - hard * step) : std::min(0.0f, speed + hard * step);
        if (speed == 0 && --hold_ticks_ == 0) next_check_ = 0; // looks again as it goes on
        pos.x += osc::dmath::sin(heading) * speed * step;
        pos.z += osc::dmath::cos(heading) * speed * step;
        Quaternion facing = unit.pending_orientation();
        if (terrain) {
            const Unit::GroundStance stance = unit.ground_stance(terrain, pos.x, pos.z, facing);
            pos.y = stance.y;
            facing = stance.orientation;
        }
        // Braking near still, it stays put if refused, and isn't sent for a
        // fresh way: that strands more of a crowd's waiting units.
        if (refused(pos)) {
            unit.note_drive(0, 0, max_speed, Unit::MotionTurn::Straight);
            return true;
        }
        unit.set_position(pos);
        unit.set_orientation(facing);
        unit.note_drive(speed, 0, max_speed, Unit::MotionTurn::Straight);
        return true;
    }

    // Waypoints along the way are passed within reach, or once crossed: past
    // the line through them square to the path on.
    while (waypoint_index_ + 1 < waypoints_.size()) {
        const Vector3& wp = waypoints_[waypoint_index_];
        const Vector3& next = waypoints_[waypoint_index_ + 1];
        const f32 dx = wp.x - pos.x;
        const f32 dz = wp.z - pos.z;
        // A sidestep point (M203c) is only a little off the path: it is
        // reached, not passed near.
        const f32 tol = sidestep_ && waypoint_index_ == sidestep_index_ ? SIDESTEP_TOLERANCE
                                                                        : WAYPOINT_TOLERANCE;
        const bool reached = dx * dx + dz * dz <= tol * tol;
        const bool crossed =
            (pos.x - wp.x) * (next.x - wp.x) + (pos.z - wp.z) * (next.z - wp.z) > 0;
        if (!reached && !crossed) break;
        ++waypoint_index_;
    }
    // Past its sidestep point, it looks again as it goes on (M203c).
    if (sidestep_ && waypoint_index_ > sidestep_index_) {
        sidestep_ = false;
        next_check_ = 0;
    }
    // Following a Moho path, a target outside the goal is driven through, and
    // its navigator, not the drive, says when it is there.
    const bool through = moho_active_ && through_target_;
    const bool final = waypoint_index_ + 1 == waypoints_.size() && !through;
    const Vector3& wp = waypoints_[waypoint_index_];
    const f32 dx = wp.x - pos.x;
    const f32 dz = wp.z - pos.z;
    const f32 dist = std::sqrt(dx * dx + dz * dz);
    f32 to_goal = dist; // along the path
    for (size_t i = waypoint_index_ + 1; i < waypoints_.size(); ++i) {
        const f32 sx = waypoints_[i].x - waypoints_[i - 1].x;
        const f32 sz = waypoints_[i].z - waypoints_[i - 1].z;
        to_goal += std::sqrt(sx * sx + sz * sz);
    }
    // Forward, or backing up to a goal close behind.
    f32 err = dist > 1e-4f ? wrap_angle(osc::dmath::atan2(dx, dz) - heading) : 0.0f;
    // Dead behind it turns the positive way, as Moho's RotateDirectionTowardTargetLimited
    // (0x006992C0) does on a zero cross product.
    if (std::abs(err) > kPi - 1e-4f) err = kPi;
    // Moho caps the speed from the heading the unit has before this tick's turn.
    const f32 err_before_turn = err;
    const f32 brake = (d.max_brake > 0 ? d.max_brake : d.max_accel) * unit.accel_mult();

    // In a crowd others may hold its spot: jostled near it without getting
    // nearer, it is as close as it will get.
    if (final) {
        if (dist < best_dist_ - 0.1f) {
            best_dist_ = dist;
            stalled_ = 0;
        } else if (unit.jostled()) {
            ++stalled_;
        }
    }
    const bool crowded = !moho_active_ && final && stalled_ >= CROWD_TICKS &&
                         dist <= 2.0f + 3.0f * unit.separation_radius();

    // There: within reach, and slow enough to stop in a tick (or the goal
    // has fallen behind it).
    if (crowded || (final && dist <= ARRIVAL_TOLERANCE &&
                    (std::abs(speed) <= brake * step + 1e-3f || std::abs(err) > REVERSE_ANGLE ||
                     dist <= 0.05f))) {
        if (moho_active_) {
            unit.note_drive(0, 0, max_speed, Unit::MotionTurn::Straight);
            return true; // holds there till its navigator says
        }
        // Undriven, it coasts what speed Moho's stopping speed left it (Unit::coast).
        arrive();
        return false;
    }
    // Moho's spline states (faf-re CAiPathSpline::Generate): chosen for each new
    // target, then stepped below. A unit that backs up and doesn't rotate on the
    // spot, stopped (or slow, or turning wide) with its target behind, backs
    // while its nose comes round, or, the target within its BackUpDistance and
    // within 60 degrees of dead behind, backs straight to it tail first; going
    // on fast, it brakes first. Any other drives on.
    constexpr f32 kStopped = 0.01f;      // kStoppedSpeedRatio
    constexpr f32 kRadToDeg = 57.29578f; // Moho compares TurnRadius with TurnRate in degrees
    const f32 align = osc::dmath::cos(err_before_turn);
    const f32 ratio = max_speed > 0 ? std::abs(speed) / max_speed : 0.0f;
    const bool wide = d.turn_radius > d.turn_rate * kRadToDeg;
    if (gear_fresh_ || wp.x != gear_target_.x || wp.z != gear_target_.z) {
        gear_target_ = wp;
        gear_fresh_ = false;
        const bool backward = speed < 0;
        if (d.max_speed_reverse <= 0 || d.rotate_on_spot) gear_ = Gear::Forward;
        else if (align < 0 && (ratio < 0.5f || wide))
            gear_ = ratio > kStopped && !backward ? Gear::BrakeForward : Gear::Reverse;
        else if (backward) gear_ = align >= 0 ? Gear::BrakeReverse : Gear::Reverse;
        else gear_ = Gear::Forward;
        backup_ = gear_ == Gear::Reverse && d.backup_distance > dist && align < -0.5f;
    }
    const bool reverse = gear_ == Gear::Reverse;
    const bool coasting =
        gear_ == Gear::Stop || gear_ == Gear::BrakeForward || gear_ == Gear::BrakeReverse;
    if (backup_) err = wrap_angle(err + kPi); // its tail to the target, braking too (PPS_6)
    const f32 cap_err = err_before_turn;

    // Turn: at its TurnRate, faster at speed where its TurnRadius allows.
    f32 omega = d.turn_rate * unit.turn_mult();
    if (d.turn_radius > 0 && dist > d.turn_radius)
        omega = std::max(omega, std::abs(speed) / d.turn_radius);
    const f32 max_turn = omega * step;
    const f32 turn = std::clamp(err, -max_turn, max_turn);
    heading = wrap_angle(heading + turn);
    const Unit::MotionTurn turning = std::abs(turn) < 1e-3f ? Unit::MotionTurn::Straight
                                     : std::abs(turn) >= max_turn * 0.99f
                                         ? Unit::MotionTurn::SharpTurn
                                         : Unit::MotionTurn::Turn;

    // How fast it may go (Moho's steering speed cap, faf-re CAiPathSpline.cpp
    // ComputeSteeringSpeedCapFromParams, 0x00699760, from the heading before
    // this tick's turn):
    // - one that rotates on the spot, slower than its RotateOnSpotThreshold
    //   share of its top speed, stands until the waypoint is within acos 0.98
    //   (11.5 degrees) of its heading;
    // - any other goes as fast as lets it turn onto the waypoint along the
    //   circle through it tangent to its heading (radius dist / 2 sin err), at
    //   half its TurnRate; on a circle at least its TurnRadius wide, at that
    //   radius a tick. Always slow enough to stop on its goal (below).
    // Moho's SteeringParams: the lesser of its blueprint's speed and its top speed, which
    // already carries its speed multiplier, times the multiplier
    const f32 top =
        std::min(reverse ? d.max_speed_reverse : unit.max_speed(), max_speed) * unit.speed_mult();
    f32 target = top;
    if (d.rotate_on_spot && d.rotate_threshold > ratio) {
        target = osc::dmath::cos(cap_err) >= 0.98f ? top : 0.0f;
    } else {
        const f32 side = std::abs(osc::dmath::sin(cap_err));
        const f32 circle = side > 0 ? dist / (2.0f * side) : 0.0f;
        const f32 radius = d.turn_radius > 0 ? d.turn_radius / unit.turn_mult()
                                             : std::numeric_limits<f32>::infinity();
        if (circle < radius) {
            if (circle > 0) target = d.turn_rate * unit.turn_mult() * circle * 0.5f;
        } else {
            target = radius / step; // the turn radius a tick
        }
    }
    target = std::min(target, top);
    // Braking to stop on its goal, at Moho's stopping speed (CAiPathSpline::Generate, PT_0):
    // sqrt(2 d brake) from where it is, or the whole way in a tick once a tick's brake covers it.
    const f32 stop_at =
        brake > 0 && !through
            ? (brake * step * step < to_goal ? std::sqrt(2.0f * brake * to_goal) : to_goal / step)
            : target;
    const bool stopping = stop_at < target;
    target = std::min(target, stop_at);
    // One that turns wider than it turns fast goes slower the further off it
    // faces (backing tail first, from its tail).
    if (wide) target *= (std::max(backup_ ? -align : align, -0.5f) + 1.0f) * 0.5f;
    if (coasting) target = 0; // braking to a stop: PPS_3, PPS_4, PPS_6

    // Speed up at its acceleration, slow down at its brake.
    const f32 want = reverse ? -target : target;
    const bool faster = want > 0 ? speed >= 0 && want > speed : speed <= 0 && want < speed;
    const f32 rate = (faster ? d.max_accel * unit.accel_mult() : brake) * step;
    speed = speed < want ? std::min(want, speed + rate) : std::max(want, speed - rate);
    if (d.rotate_on_spot && target == 0 && std::abs(speed) <= d.rotate_threshold) speed = 0;

    // Drive along its heading.
    pos.x += osc::dmath::sin(heading) * speed * step;
    pos.z += osc::dmath::cos(heading) * speed * step;
    const Quaternion level = euler_to_quat(heading, 0.0f, 0.0f);
    Quaternion facing = level;
    if (terrain) {
        const Unit::GroundStance stance = unit.ground_stance(terrain, pos.x, pos.z, level);
        pos.y = stance.y;
        facing = stance.orientation;
    }
    // The spline's states step: braking forward it stops, then backs (PPS_4);
    // backing, it goes on till its nose has come round to its target (tail
    // first: till it is within its braking distance) or the ground behind it
    // won't take it (PPS_5); braking back it stops, then drives on, or, tail
    // first, chooses again (PPS_6). Driving on, it brakes once its braking
    // distance is past its goal (PPS_7 to PPS_3), and, stopped, drives on
    // (its next spline's PPS_7).
    {
        const bool stopped = max_speed > 0 && std::abs(speed) / max_speed <= kStopped;
        const f32 decel = std::max(d.max_accel, d.max_brake);
        const f32 braking = decel > 0 ? speed * speed / (2.0f * decel) : 0.0f;
        const f32 rx = wp.x - pos.x, rz = wp.z - pos.z;
        const f32 left = std::sqrt(rx * rx + rz * rz);
        if (gear_ == Gear::Forward) {
            if (!through && braking > left + (to_goal - dist)) gear_ = Gear::Stop;
        } else if (gear_ == Gear::Stop && stopped) {
            gear_ = Gear::Forward;
        } else if (gear_ == Gear::BrakeForward && stopped) {
            gear_ = Gear::Reverse;
        } else if (gear_ == Gear::Reverse) {
            const f32 reach = std::max(unit.size_x(), unit.size_z()) + braking;
            const bool blocked =
                sim_ && sim_->unit_wont_fit_at(unit, pos.x - osc::dmath::sin(heading) * reach,
                                               pos.z - osc::dmath::cos(heading) * reach);
            const bool keep =
                backup_ ? braking <= left
                        : osc::dmath::cos(wrap_angle(osc::dmath::atan2(rx, rz) - heading)) <= 0.15f;
            if (blocked || !keep) gear_ = Gear::BrakeReverse;
        } else if (gear_ == Gear::BrakeReverse && stopped) {
            if (backup_) gear_fresh_ = true;
            gear_ = Gear::Forward;
            backup_ = false;
        }
    }
    // shortcut: Moho's PPS_7 brakes to back up when ground ahead won't take a sharp turn
    // (UnitWontFitAt, UnitIsBlockedAt); left out until a probe shows it.
    // Refused (as above): it stays where it was, as CalcMoveCommon puts it
    // back (its push, AddImpulse, is to its velocity, which its next node
    // replaces), and its steering asks for the way afresh (ProcessSplineMovement:
    // NotifyNavigatorPathRefresh). Wedged, it is still, so its navigator gives
    // the move up 30 ticks on: retail's Striker at a wall's end did. A sidestep
    // (M203c) that led there is given up.
    if (refused(pos)) {
        if (sidestep_ && waypoint_index_ == sidestep_index_ &&
            waypoint_index_ + 1 < waypoints_.size()) {
            waypoints_.erase(waypoints_.begin() + static_cast<std::ptrdiff_t>(waypoint_index_));
            sidestep_ = false;
            next_check_ = 0;
        }
        moho_.request_repath();
        unit.set_orientation(
            terrain ? unit.ground_stance(terrain, from.x, from.z, level).orientation : level);
        unit.note_drive(0, 0, top, turning);
        return true;
    }
    unit.set_position(pos);
    unit.set_orientation(facing);
    unit.note_drive(speed, stopping ? 0.0f : target, top, turning);
    return true;
}

bool Navigator::slide(Entity& entity, f32 max_speed, f64 dt, const map::Terrain* terrain) {
    if (status_ == Status::WaitingForPath) return true; // not there yet
    if (status_ == Status::Idle || max_speed <= 0) return false;
    if (waypoints_.empty() || waypoint_index_ >= waypoints_.size()) {
        set_status(Status::Idle);
        return false;
    }

    auto pos = entity.pending_position();
    f32 step = max_speed * static_cast<f32>(dt);

    // Process waypoints — may advance through multiple in one tick if fast enough
    while (waypoint_index_ < waypoints_.size()) {
        bool is_final = (waypoint_index_ == waypoints_.size() - 1);
        const auto& wp = waypoints_[waypoint_index_];
        f32 tolerance = is_final ? ARRIVAL_TOLERANCE : WAYPOINT_TOLERANCE;

        f32 dx = wp.x - pos.x;
        f32 dz = wp.z - pos.z;
        f32 dist2 = dx * dx + dz * dz;

        if (dist2 <= tolerance * tolerance) {
            // Reached this waypoint
            if (is_final) {
                pos.x = wp.x;
                pos.z = wp.z;
                if (terrain) pos.y = terrain->get_surface_height(pos.x, pos.z);
                entity.set_position(pos);
                set_status(Status::Idle);
                waypoints_.clear();
                waypoint_index_ = 0;
                return false;
            }
            // Advance to next waypoint
            waypoint_index_++;
            continue;
        }

        f32 dist = std::sqrt(dist2);

        if (step >= dist) {
            // Would overshoot — snap to waypoint
            pos.x = wp.x;
            pos.z = wp.z;
            step -= dist;
            if (is_final) {
                if (terrain) pos.y = terrain->get_surface_height(pos.x, pos.z);
                entity.set_position(pos);
                set_status(Status::Idle);
                waypoints_.clear();
                waypoint_index_ = 0;
                return false;
            }
            waypoint_index_++;
            continue;
        }

        // Move toward current waypoint
        f32 inv_dist = 1.0f / dist;
        pos.x += dx * inv_dist * step;
        pos.z += dz * inv_dist * step;
        break;
    }

    // If we exited the loop without breaking (exhausted all waypoints),
    // treat as arrived to avoid one-tick stale is_moving
    if (waypoint_index_ >= waypoints_.size()) {
        if (terrain) pos.y = terrain->get_surface_height(pos.x, pos.z);
        entity.set_position(pos);
        set_status(Status::Idle);
        waypoints_.clear();
        waypoint_index_ = 0;
        return false;
    }

    // Apply terrain height
    if (terrain) {
        pos.y = terrain->get_surface_height(pos.x, pos.z);
    }
    entity.set_position(pos);
    return true;
}

bool Navigator::update_air(Unit& unit, f64 dt,
                            const map::Terrain* terrain) {
    if (status_ == Status::WaitingForPath) return true; // air never throttles; defensive
    if (status_ == Status::Idle) return false;
    if (waypoints_.empty() || waypoint_index_ >= waypoints_.size()) {
        set_status(Status::Idle);
        return false;
    }

    const Vector3 wp = sim_ ? sim_->keep_motion_target(waypoints_[waypoint_index_], unit.army())
                            : waypoints_[waypoint_index_];
    const bool is_final = (waypoint_index_ == waypoints_.size() - 1);
    AirMove move;
    move.target = wp;
    move.elevation = unit.elevation_target();
    move.top_speed = speed_through_goal_ || !is_final;
    if (!air_hold_set_ || air_hold_.x != wp.x || air_hold_.z != wp.z) {
        const auto at = unit.pending_position();
        const f32 fx = wp.x - at.x;
        const f32 fz = wp.z - at.z;
        const f32 far = std::sqrt(fx * fx + fz * fz);
        if (far > unit.start_turn_distance()) {
            unit.set_air_facing({fx / far, 0.0f, fz / far});
        }
    }
    air_hold_ = wp;
    air_hold_set_ = true;
    fly_air_move(unit, move, sim_, terrain, static_cast<f32>(dt));

    // CUnitMotion::AtTarget, as CAiNavigatorAir::Execute asks it.
    const auto pos = unit.pending_position();
    const f32 dist2 = (wp.x - pos.x) * (wp.x - pos.x) + (wp.z - pos.z) * (wp.z - pos.z);
    f32 tolerance = 0.25f;
    if (!is_final) {
        tolerance = WAYPOINT_TOLERANCE;
    } else if (speed_through_goal_) {
        const AirCombatRules& r = unit.air_combat_rules();
        tolerance = std::max(tolerance,
                             unit.max_airspeed() * unit.speed_mult() * (r.winged ? 1.0f : 0.25f));
    }
    if (dist2 <= tolerance * tolerance) {
        if (is_final) {
            if (!speed_through_goal_) {
                set_status(Status::Idle);
                waypoints_.clear();
                waypoint_index_ = 0;
                return false;
            }
            set_status(Status::Idle);
            return false;
        }
        waypoint_index_++;
    }

    return true;
}

void Navigator::fingerprint_gear(Fnv& f) const {
    f.mix(static_cast<u64>(gear_) | static_cast<u64>(backup_ ? 1 : 0) << 8 |
          static_cast<u64>(gear_fresh_ ? 1 : 0) << 9);
    f.mix_f32(gear_target_.x);
    f.mix_f32(gear_target_.z);
}

void Navigator::fingerprint_moho(Fnv& f) const {
    f.mix(static_cast<u64>(moho_pending_ ? 1 : 0) | static_cast<u64>(moho_active_ ? 1 : 0) << 1 |
          static_cast<u64>(through_target_ ? 1 : 0) << 2 |
          static_cast<u64>(moho_amphibious_ ? 1 : 0) << 3 |
          static_cast<u64>(moho_regoal_ ? 1 : 0) << 4);
    const path::Cell none{-32768, -32768};
    f.mix(path::pack_cell(moho_steering_ ? moho_waypoint_cell_ : none));
    if (!moho_steering_ && moho_waypoint_cell_ != none) {
        f.mix(path::pack_cell(moho_waypoint_cell_));
    }
    // Where it was last update decides whether it has moved since.
    f.mix_f32(last_pos_.x);
    f.mix_f32(last_pos_.y);
    f.mix_f32(last_pos_.z);
    f.mix(moho_layer_.size());
    for (const char c : moho_layer_) f.mix(static_cast<u8>(c));
    f.mix_f32(moho_draft_);
    moho_.fingerprint(f);
    // Its spline: the node it is on, where its next is, and its steering's state.
    f.mix(spline_.nodes().size() << 8 | spline_.current() << 3 | (has_spline_ ? 1 : 0) |
          (waypoint_refresh_ ? 2 : 0) | (motion_node_set_ ? 4 : 0));
    if (!spline_.empty()) {
        const Vector3& at = spline_.nodes()[spline_.current()].position;
        f.mix_f32(at.x);
        f.mix_f32(at.z);
    }
    f.mix(collision_.type);
    f.mix_f32(steer_dest_.x);
    f.mix_f32(steer_dest_.z);
}

} // namespace osc::sim
