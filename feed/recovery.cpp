#include "recovery.hpp"

#include <cstdint>

namespace kit {

struct Recovery::Impl {
    explicit Impl(RConfig cfg) : cfg_(cfg), next_(cfg.expect) {}

    RConfig cfg_;
    Feed state_ = Feed::LIVE;
    std::uint64_t next_ = 1;
    std::uint64_t dups_ = 0;

    Out on_packet(const Packet& pkt, std::int64_t) {
        Out out;
        if (state_ == Feed::BROKEN) {
            if (pkt.count > 0 && pkt.count != 0xFFFFu && !pkt.messages.empty()) {
                if (pkt.seq + pkt.messages.size() <= next_) {
                    ++dups_;
                }
            }
            return out;
        }

        // Control packets (heartbeat = 0, end of session = 0xFFFF)
        if (pkt.count == 0 || pkt.count == 0xFFFFu) {
            if (pkt.seq > next_) {
                state_ = Feed::BROKEN;
                out.events.push_back("feed_broken");
            }
            return out;
        }

        if (pkt.messages.empty()) {
            return out;
        }

        // Overflow-safe check if entire packet is strictly below next_
        if (pkt.seq < next_ && pkt.messages.size() <= next_ - pkt.seq) {
            ++dups_;
            out.events.push_back("feed_duplicate");
            return out;
        }

        // M8: any sequence hole goes straight to BROKEN (full recovery arrives in M9).
        if (pkt.seq > next_) {
            state_ = Feed::BROKEN;
            out.events.push_back("feed_broken");
            return out;
        }

        for (std::size_t i = 0; i < pkt.messages.size(); ++i) {
            if (pkt.seq + i < next_) continue;
            out.apply.emplace_back(next_, pkt.messages[i]);
            ++next_;
        }
        return out;
    }

    Out on_tick(std::int64_t) {
        return Out{};
    }
};

Recovery::Recovery(RConfig cfg) : p_(std::make_unique<Impl>(cfg)) {}
Recovery::~Recovery() = default;

Out Recovery::on_packet(const Packet& pkt, std::int64_t now_ms) {
    return p_->on_packet(pkt, now_ms);
}

Out Recovery::on_tick(std::int64_t now_ms) {
    return p_->on_tick(now_ms);
}

Feed Recovery::state() const { return p_->state_; }
std::uint64_t Recovery::next_seq() const { return p_->next_; }
std::uint64_t Recovery::duplicate_packets() const { return p_->dups_; }

} // namespace kit
