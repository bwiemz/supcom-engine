#pragma once

#include "core/types.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace osc {

/// Per-zone accumulated statistics over a sliding window.
struct ProfileZoneStats {
    const char* name = "";
    f64 last_us = 0;    // most recent sample (microseconds)
    f64 avg_us = 0;     // rolling average
    f64 min_us = 1e12;  // min over window
    f64 max_us = 0;     // max over window
    u32 call_count = 0; // calls this frame
    u32 depth = 0;      // nesting depth (for display indentation)
    // Since enabling: what a whole run's report sums
    f64 total_us = 0;
    f64 total_self_us = 0; // of total_us, outside the zones within it
    u64 total_calls = 0;
    f64 worst_frame_us = 0; // the most this zone took in one frame
    u64 worst_frame = 0;    // which frame that was (counting from 1)
    u64 slow_frames = 0;    // frames it took over kSlowFrameUs in
};

/// One zone's timing within a single completed frame / tick.
struct ProfileFrameZone {
    const char* name = "";
    f64 elapsed_us = 0;
    f64 self_us = 0;
    u32 call_count = 0;
    u32 depth = 0;
};

/// Lightweight performance profiler with scoped timers and per-zone stats.
///
/// Usage:
///   Profiler::instance().begin_frame();
///   { PROFILE_ZONE("Sim"); ... }
///   { PROFILE_ZONE("Render"); ... }
///   Profiler::instance().end_frame();
///
/// Each thread keeps its own private zone stack (so SimThread and worker
/// threads record zones concurrently without disturbing the owner thread);
/// non-owner samples are drained and merged cleanly on end_frame() /
/// flush_threads(). Stats are accumulated in a ring buffer for rolling averages.
class Profiler {
public:
    static constexpr u32 HISTORY_SIZE = 120; // ~2 seconds at 60fps
    static constexpr u32 MAX_ZONES = 256;
    /// A frame slower than this is a hitch at 60 fps (two frames' time).
    static constexpr f64 kSlowFrameUs = 33'000;

    static Profiler& instance() {
        static Profiler s_instance;
        return s_instance;
    }

    /// Enable or disable profiling. The calling thread becomes the frame
    /// owner (calls begin_frame / end_frame); other threads (e.g. SimThread)
    /// record concurrently into per-thread buffers merged on end_frame().
    void set_enabled(bool e) {
        if (e) {
            owner_buf_.store(current_thread_buffer(), std::memory_order_release);
            enabled_.store(true, std::memory_order_release);
        } else {
            enabled_.store(false, std::memory_order_release);
            if (current_thread_buffer() == owner_buf_.load(std::memory_order_acquire)) {
                flush_threads();
            }
        }
    }
    bool enabled() const { return enabled_.load(std::memory_order_relaxed); }

    /// Call at the start of each frame to reset per-frame accumulators.
    void begin_frame() {
        if (!enabled_.load(std::memory_order_relaxed)) return;
        frame_zone_count_ = 0;
        ThreadBuffer* buf = current_thread_buffer();
        if (buf->stack_depth == 0) buf->depth = 0;
    }

    /// Call at the end of each frame to merge off-thread samples and commit to
    /// the ring buffer.
    void end_frame() {
        if (!enabled_.load(std::memory_order_relaxed)) return;
        frame_count_++;

        // Compute frame total
        auto frame_end = clock::now();
        if (frame_start_valid_) {
            f64 frame_us = to_us(frame_end - frame_start_);
            frame_time_history_[history_index_] = frame_us;
            total_frame_us_ += frame_us;
            worst_frame_us_ = std::max(worst_frame_us_, frame_us);
            if (frame_us > kSlowFrameUs) slow_frames_++;
            timed_frames_++;
        }
        frame_start_ = frame_end;
        frame_start_valid_ = true;

        // Merge samples recorded concurrently on non-owner threads (e.g. SimThread).
        drain_worker_buffers_into(frame_zones_, frame_zone_count_);

        // Preserve this frame's committed zone breakdown (for slow-tick spike dumps).
        last_frame_zone_count_ = frame_zone_count_;
        for (u32 i = 0; i < frame_zone_count_; ++i) last_frame_zones_[i] = frame_zones_[i];

        // Commit zone samples
        for (u32 i = 0; i < frame_zone_count_; ++i) {
            commit_zone_sample(frame_zones_[i], true);
        }

        history_index_ = (history_index_ + 1) % HISTORY_SIZE;
    }

