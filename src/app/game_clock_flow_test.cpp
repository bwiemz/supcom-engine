#include "app/game_clock_flow_test.hpp"

#include "core/test_status.hpp"
#include "lua/lua_state.hpp"
#include "sim/sim_state.hpp"

#include <fmt/format.h>
#include <spdlog/spdlog.h>

extern "C" {
#include <lua.h>
}

#include <cmath>

namespace osc::app {

namespace {

constexpr u32 kMaxFrames = 20000;
constexpr u32 kStepFrames = 2000;
constexpr u32 kPauseTick = 30;
constexpr u32 kReplayPauseTick = 12;
/// Four ticks' time at the scripted window's frame.
constexpr u32 kSettleFrames = 16;
constexpr u32 kHoldFrames = 8;
constexpr u32 kResumedTicks = 10;
constexpr double kTick = sim::SimState::SECONDS_PER_TICK;
/// Lua's numbers are floats.
constexpr double kSlack = 1e-5;

constexpr const char* kLaunch = R"(
    local scenario = '/maps/SCMP_009/SCMP_009_scenario.lua'
    LaunchSinglePlayerSession({
        GameOptions = { ScenarioFile = scenario },
        PlayerOptions = {
            [1] = { Human = true, PlayerName = 'Player', Faction = 1, Team = 1, StartSpot = 1 },
            [2] = { Human = false, PlayerName = 'AI', AIPersonality = 'adaptive',
                    Faction = 2, Team = 2, StartSpot = 2 },
        },
    })
)";

} // namespace

bool GameClockFlowTest::start(lua::LuaState& ui) {
    spdlog::info("=== game clock flow test: {} ===", replay_ ? "a replay" : "a skirmish");
    return replay_ || run(ui, kLaunch);
}

void GameClockFlowTest::frame(lua::LuaState& ui, const sim::SimState* sim, bool threaded,
                              bool replay_over) {
    if (done_) {
        return;
    }
    if (++frames_ > kMaxFrames) {
        fail(fmt::format("the game never reached its end ({} frames)", frames_));
        return;
    }
    lua_State* L = ui.raw();
    double active = 0.0;
    if (!sim || !call(L, "SessionIsActive", active) || active == 0.0) {
        return;
    }
    double seconds = 0.0;
    double game_time = 0.0;
    double game_tick = 0.0;
    if (!call(L, "GetGameTimeSeconds", seconds) || !call(L, "GameTime", game_time) ||
        !call(L, "GameTick", game_tick)) {
        return;
    }
    threaded_ = threaded;
    const u32 tick = sim->tick_count();
    const bool ticked = seen_ && tick != last_tick_;
    check(seconds, game_time, game_tick, tick, threaded);
    if (done_) {
        return;
    }
    if (++step_frames_ > kStepFrames) {
        fail(fmt::format("stuck at tick {}, {} frames into step {}", tick, step_frames_,
                         static_cast<int>(step_)));
        return;
    }
    switch (step_) {
    case Step::Play: {
        const bool due = replay_
                             ? tick >= kReplayPauseTick && ticked && seconds < (tick + 0.5) * kTick
                             : tick >= kPauseTick;
        if (!due) {
            break;
        }
        if (ran_between_ < tick) {
            fail(fmt::format("the clock ran on between ticks in {} frames up to tick {}",
                             ran_between_, tick));
            break;
        }
        between_ = ran_between_;
        step_tick_ = tick;
        step_seconds_ = seconds;
        if (run(ui, "SessionRequestPause()")) {
            next(replay_ ? Step::ReplayPaused : Step::Pausing);
        }
        break;
    }
    case Step::Pausing:
        if (sim->paused()) {
            next(Step::Paused);
        }
        break;
    case Step::Paused:
        if (held(seconds, tick, "paused")) {
            step_tick_ = tick;
            if (run(ui, "ConExecute('WLD_SingleStep')")) {
                next(Step::Stepping);
            }
        }
        break;
    case Step::Stepping:
        if (tick > step_tick_ + 1) {
            fail(fmt::format("a single step from tick {} went on to tick {}", step_tick_, tick));
        } else if (tick == step_tick_ + 1) {
            next(Step::Stepped);
        }
        break;
    case Step::Stepped:
        if (held(seconds, tick, "a single step on")) {
            step_tick_ = tick;
            if (run(ui, "SessionResume()")) {
                next(Step::Resumed);
            }
        }
        break;
    case Step::Resumed:
        if (tick >= step_tick_ + kResumedTicks) {
            end_tick_ = tick;
            done_ = true;
        }
        break;
    case Step::ReplayPaused:
        if (tick != step_tick_) {
            fail(fmt::format("a replay paused at tick {} went on to tick {}", step_tick_, tick));
            break;
        }
        if (seconds > step_seconds_ + kSlack && seconds < (tick + 1) * kTick - kSlack) {
            ran_on_ = true;
        }
        if (held(seconds, tick, "a replay paused")) {
            if (!ran_on_) {
                fail(fmt::format("a replay paused at {:.4f} s went to the next tick at once, not "
                                 "running on to it",
                                 step_seconds_));
            } else if (run(ui, "SessionResume()")) {
                next(Step::ReplayOver);
            }
        }
        break;
    case Step::ReplayOver:
        if (!replay_over) {
            step_frames_ = 0;
        } else if (held(seconds, tick, "a replay played out")) {
            end_tick_ = tick;
            done_ = true;
        }
        break;
    }
}

