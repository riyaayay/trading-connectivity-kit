#include "recovery.hpp"
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* d, std::size_t n) {
    kit::Recovery r{kit::RConfig{}};
    for (std::size_t i = 0, t = 0; i < n; ++t) {
        std::size_t len = 1 + d[i++];
        if (len > n - i) len = n - i;
        kit::Packet p;
        if (kit::decode_packet(d + i, len, p)) r.on_packet(p, t * 10);
        r.on_tick(t * 10 + 5);
        i += len;
    }
    return 0;
}