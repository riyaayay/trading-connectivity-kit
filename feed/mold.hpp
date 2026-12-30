#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>
namespace kit {
using Bytes = std::vector<std::uint8_t>;
struct Packet {
    std::string session;
    std::uint64_t seq = 0;
    std::uint16_t count = 0; // 0 heartbeat, 0xFFFF end of session
    std::vector<Bytes> messages;
};
bool decode_packet(const std::uint8_t* p, std::size_t n, Packet& out); // false if malformed
Bytes encode_request(const std::string& session, std::uint64_t seq, std::uint16_t count);
}