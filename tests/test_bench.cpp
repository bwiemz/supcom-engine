// The benchmark's figures (M223): tick_stats's percentiles and slowest tick.

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "app/bench.hpp"
#include "core/profiler.hpp"
#include "lua/lua_state.hpp"
#include "sim/sim_state.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <vector>

using osc::app::tick_stats;

TEST_CASE("A benchmark's tick figures, by nearest rank", "[bench]") {
    std::vector<double> ms;
    for (int i = 1; i <= 100; ++i) ms.push_back(i); // 1..100 ms
    // Out of order, the slowest one at tick 7
    std::swap(ms[6], ms[99]);
    const auto s = tick_stats(ms);
    CHECK(s.ticks == 100);
    CHECK(s.total_ms == Catch::Approx(5050));
    CHECK(s.mean_ms == Catch::Approx(50.5));
    CHECK(s.p50_ms == 50);
    CHECK(s.p90_ms == 90);
    CHECK(s.p95_ms == 95);
    CHECK(s.p99_ms == 99);
    CHECK(s.max_ms == 100);
    CHECK(s.max_tick == 7);
}

TEST_CASE("A benchmark of one tick, or none", "[bench]") {
    const auto one = tick_stats({4.0});
    CHECK(one.ticks == 1);
    CHECK(one.p50_ms == 4.0);
    CHECK(one.p99_ms == 4.0);
    CHECK(one.max_tick == 1);
    const auto none = tick_stats({});
    CHECK(none.ticks == 0);
    CHECK(none.total_ms == 0);
    CHECK(none.max_tick == 0);
}

TEST_CASE("BenchRecorder captures slow-tick spikes with top profiler zones", "[bench][profiler]") {
    const auto path = std::filesystem::temp_directory_path() / "osc_bench_spike_test.json";
    osc::lua::LuaState lua;
    osc::sim::SimState sim(lua.raw(), nullptr);
    auto& profiler = osc::Profiler::instance();
    const bool was_enabled = profiler.enabled();
    profiler.set_enabled(true);

    osc::app::BenchRecorder recorder(path.string());
    recorder.set_spike_threshold_ms(20.0);

    profiler.begin_frame();
    {
        PROFILE_ZONE("SpikeBench::work");
        sim.tick();
    }
    profiler.end_frame();

    recorder.record_tick(std::chrono::milliseconds(5), sim);
    CHECK(recorder.spikes().empty());

    recorder.record_tick(std::chrono::milliseconds(75), sim);
    REQUIRE(recorder.spikes().size() == 1);
    CHECK(recorder.spikes()[0].tick == sim.tick_count());
    CHECK(recorder.spikes()[0].ms >= 75.0);
    CHECK_FALSE(recorder.spikes()[0].top_zones.empty());
    REQUIRE(recorder.write(sim));

    profiler.set_enabled(was_enabled);

    nlohmann::json doc;
    {
        std::ifstream in(path);
        doc = nlohmann::json::parse(in);
    }
    REQUIRE(doc.contains("slow_ticks"));
    REQUIRE(doc["slow_ticks"].size() == 1);
    CHECK(doc["slow_ticks"][0]["tick"] == sim.tick_count());
    CHECK(doc["slow_ticks"][0]["ms"].get<double>() >= 75.0);
    REQUIRE(doc["slow_ticks"][0].contains("zones"));
    CHECK_FALSE(doc["slow_ticks"][0]["zones"].empty());
    for (const char* key : {"path_speculated", "path_speculation_hits", "path_speculation_misses",
                            "steer_prepass_hits", "steer_prepass_misses"}) {
        CHECK(doc["game"].contains(key));
    }
    std::filesystem::remove(path);
}
