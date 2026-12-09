#include "sim/path_search.hpp"

#include "core/worker_pool.hpp"
#include "map/terrain.hpp"
#include "sim/path_clusters.hpp"
#include "sim/path_finder.hpp"
#include "sim/path_tables.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <type_traits>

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

/// Per-queue exponential average of finished searches' expansions (transient scheduling hint
/// on the main sim thread; never game state or serialized).
std::vector<std::pair<const PathQueue*, f32>>& queue_ewma_table() {
    thread_local std::vector<std::pair<const PathQueue*, f32>> table;
    return table;
}

void erase_queue_ewma(const PathQueue* q) {
    auto& table = queue_ewma_table();
    for (size_t i = 0; i < table.size(); ++i) {
        if (table[i].first == q) {
            table[i] = table.back();
            table.pop_back();
            return;
        }
    }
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

// The sifts carry the moving entry in hand and write it (and its handle's index) once where it
// stops, rather than swapping at each level: the same comparisons in the same order, so the
// same final entries and indices as a swap at each step.
void OpenHeap::sift_up(size_t i) {
    if (i == 0) return;
    const Entry moving = entries_[i];
    while (i != 0) {
        const size_t parent = (i - 1) / 2;
        if (moving.priority > entries_[parent].priority) break;
        entries_[i] = entries_[parent];
        index_by_handle_[static_cast<size_t>(entries_[i].handle)] = static_cast<i32>(i);
        i = parent;
    }
    entries_[i] = moving;
    index_by_handle_[static_cast<size_t>(moving.handle)] = static_cast<i32>(i);
}

void OpenHeap::sift_down(size_t i, size_t count) {
    if (2 * i + 1 >= count) return;
    const Entry moving = entries_[i];
    for (;;) {
        const size_t left = 2 * i + 1;
        if (left >= count) break;
        size_t smallest = i;
        f32 smallest_priority = moving.priority;
        if (smallest_priority > entries_[left].priority) {
            smallest = left;
            smallest_priority = entries_[left].priority;
        }
        const size_t right = left + 1;
        if (right < count && smallest_priority > entries_[right].priority) smallest = right;
        if (smallest == i) break;
        entries_[i] = entries_[smallest];
        index_by_handle_[static_cast<size_t>(entries_[i].handle)] = static_cast<i32>(i);
        i = smallest;
    }
    entries_[i] = moving;
    index_by_handle_[static_cast<size_t>(moving.handle)] = static_cast<i32>(i);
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
    return run(tables, budget, nullptr);
}

PathSearch::Step PathSearch::run(PathTables& tables, i32& budget,
                                 OccupancyRect* out_blocker_bounds) {
    if (out_blocker_bounds) *out_blocker_bounds = {};
    if (!traveler_) return Step::Continue;
    if (PathFinder* finder = traveler_->as_path_finder()) {
        return run_impl(*finder, tables, budget, out_blocker_bounds);
    }
    return run_impl(*traveler_, tables, budget, out_blocker_bounds);
}

template <class T>
void PathSearch::relax_neighbour(T& t, u32 cur, f32 cur_cost, Cell to, f32 edge_cost) {
    const u32 idx = find_or_create(to);
    const f32 reached = cur_cost + edge_cost;
    Node& node = nodes_[idx];
    if (node.state == State::Unvisited) {
        node.state = State::Open;
        const f32 estimate = t.heuristic(to);
        note_candidate(to, estimate);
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

template <class T>
PathSearch::Step PathSearch::run_impl(T& t, PathTables& tables, i32& budget,
                                      OccupancyRect* out_blocker_bounds) {
    const i32 cls = t.footprint_class();
    if (cls < 0 || static_cast<size_t>(cls) >= tables.size()) return Step::PathCapExceeded;
    ClusterMap& map = tables.map(static_cast<size_t>(cls));
    TraverseCache cache{};
    cache.track_query_bounds = out_blocker_bounds != nullptr;
    t.prepare_traverse_cache(tables, cache);
    struct BoundsFlusher {
        const TraverseCache& cache;
        OccupancyRect* out;
        ~BoundsFlusher() {
            if (out && cache.queried_blockers) {
                *out = {cache.q_min_x, cache.q_min_z, cache.q_max_x, cache.q_max_z};
            }
        }
    } flusher{cache, out_blocker_bounds};

    std::vector<Neighbour> buffered;
    while (!open_.empty()) {
        const u32 cur = open_.top();
        const Cell c = nodes_[cur].cell;
        const f32 cur_cost = nodes_[cur].cost;
        // The budget is spent before the goal test: reaching the goal on the
        // last unit still costs it.
        --budget;
        ++expand_count_;
        if (budget <= 0) return Step::BudgetExhausted;
        if (t.is_goal(c)) {
            closest_ = c;
            return Step::GoalReached;
        }
        if (expand_count_ > pathcap_) return Step::PathCapExceeded;

        const i32 x = wide(c.x);
        const i32 z = wide(c.z);
        i32 level =
            t.should_search_rect(map.cluster_rect(x, z, 0)) ? 0 : static_cast<i32>(kClusterLevels);
        if (level == 0) {
            // Level 0 never spends cluster budget, so close, pop, and relax directly inline.
            nodes_[cur].state = State::Closed;
            open_.pop();
            expand_adjacent_inline(t, cur, cur_cost, c, map, cache);
        } else if (map.done()) {
            // All clusters built: work_on_cluster never fails, so relax every level inline.
            nodes_[cur].state = State::Closed;
            open_.pop();
            for (; level >= 0; --level) {
                const i32 mask = kClusterSize[static_cast<size_t>(level)] - 1;
                if ((x & mask) != 0 && (z & mask) != 0) continue; // not on its grid
                if (level == 0) {
                    expand_adjacent_inline(t, cur, cur_cost, c, map, cache);
                } else {
                    expand_cluster_edges_inline(t, cur, cur_cost, c, static_cast<u32>(level), map);
                }
                if (level > 0 &&
                    !t.should_search_rect(map.cluster_rect(x, z, static_cast<u32>(level)))) {
                    break;
                }
            }
        } else {
            // Rare fallback while clusters are still building: collect first so BudgetExhausted
            // inside work_on_cluster leaves `cur` open and zero neighbours relaxed.
            buffered.clear();
            if (!collect_buffered(t, c, map, budget, cache, buffered)) {
                return Step::BudgetExhausted;
            }
            nodes_[cur].state = State::Closed;
            open_.pop();
            for (const Neighbour& nb : buffered) {
                relax_neighbour(t, cur, cur_cost, nb.cell, nb.cost);
            }
        }
    }
    return Step::Continue;
}

template <class T>
void PathSearch::expand_adjacent_inline(T& t, u32 cur, f32 cur_cost, Cell c, const ClusterMap& map,
                                        const TraverseCache& cache) {
    const i32 cx = wide(c.x);
    const i32 cz = wide(c.z);
    // Inside an L1 cluster (2 <= (coord & (kClusterSize[1]-1)) <= kClusterSize[1]-2), all 8
    // neighbours map to the exact same L1 cluster_rect as (cx, cz).
    constexpr i32 kL1Mask = kClusterSize[1] - 1;
    const bool l1_interior = (cx & kL1Mask) >= 2 && (cx & kL1Mask) <= kL1Mask - 1 &&
                             (cz & kL1Mask) >= 2 && (cz & kL1Mask) <= kL1Mask - 1;
    if (l1_interior && !t.should_search_rect(map.cluster_rect(cx, cz, 1))) {
        return;
    }
    bool skip_bounds = false;
    if constexpr (std::is_same_v<T, PathFinder>) {
        skip_bounds = t.all_adjacent_in_bounds(cx, cz);
    }
    u32 taken = 0;
    for (size_t step = 0; step < 8; ++step) {
        if ((taken & kStepGate[step]) != kStepGate[step]) continue;
        const i32 x = cx + kStepX[step];
        const i32 z = cz + kStepZ[step];
        if (!l1_interior && !t.should_search_rect(map.cluster_rect(x, z, 1))) continue;
        const Cell to = narrow(x, z);
        if (!t.can_traverse_fast(to, cache)) continue;
        f32 cost = kStepCost[step];
        if (!skip_bounds && !t.in_bounds(c, to, cost)) continue;
        taken |= 1U << step;
        relax_neighbour(t, cur, cur_cost, to, cost);
    }
}

template <class T>
void PathSearch::expand_cluster_edges_inline(T& t, u32 cur, f32 cur_cost, Cell c, u32 level,
                                             const ClusterMap& map) {
    const i32 shift = kClusterShift[level];
    const i32 x = wide(c.x);
    const i32 z = wide(c.z);
    const OccupancyRect clusters = map.cluster_index_rect(x, z, level);
    for (i32 cx = clusters.x0; cx < clusters.x1; ++cx) {
        const i32 ox = cx << shift;
        for (i32 cz = clusters.z0; cz < clusters.z1; ++cz) {
            const i32 oz = cz << shift;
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
                    if (level != kClusterLevels &&
                        !t.should_search_rect(map.cluster_rect(cand.x, cand.z, level + 1)))
                        continue;
                    f32 cost = dequantize_edge_cost(
                        edge.bucket, octile_distance(static_cast<i32>(to_node.x) - from_node.x,
                                                     static_cast<i32>(to_node.z) - from_node.z));
                    if (!t.in_bounds(c, cand, cost)) continue;
                    relax_neighbour(t, cur, cur_cost, cand, cost);
                }
            } else {
                const auto n = static_cast<u32>(cl.nodes.size());
                for (u32 to = 0; to < n; ++to) {
                    if (to == from) continue;
                    const i8 bucket = cl.edge(from, to);
                    if (bucket < 0) continue;
                    const ClusterNode to_node = cl.nodes[to];
                    const Cell cand = narrow(ox + to_node.x, oz + to_node.z);
                    if (level != kClusterLevels &&
                        !t.should_search_rect(map.cluster_rect(cand.x, cand.z, level + 1)))
                        continue;
                    f32 cost = dequantize_edge_cost(
                        bucket, octile_distance(static_cast<i32>(to_node.x) - from_node.x,
                                                static_cast<i32>(to_node.z) - from_node.z));
                    if (!t.in_bounds(c, cand, cost)) continue;
                    relax_neighbour(t, cur, cur_cost, cand, cost);
                }
            }
        }
    }
}

template <class T>
bool PathSearch::collect_buffered(T& t, Cell c, ClusterMap& map, i32& budget,
                                  const TraverseCache& cache, std::vector<Neighbour>& out) {
    const i32 x = wide(c.x);
    const i32 z = wide(c.z);
    // Near enough to search cell by cell, or from the top of the
    // hierarchy down, as long as the cluster around it is wanted.
    i32 level =
        t.should_search_rect(map.cluster_rect(x, z, 0)) ? 0 : static_cast<i32>(kClusterLevels);
    for (; level >= 0; --level) {
        const i32 mask = kClusterSize[static_cast<size_t>(level)] - 1;
        if ((x & mask) != 0 && (z & mask) != 0) continue; // not on its grid
        const bool ok = level == 0
                            ? add_adjacent(t, c, map, cache, out)
                            : add_cluster_edges(t, c, static_cast<u32>(level), map, budget, out);
        if (!ok) return false;
        if (level > 0 && !t.should_search_rect(map.cluster_rect(x, z, static_cast<u32>(level))))
            return true;
    }
    return true;
}

template <class T>
bool PathSearch::add_adjacent(T& t, Cell c, const ClusterMap& map, const TraverseCache& cache,
                              std::vector<Neighbour>& out) {
    u32 taken = 0;
    for (size_t step = 0; step < 8; ++step) {
        if ((taken & kStepGate[step]) != kStepGate[step]) continue;
        const i32 x = wide(c.x) + kStepX[step];
        const i32 z = wide(c.z) + kStepZ[step];
        if (!t.should_search_rect(map.cluster_rect(x, z, 1))) continue;
        const Cell to = narrow(x, z);
        if (!t.can_traverse_fast(to, cache)) continue;
        f32 cost = kStepCost[step];
        if (!t.in_bounds(c, to, cost)) continue;
        out.push_back({to, cost});
        taken |= 1U << step;
    }
    return true;
}

template <class T>
bool PathSearch::add_cluster_edges(T& t, Cell c, u32 level, ClusterMap& map, i32& budget,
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
                        !t.should_search_rect(map.cluster_rect(cand.x, cand.z, level + 1)))
                        continue;
                    f32 cost = dequantize_edge_cost(
                        edge.bucket, octile_distance(static_cast<i32>(to_node.x) - from_node.x,
                                                     static_cast<i32>(to_node.z) - from_node.z));
                    if (!t.in_bounds(c, cand, cost)) continue;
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
                        !t.should_search_rect(map.cluster_rect(cand.x, cand.z, level + 1)))
                        continue;
                    f32 cost = dequantize_edge_cost(
                        bucket, octile_distance(static_cast<i32>(to_node.x) - from_node.x,
                                                static_cast<i32>(to_node.z) - from_node.z));
                    if (!t.in_bounds(c, cand, cost)) continue;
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
    erase_queue_ewma(this);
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