bool GameClockFlowTest::call(lua_State* L, const char* name, double& out) {
    lua_getglobal(L, name);
    if (lua_pcall(L, 0, 1, 0) != 0) {
        fail(fmt::format("{}(): {}", name, lua_tostring(L, -1)));
        lua_pop(L, 1);
        return false;
    }
    out = lua_isboolean(L, -1) ? lua_toboolean(L, -1) : lua_tonumber(L, -1);
    lua_pop(L, 1);
    return true;
}

bool GameClockFlowTest::run(lua::LuaState& ui, const char* code) {
    if (auto r = ui.do_string(code); !r) {
        fail(fmt::format("{}: {}", code, r.error().message));
        return false;
    }
    return true;
}

void GameClockFlowTest::check(double seconds, double game_time, double game_tick, u32 tick,
                              bool threaded) {
    if (game_time != seconds || game_tick != tick) {
        fail(fmt::format("at tick {}: GetGameTimeSeconds() {:.4f}, GameTime() {:.4f}, "
                         "GameTick() {}",
                         tick, seconds, game_time, game_tick));
        return;
    }
    if (!seen_) {
        spdlog::info("game-clock-flow: the first frame of play, at tick {}, reads {:.4f} s", tick,
                     seconds);
        if (std::abs(seconds - kTick) > kSlack) {
            fail(fmt::format("the first frame of play reads {:.4f} s at tick {}, not {:.1f}",
                             seconds, tick, kTick));
            return;
        }
        if (threaded && tick != 0) {
            fail(fmt::format("the first frame of play is at tick {}, not before the first", tick));
            return;
        }
    } else if (seconds < last_seconds_) {
        fail(fmt::format("the clock went back from {:.4f} s at tick {} to {:.4f} s at tick {}",
                         last_seconds_, last_tick_, seconds, tick));
        return;
    } else if (tick == last_tick_ && seconds > last_seconds_) {
        ++ran_between_;
    }
    if (seconds < tick * kTick - kSlack || seconds > (tick + 1) * kTick + kSlack) {
        fail(fmt::format("at tick {} the clock reads {:.4f} s", tick, seconds));
        return;
    }
    seen_ = true;
    last_tick_ = tick;
    last_seconds_ = seconds;
}

bool GameClockFlowTest::held(double seconds, u32 tick, const char* what) {
    if (step_frames_ < kSettleFrames) {
        return false;
    }
    if (step_frames_ == kSettleFrames) {
        hold_tick_ = tick;
        hold_seconds_ = seconds;
        if (std::abs(seconds - (tick + 1) * kTick) > kSlack) {
            fail(fmt::format("{} at tick {}, the clock reads {:.4f} s, not the next tick's {:.4f}",
                             what, tick, seconds, (tick + 1) * kTick));
        }
        return false;
    }
    if (tick != hold_tick_ || seconds != hold_seconds_) {
        fail(fmt::format("{} at tick {}, the clock moved on to {:.4f} s at tick {}", what,
                         hold_tick_, seconds, tick));
        return false;
    }
    return step_frames_ >= kSettleFrames + kHoldFrames;
}

void GameClockFlowTest::next(Step step) {
    step_ = step;
    step_frames_ = 0;
}

void GameClockFlowTest::fail(const std::string& why) {
    test_status::fail("[FAIL] game-clock-flow: {}", why);
    done_ = true;
}

void GameClockFlowTest::finish() const {
    if (end_tick_ != 0 && test_status::failure_count() == 0) {
        spdlog::info("[PASS] game-clock-flow: {}, {}: the clock ran on between ticks in {} "
                     "frames, held at the next tick {}, on to tick {}",
                     replay_ ? "a replay" : "a skirmish",
                     threaded_ ? "on the sim's thread" : "on the loop's", between_,
                     replay_ ? "while paused and at its end" : "while paused and a step on",
                     end_tick_);
    } else if (test_status::failure_count() == 0) {
        test_status::fail("[FAIL] game-clock-flow: the game never reached its end ({} frames)",
                          frames_);
    }
}

} // namespace osc::app
