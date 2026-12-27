#include "sim/thread_manager.hpp"
#include "core/profiler.hpp"
#include "core/test_status.hpp"
#include "sim/lua_keys.hpp"
#include "sim/lua_profile.hpp"
#include "sim/waitable.hpp"

#include <algorithm>
#include <chrono>
#include <climits>
#include <cstring>
#include <spdlog/spdlog.h>

extern "C" {
#include <lauxlib.h>
#include <lhost.h>
#include <lua.h>
}

namespace osc::sim {

namespace {

// Active coroutine/manager running inside ThreadManager::resume_all on this OS thread.
// Avoids Lua registry string hashing on l_thread_destroy / CurrentThread / Suspend / Resume
// when invoked from a running coroutine, while safely falling back to registry lookup for
// UI/external calls and supporting nested resume_all via RAII save/restore.
thread_local lua_State* g_active_coroutine = nullptr;
thread_local ThreadManager* g_active_manager = nullptr;

struct ActiveThreadGuard {
    lua_State* prev_co;
    ThreadManager* prev_mgr;

    ActiveThreadGuard(lua_State* co, ThreadManager* mgr)
        : prev_co(g_active_coroutine), prev_mgr(g_active_manager) {
        g_active_coroutine = co;
        g_active_manager = mgr;
    }
    ~ActiveThreadGuard() {
        g_active_coroutine = prev_co;
        g_active_manager = prev_mgr;
    }
    ActiveThreadGuard(const ActiveThreadGuard&) = delete;
    ActiveThreadGuard& operator=(const ActiveThreadGuard&) = delete;
};

inline void push_thread_ref_key(lua_State* L) {
    push_key(L, LuaKey::CRef);
}
inline void push_thread_serial_key(lua_State* L) {
    push_key(L, LuaKey::CSerial);
}
inline void push_thread_mt_key(lua_State* L) {
    push_key(L, LuaKey::ThreadMt);
}
inline void new_thread_wrapper_table(lua_State* L) {
    lua_newtable(L);
}

constexpr i32 encode_pending_slot(size_t idx) {
    return -static_cast<i32>(idx) - 1;
}

constexpr size_t decode_pending_slot(i32 encoded) {
    return static_cast<size_t>(-(encoded + 1));
}

ThreadManager* registered_manager(lua_State* L) {
    if (g_active_coroutine == L && g_active_manager != nullptr) {
        return g_active_manager;
    }
    lua_pushstring(L, "osc_thread_mgr");
    lua_rawget(L, LUA_REGISTRYINDEX);
    auto* tm = static_cast<ThreadManager*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    return tm;
}

} // namespace

void ThreadManager::instruction_hook(lua_State* L, lua_Debug*) {
    luaL_error(L, "instruction count exceeded");
}

ThreadManager::ThreadManager(lua_State* L) : L_(L) {}

void ThreadManager::set_ref_slot(int ref, i32 encoded_slot) {
    if (ref < 0) return;
    const auto idx = static_cast<size_t>(ref);
    if (idx >= ref_to_slot_.size()) {
        ref_to_slot_.resize(idx + 1, kNoSlot);
    }
    ref_to_slot_[idx] = encoded_slot;
}

void ThreadManager::clear_ref_slot(int ref) {
    if (ref >= 0 && static_cast<size_t>(ref) < ref_to_slot_.size()) {
        ref_to_slot_[static_cast<size_t>(ref)] = kNoSlot;
    }
}

i32 ThreadManager::lookup_ref_slot(int ref) const {
    if (ref < 0 || static_cast<size_t>(ref) >= ref_to_slot_.size()) {
        return kNoSlot;
    }
    return ref_to_slot_[static_cast<size_t>(ref)];
}

void ThreadManager::mark_dead(size_t slot) {
    ThreadEntry& t = threads_[slot];
    if (!t.dead) {
        t.dead = true;
        wake_ticks_[slot] = INT32_MAX;
        ++dead_count_;
        clear_ref_slot(t.lua_ref);
    }
}

void ThreadManager::rebuild_indices() {
    ref_to_slot_.clear();
    dead_count_ = 0;
    running_slot_ = -1;
    source_ts_gc_epoch_ = 0;
    std::fill(std::begin(source_ts_cache_), std::end(source_ts_cache_), SourceTsSlot{});
    const size_t n = threads_.size();
    if (wake_ticks_.size() != n) {
        wake_ticks_.resize(n, 0);
    }
    if (fork_sites_.size() != n) {
        fork_sites_.resize(n);
    }
    int max_ref = -1;
    for (size_t i = 0; i < n; ++i) {
        if (threads_[i].dead) {
            wake_ticks_[i] = INT32_MAX;
            ++dead_count_;
        } else if (threads_[i].lua_ref > max_ref) {
            max_ref = threads_[i].lua_ref;
        }
    }
    if (max_ref >= 0) {
        ref_to_slot_.assign(static_cast<size_t>(max_ref) + 1, kNoSlot);
        for (size_t i = 0; i < n; ++i) {
            if (!threads_[i].dead && threads_[i].lua_ref >= 0) {
                ref_to_slot_[static_cast<size_t>(threads_[i].lua_ref)] = static_cast<i32>(i);
            }
        }
    }
}

u32 ThreadManager::intern_source(std::string_view src) {
    if (src.empty()) return 0;
    if (const auto it = source_pool_index_.find(src); it != source_pool_index_.end()) {
        return it->second;
    }
    source_pool_.emplace_back(src);
    const auto id = static_cast<u32>(source_pool_.size());
    source_pool_index_.emplace(source_pool_.back(), id);
    return id;
}

std::string ThreadManager::format_source(ForkSite site) const {
    if (site.source_id == 0 || site.source_id > source_pool_.size()) {
        return {};
    }
    const std::string& base = source_pool_[static_cast<size_t>(site.source_id) - 1];
    if (site.line <= 0) {
        return base;
    }
    std::string out;
    out.reserve(base.size() + 12);
    out.append(base);
    out.push_back(':');
    out.append(std::to_string(site.line));
    return out;
}

// Destroy method for thread wrapper tables.
// Reads _c_ref from self, looks up ThreadManager, kills thread.
static int l_thread_destroy(lua_State* L) {
    push_thread_ref_key(L);
    lua_rawget(L, 1);
    if (!lua_isnumber(L, -1)) {
        lua_pop(L, 1);
        return 0;
    }
    int ref = static_cast<int>(lua_tonumber(L, -1));
    lua_pop(L, 1);
    push_thread_serial_key(L);
    lua_rawget(L, 1);
    const u64 serial = lua_isnumber(L, -1) ? static_cast<u64>(lua_tonumber(L, -1)) : 0;
    lua_pop(L, 1);

    ThreadManager* mgr = registered_manager(L);
    if (mgr && ref >= 0) {
        mgr->kill_thread(ref, serial);
    }
    return 0;
}

void ThreadManager::create_thread_metatable(lua_State* L) {
    // Create: { __index = { Destroy = l_thread_destroy } }
    lua_newtable(L); // metatable
    lua_pushstring(L, "__index");
    lua_newtable(L); // methods
    lua_pushstring(L, "Destroy");
    lua_pushcfunction(L, l_thread_destroy);
    lua_rawset(L, -3); // methods.Destroy = fn
    lua_rawset(L, -3); // mt.__index = methods

    // Cache in registry
    push_thread_mt_key(L);
    lua_pushvalue(L, -2);
    lua_rawset(L, LUA_REGISTRYINDEX);
}

void ThreadManager::rebind(lua_State* L) {
    threads_.clear();
    wake_ticks_.clear();
    fork_sites_.clear();
    pending_threads_.clear();
    pending_wake_ticks_.clear();
    pending_fork_sites_.clear();
    ref_to_slot_.clear();
    source_ts_gc_epoch_ = 0;
    std::fill(std::begin(source_ts_cache_), std::end(source_ts_cache_), SourceTsSlot{});
    dead_count_ = 0;
    running_slot_ = -1;
    resuming_ = false;
    L_ = L;
}

ThreadEntry* ThreadManager::find_running(lua_State* co) {
    if (running_slot_ >= 0 && static_cast<size_t>(running_slot_) < threads_.size()) {
        ThreadEntry& cur = threads_[static_cast<size_t>(running_slot_)];
        if (!cur.dead && cur.coroutine == co) return &cur;
    }
    for (auto& t : threads_)
        if (!t.dead && t.coroutine == co) return &t;
    for (auto& t : pending_threads_)
        if (!t.dead && t.coroutine == co) return &t;
    return nullptr;
}

int ThreadManager::lua_current_thread(lua_State* L) {
    ThreadManager* tm = registered_manager(L);
    const ThreadEntry* t = tm ? tm->find_running(L) : nullptr;
    if (!t || t->wrapper_ref < 0) {
        lua_pushnil(L);
        return 1;
    }
    lua_rawgeti(L, LUA_REGISTRYINDEX, t->wrapper_ref);
    return 1;
}

int ThreadManager::lua_suspend_current_thread(lua_State* L) {
    ThreadManager* tm = registered_manager(L);
    ThreadEntry* t = tm ? tm->find_running(L) : nullptr;
    if (!t) {
        spdlog::warn("SuspendCurrentThread called outside a thread");
        return 0;
    }
    t->suspended = true;
    return lua_yield(L, 0);
}

void ThreadManager::hold_wait_object(lua_State* L, int idx) {
    ThreadManager* tm = registered_manager(L);
    ThreadEntry* t = tm ? tm->find_running(L) : nullptr;
    if (!t) {
        return;
    }
    if (t->wait_ref >= 0) {
        luaL_unref(L, LUA_REGISTRYINDEX, t->wait_ref);
    }
    lua_pushvalue(L, idx);
    t->wait_ref = luaL_ref(L, LUA_REGISTRYINDEX);
}

int ThreadManager::lua_resume_thread(lua_State* L) {
    ThreadManager* tm = registered_manager(L);
    if (!tm || !lua_istable(L, 1)) return 0;
    push_thread_ref_key(L);
    lua_rawget(L, 1);
    push_thread_serial_key(L);
    lua_rawget(L, 1);
    if (!lua_isnumber(L, -2) || !lua_isnumber(L, -1)) {
        lua_pop(L, 2);
        return 0;
    }
    const auto ref = static_cast<int>(lua_tonumber(L, -2));
    const auto serial = static_cast<u64>(lua_tonumber(L, -1));
    lua_pop(L, 2);
    const i32 slot = tm->lookup_ref_slot(ref);
    if (slot == kNoSlot) return 0;
    ThreadEntry& t = slot >= 0 ? tm->threads_[static_cast<size_t>(slot)]
                               : tm->pending_threads_[decode_pending_slot(slot)];
    i32& wake = slot >= 0 ? tm->wake_ticks_[static_cast<size_t>(slot)]
                          : tm->pending_wake_ticks_[decode_pending_slot(slot)];
    if (t.dead || t.lua_ref != ref || t.serial != serial) {
        return 0;
    }
    if (t.suspended) {
        t.suspended = false;
        tm->requeue(slot, 0);
    } else if (wake != INT32_MAX) {
        wake = 0;
    }
    return 0;
}

void ThreadManager::register_in_registry(lua_State* L) {
    lua_pushstring(L, "osc_thread_mgr");
    lua_pushlightuserdata(L, this);
    lua_rawset(L, LUA_REGISTRYINDEX);
}

int ThreadManager::fork_thread(lua_State* L) {
    // Stack: [1]=function, [2..n]=args
    luaL_checktype(L, 1, LUA_TFUNCTION);
    const int nargs = lua_gettop(L) - 1;

    // Fused L5 fork: creates coroutine, copies fn+args directly, allocates
    // registry ref inline (falling back to luaL_ref once if freelist unset),
    // and captures exact level-2/level-1 Proto->source TString* + line without
    // lua_Debug / luaO_chunkid overhead.
    lua_State* co = nullptr;
    int ref = LUA_NOREF;
    const void* src_ts = nullptr;
    const char* src_str = nullptr;
    size_t src_len = 0;
    int line = 0;
    const int found_site =
        lua_fork_thread_fast(L, nargs, &co, &ref, &src_ts, &src_str, &src_len, &line);
    if (ref == LUA_NOREF) {
        // lua_fork_thread_fast pushed `co` onto L for one-time luaL_ref fallback.
        ref = luaL_ref(L, LUA_REGISTRYINDEX);
    }

    // Unconditionally preserve deterministic fork_sites_ for StateIO::save.
    ForkSite site;
    if (found_site && src_ts != nullptr && src_str != nullptr && line > 0) {
        const u64 ep = osc_lua_gc_epoch(L);
        if (ep != source_ts_gc_epoch_) {
            source_ts_gc_epoch_ = ep;
            std::fill(std::begin(source_ts_cache_), std::end(source_ts_cache_), SourceTsSlot{});
        }
        const auto h = static_cast<size_t>((reinterpret_cast<uintptr_t>(src_ts) >> 4) ^
                                           (reinterpret_cast<uintptr_t>(src_ts) >> 12));
        auto& slot = source_ts_cache_[h & (std::size(source_ts_cache_) - 1)];
        if (slot.ts == src_ts && slot.source_id != 0) {
            site.source_id = slot.source_id;
        } else {
            const u32 id = intern_source(std::string_view(src_str, src_len));
            slot.ts = src_ts;
            slot.source_id = id;
            site.source_id = id;
        }
        site.line = line;
    }

    ThreadEntry entry;
    entry.coroutine = co;
    entry.lua_ref = ref;
    entry.serial = next_serial_++;
    entry.dead = false;

    // Build wrapper: { _c_ref, _c_serial } with shared metatable that has Destroy.
    // This matches the original engine's CThread userdata behavior.
    new_thread_wrapper_table(L);
    int wrapper = lua_gettop(L);

    push_thread_ref_key(L);
    lua_pushdouble(L, ref);
    lua_rawset(L, wrapper);
    // Which thread, not only which ref: refs are reused (see kill_thread).
    push_thread_serial_key(L);
    lua_pushdouble(L, static_cast<lua_Number>(entry.serial));
    lua_rawset(L, wrapper);

    // Get or create the shared "__osc_thread_mt" metatable
    push_thread_mt_key(L);
    lua_rawget(L, LUA_REGISTRYINDEX);
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        create_thread_metatable(L);
    }
    lua_setmetatable(L, wrapper);