void PathQueue::note_search_size(u32 expansions) {
    const auto e = static_cast<f32>(expansions);
    auto& table = queue_ewma_table();
    for (auto& entry : table) {
        if (entry.first == this) {
            entry.second = entry.second <= 0.0f ? e : entry.second * 0.75f + e * 0.25f;
            return;
        }
    }
    table.emplace_back(this, e);
}

size_t PathQueue::batch_slots(i32 budget, size_t limit) const {
    if (budget <= 0) return limit;
    f32 avg = 0.0f;
    for (const auto& entry : queue_ewma_table()) {
        if (entry.first == this) {
            avg = entry.second;
            break;
        }
    }
    if (avg < 1.0f) return limit;
    const f32 fit = static_cast<f32>(budget) / avg;
    if (fit >= static_cast<f32>(limit)) return limit;
    return std::min(limit, static_cast<size_t>(fit) + 1);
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
        note_search_size(search_.expansions());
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
            // Only as many slots as the budget can finish: a batch whose first search runs the
            // budget out throws every other slot's work away.
            const size_t limit =
                batch_slots(budget, std::min<size_t>(pool->workers(), kMaxParallelBatch));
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
                        note_search_size(search_.expansions());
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
                        note_search_size(scratch_searches[k].expansions());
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
        s.uses_blockers = false;
        s.queue = nullptr;
        s.traveler = nullptr;
        s.blocker_bounds = {};
        s.search.drop();
    }
    active_indices_.clear();
    blocker_rect_count_ = 0;
    blockers_overflowed_ = false;
    valid_ = false;
}

