#pragma once

#include "core/types.hpp"

#include <climits>
#include <deque>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

struct lua_State;
struct lua_Debug;

namespace osc::sim {

struct ThreadEntry {
    lua_State* coroutine = nullptr;
    u64 serial = 0;   // unique per thread (refs are reused)
    int lua_ref = -2; // LUA_NOREF — no registry ref yet
    // Keeps the handle ForkThread gave out alive until the thread ends, as
    // Moho's task keeps its Lua object: scripts hold threads in trash bags,
    // which are weak tables, and one collected there was never killed.
    int wrapper_ref = -2;
    bool dead = false;
    /// SuspendCurrentThread: asleep until ResumeThread wakes it.
    bool suspended = false;
    /// WaitFor's object (a registry ref) while the thread waits on it.
    int wait_ref = -2;
};

class Waitable;

class ThreadManager {
    friend struct StateIO; // snapshots (state_io.hpp)
public:
    // 0 = disabled. The original GPG engine had no per-resume instruction
    // budget.  FA's AI builder setup (ExecutePlan → SetupMainBase → AddBuilder
    // → deepcopy) executes tens of millions of instructions during
    // initialization.  A non-zero budget kills those threads before they finish.
    static constexpr i32 DEFAULT_INSTRUCTION_BUDGET = 0;

    explicit ThreadManager(lua_State* L);

    /// ForkThread: creates a coroutine from the function at stack position 1.
    /// Expects stack: [1]=function, [2..n]=args.
    /// Returns a wrapper table with Destroy() support (like CThread).
    int fork_thread(lua_State* L);

    /// Kill a thread by its registry ref and serial. Refs are reused once a
    /// thread ends, so a stale handle (a finished thread's, kept in a trash
    /// bag) must not kill the thread that took its ref: the serial must
    /// match too. Serial 0 matches the ref alone.
    void kill_thread(int ref, u64 serial = 0);
    /// KillThread(handle): the ForkThread handle at stack `index`
    void kill_handle(lua_State* L, int index);

    /// Store a pointer to this ThreadManager in the Lua registry
    /// so thread wrapper Destroy() can find it.
    void register_in_registry(lua_State* L);

    /// Serve a new Lua state (a new UI state, M191 step 4): the old state's
    /// threads are forgotten, closed with it. Serials keep counting, so a
    /// wake meant for a forgotten thread finds none.
    void rebind(lua_State* L);

    /// Resume all eligible threads for the given tick.
    void resume_all(u32 current_tick);

    /// Number of active (non-dead) threads.
    size_t active_count() const;

    /// Each live thread's serial and wake tick, in order (the sim checksum's
    /// threads domain: what the scripts will run, and when).
    template <typename F> void for_each_live(F&& fn) const {
        const size_t n = threads_.size();
        for (size_t i = 0; i < n; ++i)
            if (!threads_[i].dead) fn(threads_[i].serial, wake_ticks_[i]);
    }

    /// One line per live thread: where it was forked, where it is suspended
    /// now (innermost Lua frames), and when it next runs. A debugging aid
    /// for "the scripts run without errors but nothing happens".
    std::vector<std::string> describe_threads() const;

    /// Wake the thread parked on `w` by WaitFor, if it still lives (it runs
    /// again at `current_tick`), and clear the waiter.
    void wake(Waitable& w, u32 current_tick);

    /// Kill the threads parked on `w`, which is destroyed (Moho's ~CTaskEvent).
    void kill_waiters(Waitable& w);

    /// Moho's thread calls, for a Lua state whose manager registered itself:
    /// CurrentThread() -> the running thread's handle (ForkThread's);
    /// SuspendCurrentThread() -> it sleeps until ResumeThread(handle), as
    /// SingleEvent/MultiEvent wait (SimCamera's moves).
    static int lua_current_thread(lua_State* L);
    static int lua_suspend_current_thread(lua_State* L);
    static int lua_resume_thread(lua_State* L);

