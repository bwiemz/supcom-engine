#include "sim/command_codec.hpp"
#include "sim/net_transport.hpp"

#include <spdlog/spdlog.h>

#include <cstddef>
#include <cstdint>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    static const bool silenced = []() {
        spdlog::set_level(spdlog::level::off);
        return true;
    }();
    (void)silenced;

    std::vector<osc::u8> raw(data, data + size);

    // 1. Direct command decoder fuzzing.
    osc::sim::ByteReader direct(raw);
    osc::sim::ScheduledCommand cmd;
    (void)osc::sim::read_command(direct, cmd);

    // 2. TCP length-prefixed wire frame extraction + decoding each frame.
    std::vector<std::vector<osc::u8>> frames;
    if (osc::sim::extract_wire_frames(raw, frames)) {
        for (const auto& frame : frames) {
            osc::sim::ByteReader fr(frame);
            osc::sim::ScheduledCommand fcmd;
            (void)osc::sim::read_command(fr, fcmd);
        }
    }
    return 0;
}
