#pragma once

#include <algorithm>

namespace osc {

/// Fixed-timestep scheduling for the sim: add this frame's (speed-scaled)
/// time to `accumulator` and return how many whole `step`s to run now, at
/// most `max_steps`. If more were due, the backlog is dropped (keeping only
/// the fractional remainder) so a sim that cannot keep up slows the game
/// down instead of making every frame run ever more ticks -- the "spiral of
/// death" that freezes rendering and input.
inline int consume_fixed_steps(double& accumulator, double frame_dt, double step,
                               int max_steps) {
    accumulator += std::max(frame_dt, 0.0);
    int steps = 0;
    while (accumulator >= step && steps < max_steps) {
        accumulator -= step;
        ++steps;
    }
    if (accumulator >= step) accumulator = std::min(accumulator, step * 0.999);
    return steps;
}

/// CWldSession::SessionFrame (faf-re): one tick after a beat that didn't advance the sim.
inline int session_ticks(double& accumulator, bool& one_tick, double frame_dt, double step,
                         int max_steps) {
    if (one_tick) {
        one_tick = false;
        accumulator = 0.0;
        return 1;
    }
    return consume_fixed_steps(accumulator, frame_dt, step, max_steps);
}

/// Cap ticks queued per sim-thread job so UI scripts, clicks, and animations
/// stay responsive when heavy late-game ticks are sped up past real time.
inline int adaptive_sim_batch(double tick_ms, int max_steps, double budget_ms = 20.0) {
    if (max_steps <= 1) return std::max(max_steps, 0);
    if (tick_ms <= 0.0 || budget_ms <= 0.0) return max_steps;
    const int fit = static_cast<int>(budget_ms / tick_ms);
    return std::clamp(fit, 1, max_steps);
}

/// Accumulates frame delta across skipped UI frames (draw_while_ticking) so
/// UI animations (OnFrame) and clocks run at real-time speed when the sim
/// thread is busy across multiple render frames.
struct SkippedFrameDelta {
    double accum = 0.0;

    void add(double dt, double cap = 0.5) {
        if (dt > 0.0 && dt < 1.0) {
            accum = std::min(accum + dt, cap);
        }
    }

    double consume(double dt, double cap = 0.5) {
        const double step = (dt > 0.0 && dt < 1.0) ? dt : 0.0;
        const double total = std::min(step + accum, cap);
        accum = 0.0;
        return total;
    }

    void reset() { accum = 0.0; }
};

} // namespace osc
