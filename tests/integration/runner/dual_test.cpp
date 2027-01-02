#include "integration_tests.hpp"
#include "render_probe.hpp"
#include "tick_until.hpp"

#include "support/dual_scenes.hpp"

#include "core/test_status.hpp"
#include "lua/init_loader.hpp"
#include "lua/lua_state.hpp"
#include "sim/sim_state.hpp"

#include <spdlog/sinks/base_sink.h>
#include <spdlog/spdlog.h>

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace osc::test {

namespace {

std::string lua_long_string(const std::string& text) {
    return "[[" + text + "]]";
}

std::string field(lua_State* L, int table, const char* key) {
    lua_pushstring(L, key);
    lua_gettable(L, table);
    std::string value = lua_isstring(L, -1) ? lua_tostring(L, -1) : "";
    lua_pop(L, 1);
    return value;
}

class LineSink final : public spdlog::sinks::base_sink<std::mutex> {
public:
    std::vector<std::string> lines() {
        const std::lock_guard lock(mutex_);
        return lines_;
    }

protected:
    void sink_it_(const spdlog::details::log_msg& msg) override {
        lines_.emplace_back(msg.payload.data(), msg.payload.size());
    }
    void flush_() override {}

private:
    std::vector<std::string> lines_;
};

class LogTap {
public:
    LogTap() : previous_(spdlog::default_logger()), sink_(std::make_shared<LineSink>()) {
        sink_->set_level(spdlog::level::warn);
        auto sinks = previous_->sinks();
        sinks.push_back(sink_);
        auto logger =
            std::make_shared<spdlog::logger>(previous_->name(), sinks.begin(), sinks.end());
        logger->set_level(previous_->level());
        logger->flush_on(previous_->flush_level());
        spdlog::set_default_logger(logger);
    }
    ~LogTap() { spdlog::set_default_logger(previous_); }
    LogTap(const LogTap&) = delete;
    LogTap& operator=(const LogTap&) = delete;
    std::vector<std::string> lines() const { return sink_->lines(); }

private:
    std::shared_ptr<spdlog::logger> previous_;
    std::shared_ptr<LineSink> sink_;
};

std::vector<dual::ExpectedError> expected_errors(lua_State* L) {
    std::vector<dual::ExpectedError> expected;
    lua_getglobal(L, "DT");
    lua_pushstring(L, "errors");
    lua_gettable(L, -2);
    if (lua_istable(L, -1)) {
        const int list = lua_gettop(L);
        for (int i = 1, n = luaL_getn(L, list); i <= n; ++i) {
            lua_rawgeti(L, list, i);
            const int e = lua_gettop(L);
            expected.push_back({field(L, e, "scene"), field(L, e, "text")});
            lua_pop(L, 1);
        }
    }
    lua_pop(L, 2);
    return expected;
}

int plan_end(lua_State* L) {
    lua_getglobal(L, "DT");
    lua_pushstring(L, "ends");
    lua_gettable(L, -2);
    const int ends = lua_isnumber(L, -1) ? static_cast<int>(lua_tonumber(L, -1)) : 0;
    lua_pop(L, 2);
    return ends;
}

} // namespace

bool dual_test_init(lua::InitConfig& config, const std::string& dir) {
    const fs::path scenes = fs::absolute(dir);
    if (!fs::exists(scenes / "lua" / "dualtest" / "harness.lua")) {
        spdlog::error("--dual-test {}: no lua/dualtest/harness.lua there", scenes.string());
        return false;
    }
    const fs::path init =
        fs::temp_directory_path() /
        ("osc-dual-init-" +
         std::to_string(std::hash<std::string>{}(scenes.string() + config.init_file.string())) +
         ".lua");
    std::ofstream out(init);
    out << "InitFileDir = " << lua_long_string(config.init_file.parent_path().generic_string())
        << "\n"
        << "dofile(" << lua_long_string(config.init_file.generic_string()) << ")\n"
        << "table.insert(path, {dir = " << lua_long_string(scenes.generic_string())
        << ", mountpoint = '/'})\n";
    if (!out) {
        spdlog::error("--dual-test: can't write {}", init.string());
        return false;
    }
    spdlog::info("--dual-test: {} over {}", scenes.string(), config.init_file.string());
    config.init_file = init;
    return true;
}

std::vector<std::string> dual_lint(const std::string& dir) {
    return dual::lint_dir(dir);
}

void test_dual(TestContext& ctx, const std::string& dir) {
    spdlog::info("=== DUAL TEST: scenes Moho can play too ===");
    Tally t;
    for (const std::string& problem : dual::lint_dir(dir)) {
        t.check(false, "lint: " + problem);
    }
    lua_State* L = ctx.L;
    if (!tick_until(ctx, "the dual-test scenes are planned", 600,
                    "DT ~= nil and (DT.ends ~= nil or DT.done)")) {
        return;
    }
    const auto expected = expected_errors(L);
    for (const auto& e : expected) {
        osc::test_status::allow_failure(e.text);
    }
    std::vector<std::string> logged;
    std::optional<int> ticks;
    {
        const LogTap tap;
        ticks = tick_until(ctx, "the dual-test scenes finish", plan_end(L) + 100, "DT.done");
        logged = tap.lines();
    }
    if (!ticks) {
        return;
    }
    for (const auto& e : dual::unseen_errors(expected, logged)) {
        t.check(false, e.scene + " error.expected = " + e.text + " (logged nowhere)");
    }
    lua_getglobal(L, "DT");
    lua_pushstring(L, "results");
    lua_gettable(L, -2);
    const int results = lua_gettop(L);
    const int n = luaL_getn(L, results);
    for (int i = 1; i <= n; ++i) {
        lua_rawgeti(L, results, i);
        const int r = lua_gettop(L);
        lua_pushstring(L, "ok");
        lua_gettable(L, r);
        const bool ok = lua_toboolean(L, -1) != 0;
        lua_pop(L, 1);
        t.check(ok, field(L, r, "scene") + " " + field(L, r, "check") + " = " +
                        field(L, r, "value") + " (" + field(L, r, "expect") + ")");
        lua_pop(L, 1);
    }
    lua_pop(L, 2);
    t.check(n > 0, "the scenes checked something");
    spdlog::info("Dual test: {}/{} passed after {} ticks", t.pass, t.pass + t.fail, *ticks);
}

} // namespace osc::test