    lua_pushvalue(L, wrapper);
    entry.wrapper_ref = luaL_ref(L, LUA_REGISTRYINDEX);

    // If we're inside resume_all, buffer to avoid iterator invalidation
    if (resuming_) {
        const size_t slot = pending_threads_.size();
        pending_threads_.push_back(entry);
        pending_wake_ticks_.push_back(0);
        pending_fork_sites_.push_back(site);
        set_ref_slot(ref, encode_pending_slot(slot));
    } else {
        const size_t slot = threads_.size();
        threads_.push_back(entry);
        wake_ticks_.push_back(0);
        fork_sites_.push_back(site);
        set_ref_slot(ref, static_cast<i32>(slot));
    }

    return 1;
}

void ThreadManager::kill_handle(lua_State* L, int index) {
    if (!lua_istable(L, index)) {
        return;
    }
    push_thread_ref_key(L);
    lua_rawget(L, index);
    push_thread_serial_key(L);
    lua_rawget(L, index);
    if (lua_isnumber(L, -2)) {
        const int ref = static_cast<int>(lua_tonumber(L, -2));
        const u64 serial = lua_isnumber(L, -1) ? static_cast<u64>(lua_tonumber(L, -1)) : 0;
        if (ref >= 0) {
            kill_thread(ref, serial);
        }
    }
    lua_pop(L, 2);
}

