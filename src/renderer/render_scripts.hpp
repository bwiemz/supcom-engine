#pragma once

namespace osc::renderer {

/// Script and Lua access mode for rendering passes:
/// - AllAllowed: sim is idle; live-sim-reading scripts and UI-state reads are both allowed.
/// - SnapshotOnly: sim is ticking concurrently on SimThread; live-sim-reading scripts are
///   locked out (`live_sim_locked()`), while read-only UI-state blueprint lookups remain allowed.
/// - Suspended: busy draw (`draw_while_ticking`); live sim is locked and script/blueprint cache
///   misses are deferred until a settled draw.
enum class RenderScriptMode {
    AllAllowed,
    SnapshotOnly,
    Suspended,
};

/// Scoped thread-local policy separating live-sim script access from UI-state blueprint reads.
class RenderScriptScope {
public:
    /// Backward-compatible single-flag scope:
    /// `true` -> AllAllowed, `false` -> Suspended.
    explicit RenderScriptScope(bool allowed)
        : RenderScriptScope(allowed ? RenderScriptMode::AllAllowed : RenderScriptMode::Suspended) {}

    explicit RenderScriptScope(RenderScriptMode mode)
        : prev_ui_lua_(ui_lua_allowed_), prev_live_sim_locked_(live_sim_locked_) {
        ui_lua_allowed_ = (mode != RenderScriptMode::Suspended);
        live_sim_locked_ = (mode != RenderScriptMode::AllAllowed);
    }

    RenderScriptScope(bool ui_lua_allowed, bool live_sim_locked)
        : prev_ui_lua_(ui_lua_allowed_), prev_live_sim_locked_(live_sim_locked_) {
        ui_lua_allowed_ = ui_lua_allowed;
        live_sim_locked_ = live_sim_locked;
    }

    ~RenderScriptScope() {
        ui_lua_allowed_ = prev_ui_lua_;
        live_sim_locked_ = prev_live_sim_locked_;
    }

    RenderScriptScope(const RenderScriptScope&) = delete;
    RenderScriptScope& operator=(const RenderScriptScope&) = delete;

    /// True when UI-state-only blueprint/parameter reads are permitted.
    static bool allowed() { return ui_lua_allowed_; }
    static bool ui_lua_allowed() { return ui_lua_allowed_; }
    /// True while live SimState / sim_lua_state are owned by the sim thread.
    static bool live_sim_locked() { return live_sim_locked_; }
    /// True only when live-sim-reading UI scripts (OnFrame, LazyVar, OnRenderWorld, etc.) may run.
    static bool live_sim_scripts_allowed() { return ui_lua_allowed_ && !live_sim_locked_; }

private:
    bool prev_ui_lua_;
    bool prev_live_sim_locked_;
    inline static thread_local bool ui_lua_allowed_ = true;
    inline static thread_local bool live_sim_locked_ = false;
};

} // namespace osc::renderer