    /// Merge any pending off-thread zone samples into persistent totals
    /// without advancing the frame counter.
    void flush_threads() {
        ProfileFrameZone drained[MAX_ZONES];
        u32 drained_count = 0;
        drain_worker_buffers_into(drained, drained_count);
        for (u32 i = 0; i < drained_count; ++i) {
            commit_zone_sample(drained[i], false);
        }
    }

    /// Start timing a named zone (typically called via PROFILE_ZONE macro).
    /// Returns true if a stack entry was pushed and must be paired with pop_zone().
    bool push_zone(const char* name) {
        if (!enabled_.load(std::memory_order_acquire)) return false;
        ThreadBuffer* buf = current_thread_buffer();
        if (buf->stack_depth >= MAX_STACK) return false;

        buf->stack[buf->stack_depth] = {name, clock::now(), buf->depth, 0.0};
        buf->stack_depth++;
        buf->depth++;
        return true;
    }

    /// End timing the current zone.
    void pop_zone() {
        ThreadBuffer* buf = current_thread_buffer();
        if (buf->stack_depth == 0) return;

        buf->stack_depth--;
        auto& entry = buf->stack[buf->stack_depth];
        buf->depth = entry.depth;
        if (!enabled_.load(std::memory_order_relaxed)) return;

        const f64 elapsed = to_us(clock::now() - entry.start);
        // Its own time: less what the zones within it took (self time, what
        // a ranking of costs sums without counting a nested zone twice)
        const f64 self = elapsed - entry.child_us;
        if (buf->stack_depth > 0) buf->stack[buf->stack_depth - 1].child_us += elapsed;

        if (buf == owner_buf_.load(std::memory_order_acquire)) {
            accumulate_zone(frame_zones_, frame_zone_count_, entry.name, elapsed, self, 1,
                            entry.depth);
        } else {
            std::lock_guard<std::mutex> lock(buf->mutex);
            accumulate_zone(buf->pending, buf->pending_count, entry.name, elapsed, self, 1,
                            entry.depth);
        }
    }

    /// Get all active zone stats (for overlay display or log output).
    const ProfileZoneStats* zone_stats() const { return zones_; }
    /// Zones committed by the most recent end_frame() (owner + merged workers).
    const ProfileFrameZone* last_frame_zones() const { return last_frame_zones_; }
    u32 last_frame_zone_count() const { return last_frame_zone_count_; }
    /// This frame's time so far in zone `name`, in microseconds (0 when it
    /// hasn't run): the render benchmark reads it before the frame ends.
    f64 frame_zone_us(const char* name) const {
        const i32 i = find_zone_in(frame_zones_, frame_zone_count_, name);
        return i >= 0 ? frame_zones_[i].elapsed_us : 0.0;
    }
    u32 zone_count() const { return persistent_zone_count_; }
    /// The run's frames since enabling, their time, and the worst of them.
    u64 timed_frames() const { return timed_frames_; }
    f64 total_frame_us() const { return total_frame_us_; }
    f64 worst_frame_us() const { return worst_frame_us_; }

    /// Get frame time history (for sparkline graph).
    const f64* frame_time_history() const { return frame_time_history_; }
    u32 history_index() const { return history_index_; }
    u32 frame_count() const { return frame_count_; }

    /// Get average frame time in microseconds.
    f64 avg_frame_time_us() const {
        u32 window = std::min(frame_count_, HISTORY_SIZE);
        if (window == 0) return 0;
        f64 sum = 0;
        for (u32 i = 0; i < window; ++i) {
            u32 hi = (history_index_ + HISTORY_SIZE - 1 - i) % HISTORY_SIZE;
            sum += frame_time_history_[hi];
        }
        return sum / window;
    }

    /// Print a summary report to spdlog.
    void log_summary() const {
        if (persistent_zone_count_ == 0) return;

        f64 avg_frame = avg_frame_time_us();
        spdlog::info("=== Performance Profile Summary ===");
        spdlog::info("  Avg frame: {:.1f} us ({:.1f} FPS)",
                     avg_frame, avg_frame > 0 ? 1e6 / avg_frame : 0);
        spdlog::info("  {:<30s} {:>8s} {:>8s} {:>8s} {:>8s}",
                     "Zone", "Last", "Avg", "Min", "Max");
        spdlog::info("  {:-<30s} {:-<8s} {:-<8s} {:-<8s} {:-<8s}",
                     "", "", "", "", "");

        for (u32 i = 0; i < persistent_zone_count_; ++i) {
            auto& z = zones_[i];
            std::string indent(z.depth * 2, ' ');
            spdlog::info("  {:<30s} {:>7.1f}us {:>7.1f}us {:>7.1f}us {:>7.1f}us",
                         indent + z.name, z.last_us, z.avg_us, z.min_us, z.max_us);
        }
        spdlog::info("===================================");
    }