void CrossArmyPathSpeculator::note_blocker_rect(f32 min_x, f32 min_z, f32 max_x,
                                                f32 max_z) noexcept {
    if (!valid_ || blockers_overflowed_) return;
    if (!std::isfinite(min_x) || !std::isfinite(min_z) || !std::isfinite(max_x) ||
        !std::isfinite(max_z) || blocker_rect_count_ >= kMaxBlockerRects) {
        blockers_overflowed_ = true;
        return;
    }
    blocker_rects_[blocker_rect_count_++] = {min_x, min_z, max_x, max_z};
}

bool CrossArmyPathSpeculator::blocker_bounds_mutated(const OccupancyRect& q) const noexcept {
    if (q.x0 >= q.x1 || q.z0 >= q.z1) return false;
    if (blockers_overflowed_) return true;
    const f32 qx0 = static_cast<f32>(q.x0);
    const f32 qz0 = static_cast<f32>(q.z0);
    const f32 qx1 = static_cast<f32>(q.x1);
    const f32 qz1 = static_cast<f32>(q.z1);
    for (size_t i = 0; i < blocker_rect_count_; ++i) {
        const BlockerRect& r = blocker_rects_[i];
        if (!(r.min_x > qx1 || qx0 > r.max_x || r.min_z > qz1 || qz0 > r.max_z)) {
            return true;
        }
    }
    return false;
}

