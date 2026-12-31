// Snapshots of Moho pathing (roadmap item 4c-2c): each unit's path
// navigator and finder, each army's path queue with its search in flight,
// and each footprint class's cluster map's dirty bits and the clusters whose
// ground was flattened since they were built. Moho restarts a
// search in flight on a load; the engine resumes it, so a loaded game goes
// on exactly as the saved one would (the save/load oracle compares them).

#include "core/worker_pool.hpp"
#include "map/terrain.hpp"
#include "sim/army_brain.hpp"
#include "sim/entity_registry.hpp"
#include "sim/navigator.hpp"
#include "sim/path_clusters.hpp"
#include "sim/path_finder.hpp"
#include "sim/path_navigator.hpp"
#include "sim/path_search.hpp"
#include "sim/path_spline.hpp"
#include "sim/path_tables.hpp"
#include "sim/sim_state.hpp"
#include "sim/state_io.hpp"
#include "sim/unit.hpp"

#include <array>
#include <span>
#include <unordered_map>
#include <vector>

namespace osc::sim {

namespace {

void save_rect(StateWriter& w, const OccupancyRect& r) {
    w.i32v(r.x0);
    w.i32v(r.z0);
    w.i32v(r.x1);
    w.i32v(r.z1);
}

OccupancyRect load_rect(StateReader& r) {
    OccupancyRect o;
    o.x0 = r.i32v();
    o.z0 = r.i32v();
    o.x1 = r.i32v();
    o.z1 = r.i32v();
    return o;
}

void save_cell(StateWriter& w, path::Cell c) {
    w.i32v(c.x);
    w.i32v(c.z);
}

path::Cell load_cell(StateReader& r) {
    path::Cell c;
    c.x = r.i32v();
    c.z = r.i32v();
    return c;
}

void save_cells(StateWriter& w, std::span<const path::Cell> cells) {
    w.size(cells.size());
    for (const path::Cell c : cells) save_cell(w, c);
}

std::vector<path::Cell> load_cells(StateReader& r) {
    std::vector<path::Cell> cells(r.size(8));
    for (path::Cell& c : cells) c = load_cell(r);
    return cells;
}

void save_footprint(StateWriter& w, const blueprints::Footprint& f) {
    w.u8v(f.size_x);
    w.u8v(f.size_z);
    w.u8v(f.caps);
    w.u8v(f.flags);
    w.f32v(f.max_slope);
    w.f32v(f.min_water_depth);
    w.f32v(f.max_water_depth);
}

blueprints::Footprint load_footprint(StateReader& r) {
    blueprints::Footprint f;
    f.size_x = r.u8v();
    f.size_z = r.u8v();
    f.caps = r.u8v();
    f.flags = r.u8v();
    f.max_slope = r.f32v();
    f.min_water_depth = r.f32v();
    f.max_water_depth = r.f32v();
    return f;
}

void save_goal(StateWriter& w, const path::NavGoal& g) {
    save_rect(w, g.outer);
    save_rect(w, g.inner);
}

path::NavGoal load_goal(StateReader& r) {
    path::NavGoal g;
    g.outer = load_rect(r);
    g.inner = load_rect(r);
    return g;
}

// A PathWorld's terrain and grid are the sim's own, set again on a load.
void save_world(StateWriter& w, const path::PathWorld& world) {
    save_rect(w, world.playable);
    w.b(world.use_whole_map);
    w.i32v(world.pathcap);
    w.b(world.blockers != nullptr);
    w.id(world.owner);
}

path::PathWorld load_world(StateReader& r, const SimState& sim) {
    path::PathWorld world;
    world.terrain = sim.terrain();
    world.grid = &sim.occupancy();
    world.playable = load_rect(r);
    world.use_whole_map = r.b();
    world.pathcap = r.i32v();
    // The mobile units are the sim's, asked for the unit it was saved for.
    world.blockers = r.b() ? &sim.unit_blockers() : nullptr;
    world.owner = r.id();
    // The sim's, which isn't saved either
    world.personal_pos_max_distance = sim.navigator_personal_pos_max_distance();
    return world;
}

} // namespace

EntityId StateIO::traveler_id(const SimState& sim, const path::Traveler* t) {
    EntityId id{};
    sim.entity_registry().for_each_unit([&](const Entity& e) {
        if (!id && &static_cast<const Unit&>(e).navigator_.moho_.finder_ == t) {
            id = e.entity_id();
        }
    });
    return id;
}

path::PathFinder* StateIO::traveler_of(SimState& sim, EntityId id) {
    Entity* e = sim.entity_registry().find(id);
    if (!e || !e->is_unit()) return nullptr;
    return &static_cast<Unit*>(e)->navigator_.moho_.finder_;
}

// ------------------------------------------------------------- PathFinder

void StateIO::save(StateWriter& w, const path::PathFinder& f) {
    // queue_: the army queue's load sets it; prev_, next_, in_pending_: intrusive links rebuilt on
    // load
    save_world(w, f.world_);
    save_footprint(w, f.footprint_);
    w.i32v(f.class_);
    w.b(f.on_water_);
    w.i32v(f.max_span_);
    save_goal(w, f.goal_);
    w.b(f.goal_fits_);
    w.u8v(static_cast<u8>(f.type_));
    save_cell(w, f.anchor_);
    w.b(f.inside_playable_);
    w.b(f.has_occupancy_mask_);
    w.size(f.history_.size());
    for (const OccupancyRect& h : f.history_) save_rect(w, h);
    w.b(f.has_result_);
    w.b(f.reached_);
    save_cells(w, f.path_);
    w.b(f.listener_ != nullptr); // only ever its own navigator
}

void StateIO::load(StateReader& r, path::PathFinder& f, const SimState& sim,
                   path::PathListener* owner) {
    f.world_ = load_world(r, sim);
    f.footprint_ = load_footprint(r);
    f.class_ = r.i32v();
    f.on_water_ = r.b();
    f.max_span_ = r.i32v();
    f.goal_ = load_goal(r);
    f.goal_fits_ = r.b();
    f.type_ = static_cast<path::SearchType>(r.u8v());
    f.anchor_ = load_cell(r);
    f.inside_playable_ = r.b();
    f.has_occupancy_mask_ = r.b();
    f.history_.resize(r.size(16));
    for (OccupancyRect& h : f.history_) h = load_rect(r);
    f.has_result_ = r.b();
    f.reached_ = r.b();
    f.path_ = load_cells(r);
    f.listener_ = r.b() ? owner : nullptr;
}

// ---------------------------------------------------------- PathNavigator

void StateIO::save(StateWriter& w, const path::Spline& s) {
    w.size(s.nodes_.size());
    for (const path::Node& n : s.nodes_) {
        w.vec3(n.position);
        w.vec3(n.direction);
    }
    w.u64v(s.current_);
    w.u8v(static_cast<u8>(s.type_));
    w.b(s.braking_forward_);
    w.vec3(s.cont_position_);
    w.vec3(s.cont_direction_);
    w.vec3(s.cont_velocity_);
    w.u8v(static_cast<u8>(s.cont_state_));
}

void StateIO::load(StateReader& r, path::Spline& s) {
    s.nodes_.resize(r.size(24));
    for (path::Node& n : s.nodes_) {
        n.position = r.vec3();
        n.direction = r.vec3();
    }
    s.current_ = static_cast<size_t>(r.u64v());
    s.type_ = static_cast<path::PathType>(r.u8v());
    s.braking_forward_ = r.b();
    s.cont_position_ = r.vec3();
    s.cont_direction_ = r.vec3();
    s.cont_velocity_ = r.vec3();
    s.cont_state_ = static_cast<path::PointState>(r.u8v());
}

void StateIO::save(StateWriter& w, const path::PathNavigator& n) {
    // queue_: its unit's army's, set again on a load
    save(w, n.finder_);
    save_footprint(w, n.footprint_);
    w.b(n.on_water_);
    save_world(w, n.world_);
    w.f32v(n.unit_.x);
    w.f32v(n.unit_.y);
    w.f32v(n.unit_.z);
    w.b(n.unit_.moved);
    w.b(n.unit_.immobile);
    w.b(n.unit_.attacking);
    w.u32v(n.unit_.layer);
    w.b(n.unit_.waiting_for_transport);
    w.u8v(static_cast<u8>(n.state_));
    save_goal(w, n.goal_);
    // path_head_: only the remaining tail [path_head_..end) is written; loaded with path_head_ = 0
    save_cells(w, n.path());
    save_cell(w, n.current_);
    save_cell(w, n.target_);
    w.u32v(n.last_blocked_cell_);
    w.u32v(n.last_layer_);
    w.i32v(n.last_node_index_);
    w.i32v(n.search_fail_count_);
    w.i32v(n.retry_delay_);
    w.i32v(n.no_forward_fail_count_);
    w.f32v(n.repath_threshold_);
    w.u32v(n.last_repath_tick_);
    w.i32v(n.no_progress_ticks_);
    w.b(n.forward_probe_);
    w.b(n.repath_requested_);
    w.b(n.extended_probe_);
    w.b(n.target_within_one_cell_);
    w.b(n.pathfinding_);
    w.b(n.goal_problem_);
    w.i32v(n.request_mode_);
    w.i32v(n.request_countdown_);
}

void StateIO::load(StateReader& r, path::PathNavigator& n, SimState& sim, i32 army) {
    load(r, n.finder_, sim, &n);
    n.footprint_ = load_footprint(r);
    n.on_water_ = r.b();
    n.world_ = load_world(r, sim);
    ArmyBrain* a = sim.get_army(army);
    n.queue_ = a ? &a->path_queue() : nullptr;
    n.unit_.x = r.f32v();
    n.unit_.y = r.f32v();
    n.unit_.z = r.f32v();
    n.unit_.moved = r.b();
    n.unit_.immobile = r.b();
    n.unit_.attacking = r.b();
    n.unit_.layer = r.u32v();
    n.unit_.waiting_for_transport = r.b();
    n.state_ = static_cast<path::PathNavigator::State>(r.u8v());
    n.goal_ = load_goal(r);
    n.path_ = load_cells(r);
    n.path_head_ = 0;
    n.current_ = load_cell(r);
    n.target_ = load_cell(r);
    n.last_blocked_cell_ = r.u32v();
    n.last_layer_ = r.u32v();
    n.last_node_index_ = r.i32v();
    n.search_fail_count_ = r.i32v();
    n.retry_delay_ = r.i32v();
    n.no_forward_fail_count_ = r.i32v();
    n.repath_threshold_ = r.f32v();
    n.last_repath_tick_ = r.u32v();
    n.no_progress_ticks_ = r.i32v();
    n.forward_probe_ = r.b();
    n.repath_requested_ = r.b();
    n.extended_probe_ = r.b();
    n.target_within_one_cell_ = r.b();
    n.pathfinding_ = r.b();
    n.goal_problem_ = r.b();
    n.request_mode_ = r.i32v();
    n.request_countdown_ = r.i32v();
}

// --------------------------------------------------------- PathSearch

void StateIO::save(StateWriter& w, const path::PathSearch& s) {
    // traveler_: the queue's save names it; index_: made again from nodes_;
    // neighbours_: reusable scratch cleared each expand()
    w.size(s.nodes_.size());
    for (const path::PathSearch::Node& n : s.nodes_) {
        save_cell(w, n.cell);
        w.u8v(static_cast<u8>(n.state));
        w.i32v(n.parent);
        w.f32v(n.cost);
        w.f32v(n.estimate);
        w.i32v(n.handle);
    }
    // OpenHeap
    w.size(s.open_.entries_.size());
    for (const path::OpenHeap::Entry& e : s.open_.entries_) {
        w.f32v(e.priority);
        w.u32v(e.node);
        w.i32v(e.handle);
    }
    w.size(s.open_.index_by_handle_.size());
    for (const i32 i : s.open_.index_by_handle_) w.i32v(i);
    w.i32v(s.open_.free_handle_);
    save_cell(w, s.closest_);
    w.f32v(s.closest_distance_);
    w.i32v(s.expand_count_);
    w.i32v(s.pathcap_);
}

void StateIO::load(StateReader& r, path::PathSearch& s) {
    s.nodes_.resize(r.size(25));
    s.index_.clear();
    for (size_t i = 0; i < s.nodes_.size() && r.ok(); ++i) {
        path::PathSearch::Node& n = s.nodes_[i];
        n.cell = load_cell(r);
        n.state = static_cast<path::PathSearch::State>(r.u8v());
        n.parent = r.i32v();
        n.cost = r.f32v();
        n.estimate = r.f32v();
        n.handle = r.i32v();
        s.index_.set(path::pack_cell(n.cell), static_cast<u32>(i),
                     n.state == path::PathSearch::State::Closed ? path::CellIndex::kClosed
                                                                : n.cost);
    }
    std::vector<path::OpenHeap::Entry> entries(r.size(12));
    for (path::OpenHeap::Entry& e : entries) {
        e.priority = r.f32v();
        e.node = r.u32v();
        e.handle = r.i32v();
        if (e.node >= s.nodes_.size()) return r.fail("a path search's heap names no node");
    }
    std::vector<i32> by_handle(r.size(4));
    for (i32& i : by_handle) i = r.i32v();
    s.open_.restore(std::move(entries), std::move(by_handle), r.i32v());
    s.closest_ = load_cell(r);
    s.closest_distance_ = r.f32v();
    s.expand_count_ = r.i32v();
    s.pathcap_ = r.i32v();
}

// ---------------------------------------------------------- PathQueue

void StateIO::save(StateWriter& w, const path::PathQueue& q, const SimState& sim) {
    // searches_done_, expansions_done_: the bench's counters, not game state
    // head_, tail_, pending_count_: intrusive pending list serialized in FIFO order
    w.size(q.pending_count_);
    for (const path::Traveler* t = q.head_; t; t = t->next_) {
        w.id(traveler_id(sim, t));
    }
    w.id(q.search_.traveler_ ? traveler_id(sim, q.search_.traveler_) : EntityId());
    save(w, q.search_);
}

void StateIO::load(StateReader& r, path::PathQueue& q, SimState& sim) {
    for (path::Traveler* t = q.head_; t;) {
        path::Traveler* next = t->next_;
        t->queue_ = nullptr;
        t->prev_ = nullptr;
        t->next_ = nullptr;
        t->in_pending_ = false;
        t = next;
    }
    q.head_ = nullptr;
    q.tail_ = nullptr;
    q.pending_count_ = 0;
    if (q.search_.traveler_) q.search_.traveler_->queue_ = nullptr;
    q.search_.traveler_ = nullptr;
    const size_t pending = r.size(8);
    for (size_t i = 0; i < pending && r.ok(); ++i) {
        path::PathFinder* f = traveler_of(sim, r.id());
        if (!f) return r.fail("a path queue names no unit");
        if (f->queue_) return r.fail("a path queue names a unit twice");
        q.push_back_pending(*f);
        f->queue_ = &q;
    }
    if (const EntityId id = r.id()) {
        path::PathFinder* f = traveler_of(sim, id);
        if (!f) return r.fail("a path search names no unit");
        if (f->queue_) return r.fail("a path search names a queued unit");
        q.search_.traveler_ = f;
        f->queue_ = &q;
    }
    load(r, q.search_);
}

// ------------------------------------------------------- Cluster maps

void StateIO::save_path_maps(StateWriter& w, const SimState& sim) {
    // ClusterMap: source_, cache_, width_, height_, size_x_, size_z_ and
    // levels_ follow from the map and the classes (levels_ rebuilt below),
    // but for the clean clusters flattened since: they keep the old ground
    const PathTables* tables = sim.path_tables_.get();
    w.size(tables ? tables->size() : 0);
    if (!tables) return;
    std::unordered_map<const path::Cluster*, path::OccupationWindow> built_from;
    if (!tables->terrain().flattenings().empty()) {
        for (const auto& [window, cluster] : tables->cache().by_window_) {
            if (const path::ClusterRef live = cluster.lock()) {
                built_from.emplace(live.get(), window);
            }
        }
    }
    for (size_t m = 0; m < tables->size(); ++m) {
        const path::ClusterMap& map = tables->map(m);
        for (u32 level = 1; level <= path::kClusterLevels; ++level) {
            const path::BitGrid& bits = map.dirty_[level];
            w.i32v(bits.width_);
            w.i32v(bits.height_);
            w.size(bits.words_.size());
            for (const u32 word : bits.words_) w.u32v(word);
        }
        w.u32v(map.progress_);
        w.b(map.done_);
        path::BitGrid flattened(map.clusters_x(1), map.clusters_z(1));
        constexpr i32 kShift = path::kClusterShift[1];
        for (const map::Flattening& f : tables->terrain().flattenings()) {
            flattened.fill({(f.x0 - 1 - map.size_x_) >> kShift, (f.z0 - 1 - map.size_z_) >> kShift,
                            (f.x1 >> kShift) + 1, (f.z1 >> kShift) + 1},
                           true);
        }
        struct Stale {
            i32 cx = 0;
            i32 cz = 0;
            path::OccupationWindow window;
        };
        std::vector<Stale> stale;
        flattened.for_each_set_from(0, [&](u32, i32 cx, i32 cz) {
            if (!map.dirty(1, cx, cz)) {
                const auto was = built_from.find(map.cluster(1, cx, cz));
                if (was != built_from.end() &&
                    !(was->second == map.source_.window(cx << kShift, cz << kShift))) {
                    stale.push_back({cx, cz, was->second});
                }
            }
            return true;
        });
        w.size(stale.size());
        for (const Stale& s : stale) {
            w.i32v(s.cx);
            w.i32v(s.cz);
            for (const u16 row : s.window.rows) {
                w.u16v(row);
            }
        }
    }
}

void StateIO::load_path_maps(StateReader& r, SimState& sim) {
    PathTables* tables = sim.path_tables_.get();
    const size_t maps = r.size(4);
    if (maps != (tables ? tables->size() : 0)) return r.fail("another count of path maps");
    for (size_t m = 0; m < maps && r.ok(); ++m) {
        path::ClusterMap& map = tables->map(m);
        for (u32 level = 1; level <= path::kClusterLevels; ++level) {
            path::BitGrid& bits = map.dirty_[level];
            const i32 width = r.i32v();
            const i32 height = r.i32v();
            if (width != bits.width_ || height != bits.height_)
                return r.fail("a path map of another size");
            bits.words_.resize(r.size(4));
            for (u32& word : bits.words_) word = r.u32v();
        }
        map.progress_ = r.u32v();
        map.done_ = r.b();
        map.rebuild_clean(&WorkerPool::instance());
        const size_t stale = r.size(26);
        for (size_t i = 0; i < stale && r.ok(); ++i) {
            const i32 cx = r.i32v();
            const i32 cz = r.i32v();
            path::OccupationWindow window;
            for (u16& row : window.rows) {
                row = r.u16v();
            }
            if (cx < 0 || cz < 0 || cx >= map.clusters_x(1) || cz >= map.clusters_z(1)) {
                return r.fail("a path cluster off its map");
            }
            map.levels_[1][map.index(1, cx, cz)] = map.cache_.fetch(window);
            const i32 px = cx >> 2;
            const i32 pz = cz >> 2;
            if (map.dirty(2, px, pz)) {
                continue;
            }
            std::array<path::ClusterRef, 16> children;
            size_t child = 0;
            for (i32 z = 0; z < 4; ++z) {
                for (i32 x = 0; x < 4; ++x) {
                    children[child++] = map.cluster_ref(1, px * 4 + x, pz * 4 + z);
                }
            }
            map.levels_[2][map.index(2, px, pz)] = map.cache_.fetch(children, 1);
        }
    }
}

} // namespace osc::sim