    /// Print the whole run's totals to spdlog, the costliest zone first: where
    /// a match's time went, and each zone's worst frame (what a stutter is).
    void log_totals() const {
        if (persistent_zone_count_ == 0 || timed_frames_ == 0) return;
        std::vector<u32> order(persistent_zone_count_);
        for (u32 i = 0; i < persistent_zone_count_; ++i) order[i] = i;
        std::sort(order.begin(), order.end(),
                  [this](u32 a, u32 b) { return zones_[a].total_us > zones_[b].total_us; });
        spdlog::info("=== Profile totals: {} frames, {:.1f} s, mean {:.2f} ms, worst {:.1f} ms, "
                     "{} over {:.0f} ms ===",
                     timed_frames_, total_frame_us_ / 1e6, total_frame_us_ / timed_frames_ / 1e3,
                     worst_frame_us_ / 1e3, slow_frames_, kSlowFrameUs / 1e3);
        spdlog::info("  {:<28s} {:>9s} {:>6s} {:>10s} {:>9s} {:>10s} {:>8s} {:>6s}", "Zone",
                     "Total s", "%", "Calls", "ms/frame", "Worst ms", "at frame", "slow");
        for (const u32 i : order) {
            const auto& z = zones_[i];
            spdlog::info("  {:<28s} {:>9.2f} {:>5.1f}% {:>10} {:>9.3f} {:>10.2f} {:>8} {:>6}",
                         z.name, z.total_us / 1e6, 100.0 * z.total_us / total_frame_us_,
                         z.total_calls, z.total_us / timed_frames_ / 1e3, z.worst_frame_us / 1e3,
                         z.worst_frame, z.slow_frames);
        }
    }

private:
    using clock = std::chrono::high_resolution_clock;
    using time_point = clock::time_point;

    static f64 to_us(std::chrono::high_resolution_clock::duration d) {
        return std::chrono::duration<f64, std::micro>(d).count();
    }

    struct StackEntry {
        const char* name;
        time_point start;
        u32 depth;
        f64 child_us; ///< what the zones within it have taken so far
    };

    static constexpr u32 MAX_STACK = 32;

    /// Per-thread zone stack and pending samples (owned by Profiler so worker
    /// threads exiting before end_frame() never leave dangling pointers).
    struct ThreadBuffer {
        u32 depth = 0;
        u32 stack_depth = 0;
        StackEntry stack[MAX_STACK] = {};
        std::mutex mutex;
        ProfileFrameZone pending[MAX_ZONES] = {};
        u32 pending_count = 0;
    };

    ThreadBuffer* current_thread_buffer() {
        thread_local ThreadBuffer* tls_buf = nullptr;
        thread_local Profiler* tls_owner = nullptr;
        if (tls_buf && tls_owner == this) return tls_buf;
        auto buf = std::make_unique<ThreadBuffer>();
        ThreadBuffer* raw = buf.get();
        {
            std::lock_guard<std::mutex> lock(threads_mutex_);
            threads_.push_back(std::move(buf));
        }
        tls_buf = raw;
        tls_owner = this;
        return raw;
    }

    static i32 find_zone_in(const ProfileFrameZone* zones, u32 count, const char* name) {
        for (u32 i = 0; i < count; ++i) {
            if (zones[i].name == name || std::strcmp(zones[i].name, name) == 0)
                return static_cast<i32>(i);
        }
        return -1;
    }

    static void accumulate_zone(ProfileFrameZone* zones, u32& count, const char* name, f64 elapsed,
                                f64 self, u32 calls, u32 depth) {
        const i32 fz = find_zone_in(zones, count, name);
        if (fz >= 0) {
            zones[fz].elapsed_us += elapsed;
            zones[fz].self_us += self;
            zones[fz].call_count += calls;
        } else if (count < MAX_ZONES) {
            auto& z = zones[count++];
            z.name = name;
            z.elapsed_us = elapsed;
            z.self_us = self;
            z.call_count = calls;
            z.depth = depth;
        }
    }

    void drain_worker_buffers_into(ProfileFrameZone* dst, u32& dst_count) {
        const ThreadBuffer* owner = owner_buf_.load(std::memory_order_acquire);
        std::vector<ThreadBuffer*> workers;
        {
            std::lock_guard<std::mutex> lock(threads_mutex_);
            workers.reserve(threads_.size());
            for (const auto& up : threads_) {
                if (up.get() != owner) workers.push_back(up.get());
            }
        }
        ProfileFrameZone scratch[MAX_ZONES];
        for (ThreadBuffer* buf : workers) {
            u32 n = 0;
            {
                std::lock_guard<std::mutex> lock(buf->mutex);
                n = buf->pending_count;
                for (u32 i = 0; i < n; ++i) scratch[i] = buf->pending[i];
                buf->pending_count = 0;
            }
            for (u32 i = 0; i < n; ++i) {
                accumulate_zone(dst, dst_count, scratch[i].name, scratch[i].elapsed_us,
                                scratch[i].self_us, scratch[i].call_count, scratch[i].depth);
            }
        }
    }