void ThreadManager::kill_thread(int ref, u64 serial) {
    const i32 slot = lookup_ref_slot(ref);
    if (slot == kNoSlot) return;
    if (slot >= 0) {
        const auto idx = static_cast<size_t>(slot);
        const ThreadEntry& t = threads_[idx];
        if (t.lua_ref == ref && (serial == 0 || t.serial == serial)) {
            mark_dead(idx);
        }
    } else {
        const size_t idx = decode_pending_slot(slot);
        ThreadEntry& t = pending_threads_[idx];
        if (t.lua_ref == ref && (serial == 0 || t.serial == serial)) {
            t.dead = true;
            pending_wake_ticks_[idx] = INT32_MAX;
            clear_ref_slot(ref);
        }
    }
}

void ThreadManager::splice_pending() {
    const size_t base = threads_.size();
    const size_t n = pending_threads_.size();
    threads_.reserve(base + n);
    wake_ticks_.reserve(base + n);
    fork_sites_.reserve(base + n);
    for (size_t k = 0; k < n; ++k) {
        const ThreadEntry& pe = pending_threads_[k];
        const i32 wt = pending_wake_ticks_[k];
        const ForkSite fs = pending_fork_sites_[k];
        const size_t slot = base + k;
        threads_.push_back(pe);
        wake_ticks_.push_back(pe.dead ? INT32_MAX : wt);
        fork_sites_.push_back(fs);
        if (pe.dead) {
            ++dead_count_;
        } else if (pe.lua_ref >= 0) {
            set_ref_slot(pe.lua_ref, static_cast<i32>(slot));
        }
    }
    pending_threads_.clear();
    pending_wake_ticks_.clear();
    pending_fork_sites_.clear();
}

