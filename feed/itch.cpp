#include "itch.hpp"

#include <cstddef>
#include <cstdint>
#include <string>

namespace kit {
namespace {

std::uint16_t read_u16_be(const std::uint8_t* p) {
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(p[0]) << 8) |
                                      static_cast<std::uint16_t>(p[1]));
}

std::uint32_t read_u32_be(const std::uint8_t* p) {
    return (static_cast<std::uint32_t>(p[0]) << 24) |
           (static_cast<std::uint32_t>(p[1]) << 16) |
           (static_cast<std::uint32_t>(p[2]) << 8) |
           static_cast<std::uint32_t>(p[3]);
}

std::uint64_t read_u48_be(const std::uint8_t* p) {
    std::uint64_t v = 0;
    for (int i = 0; i < 6; ++i) {
        v = (v << 8) | static_cast<std::uint64_t>(p[i]);
    }
    return v;
}

std::uint64_t read_u64_be(const std::uint8_t* p) {
    std::uint64_t v = 0;
    for (int i = 0; i < 8; ++i) {
        v = (v << 8) | static_cast<std::uint64_t>(p[i]);
    }
    return v;
}

std::string read_stock(const std::uint8_t* p) {
    std::size_t len = 8;
    while (len > 0 && p[len - 1] == ' ') {
        --len;
    }
    return std::string(reinterpret_cast<const char*>(p), len);
}

} // namespace

bool decode_itch(const std::uint8_t* p, std::size_t n, ItchMsg& out) {
    out = ItchMsg{};
    if (p == nullptr || n < 12) {
        return false;
    }

    const char type = static_cast<char>(p[0]);
    out.type = type;
    out.locate = read_u16_be(p + 1);
    out.ts_ns = read_u48_be(p + 5);

    switch (type) {
        case 'S':
            if (n != 12) return false;
            out.event = static_cast<char>(p[11]);
            return true;

        case 'R':
            if (n != 39) return false;
            out.stock = read_stock(p + 11);
            return true;

        case 'H':
            if (n != 25) return false;
            out.stock = read_stock(p + 11);
            out.state = static_cast<char>(p[19]);
            return true;

        case 'A':
            if (n != 36) return false;
            out.ref = read_u64_be(p + 11);
            out.side = static_cast<char>(p[19]);
            out.shares = read_u32_be(p + 20);
            out.stock = read_stock(p + 24);
            out.price = read_u32_be(p + 32);
            return true;

        case 'F':
            if (n != 40) return false;
            out.ref = read_u64_be(p + 11);
            out.side = static_cast<char>(p[19]);
            out.shares = read_u32_be(p + 20);
            out.stock = read_stock(p + 24);
            out.price = read_u32_be(p + 32);
            return true;

        case 'E':
            if (n != 31) return false;
            out.ref = read_u64_be(p + 11);
            out.shares = read_u32_be(p + 19);
            return true;

        case 'C':
            if (n != 36) return false;
            out.ref = read_u64_be(p + 11);
            out.shares = read_u32_be(p + 19);
            out.price = read_u32_be(p + 32);
            return true;

        case 'X':
            if (n != 23) return false;
            out.ref = read_u64_be(p + 11);
            out.shares = read_u32_be(p + 19);
            return true;

        case 'D':
            if (n != 19) return false;
            out.ref = read_u64_be(p + 11);
            return true;

        case 'U':
            if (n != 35) return false;
            out.ref = read_u64_be(p + 11);
            out.new_ref = read_u64_be(p + 19);
            out.shares = read_u32_be(p + 27);
            out.price = read_u32_be(p + 31);
            return true;

        default:
            out = ItchMsg{};
            return false;
    }
}

} // namespace kit
