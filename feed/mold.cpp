#include "mold.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace kit {
namespace {

std::uint16_t read_u16_be(const std::uint8_t* p) {
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(p[0]) << 8) |
                                      static_cast<std::uint16_t>(p[1]));
}

std::uint64_t read_u64_be(const std::uint8_t* p) {
    std::uint64_t v = 0;
    for (int i = 0; i < 8; ++i) {
        v = (v << 8) | static_cast<std::uint64_t>(p[i]);
    }
    return v;
}

void write_u16_be(std::uint8_t* p, std::uint16_t v) {
    p[0] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
    p[1] = static_cast<std::uint8_t>(v & 0xFFu);
}

void write_u64_be(std::uint8_t* p, std::uint64_t v) {
    for (int i = 7; i >= 0; --i) {
        p[i] = static_cast<std::uint8_t>(v & 0xFFu);
        v >>= 8;
    }
}

} // namespace

bool decode_packet(const std::uint8_t* p, std::size_t n, Packet& out) {
    out = Packet{};
    if (p == nullptr || n < 20) {
        return false;
    }

    out.session.assign(reinterpret_cast<const char*>(p), 10);
    out.seq = read_u64_be(p + 10);
    out.count = read_u16_be(p + 18);

    if (out.count == 0 || out.count == 0xFFFFu) {
        return n == 20;
    }

    std::size_t off = 20;
    out.messages.reserve(std::min<std::size_t>(out.count, (n - 20) / 2));
    for (std::uint16_t i = 0; i < out.count; ++i) {
        if (n - off < 2) {
            out = Packet{};
            return false;
        }
        const std::uint16_t mlen = read_u16_be(p + off);
        off += 2;
        if (mlen > n - off) {
            out = Packet{};
            return false;
        }
        out.messages.emplace_back(p + off, p + off + mlen);
        off += mlen;
    }

    if (off != n) {
        out = Packet{};
        return false;
    }
    return true;
}

Bytes encode_request(const std::string& session, std::uint64_t seq, std::uint16_t count) {
    Bytes buf(20, static_cast<std::uint8_t>(' '));
    const std::size_t copy_n = std::min<std::size_t>(10, session.size());
    if (copy_n > 0) {
        std::memcpy(buf.data(), session.data(), copy_n);
    }
    write_u64_be(buf.data() + 10, seq);
    write_u16_be(buf.data() + 18, count);
    return buf;
}

} // namespace kit
