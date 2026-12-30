#pragma once
#include <memory>
#include <utility>
#include "mold.hpp"
namespace kit {
struct RConfig {
    std::uint64_t expect = 1;
    int reorder_wait_ms = 50, retry_ms = 200, max_requests = 5;
    std::size_t max_buffer_msgs = 100000, max_buffer_bytes = 16u << 20;
};
enum class Feed { LIVE, WAITING, STALE, BROKEN };
struct Out {
    std::vector<std::pair<std::uint64_t, Bytes>> apply;              // in order
    std::vector<std::pair<std::uint64_t, std::uint16_t>> requests;  // first, count
    std::vector<std::string> events;
};
class Recovery {
public:
    explicit Recovery(RConfig); ~Recovery();
    Out on_packet(const Packet&, std::int64_t now_ms);
    Out on_tick(std::int64_t now_ms);
    Feed state() const;
    std::uint64_t next_seq() const;
    std::uint64_t duplicate_packets() const;
private:
    struct Impl; std::unique_ptr<Impl> p_;
};
}