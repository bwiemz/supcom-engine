#include "sim/reliable_udp.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace {

class FuzzDatagramPort : public osc::sim::DatagramPort {
public:
    void push_incoming(osc::sim::UdpAddress from, std::vector<osc::u8> dgram) {
        incoming_.emplace_back(from, std::move(dgram));
    }

    /// A hello is answered with a cookie to bring back (type 7, then the tag
    /// and it): the peers do, or none would get a stream to send more to.
    void send_to(const osc::sim::UdpAddress& to, const std::vector<osc::u8>& datagram) override {
        if (datagram.size() < 2 || datagram[1] != 7) return;
        std::vector<osc::u8> hello = datagram;
        hello[1] = 1;
        incoming_.emplace_back(to, std::move(hello));
    }

    std::vector<std::pair<osc::sim::UdpAddress, std::vector<osc::u8>>> receive() override {
        std::vector<std::pair<osc::sim::UdpAddress, std::vector<osc::u8>>> out;
        out.swap(incoming_);
        return out;
    }

private:
    std::vector<std::pair<osc::sim::UdpAddress, std::vector<osc::u8>>> incoming_;
};

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    static const bool silenced = []() {
        spdlog::set_level(spdlog::level::off);
        return true;
    }();
    (void)silenced;

    FuzzDatagramPort port;
    osc::sim::ReliableUdp udp(port);
    udp.listen(true);

    size_t pos = 0;
    osc::i64 now = 100;
    while (pos + 2 <= size) {
        const osc::u16 peer_port = static_cast<osc::u16>(10000u + (data[pos] & 0x0Fu));
        const size_t len = std::min<size_t>(data[pos + 1], size - (pos + 2));
        pos += 2;
        osc::sim::UdpAddress addr{0x7F000001u, peer_port};
        port.push_incoming(addr, std::vector<osc::u8>(data + pos, data + pos + len));
        pos += len;

        udp.pump(now);
        for (osc::u32 id : udp.take_accepted()) {
            (void)udp.take_received(id);
        }
        now += 25;
    }
    udp.pump(now + 2000);
    return 0;
}
