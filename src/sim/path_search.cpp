#include "sim/path_search.hpp"

#include "core/worker_pool.hpp"
#include "map/terrain.hpp"
#include "sim/path_clusters.hpp"
#include "sim/path_tables.hpp"

#include <algorithm>
#include <array>
#include <limits>

namespace osc::sim::path {

namespace {

// The cells around a cell in Moho's order (PathTables.cpp): the sides,
// then the diagonals, each only once both its sides were taken.
constexpr std::array<i32, 8> kStepX = {0, -1, 0, 1, -1, -1, 1, 1};
constexpr std::array<i32, 8> kStepZ = {-1, 0, 1, 0, -1, 1, 1, -1};
constexpr std::array<u32, 8> kStepGate = {0, 0, 0, 0, 3, 6, 12, 9};
constexpr std::array<f32, 8> kStepCost = {1.0f, 1.0f, 1.0f, 1.0f, 1.414f, 1.414f, 1.414f, 1.414f};

/// Moho reads a cell's coordinates through their 16 bits unsigned.
i32 wide(i32 v) {
    return static_cast<i32>(static_cast<u16>(v));
}

/// And stores a cell as 16 bits signed.
Cell narrow(i32 x, i32 z) {
    return {static_cast<i16>(x), static_cast<i16>(z)};
}

} // namespace

i32 OpenHeap::push(f32 priority, u32 node) {
    const size_t at = entries_.size();
    i32 handle = 0;
    if (free_handle_ == -1) {
        handle = static_cast<i32>(index_by_handle_.size());
        index_by_handle_.push_back(static_cast<i32>(at));
    } else {
        handle = free_handle_;
        free_handle_ = index_by_handle_[static_cast<size_t>(handle)];
        index_by_handle_[static_cast<size_t>(handle)] = static_cast<i32>(at);
    }
    entries_.push_back({priority, node, handle});
    sift_up(at);
    return handle;
}

void OpenHeap::pop() {
    const size_t count = entries_.size();
    if (count == 0) return;
    const size_t last = count - 1;
    if (count != 1) {
        swap(last, 0);
        sift_down(0, last);
    }
    const i32 released = entries_[last].handle;
    index_by_handle_[static_cast<size_t>(released)] = free_handle_;
    free_handle_ = released;
    entries_.resize(last);
}

void OpenHeap::update(i32 handle, f32 priority) {
    const auto i = static_cast<size_t>(index_by_handle_[static_cast<size_t>(handle)]);
    const f32 previous = entries_[i].priority;
    entries_[i].priority = priority;
    if (previous > priority) sift_up(i);
    else sift_down(i, entries_.size());
}

void OpenHeap::clear() {
    entries_.clear();
    index_by_handle_.clear();
    free_handle_ = -1;
}

void OpenHeap::restore(std::vector<Entry> entries, std::vector<i32> index_by_handle,
                       i32 free_handle) {
    entries_ = std::move(entries);
    index_by_handle_ = std::move(index_by_handle);
    free_handle_ = free_handle;
}

void OpenHeap::swap(size_t a, size_t b) {
    std::swap(entries_[a], entries_[b]);
    index_by_handle_[static_cast<size_t>(entries_[a].handle)] = static_cast<i32>(a);
    index_by_handle_[static_cast<size_t>(entries_[b].handle)] = static_cast<i32>(b);
}

void OpenHeap::sift_up(size_t i) {
    while (i != 0) {
        const size_t parent = (i - 1) / 2;
        if (entries_[i].priority > entries_[parent].priority) break;
        swap(parent, i);
        i = parent;
    }
}

void OpenHeap::sift_down(size_t i, size_t count) {
    for (;;) {
        const size_t left = 2 * i + 1;
        if (left >= count) break;
        size_t smallest = i;
        if (entries_[i].priority > entries_[left].priority) smallest = left;
        const size_t right = left + 1;
        if (right < count && entries_[smallest].priority > entries_[right].priority)
            smallest = right;
        if (smallest == i) break;
        swap(i, smallest);
        i = smallest;
    }
}

u32* CellIndex::slot_of(u32 key, bool& found) {
    if (slots_.empty() || (size_ + 1) * 2 > slots_.size()) grow();
    const auto mask = static_cast<u32>(slots_.size() - 1);
    for (u32 i = home(key);; i = (i + 1) & mask) {
        Slot& slot = slots_[i];
        if (slot.generation != generation_) {
            slot.generation = generation_;
            slot.key = key;
            ++size_;
            found = false;
            return &slot.node;
        }
        if (slot.key == key) {
            found = true;
            return &slot.node;
        }
    }
}

std::pair<u32, bool> CellIndex::try_emplace(u32 key, u32 node) {
    bool found = false;
    u32* slot = slot_of(key, found);
    if (!found) *slot = node;
    return {*slot, !found};
}

void CellIndex::set(u32 key, u32 node) {
    bool found = false;
    *slot_of(key, found) = node;
}

const u32* CellIndex::find(u32 key) const {
    if (slots_.empty()) return nullptr;
    const auto mask = static_cast<u32>(slots_.size() - 1);
    for (u32 i = home(key);; i = (i + 1) & mask) {
        const Slot& slot = slots_[i];
        if (slot.generation != generation_) return nullptr;
        if (slot.key == key) return &slot.node;
    }
}

void CellIndex::clear() {
    size_ = 0;
    if (++generation_ == 0) {
        // Wrapped: no slot may look current.
        for (Slot& slot : slots_) slot.generation = 0;
        generation_ = 1;
    }
}

void CellIndex::grow() {
    std::vector<Slot> old = std::move(slots_);
    slots_.assign(std::max<size_t>(1024, old.size() * 2), Slot{});
    shift_ = 32;
    for (size_t n = slots_.size(); n > 1; n >>= 1) --shift_;
    const u32 live = generation_;
    generation_ = 1;
    size_ = 0;
    for (const Slot& slot : old)
        if (slot.generation == live) set(slot.key, slot.node);
}

u32 PathSearch::find_or_create(Cell c) {
    const auto [node, made] = index_.try_emplace(pack_cell(c), static_cast<u32>(nodes_.size()));
    if (made) {
        Node n;
        n.cell = c;
        nodes_.push_back(n);
    }
    return node;
}

void PathSearch::note_candidate(Cell c, f32 estimate) {
    if (closest_distance_ > estimate) {
        closest_ = c;
        closest_distance_ = estimate;
    }
}

void PathSearch::begin(Traveler& t) {
    traveler_ = &t;
    expand_count_ = 0;
    pathcap_ = t.pathcap();
    closest_ = t.anchor();
    closest_distance_ = std::numeric_limits<f32>::max();
    nodes_.clear();
    index_.clear();
    open_.clear();
    // Moho's AddStartNode.
    const u32 start = find_or_create(closest_);
    Node& n = nodes_[start];
    n.state = State::Open;
    const f32 estimate = t.heuristic(closest_);
    note_candidate(closest_, estimate);
    n.estimate = estimate;
    n.parent = -1;
    n.cost = 0;
    n.handle = open_.push(estimate, start);
}

PathSearch::Step PathSearch::run(PathTables& tables, i32& budget) {
    if (!traveler_) return Step::Continue;
    const i32 cls = traveler_->footprint_class();
    if (cls < 0 || static_cast<size_t>(cls) >= tables.size()) return Step::PathCapExceeded;
    ClusterMap& map = tables.map(static_cast<size_t>(cls));
    TraverseCache cache{};
    traveler_->prepare_traverse_cache(tables, cache);
    while (!open_.empty()) {
        const u32 cur = open_.top();
        neighbours_.clear();
        const Step step = expand(nodes_[cur].cell, map, budget, cache, neighbours_);
        if (step != Step::Continue) return step;
        nodes_[cur].state = State::Closed;
        open_.pop();
        for (const Neighbour& nb : neighbours_) {
            const u32 idx = find_or_create(nb.cell);
            const f32 reached = nodes_[cur].cost + nb.cost;
            Node& node = nodes_[idx];
            if (node.state == State::Unvisited) {
                node.state = State::Open;
                const f32 estimate = traveler_->heuristic(nb.cell);
                note_candidate(nb.cell, estimate);
                node.estimate = estimate;
                node.parent = static_cast<i32>(cur);
                node.cost = reached;
                node.handle = open_.push(reached + estimate, idx);
            } else if (node.state == State::Open && node.cost > reached) {
                node.parent = static_cast<i32>(cur);
                node.cost = reached;
                open_.update(node.handle, node.estimate + reached);
            }
            // Closed: never opened again.
        }
    }
    return Step::Continue;
}

PathSearch::Step PathSearch::expand(Cell c, ClusterMap& map, i32& budget,
                                    const TraverseCache& cache, std::vector<Neighbour>& out) {
    // The budget is spent before the goal test: reaching the goal on the
    // last unit still costs it.
    --budget;
    ++expand_count_;
    if (budget <= 0) return Step::BudgetExhausted;
    if (traveler_->is_goal(c)) {
        closest_ = c;
        return Step::GoalReached;
    }
    if (expand_count_ > pathcap_) return Step::PathCapExceeded;
    return collect(c, map, budget, cache, out) ? Step::Continue : Step::BudgetExhausted;
}

bool PathSearch::collect(Cell c, ClusterMap& map, i32& budget, const TraverseCache& cache,
                         std::vector<Neighbour>& out) {
    const i32 x = wide(c.x);
    const i32 z = wide(c.z);
    // Near enough to search cell by cell, or from the top of the
    // hierarchy down, as long as the cluster around it is wanted.
    i32 level = traveler_->should_search_rect(map.cluster_rect(x, z, 0))
                    ? 0
                    : static_cast<i32>(kClusterLevels);
    for (; level >= 0; --level) {
        const i32 mask = kClusterSize[static_cast<size_t>(level)] - 1;
        if ((x & mask) != 0 && (z & mask) != 0) continue; // not on its grid
        const bool ok = level == 0
                            ? add_adjacent(c, map, cache, out)
                            : add_cluster_edges(c, static_cast<u32>(level), map, budget, out);
        if (!ok) return false;
        if (level > 0 &&
            !traveler_->should_search_rect(map.cluster_rect(x, z, static_cast<u32>(level))))
            return true;
    }
    return true;
}

bool PathSearch::add_adjacent(Cell c, const ClusterMap& map, const TraverseCache& cache,
                              std::vector<Neighbour>& out) {
    u32 taken = 0;
    for (size_t step = 0; step < 8; ++step) {
        if ((taken & kStepGate[step]) != kStepGate[step]) continue;
        const i32 x = wide(c.x) + kStepX[step];
        const i32 z = wide(c.z) + kStepZ[step];
        if (!traveler_->should_search_rect(map.cluster_rect(x, z, 1))) continue;
        const Cell to = narrow(x, z);
        if (!traveler_->can_traverse_fast(to, cache)) continue;
        f32 cost = kStepCost[step];
        if (!traveler_->in_bounds(c, to, cost)) continue;
        out.push_back({to, cost});
        taken |= 1U << step;
    }
    return true;
}

bool PathSearch::add_cluster_edges(Cell c, u32 level, ClusterMap& map, i32& budget,
                                   std::vector<Neighbour>& out) {
    const i32 shift = kClusterShift[level];
    const i32 x = wide(c.x);
    const i32 z = wide(c.z);
    const OccupancyRect clusters = map.cluster_index_rect(x, z, level);
    for (i32 cx = clusters.x0; cx < clusters.x1; ++cx) {
        const i32 ox = cx << shift;
        for (i32 cz = clusters.z0; cz < clusters.z1; ++cz) {
            const i32 oz = cz << shift;
            if (!map.work_on_cluster(cx, cz, level, budget)) return false;
            const Cluster* held = map.cluster(level, cx, cz);
            if (!held) continue;
            const Cluster& cl = *held;
            const u32 from = cl.find_node(static_cast<u8>(x - ox), static_cast<u8>(z - oz));
            if (from == cl.nodes.size()) continue;
            const ClusterNode from_node = cl.nodes[from];
            if (cl.adj_offset.size() == cl.nodes.size() + 1) {
                const u32 edge_begin = cl.adj_offset[from];
                const u32 edge_end = cl.adj_offset[from + 1];
                for (u32 e = edge_begin; e < edge_end; ++e) {
                    const Cluster::AdjEdge edge = cl.adj_edges[e];
                    const ClusterNode to_node = cl.nodes[edge.to];
                    const Cell cand = narrow(ox + to_node.x, oz + to_node.z);
                    // Below the top, only into a parent cluster still wanted.
                    if (level != kClusterLevels &&
                        !traveler_->should_search_rect(map.cluster_rect(cand.x, cand.z, level + 1)))
                        continue;
                    f32 cost = dequantize_edge_cost(
                        edge.bucket, octile_distance(static_cast<i32>(to_node.x) - from_node.x,
                                                     static_cast<i32>(to_node.z) - from_node.z));
                    if (!traveler_->in_bounds(c, cand, cost)) continue;
                    out.push_back({cand, cost});
                }
            } else {
                const auto n = static_cast<u32>(cl.nodes.size());
                for (u32 to = 0; to < n; ++to) {
                    if (to == from) continue;
                    const i8 bucket = cl.edge(from, to);
                    if (bucket < 0) continue;
                    const ClusterNode to_node = cl.nodes[to];
                    const Cell cand = narrow(ox + to_node.x, oz + to_node.z);
                    // Below the top, only into a parent cluster still wanted.
                    if (level != kClusterLevels &&
                        !traveler_->should_search_rect(map.cluster_rect(cand.x, cand.z, level + 1)))
                        continue;
                    f32 cost = dequantize_edge_cost(
                        bucket, octile_distance(static_cast<i32>(to_node.x) - from_node.x,
                                                static_cast<i32>(to_node.z) - from_node.z));
                    if (!traveler_->in_bounds(c, cand, cost)) continue;
                    out.push_back({cand, cost});
                }
            }
        }
    }
    return true;
}

void PathSearch::finish(bool reached) {
    std::vector<Cell> cells;
    if (const u32* node = index_.find(pack_cell(closest_))) {
        for (i32 i = static_cast<i32>(*node); i >= 0; i = nodes_[static_cast<size_t>(i)].parent)
            cells.push_back(nodes_[static_cast<size_t>(i)].cell);
        std::reverse(cells.begin(), cells.end());
    }
    Traveler* t = traveler_;
    traveler_ = nullptr;
    if (t) t->on_path(reached, std::move(cells));
}

void PathSearch::fingerprint(Fnv& f) const {
    if (!traveler_) {
        f.mix(0);
        return;
    }
    // Its nodes are what its expansions made from the anchor; how many,
    // how many are open, and the nearest found tell a search's progress.
    f.mix(traveler_->owner().key() + 1);
    f.mix(nodes_.size());
    f.mix(open_.entries().size());
    f.mix(static_cast<u32>(expand_count_));
    f.mix(static_cast<u32>(pathcap_));
    f.mix(pack_cell(closest_));
    f.mix_f32(closest_distance_);
}

Traveler::~Traveler() {
    if (queue_) queue_->cancel(*this);
}

PathQueue::~PathQueue() {
    for (Traveler* t = head_; t;) {
        Traveler* next = t->next_;
        t->queue_ = nullptr;
        t->prev_ = nullptr;
        t->next_ = nullptr;
        t->in_pending_ = false;
        t = next;
    }
    head_ = nullptr;
    tail_ = nullptr;
    pending_count_ = 0;
    if (Traveler* t = search_.traveler()) t->queue_ = nullptr;
}

void PathQueue::push_back_pending(Traveler& t) {
    t.prev_ = tail_;
    t.next_ = nullptr;
    if (tail_) tail_->next_ = &t;
    else head_ = &t;
    tail_ = &t;
    t.in_pending_ = true;
    ++pending_count_;
}

void PathQueue::unlink_pending(Traveler& t) {
    if (!t.in_pending_) return;
    if (t.prev_) t.prev_->next_ = t.next_;
    else head_ = t.next_;
    if (t.next_) t.next_->prev_ = t.prev_;
    else tail_ = t.prev_;
    t.prev_ = nullptr;
    t.next_ = nullptr;
    t.in_pending_ = false;
    --pending_count_;
}

void PathQueue::queue(Traveler& t) {
    // Moho's DList push_back: one already queued, or in flight, moves to
    // the back (an abandoned search starts again when its turn comes).
    if (t.queue_) t.queue_->cancel(t);
    push_back_pending(t);
    t.queue_ = this;
}

void PathQueue::cancel(Traveler& t) {
    if (t.queue_ != this) return;
    if (search_.traveler() == &t) search_.drop();
    unlink_pending(t);
    t.queue_ = nullptr;
}

bool PathQueue::queued(const Traveler& t) const {
    return t.queue_ == this;
}

void PathQueue::work_serial_step(PathTables& tables, i32& budget, WorkerPool* pool) {
    if (!search_.traveler()) {
        if (!head_) return;
        Traveler* t = head_;
        unlink_pending(*t);
        if (const blueprints::Footprint* fp = t->prewarm_footprint()) {
            tables.prewarm_caps(*fp, pool);
        }
        search_.begin(*t);
    } else if (const blueprints::Footprint* fp = search_.traveler()->prewarm_footprint()) {
        tables.prewarm_caps(*fp, pool);
    }
    const PathSearch::Step step = search_.run(tables, budget);
    // Out of budget, it stays in flight for the next tick.
    if (step != PathSearch::Step::BudgetExhausted) {
        ++searches_done_;
        expansions_done_ += search_.expansions();
        // Off the queue before it hears: hearing, it may queue again.
        search_.traveler()->queue_ = nullptr;
        search_.finish(step == PathSearch::Step::GoalReached);
    }
}

void PathQueue::work(PathTables& tables, i32& budget) {
    work(tables, budget, &WorkerPool::instance());
}

void PathQueue::work(PathTables& tables, i32& budget, WorkerPool* pool) {
    if (budget <= 0 || (!search_.traveler() && !head_)) return;
    tables.sync_caps(pool);
    tables.prepare_parallel_terrain();

    constexpr size_t kMinParallelBatch = 4;
    constexpr size_t kMaxParallelBatch = 16;
    thread_local std::vector<PathSearch> scratch_searches;

    while (budget > 0) {
        if (!search_.traveler() && !head_) return;
        if (pool && pool->workers() > 0 && tables.done()) {
            const size_t limit = std::min<size_t>(pool->workers(), kMaxParallelBatch);
            std::array<Traveler*, kMaxParallelBatch> batch_travelers{};
            size_t batch_count = 0;
            bool use_inflight = false;
            if (Traveler* active = search_.traveler()) {
                if (active->parallel_safe()) {
                    batch_travelers[batch_count++] = active;
                    use_inflight = true;
                }
            }
            if (use_inflight || !search_.traveler()) {
                for (Traveler* cur = head_; cur && batch_count < limit; cur = cur->next_) {
                    if (!cur->parallel_safe()) break;
                    batch_travelers[batch_count++] = cur;
                }
            }
            if (batch_count >= kMinParallelBatch) {
                // Pre-warm multi-cell terrain caps on the main thread before parallel dispatch.
                for (size_t k = 0; k < batch_count; ++k) {
                    if (const blueprints::Footprint* fp = batch_travelers[k]->prewarm_footprint()) {
                        tables.prewarm_caps(*fp, pool);
                    }
                }
                if (scratch_searches.size() < batch_count) {
                    scratch_searches.resize(batch_count);
                }
                struct SlotResult {
                    PathSearch::Step step = PathSearch::Step::Continue;
                    i32 budget_after = 0;
                };
                std::array<SlotResult, kMaxParallelBatch> results{};
                const i32 start_budget = budget;
                // Capture main-thread buffer pointer explicitly: referencing `thread_local`
                // `scratch_searches` inside the worker lambda would access each worker's own
                // unresized TLS instance.
                PathSearch* const scratch_data = scratch_searches.data();
                pool->parallel_for(batch_count, 1, [&](size_t lo, size_t hi) {
                    for (size_t k = lo; k < hi; ++k) {
                        PathSearch& ps = (k == 0 && use_inflight) ? search_ : scratch_data[k];
                        if (!(k == 0 && use_inflight)) {
                            ps.begin(*batch_travelers[k]);
                        }
                        i32 slot_budget = start_budget;
                        results[k].step = ps.run(tables, slot_budget);
                        results[k].budget_after = slot_budget;
                    }
                });

                const auto clear_scratch = [&] {
                    for (size_t k = 0; k < batch_count; ++k) scratch_searches[k].drop();
                };

                bool need_serial_tail = false;
                for (size_t k = 0; k < batch_count; ++k) {
                    Traveler* t = batch_travelers[k];
                    if (k == 0 && use_inflight) {
                        budget = results[0].budget_after;
                        if (results[0].step == PathSearch::Step::BudgetExhausted) {
                            clear_scratch();
                            return;
                        }
                        ++searches_done_;
                        expansions_done_ += search_.expansions();
                        search_.traveler()->queue_ = nullptr;
                        search_.finish(results[0].step == PathSearch::Step::GoalReached);
                        continue;
                    }
                    if (head_ != t) {
                        need_serial_tail = true;
                        break;
                    }
                    const i32 used = start_budget - results[k].budget_after;
                    if (results[k].step != PathSearch::Step::BudgetExhausted && used < budget) {
                        unlink_pending(*t);
                        budget -= used;
                        ++searches_done_;
                        expansions_done_ += scratch_searches[k].expansions();
                        t->queue_ = nullptr;
                        // Swap into search_ before finish() so q.search() retains the exact last
                        // completed search state (nodes(), expansions()) just like serial mode.
                        std::swap(search_, scratch_searches[k]);
                        search_.finish(results[k].step == PathSearch::Step::GoalReached);
                        continue;
                    }
                    if (k == 0 && results[0].step == PathSearch::Step::BudgetExhausted) {
                        // Slot 0 ran with the exact remaining budget and exhausted it: move-swap
                        // straight into search_ with zero re-run.
                        unlink_pending(*t);
                        std::swap(search_, scratch_searches[0]);
                        budget = results[0].budget_after;
                        clear_scratch();
                        return;
                    }
                    need_serial_tail = true;
                    break;
                }
                clear_scratch();
                if (need_serial_tail && budget > 0) {
                    work_serial_step(tables, budget, pool);
                }
                continue;
            }
        }
        work_serial_step(tables, budget, pool);
    }
}

void PathQueue::fingerprint(Fnv& f) const {
    f.mix(pending_count_);
    for (const Traveler* t = head_; t; t = t->next_) f.mix(t->owner());
    search_.fingerprint(f);
}

void CrossArmyPathSpeculator::reset() {
    for (Slot& s : slots_) {
        s.active = false;
        s.queue = nullptr;
        s.traveler = nullptr;
        s.search.drop();
    }
    active_indices_.clear();
    valid_ = false;
}

void CrossArmyPathSpeculator::speculate(PathTables& tables, const OccupancyGrid& grid,
                                        std::span<const Request> armies, WorkerPool* pool) {
    reset();
    if (!pool || pool->workers() == 0 || !tables.done() || armies.size() < 2) return;
    tables.sync_caps(pool);
    tables.prepare_parallel_terrain();
    terrain_stamp_ = tables.terrain().stamp();
    occupancy_stamp_ = grid.stamp();

    if (slots_.size() < armies.size()) slots_.resize(armies.size());
    active_indices_.clear();

    for (size_t i = 0; i < armies.size(); ++i) {
        PathQueue* q = armies[i].queue;
        const i32 budget = armies[i].budget;
        if (!q || budget <= 0) continue;
        Traveler* t = q->search_.traveler();
        const bool was_inflight = t != nullptr;
        if (!t) t = q->head_;
        // Strictly speculate SearchType::None (blocker-free) searches so prior armies'
        // navigate/steer/weapon passes cannot invalidate MobileBlockers queries.
        if (!t || t->uses_blockers() || !t->parallel_safe()) continue;
        if (const blueprints::Footprint* fp = t->prewarm_footprint()) {
            tables.prewarm_caps(*fp, pool);
        }
        Slot& slot = slots_[i];
        slot.active = true;
        slot.was_inflight = was_inflight;
        slot.queue = q;
        slot.traveler = t;
        slot.owner_id = t->owner();
        slot.traveler_fp = t->spec_fingerprint();
        slot.start_expansions = was_inflight ? q->search_.expansions() : 0;
        slot.start_nodes = was_inflight ? q->search_.nodes().size() : 0;
        slot.start_budget = budget;
        slot.budget_after = budget;
        slot.step = PathSearch::Step::Continue;
        if (was_inflight) {
            slot.search = q->search_;
        } else {
            slot.search.begin(*t);
        }
        active_indices_.push_back(i);
    }

    if (active_indices_.size() < 2) {
        reset();
        return;
    }

    pool->parallel_for(active_indices_.size(), 1, [&](size_t lo, size_t hi) {
        for (size_t k = lo; k < hi; ++k) {
            Slot& slot = slots_[active_indices_[k]];
            i32 b = slot.start_budget;
            slot.step = slot.search.run(tables, b);
            slot.budget_after = b;
        }
    });
    valid_ = true;
}

void CrossArmyPathSpeculator::commit_or_work(size_t army_index, PathQueue& queue,
                                             PathTables& tables, const OccupancyGrid& grid,
                                             i32& budget, WorkerPool* pool) {
    if (valid_ && army_index < slots_.size()) {
        Slot& slot = slots_[army_index];
        if (slot.active) {
            slot.active = false;
            const bool queue_matches =
                slot.was_inflight
                    ? (queue.search_.traveler() == slot.traveler &&
                       queue.search_.expansions() == slot.start_expansions &&
                       queue.search_.nodes().size() == slot.start_nodes)
                    : (queue.search_.traveler() == nullptr && queue.head_ == slot.traveler);
            const bool match = slot.queue == &queue && tables.done() &&
                               tables.terrain().stamp() == terrain_stamp_ &&
                               grid.stamp() == occupancy_stamp_ && budget == slot.start_budget &&
                               queue_matches && slot.traveler->owner() == slot.owner_id &&
                               slot.traveler->spec_fingerprint() == slot.traveler_fp;
            if (match) {
                ++hits_;
                if (!slot.was_inflight) queue.unlink_pending(*slot.traveler);
                std::swap(queue.search_, slot.search);
                slot.search.drop();
                budget = slot.budget_after;
                if (slot.step != PathSearch::Step::BudgetExhausted) {
                    ++queue.searches_done_;
                    queue.expansions_done_ += queue.search_.expansions();
                    queue.search_.traveler()->queue_ = nullptr;
                    queue.search_.finish(slot.step == PathSearch::Step::GoalReached);
                }
                if (budget > 0) {
                    queue.work(tables, budget, pool);
                }
                return;
            }
            ++misses_;
            slot.search.drop();
        }
    }
    queue.work(tables, budget, pool);
}

} // namespace osc::sim::path