    /// WaitFor(object): the running thread keeps the object at `idx`.
    static void hold_wait_object(lua_State* L, int idx);

    /// Set the maximum number of Lua VM instructions per coroutine resume.
    /// Set to 0 to disable the instruction limit.
    void set_instruction_budget(i32 budget) { instruction_budget_ = budget; }

private:
    /// Cold fork-site metadata kept parallel to threads_ (formatted lazily on
    /// error, slow resume, describe_threads, or snapshot save).
    struct ForkSite {
        u32 source_id = 0; ///< 0 = none; 1-based index into source_pool_
        i32 line = 0;      ///< > 0: append ":<line>"; == 0: source_pool_ entry verbatim
    };

    static constexpr i32 kNoSlot = INT32_MIN;

    /// A resume slower than this is logged under --profile (a hitch at
    /// 60 fps).
    static constexpr double kSlowResumeMs = 30.0;
    /// Where coroutine `co` is: its top four frames, file:line (name).
    static std::string where_in(lua_State* co);

    lua_State* L_;
    std::vector<ThreadEntry> threads_;
    /// Parallel to threads_: 4B/thread wake tick (INT32_MAX when dead, suspended, or WaitFor).
    std::vector<i32> wake_ticks_;
    /// Parallel to threads_: cold fork-site info (source_id + line).
    std::vector<ForkSite> fork_sites_;
    std::vector<ThreadEntry> pending_threads_; // buffered during resume_all
    std::vector<i32> pending_wake_ticks_;      // parallel to pending_threads_
    std::vector<ForkSite> pending_fork_sites_; // parallel to pending_threads_
    /// Dense lua_ref -> slot index (>= 0 in threads_, < 0 & != kNoSlot in pending_threads_).
    std::vector<i32> ref_to_slot_;
    /// Interned unique Lua source strings (deque for pointer stability of string_view keys).
    std::deque<std::string> source_pool_;
    std::unordered_map<std::string_view, u32> source_pool_index_;
    /// Transient direct-mapped TString* -> source_pool_ id cache, guarded by osc_lua_gc_epoch.
    struct SourceTsSlot {
        const void* ts = nullptr;
        u32 source_id = 0;
    };
    u64 source_ts_gc_epoch_ = 0;
    SourceTsSlot source_ts_cache_[64]{};
    bool resuming_ = false; // true while inside resume_all loop
    i32 running_slot_ = -1; // active threads_ index during lua_resume
    size_t dead_count_ = 0; // dead entries currently in threads_
    u64 next_serial_ = 1;
    i32 instruction_budget_ = DEFAULT_INSTRUCTION_BUDGET;

    void set_ref_slot(int ref, i32 encoded_slot);
    void clear_ref_slot(int ref);
    i32 lookup_ref_slot(int ref) const;
    void mark_dead(size_t slot);
    /// `kind`: lhost.h's LUA_THREAD_*. True: the thread runs again at once.
    bool settle(size_t slot, int kind, int ticks, void* waitable, i32 now);
    void end_with_error(size_t slot, const std::string& message);
    /// CTaskThread::Unstage: the thread joins its stage's list at the end.
    void requeue(i32 slot, i32 wake_tick);
    void splice_pending();
    /// Moho's CWaitForTask::Execute, run again as the woken thread's turn
    /// comes: true, and parked on it again, if its object is not done by now.
    bool waits_again(ThreadEntry& t);
    void cleanup_dead_threads();
    void rebuild_indices();
    u32 intern_source(std::string_view src);
    std::string format_source(ForkSite site) const;
    /// The live thread running on coroutine `co`, or null.
    ThreadEntry* find_running(lua_State* co);

    /// Create and cache the shared metatable for thread wrapper tables.
    static void create_thread_metatable(lua_State* L);

    /// Hook callback fired when a coroutine exceeds its instruction budget.
    static void instruction_hook(lua_State* L, lua_Debug* ar);
};

} // namespace osc::sim
