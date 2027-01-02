#pragma once

// The integration runner's test modes (tests/integration/runner): the
// engine's run (src/app) with them is osc_integration.

#include "app/app.hpp"
#include "attack_move_click_test.hpp"
#include "integration_tests.hpp"

#include <optional>
#include <set>
#include <string>

namespace osc::test {

class IntegrationModes : public app::TestModes {
public:
    std::string usage() const override;
    std::vector<app::CommandLineOption> options() const override;
    app::TestRequest parse(int argc, char* argv[]) override;
    std::optional<int> before_boot(int argc, char* argv[]) override;
    std::optional<int> before_init(lua::InitConfig& config) override;
    std::optional<int> front_end(app::Engine& e) override;
    void frame_view(app::Engine& e, app::Frame& frame) override;
    void frame_rendered(app::Engine& e, app::Frame& frame) override;
    bool frames_done() const override;
    std::optional<int> after_window() override;
    std::optional<int> headless_first(app::Engine& e) override;
    void headless(app::Engine& e) override;

private:
    /// Whether the command line gave this mode's flag.
    bool has(const char* flag) const;

    std::set<std::string, std::less<>> given_; // the headless modes asked for
    bool interp_ = false;                      // --interp-test
    std::string dual_dir_;                     // --dual-test <dir>
    std::string render_dump_path_;             // --render-dump <file>
    bool mouse_scene_ = false;                 // --mouse-scene
    bool mouse_scene_spawned_ = false;
    u32 count_marks_frames_ = 0; // --count-marks <frames>
    u32 marks_frames_seen_ = 0;
    size_t marks_most_ = 0; // the most order marks drawn at once
    InterpProbe interp_probe_;
    std::optional<RenderDumpProbe> render_dump_;
    std::optional<AttackMoveClickProbe> attack_move_click_; // --attack-move-click-test
};

/// The two-process multiplayer harness (lan_modes.cpp): --mp-host/--mp-join
/// host and join a lobby, launch, and play a lockstep match over its
/// connections; --mp-desync diverges the host, --mp-drop-at N makes the
/// joiner leave at round N, --mp-slow MS makes each of its rounds take MS,
/// --mp-freeze-at N stops its process at round N.
int run_mp_lobby_test(bool is_host, const std::string& address, u16 port, u32 frames,
                      bool inject_desync, u32 drop_at, u32 slow_ms, u32 freeze_at);

} // namespace osc::test
