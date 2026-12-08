#pragma once

#include "core/types.hpp"

#include <cstddef>
#include <functional>
#include <type_traits>

namespace osc {

/// Spare cores for the sim's work that splits into independent pieces
/// (WOPC, 2026-10-20: a late eight-AI match ticks on one core of six).
///
/// for_each(n, grain, fn) / parallel_for(n, grain, fn) runs fn(begin, end) over
/// [0, n) in chunks, on the pool's threads and the caller's, and returns when
/// every chunk is done. The game stays deterministic as long as each index's
/// work reads what no other index writes and writes only its own result (a slot
/// of a vector sized beforehand): the caller then applies the results in index
/// order on its own thread. Nothing that runs Lua, sends an event or touches
/// shared state belongs in fn.
///
/// One dispatch at a time: another thread's call waits for it, and a call from
/// inside fn (or with too little work to share) runs inline on the caller with
/// zero heap allocation or worker wakeup.
class WorkerPool {
public:
    using Range = std::function<void(size_t begin, size_t end)>;
    using RawRange = void (*)(size_t begin, size_t end, void* ctx);

    /// The process's pool: leaves two threads of headroom for the main/render
    /// and OS threads, with at least one worker when enabled.
    static WorkerPool& instance();

    /// fn over [0, count) in chunks of at least `grain` indices.
    void for_each(size_t count, size_t grain, const Range& fn);

    /// Zero-allocation raw callback dispatch over [0, count).
    void for_each_raw(size_t count, size_t grain, RawRange fn, void* ctx);

    /// Zero-allocation templated dispatch over [0, count) in chunks of `grain`.
    template <typename Fn> void parallel_for(size_t count, size_t grain, Fn&& fn) {
        if (count == 0) return;
        using FnType = std::remove_reference_t<Fn>;
        const auto thunk = [](size_t begin, size_t end, void* raw) {
            (*static_cast<FnType*>(raw))(begin, end);
        };
        for_each_raw(count, grain, thunk, const_cast<void*>(static_cast<const void*>(&fn)));
    }

    /// Threads besides the caller's that share the work.
    u32 workers() const;

    /// Use no workers (the caller's thread alone): a run to compare with.
    void set_enabled(bool enabled);
    bool enabled() const;

    struct Impl;

private:
    WorkerPool();
    ~WorkerPool();
    Impl* impl_;
};

} // namespace osc
