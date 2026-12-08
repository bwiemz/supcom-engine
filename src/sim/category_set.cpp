#include "sim/category_set.hpp"

#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace osc::sim {

namespace {

/// Hashes a name as a string_view, so a lookup copies no string.
struct NameHash {
    using is_transparent = void;
    size_t operator()(std::string_view name) const noexcept {
        return std::hash<std::string_view>{}(name);
    }
};

struct Registry {
    std::mutex mutex;
    std::atomic<u32> count{0};
    std::unordered_map<std::string, u32, NameHash, std::equal_to<>> ids;
    std::vector<std::string> names_by_id;
};

Registry& registry() {
    static Registry r;
    return r;
}

/// Per-thread read-only mirror of the append-only global registry.
/// Ids are immutable once assigned, so hits require zero locks and zero atomics.
struct LocalCache {
    u32 synced_count = 0;
    std::unordered_map<std::string, u32, NameHash, std::equal_to<>> ids;
};

LocalCache& local_cache() {
    thread_local LocalCache cache;
    return cache;
}

void sync_local_locked(const Registry& r, LocalCache& local) {
    const u32 total = static_cast<u32>(r.names_by_id.size());
    while (local.synced_count < total) {
        const u32 id = local.synced_count++;
        local.ids.emplace(r.names_by_id[id], id);
    }
}

} // namespace

u32 CategoryIds::intern(std::string_view name) {
    auto& local = local_cache();
    if (const auto it = local.ids.find(name); it != local.ids.end()) {
        return it->second;
    }
    auto& r = registry();
    const std::lock_guard lock(r.mutex);
    sync_local_locked(r, local);
    if (const auto it = r.ids.find(name); it != r.ids.end()) {
        return it->second;
    }
    const u32 id = static_cast<u32>(r.names_by_id.size());
    r.names_by_id.emplace_back(name);
    r.ids.emplace(r.names_by_id.back(), id);
    local.ids.emplace(r.names_by_id.back(), id);
    local.synced_count = id + 1;
    r.count.store(id + 1, std::memory_order_release);
    return id;
}

std::optional<u32> CategoryIds::find(std::string_view name) {
    auto& local = local_cache();
    if (const auto it = local.ids.find(name); it != local.ids.end()) {
        return it->second;
    }
    auto& r = registry();
    const u32 global_count = r.count.load(std::memory_order_acquire);
    if (global_count == local.synced_count) {
        return std::nullopt;
    }
    const std::lock_guard lock(r.mutex);
    sync_local_locked(r, local);
    const auto it = local.ids.find(name);
    if (it == local.ids.end()) return std::nullopt;
    return it->second;
}

u32 CategoryIds::count() noexcept {
    return registry().count.load(std::memory_order_acquire);
}

} // namespace osc::sim