void ThreadManager::resume_all(u32 current_tick) {
    resuming_ = true;
    const i32 now = static_cast<i32>(current_tick);

    // Set instruction count hook to prevent infinite loops.
    // Skip hook setup for very large budgets (>= 1M) since they're
    // effectively unlimited — avoids per-instruction callback overhead.
    const bool need_hook = (instruction_budget_ > 0 && instruction_budget_ < 1000000);
    // Under --profile, a resume long enough to be a hitch says where
    // it stopped and where it was forked: a stutter's script. The Lua
    // profile's hook only when one was asked for (not the render
    // benchmark's zones: it runs on every call).
    const bool timed = Profiler::instance().enabled();
    const bool lua_prof = lua_profile::enabled() && !need_hook;

    // A thread forked here runs this tick after the rest: Moho's
    // CTaskStage::UserFrame runs its list to the end, where ForkThread adds.
    bool again = false;
    for (size_t i = 0;; i += again ? 0 : 1) {
        again = false;
        if (!pending_threads_.empty()) {
            splice_pending();
        }
        if (i >= threads_.size()) {
            break;
        }
        // Scan packed 4B wake_ticks_ (16 threads/cache line) before touching ThreadEntry.
        if (wake_ticks_[i] > now) {
            continue;
        }
        auto& t = threads_[i];
        if (t.dead) {
            continue;
        }
        if (t.wait_ref >= 0 && waits_again(t)) {
            wake_ticks_[i] = INT32_MAX;
            continue;
        }

        if (!need_hook && !lua_prof) {
            // Fused L5 hot path: combines nargs, lua_resume, dead check, yield
            // value extraction, and stack reset in one Lua boundary call (also
            // active under --profile when lua_prof is off, wrapping timing around it).
            int kind = -1;
            int yield_ticks = 0;
            void* yield_waitable = nullptr;
            const auto started =
                timed ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            int status = 0;
            {
                const i32 prev_slot = running_slot_;
                running_slot_ = static_cast<i32>(i);
                const ActiveThreadGuard guard(t.coroutine, this);
                status = lua_resume_thread_fast(t.coroutine, &kind, &yield_ticks, &yield_waitable);
                running_slot_ = prev_slot;
            }
            if (timed) {
                const f64 ms = std::chrono::duration<f64, std::milli>(
                                   std::chrono::steady_clock::now() - started)
                                   .count();
                if (ms > kSlowResumeMs) {
                    const std::string src = format_source(fork_sites_[i]);
                    spdlog::info(
                        "Slow Lua thread: {:.1f} ms at tick {}, stopped at {}, forked at {}", ms,
                        current_tick, where_in(t.coroutine), src.empty() ? "?" : src);
                }
            }
            if (status == 0) {
                if (kind == LUA_THREAD_DEAD) {
                    mark_dead(i);
                } else if (t.suspended) {
                    wake_ticks_[i] = INT32_MAX;
                } else if (kind == LUA_THREAD_YIELD_NUM) {
                    if (yield_ticks == 0) {
                        again = true;
                        continue;
                    }
                    if (!t.dead) {
                        wake_ticks_[i] = now + std::max(1, yield_ticks - 1);
                    }
                } else if (kind == LUA_THREAD_YIELD_PTR) {
                    auto* waitable = static_cast<Waitable*>(yield_waitable);
                    waitable->add_waiting_thread(t.lua_ref, t.serial);
                    wake_ticks_[i] = INT32_MAX;
                    continue;
                } else {
                    if (!t.dead) {
                        wake_ticks_[i] = now + 1;
                    }
                }
            } else {
                const char* err = lua_tostring(t.coroutine, -1);
                const std::string src = format_source(fork_sites_[i]);
                spdlog::warn("Thread error: {} [forked at {}]", err ? err : "(unknown)",
                             src.empty() ? "?" : src);
                if (test_status::count_lua_failures()) {
                    test_status::record_failure(fmt::format("Lua thread error: {} [forked at {}]",
                                                            err ? err : "(unknown)",
                                                            src.empty() ? "?" : src));
                }
                mark_dead(i);
            }
            continue;
        }

        if (need_hook) {
            lua_sethook(t.coroutine, instruction_hook, LUA_MASKCOUNT, instruction_budget_);
        }

        // Lua 5.0 lua_resume(L, nargs): for initial call, the function
        // is at L->top - (nargs+1).  On first resume the coroutine stack
        // is [fn, arg1, ..., argN] so nargs = gettop - 1.  After a yield
        // we clear the stack (settop 0), so gettop - 1 = -1 → clamp to 0.
        int nargs = std::max(0, lua_gettop(t.coroutine) - 1);
        if (lua_prof) lua_profile::attach(t.coroutine);
        const auto started =
            timed ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        int status = 0;
        {
            const i32 prev_slot = running_slot_;
            running_slot_ = static_cast<i32>(i);
            const ActiveThreadGuard guard(t.coroutine, this);
            status = lua_resume(t.coroutine, nargs);
            running_slot_ = prev_slot;
        }
        if (timed) {
            const f64 ms =
                std::chrono::duration<f64, std::milli>(std::chrono::steady_clock::now() - started)
                    .count();
            if (ms > kSlowResumeMs) {
                const std::string src = format_source(fork_sites_[i]);
                spdlog::info("Slow Lua thread: {:.1f} ms at tick {}, stopped at {}, forked at {}",
                             ms, current_tick, where_in(t.coroutine), src.empty() ? "?" : src);
            }
        }

        // Clear hook after resume
        if (need_hook) {
            lua_sethook(t.coroutine, nullptr, 0, 0);
        }

        if (status == 0) {
            // Lua 5.0: resume returns 0 for both yield and normal return.
            // Check if the coroutine is dead or suspended using the same
            // heuristic as Lua 5.0's coroutine.status (lbaselib.c):
            lua_Debug ar;
            if (lua_getstack(t.coroutine, 0, &ar) == 0) {
                // Thread finished normally (dead) — no active frames.
                // Discard any return values the thread may have produced.
                lua_settop(t.coroutine, 0);
                mark_dead(i);
            } else if (t.suspended) {
                // SuspendCurrentThread: asleep until ResumeThread
                lua_settop(t.coroutine, 0);
                wake_ticks_[i] = INT32_MAX;
            } else {
                // Thread yielded. Check what it yielded:
                // - number → WaitTicks(n), resume after n ticks
                // - lightuserdata → WaitFor(manipulator), sleep until woken
                i32 wait_ticks = 1;
                if (lua_gettop(t.coroutine) > 0) {
                    if (lua_type(t.coroutine, -1) == LUA_TNUMBER) {
                        // Moho's CTaskThread keeps n - 1 pending frames for a
                        // yield of n, and runs a yield of 0 again at once.
                        const auto n = static_cast<i32>(lua_tonumber(t.coroutine, -1));
                        if (n == 0) {
                            lua_settop(t.coroutine, 0);
                            again = true;
                            continue;
                        }
                        wait_ticks = std::max(1, n - 1);
                    } else if (lua_type(t.coroutine, -1) == LUA_TLIGHTUSERDATA) {
                        // WaitFor(waitable) — store thread ref on
                        // waitable, sleep until it completes
                        auto* waitable = static_cast<Waitable*>(lua_touserdata(t.coroutine, -1));
                        waitable->add_waiting_thread(t.lua_ref, t.serial);
                        lua_settop(t.coroutine, 0);
                        wake_ticks_[i] = INT32_MAX;
                        continue;
                    }
                }
                lua_settop(t.coroutine, 0); // clear yielded values
                if (!t.dead) {
                    wake_ticks_[i] = now + wait_ticks;
                }
            }
        } else {
            // Thread errored
            const char* err = lua_tostring(t.coroutine, -1);
            const std::string src = format_source(fork_sites_[i]);
            spdlog::warn("Thread error: {} [forked at {}]", err ? err : "(unknown)",
                         src.empty() ? "?" : src);
            // In test modes a dying script thread is a failed run (the Lua
            // error budget), even if the test's own checks passed.
            if (test_status::count_lua_failures()) {
                test_status::record_failure(fmt::format("Lua thread error: {} [forked at {}]",
                                                        err ? err : "(unknown)",
                                                        src.empty() ? "?" : src));
            }
            mark_dead(i);
        }
    }

    resuming_ = false;
    if (dead_count_ > 0) {
        cleanup_dead_threads();
    }
}

