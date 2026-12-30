#pragma once
#include <cstdint>
#include <utility>
#include "orders.hpp"
namespace kit {
struct Sent { std::uint32_t seq; std::string type, cl_ord_id, orig_id; std::int64_t sent_ms; };
struct Plan {
    std::vector<std::uint32_t> replay;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> gapfill; // inclusive [from,to]
    std::vector<std::string> not_delivered, cancel_not_delivered, skipped_ack;
};
Plan plan_resend(const std::vector<Sent>&, const OrderStore&, std::int64_t now_ms,
                 int stale_after_s, int cancel_stale_after_s,
                 std::uint32_t begin, std::uint32_t end); // end 0 = all
}