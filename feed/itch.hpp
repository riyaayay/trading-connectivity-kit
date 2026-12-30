#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
namespace kit {
struct ItchMsg {
    char type = 0, side = 0, event = 0, state = 0;
    std::uint16_t locate = 0;
    std::uint64_t ts_ns = 0, ref = 0, new_ref = 0;
    std::uint32_t shares = 0, price = 0;
    std::string stock; // trailing spaces removed
};
// false for an unsupported type or a wrong length
bool decode_itch(const std::uint8_t* p, std::size_t n, ItchMsg& out);
}