// A zone's own time (self time) is its time less the zones within it: what
// a ranking of a run's costs (the Performance Lab's, --bench's profile) sums
// without counting a nested zone twice.

#include <catch2/catch_test_macros.hpp>

#include "core/profiler.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <string>
#include <thread>

namespace {

const osc::ProfileZoneStats* zone(const char* name) {
    const auto& p = osc::Profiler::instance();
    for (osc::u32 i = 0; i < p.zone_count(); ++i)
        if (std::strcmp(p.zone_stats()[i].name, name) == 0) return &p.zone_stats()[i];
    return nullptr;
}

void busy(std::chrono::milliseconds ms) {
    const auto until = std::chrono::steady_clock::now() + ms;
    while (std::chrono::steady_clock::now() < until) {}
}

} // namespace

TEST_CASE("A zone's self time leaves out the zones within it", "[profiler]") {
    auto& p = osc::Profiler::instance();
    const bool was = p.enabled();
    p.set_enabled(true);
    p.begin_frame();
    {
        PROFILE_ZONE("SelfTest::outer");
        busy(std::chrono::milliseconds(4));
        for (int i = 0; i < 2; ++i) {
            PROFILE_ZONE("SelfTest::inner");
            busy(std::chrono::milliseconds(6));
        }
    }
    p.end_frame();
    p.set_enabled(was);

    const auto* outer = zone("SelfTest::outer");
    const auto* inner = zone("SelfTest::inner");
    REQUIRE(outer != nullptr);
    REQUIRE(inner != nullptr);
    // The inner zone has nothing within it: its self time is its time
    CHECK(inner->total_self_us == inner->total_us);
    CHECK(inner->total_calls == 2);
    // The outer zone's self time is its time less the inner zone's, exactly
    CHECK(outer->total_self_us == outer->total_us - inner->total_us);
    // and not its whole time. Lower bounds only: a busy machine can stretch any zone.
    CHECK(inner->total_us >= 11'500.0);
    CHECK(outer->total_self_us >= 3'500.0);
    CHECK(outer->total_self_us < outer->total_us);
}

TEST_CASE("Off-thread profiler zones record concurrently without disturbing the owner's stack",
          "[profiler][thread]") {
    auto& p = osc::Profiler::instance();
    const bool was = p.enabled();
    p.set_enabled(true);
    std::atomic<bool> stop{false};
    std::atomic<osc::u64> worker_iters{0};
    std::thread other([&] {
        while (!stop.load(std::memory_order_relaxed) ||
               worker_iters.load(std::memory_order_relaxed) < 5) {
            PROFILE_ZONE("ThreadTest::foreign_outer");
            { PROFILE_ZONE("ThreadTest::foreign_inner"); }
            worker_iters.fetch_add(1, std::memory_order_relaxed);
        }
    });
    for (int frame = 0; frame < 100; ++frame) {
        p.begin_frame();
        { PROFILE_ZONE("ThreadTest::owner"); }
        p.end_frame();
    }
    stop.store(true, std::memory_order_relaxed);
    other.join();
    p.set_enabled(was);

    const auto* owner = zone("ThreadTest::owner");
    const auto* foreign_outer = zone("ThreadTest::foreign_outer");
    const auto* foreign_inner = zone("ThreadTest::foreign_inner");
    REQUIRE(owner != nullptr);
    CHECK(owner->total_calls == 100);
    REQUIRE(foreign_outer != nullptr);
    REQUIRE(foreign_inner != nullptr);
    CHECK(foreign_outer->total_calls == worker_iters.load());
    CHECK(foreign_inner->total_calls == worker_iters.load());
    CHECK(foreign_inner->total_self_us == foreign_inner->total_us);
    CHECK(foreign_outer->total_self_us <= foreign_outer->total_us);
}

TEST_CASE("Profiler retains more than 64 distinct zones without dropping", "[profiler]") {
    static const std::array<std::string, 100> kZoneNames = [] {
        std::array<std::string, 100> names;
        for (size_t i = 0; i < names.size(); ++i) {
            names[i] = "ManyZones::zone_" + std::to_string(i);
        }
        return names;
    }();

    auto& p = osc::Profiler::instance();
    const bool was = p.enabled();
    p.set_enabled(true);
    p.begin_frame();
    for (const std::string& name : kZoneNames) {
        osc::ProfileScope scope(name.c_str());
    }
    p.end_frame();
    const osc::u32 last_count = p.last_frame_zone_count();
    p.set_enabled(was);

    CHECK(osc::Profiler::MAX_ZONES >= 256);
    CHECK(last_count >= 100);
    for (const std::string& name : kZoneNames) {
        const auto* z = zone(name.c_str());
        REQUIRE(z != nullptr);
        CHECK(z->total_calls >= 1);
    }
}
