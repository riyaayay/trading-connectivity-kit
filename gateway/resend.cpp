#include "resend.hpp"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace kit {

Plan plan_resend(const std::vector<Sent>& sent,
                 const OrderStore& orders,
                 std::int64_t now_ms,
                 int stale_after_s,
                 int cancel_stale_after_s,
                 std::uint32_t begin,
                 std::uint32_t end) {
    Plan plan;
    if (sent.empty()) return plan;

    std::map<std::uint32_t, const Sent*> by_seq;
    std::uint32_t last_sent = 0;
    for (const auto& s : sent) {
        by_seq[s.seq] = &s;
        if (s.seq > last_sent) last_sent = s.seq;
    }

    const std::uint32_t eff_begin = (begin == 0) ? 1u : begin;
    const std::uint32_t eff_end = (end == 0 || end > last_sent) ? last_sent : end;
    if (eff_end < eff_begin) return plan;

    const std::int64_t order_limit_ms = static_cast<std::int64_t>(stale_after_s) * 1000;
    const std::int64_t cancel_limit_ms = static_cast<std::int64_t>(cancel_stale_after_s) * 1000;

    auto add_gapfill = [&](std::uint32_t seq) {
        if (!plan.gapfill.empty() && plan.gapfill.back().second + 1 == seq) {
            plan.gapfill.back().second = seq;
        } else {
            plan.gapfill.emplace_back(seq, seq);
        }
    };

    for (std::uint32_t seq = eff_begin; seq <= eff_end; ++seq) {
        auto it = by_seq.find(seq);
        if (it == by_seq.end()) {
            add_gapfill(seq);
            continue;
        }
        const Sent& s = *it->second;
        if (s.type == "D") {
            const Order* ord = orders.find(s.cl_ord_id);
            if (ord != nullptr && ord->exec_state == "PENDING_NEW") {
                const std::int64_t age_ms = now_ms - s.sent_ms;
                if (stale_after_s > 0 && age_ms >= order_limit_ms) {
                    plan.not_delivered.push_back(s.cl_ord_id);
                    add_gapfill(seq);
                } else {
                    plan.replay.push_back(seq);
                }
            } else if (ord != nullptr && ord->exec_state == "NOT_DELIVERED") {
                add_gapfill(seq);
            } else {
                // Already acknowledged (or has any execution report): never replay.
                plan.skipped_ack.push_back(s.cl_ord_id);
                add_gapfill(seq);
            }
        } else if (s.type == "F") {
            const Order* ord = orders.find(s.orig_id);
            const bool still_pending = (ord != nullptr && ord->pending_cancel &&
                                        (s.cl_ord_id.empty() || ord->cancel_id == s.cl_ord_id));
            if (still_pending) {
                const std::int64_t age_ms = now_ms - s.sent_ms;
                if (cancel_stale_after_s > 0 && age_ms >= cancel_limit_ms) {
                    plan.cancel_not_delivered.push_back(s.orig_id);
                    add_gapfill(seq);
                } else {
                    plan.replay.push_back(seq);
                }
            } else {
                add_gapfill(seq);
            }
        } else {
            // Session messages and rejects are always gap-filled.
            add_gapfill(seq);
        }
    }

    return plan;
}

} // namespace kit
