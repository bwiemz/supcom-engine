#pragma once

#include "core/types.hpp"

#include <utility>
#include <vector>

namespace osc::sim {

/// Base class for objects that can be waited on via WaitFor().
/// Both Manipulator and EconomyEvent inherit from this.
class Waitable {
    friend struct StateIO; // snapshots (state_io.hpp)
public:
    struct Waiter {
        int ref = -2;
        u64 serial = 0;
    };

    virtual ~Waitable() = default;

    /// Whether the waitable has reached its goal / is done.
    virtual bool is_done() const = 0;

    /// Whether the waitable has been destroyed/cancelled.
    virtual bool is_cancelled() const = 0;

    // WaitFor support: every thread parked on this object, in wait order, as
    // its registry ref and ThreadManager serial. A killed thread's ref returns
    // to Lua's free list and can name a new thread, so a wake must match both.
    bool has_waiting_thread() const { return !waiters_.empty(); }
    const std::vector<Waiter>& waiters() const { return waiters_; }
    void add_waiting_thread(int ref, u64 serial) {
        if (ref < 0) return;
        for (const Waiter& w : waiters_) {
            if (w.ref == ref && w.serial == serial) return;
        }
        waiters_.push_back({ref, serial});
    }
    void set_waiting_thread(int ref, u64 serial) { add_waiting_thread(ref, serial); }
    std::vector<Waiter> take_waiters() {
        std::vector<Waiter> out;
        out.swap(waiters_);
        return out;
    }
    void clear_waiting_thread() { waiters_.clear(); }

protected:
    std::vector<Waiter> waiters_;
};

} // namespace osc::sim