std::string ThreadManager::where_in(lua_State* co) {
    std::string where;
    lua_Debug ar;
    for (int level = 0; level < 4 && lua_getstack(co, level, &ar); ++level) {
        lua_getinfo(co, "Sln", &ar);
        if (!where.empty()) where += " <- ";
        where += std::string(ar.short_src) + ":" + std::to_string(ar.currentline);
        if (ar.name) where += std::string(" (") + ar.name + ")";
    }
    return where;
}

std::vector<std::string> ThreadManager::describe_threads() const {
    std::vector<std::string> out;
    const size_t n = threads_.size();
    out.reserve(n - dead_count_);
    for (size_t i = 0; i < n; ++i) {
        const ThreadEntry& t = threads_[i];
        if (t.dead) continue;
        const std::string where = where_in(t.coroutine);
        const std::string src = format_source(fork_sites_[i]);
        out.push_back("next tick " + std::to_string(wake_ticks_[i]) + " | at " +
                      (where.empty() ? std::string("?") : where) + " | forked at " +
                      (src.empty() ? std::string("?") : src));
    }
    return out;
}

size_t ThreadManager::active_count() const {
    return threads_.size() - dead_count_;
}

void ThreadManager::wake(Waitable& w, u32 current_tick) {
    const auto waiters = w.take_waiters();
    for (const Waitable::Waiter& waiter : waiters) {
        const i32 slot = lookup_ref_slot(waiter.ref);
        if (slot == kNoSlot) continue;
        const ThreadEntry& t = slot >= 0 ? threads_[static_cast<size_t>(slot)]
                                         : pending_threads_[decode_pending_slot(slot)];
        if (!t.dead && t.lua_ref == waiter.ref && t.serial == waiter.serial) {
            requeue(slot, static_cast<i32>(current_tick));
        }
    }
}

