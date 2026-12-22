#include "core/worker_pool.hpp"
#include "platform/crash_handler.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <exception>
#include <mutex>
#include <thread>
#include <vector>

namespace osc {

namespace {

/// One dispatch's work, stack-allocated in the caller and referenced by active
/// workers while Impl::job points to it. The caller clears Impl::job under
/// Impl::m and waits until done == chunks && active_workers == 0 before the
/// stack frame unwinds, so no worker can ever touch a finished Job.
struct Job {
    WorkerPool::RawRange fn = nullptr;
    void* ctx = nullptr;
    size_t count = 0;
    size_t grain = 1;
    size_t chunks = 0;
    std::atomic<size_t> next{0};
    std::atomic<size_t> done{0};
    size_t active_workers = 0;  // guarded by Impl::m
    std::exception_ptr failure; // guarded by Impl::m; rethrown after every chunk completes
};

/// Whether this thread is running a chunk (a dispatch inside one runs inline).
thread_local bool g_in_chunk = false;

struct InChunk {
    bool outer = g_in_chunk;
    InChunk() { g_in_chunk = true; }
    ~InChunk() { g_in_chunk = outer; }
};

} // namespace

struct WorkerPool::Impl {
    std::vector<std::thread> threads;
    std::mutex call; ///< one dispatch at a time
    std::mutex m;    ///< guards job, generation, stop, active_workers, failure
    std::condition_variable work, finished;
    Job* job = nullptr;
    u64 generation = 0;
    bool stop = false;
    std::atomic<bool> enabled{true};

    ~Impl() {
        {
            const std::lock_guard lock(m);
            stop = true;
        }
        work.notify_all();
        for (auto& thread : threads) thread.join();
    }

    void run(Job& j) {
        const InChunk guard;
        size_t local_done = 0;
        for (;;) {
            const size_t idx = j.next.fetch_add(1, std::memory_order_relaxed);
            if (idx >= j.chunks) break;
            const size_t begin = idx * j.grain;
            try {
                j.fn(begin, std::min(begin + j.grain, j.count), j.ctx);
            } catch (...) {
                const std::lock_guard lock(m);
                if (!j.failure) j.failure = std::current_exception();
            }
            ++local_done;
        }
        if (local_done > 0) {
            j.done.fetch_add(local_done, std::memory_order_release);
        }
    }

    void worker() {
        osc::platform::install_thread_crash_stack();
        u64 seen = 0;
        for (;;) {
            Job* mine = nullptr;
            {
                std::unique_lock<std::mutex> lock(m);
                work.wait(lock, [&] { return stop || (generation != seen && job != nullptr); });
                if (stop) return;
                seen = generation;
                mine = job;
                ++mine->active_workers;
            }
            run(*mine);
            {
                const std::lock_guard<std::mutex> lock(m);
                if (--mine->active_workers == 0 &&
                    mine->done.load(std::memory_order_acquire) == mine->chunks) {
                    finished.notify_all();
                }
            }
        }
    }
};

WorkerPool::WorkerPool() : impl_(new Impl) {
    const u32 hardware = std::max(1u, std::thread::hardware_concurrency());
    const u32 count = std::max(1u, hardware > 2 ? hardware - 2 : 1u);
    try {
        for (u32 i = 0; i < count; ++i) impl_->threads.emplace_back([this] { impl_->worker(); });
    } catch (...) {
        delete impl_; // join any workers already started before construction failed
        throw;
    }
}

WorkerPool::~WorkerPool() {
    delete impl_;
}

WorkerPool& WorkerPool::instance() {
    static WorkerPool pool;
    return pool;
}

u32 WorkerPool::workers() const {
    return impl_->enabled.load(std::memory_order_relaxed) ? static_cast<u32>(impl_->threads.size())
                                                          : 0;
}

void WorkerPool::set_enabled(bool enabled) {
    impl_->enabled.store(enabled, std::memory_order_relaxed);
}

bool WorkerPool::enabled() const {
    return impl_->enabled.load(std::memory_order_relaxed);
}

void WorkerPool::for_each(size_t count, size_t grain, const Range& fn) {
    if (count == 0) return;
    const auto thunk = [](size_t begin, size_t end, void* raw) {
        (*static_cast<const Range*>(raw))(begin, end);
    };
    for_each_raw(count, grain, thunk, const_cast<void*>(static_cast<const void*>(&fn)));
}

void WorkerPool::for_each_raw(size_t count, size_t grain, RawRange fn, void* ctx) {
    if (count == 0) return;
    grain = std::max<size_t>(grain, 1);
    if (!impl_->enabled.load(std::memory_order_relaxed) || impl_->threads.empty() || g_in_chunk ||
        count <= grain) {
        const InChunk guard;
        fn(0, count, ctx);
        return;
    }
    const std::lock_guard<std::mutex> one(impl_->call);
    const size_t chunks = (count + grain - 1) / grain;
    Job job;
    job.fn = fn;
    job.ctx = ctx;
    job.count = count;
    job.grain = grain;
    job.chunks = chunks;
    size_t wake = 0;
    const size_t total_threads = impl_->threads.size();
    {
        const std::lock_guard<std::mutex> lock(impl_->m);
        impl_->job = &job;
        ++impl_->generation;
        wake = std::min(chunks - 1, total_threads);
    }
    if (wake >= total_threads) {
        impl_->work.notify_all();
    } else {
        for (size_t i = 0; i < wake; ++i) impl_->work.notify_one();
    }
    impl_->run(job);
    {
        std::unique_lock<std::mutex> lock(impl_->m);
        impl_->job = nullptr;
        impl_->finished.wait(lock, [&] {
            return job.done.load(std::memory_order_acquire) == job.chunks &&
                   job.active_workers == 0;
        });
    }
    if (job.failure) std::rethrow_exception(job.failure);
}

} // namespace osc