void CrossArmyPathSpeculator::speculate(PathTables& tables, const OccupancyGrid& grid,
                                        std::span<const Request> armies, WorkerPool* pool,
                                        bool allow_blockers) {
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
        if (!t || !t->parallel_safe()) continue;
        const bool uses_blockers = t->uses_blockers();
        if (uses_blockers && !allow_blockers) continue;
        if (const blueprints::Footprint* fp = t->prewarm_footprint()) {
            tables.prewarm_caps(*fp, pool);
        }
        Slot& slot = slots_[i];
        slot.active = true;
        slot.was_inflight = was_inflight;
        slot.uses_blockers = uses_blockers;
        slot.queue = q;
        slot.traveler = t;
        slot.owner_id = t->owner();
        slot.traveler_fp = t->spec_fingerprint();
        slot.start_expansions = was_inflight ? q->search_.expansions() : 0;
        slot.start_nodes = was_inflight ? q->search_.nodes().size() : 0;
        slot.start_budget = budget;
        slot.budget_after = budget;
        slot.blocker_bounds = {};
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
            slot.step =
                slot.search.run(tables, b, slot.uses_blockers ? &slot.blocker_bounds : nullptr);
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
            const bool blockers_ok =
                !slot.uses_blockers || !blocker_bounds_mutated(slot.blocker_bounds);
            const bool match = slot.queue == &queue && tables.done() && blockers_ok &&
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
                    queue.note_search_size(queue.search_.expansions());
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