void ThreadManager::requeue(i32 slot, i32 wake_tick) {
    const bool pending = slot < 0;
    const size_t idx = pending ? decode_pending_slot(slot) : static_cast<size_t>(slot);
    ThreadEntry& old = pending ? pending_threads_[idx] : threads_[idx];
    const ThreadEntry moved = old;
    const ForkSite site = pending ? pending_fork_sites_[idx] : fork_sites_[idx];
    old.coroutine = nullptr;
    old.lua_ref = -2;
    old.wrapper_ref = -2;
    old.wait_ref = -2;
    old.dead = true;
    if (pending) {
        pending_wake_ticks_[idx] = INT32_MAX;
    } else {
        wake_ticks_[idx] = INT32_MAX;
        ++dead_count_;
    }
    if (resuming_) {
        pending_threads_.push_back(moved);
        pending_wake_ticks_.push_back(wake_tick);
        pending_fork_sites_.push_back(site);
        set_ref_slot(moved.lua_ref, encode_pending_slot(pending_threads_.size() - 1));
    } else {
        threads_.push_back(moved);
        wake_ticks_.push_back(wake_tick);
        fork_sites_.push_back(site);
        set_ref_slot(moved.lua_ref, static_cast<i32>(threads_.size() - 1));
    }
}

bool ThreadManager::waits_again(ThreadEntry& t) {
    lua_rawgeti(L_, LUA_REGISTRYINDEX, t.wait_ref);
    void* object = nullptr;
    const unsigned int found = lua_get_cobject(L_, -1, &object, nullptr, nullptr);
    lua_pop(L_, 1);
    auto* w = (found & LUA_COBJECT_OBJ) != 0 ? static_cast<Waitable*>(object) : nullptr;
    if (w && !w->is_cancelled() && !w->is_done()) {
        w->add_waiting_thread(t.lua_ref, t.serial);
        return true;
    }
    luaL_unref(L_, LUA_REGISTRYINDEX, t.wait_ref);
    t.wait_ref = -2;
    return false;
}

