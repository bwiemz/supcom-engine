#include "sim/sca_parser.hpp"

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

    std::vector<char> buf(reinterpret_cast<const char*>(data),
                          reinterpret_cast<const char*>(data) + size);
    (void)osc::sim::parse_sca(buf);
    return 0;
}
