#pragma once

// --game-clock-flow-test: the user side's game time read every frame of a
// skirmish launched from the front end or, with --watch, of a replay.

#include "core/types.hpp"

#include <string>

struct lua_State;

namespace osc::lua {
class LuaState;
}
namespace osc::sim {
class SimState;
}

namespace osc::app {

class GameClockFlowTest {
public:
    explicit GameClockFlowTest(bool replay) : replay_(replay) {}

    bool start(lua::LuaState& ui);
    void frame(lua::LuaState& ui, const sim::SimState* sim, bool threaded, bool replay_over);
    bool done() const { return done_; }
    void finish() const;

private:
    enum class Step { Play, Pausing, Paused, Stepping, Stepped, Resumed, ReplayPaused, ReplayOver };

    bool call(lua_State* L, const char* name, double& out);
    bool run(lua::LuaState& ui, const char* code);
    void check(double seconds, double game_time, double game_tick, u32 tick, bool threaded);
    bool held(double seconds, u32 tick, const char* what);
    void next(Step step);
    void fail(const std::string& why);

    bool replay_ = false;
    bool threaded_ = false;
    Step step_ = Step::Play;
    u32 frames_ = 0;
    u32 step_frames_ = 0;
    bool seen_ = false;
    u32 last_tick_ = 0;
    double last_seconds_ = 0.0;
    u32 ran_between_ = 0;
    u32 between_ = 0;
    u32 step_tick_ = 0;
    double step_seconds_ = 0.0;
    u32 hold_tick_ = 0;
    double hold_seconds_ = 0.0;
    bool ran_on_ = false;
    u32 end_tick_ = 0;
    bool done_ = false;
};

} // namespace osc::app