void ThreadManager::cleanup_dead_threads() {
    if (dead_count_ == 0) return;
    // Release dead threads' registry refs, in order: the handle's first, as
    // Lua reuses the last one freed and the next thread forked takes the
    // coroutine's. Then drop them in one pass, the live ones keeping their
    // order (erasing each where it stood cost a move of the rest: a late
    // game holds thousands of threads, and dozens end in a tick).
    const size_t n = threads_.size();
    for (size_t i = 0; i < n; ++i) {
        ThreadEntry& t = threads_[i];
        if (!t.dead) continue;
        if (t.wait_ref >= 0) {
            luaL_unref(L_, LUA_REGISTRYINDEX, t.wait_ref);
            t.wait_ref = -2;
        }
        if (t.wrapper_ref >= 0) {
            luaL_unref(L_, LUA_REGISTRYINDEX, t.wrapper_ref);
            t.wrapper_ref = -2;
        }
        if (t.lua_ref >= 0) {
            clear_ref_slot(t.lua_ref);
            luaL_unref(L_, LUA_REGISTRYINDEX, t.lua_ref);
            t.lua_ref = -2; // LUA_NOREF — prevent double-unref
            // Nothing can reach the coroutine now (scripts hold its handle, not it), but the
            // next collection may be 70 ticks off, and a thousand units' first scripts leave
            // four thousand of them.
            lua_retirethread(t.coroutine);
        }
    }
    size_t write = 0;
    for (size_t read = 0; read < n; ++read) {
        if (threads_[read].dead) continue;
        if (write != read) {
            threads_[write] = threads_[read];
            wake_ticks_[write] = wake_ticks_[read];
            fork_sites_[write] = fork_sites_[read];
            if (threads_[write].lua_ref >= 0) {
                ref_to_slot_[static_cast<size_t>(threads_[write].lua_ref)] =
                    static_cast<i32>(write);
            }
        }
        ++write;
    }
    threads_.resize(write);
    wake_ticks_.resize(write);
    fork_sites_.resize(write);
    dead_count_ = 0;
}

} // namespace osc::sim
