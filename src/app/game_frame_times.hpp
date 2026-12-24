#pragma once

#include "core/types.hpp"

#include <algorithm>
#include <vector>

namespace osc::app {

struct FrameTime {
    f64 measured_s = 0;
    f64 step_s = 0;
};

/// The frames' measured times while a game plays: how many, their sum, the
/// worst, and those over 20, 33 and 50 ms (at 60 fps: one frame dropped,
/// two, three).
struct GameFrameTimes {
    u64 frames = 0;
    f64 total_ms = 0, worst_ms = 0;
    u64 over_20 = 0, over_33 = 0, over_50 = 0;
    f64 in_game_s = 0; ///< for --play-for; by the step, so fixed-step runs end alike
    /// The drawn game time (note_drawn_time): frames it stood still
    /// while the game ran, and its pace's change from frame to frame,
    /// summed over the frames counted.
    u64 held = 0;
    f64 uneven = 0, expected = 0, last_drawn = -1.0, last_pace = -1.0;

    void count(const FrameTime& frame) {
        const f64 ms = frame.measured_s * 1000.0;
        ++frames;
        total_ms += ms;
        worst_ms = std::max(worst_ms, ms);
        over_20 += ms > 20.0 ? 1 : 0;
        over_33 += ms > 33.0 ? 1 : 0;
        over_50 += ms > 50.0 ? 1 : 0;
        in_game_s += frame.step_s;
    }
};

/// The same over the stretch the match record's next `perf` record
/// covers (write_perf_sample), with the ticks' own run time.
struct PerfStretch {
    f64 wall_s = 0; ///< by the step: --fast-match spaces its records by game time
    std::vector<f32> frame_ms;
    u32 over_33 = 0, held = 0;
    f64 pace_change = 0;
    u32 paces = 0;
    f64 tick_ms = 0, tick_ms_worst = 0;
    u32 ticks_timed = 0;

    void count(const FrameTime& frame) {
        const f64 ms = frame.measured_s * 1000.0;
        frame_ms.push_back(static_cast<f32>(ms));
        over_33 += ms > 33.0 ? 1 : 0;
        wall_s += frame.step_s;
    }
    void clear() { *this = PerfStretch{}; }
};

} // namespace osc::app