    void commit_zone_sample(const ProfileFrameZone& sample, bool update_history) {
        i32 idx = find_or_create_zone(sample.name);
        if (idx < 0) return;

        auto& zone = zones_[idx];
        zone.depth = sample.depth;
        zone.last_us = sample.elapsed_us;
        zone.call_count = sample.call_count;
        zone.total_us += sample.elapsed_us;
        zone.total_self_us += sample.self_us;
        zone.total_calls += sample.call_count;
        if (sample.elapsed_us > zone.worst_frame_us) {
            zone.worst_frame_us = sample.elapsed_us;
            zone.worst_frame = frame_count_;
        }
        if (sample.elapsed_us > kSlowFrameUs) zone.slow_frames++;

        if (!update_history) return;

        auto& hist = zone_history_[idx];
        hist[history_index_] = sample.elapsed_us;

        f64 sum = 0, mn = 1e12, mx = 0;
        u32 valid_count = 0;
        u32 window = std::min(frame_count_, HISTORY_SIZE);
        for (u32 j = 0; j < window; ++j) {
            u32 hi = (history_index_ + HISTORY_SIZE - j) % HISTORY_SIZE;
            f64 v = hist[hi];
            if (v >= 0) {
                sum += v;
                mn = std::min(mn, v);
                mx = std::max(mx, v);
                valid_count++;
            }
        }
        zone.avg_us = valid_count > 0 ? sum / valid_count : 0;
        zone.min_us = valid_count > 0 ? mn : 0;
        zone.max_us = mx;
    }

    std::atomic<bool> enabled_{false};
    std::atomic<ThreadBuffer*> owner_buf_{nullptr};
    std::mutex threads_mutex_;
    std::vector<std::unique_ptr<ThreadBuffer>> threads_;

    // Per-frame accumulation (reset each begin_frame)
    ProfileFrameZone frame_zones_[MAX_ZONES] = {};
    u32 frame_zone_count_ = 0;

    // Last committed frame's zones (for slow-tick spike dumps)
    ProfileFrameZone last_frame_zones_[MAX_ZONES] = {};
    u32 last_frame_zone_count_ = 0;

    // Persistent zone stats
    ProfileZoneStats zones_[MAX_ZONES] = {};
    u32 persistent_zone_count_ = 0;

    // History ring buffers
    std::array<f64, HISTORY_SIZE> zone_history_[MAX_ZONES] = {};
    f64 frame_time_history_[HISTORY_SIZE] = {};
    u32 history_index_ = 0;
    u32 frame_count_ = 0;

    time_point frame_start_;
    bool frame_start_valid_ = false;
    f64 total_frame_us_ = 0;
    f64 worst_frame_us_ = 0;
    u64 timed_frames_ = 0;
    u64 slow_frames_ = 0;

    i32 find_or_create_zone(const char* name) {
        for (u32 i = 0; i < persistent_zone_count_; ++i) {
            if (zones_[i].name == name || std::strcmp(zones_[i].name, name) == 0)
                return static_cast<i32>(i);
        }
        if (persistent_zone_count_ < MAX_ZONES) {
            zones_[persistent_zone_count_].name = name;
            // Initialize history to -1 (invalid)
            zone_history_[persistent_zone_count_].fill(-1.0);
            return static_cast<i32>(persistent_zone_count_++);
        }
        return -1;
    }
};

/// RAII scoped timer that pushes/pops a profiler zone.
struct ProfileScope {
    explicit ProfileScope(const char* name) : active_(Profiler::instance().push_zone(name)) {}
    ~ProfileScope() {
        if (active_) Profiler::instance().pop_zone();
    }
    ProfileScope(const ProfileScope&) = delete;
    ProfileScope& operator=(const ProfileScope&) = delete;

private:
    bool active_ = false;
};

} // namespace osc

/// Convenience macro for scoped profiling. Uses a static string literal.
#define PROFILE_CONCAT_(a, b) a##b
#define PROFILE_CONCAT(a, b) PROFILE_CONCAT_(a, b)
#define PROFILE_ZONE(name) ::osc::ProfileScope PROFILE_CONCAT(_profile_scope_, __LINE__)(name)
