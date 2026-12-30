#include "recovery.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <map>

namespace kit {
namespace {

std::uint16_t clamped_count(std::uint64_t from, std::uint64_t upto) {
    if (upto <= from) return 1;
    const std::uint64_t diff = upto - from;
    return static_cast<std::uint16_t>(std::min<std::uint64_t>(diff, 65534u));
}

} // namespace

struct Recovery::Impl {
    explicit Impl(RConfig cfg) : cfg_(cfg), next_(cfg.expect) {}

    RConfig cfg_;
    Feed state_ = Feed::LIVE;
    std::uint64_t next_ = 1;
    std::uint64_t dup_packets_ = 0;

    std::map<std::uint64_t, Bytes> buf_;
    std::size_t buf_bytes_ = 0;
    std::uint64_t control_target_ = 0;

    std::int64_t reorder_start_ms_ = 0;
    std::int64_t last_req_ms_ = 0;
    int requests_used_ = 0;

    std::uint64_t gap_target() const {
        if (!buf_.empty()) {
            return buf_.begin()->first;
        }
        if (control_target_ > next_) {
            return control_target_;
        }
        return next_ + 1;
    }

    void enter_broken(Out& out) {
        buf_.clear();
        buf_bytes_ = 0;
        control_target_ = 0;
        state_ = Feed::BROKEN;
        out.events.push_back("feed_broken");
    }

    void send_request(Out& out, std::int64_t now_ms) {
        const std::uint64_t upto = gap_target();
        const std::uint16_t cnt = clamped_count(next_, upto);
        out.requests.emplace_back(next_, cnt);
        ++requests_used_;
        last_req_ms_ = now_ms;
    }

    void drain_contiguous(Out& out) {
        while (!buf_.empty() && buf_.begin()->first == next_) {
            auto it = buf_.begin();
            buf_bytes_ -= it->second.size();
            out.apply.emplace_back(next_, std::move(it->second));
            buf_.erase(it);
            ++next_;
        }
    }

    void finish_if_caught_up(Out& out) {
        if (buf_.empty() && (control_target_ == 0 || next_ >= control_target_)) {
            const Feed prev = state_;
            control_target_ = 0;
            requests_used_ = 0;
            state_ = Feed::LIVE;
            if (prev == Feed::WAITING) {
                out.events.push_back("feed_reorder_healed");
            } else if (prev == Feed::STALE) {
                out.events.push_back("feed_recovered");
            }
        }
    }

    bool buffer_msg(std::uint64_t seq, const Bytes& bytes, Out& out) {
        if (seq < next_ || buf_.count(seq) != 0) return true;
        if (buf_.size() >= cfg_.max_buffer_msgs) {
            enter_broken(out);
            return false;
        }
        if (bytes.size() > cfg_.max_buffer_bytes ||
            buf_bytes_ > cfg_.max_buffer_bytes - bytes.size()) {
            enter_broken(out);
            return false;
        }
        buf_.emplace(seq, bytes);
        buf_bytes_ += bytes.size();
        return true;
    }

    Out on_packet(const Packet& pkt, std::int64_t now_ms) {
        Out out;
        const bool is_control = (pkt.count == 0 || pkt.count == 0xFFFFu);

        if (state_ == Feed::BROKEN) {
            if (!is_control && !pkt.messages.empty() &&
                pkt.seq < next_ && pkt.messages.size() <= next_ - pkt.seq) {
                ++dup_packets_;
            }
            return out;
        }

        if (is_control) {
            if (pkt.seq > next_) {
                if (pkt.seq > control_target_) {
                    control_target_ = pkt.seq;
                }
                if (state_ == Feed::LIVE) {
                    state_ = Feed::WAITING;
                    reorder_start_ms_ = now_ms;
                }
            }
            return out;
        }

        if (pkt.messages.empty()) {
            return out;
        }

        // Check whether every message in this packet is already applied or buffered.
        bool has_new = false;
        for (std::size_t i = 0; i < pkt.messages.size(); ++i) {
            if (i > std::numeric_limits<std::uint64_t>::max() - pkt.seq) break;
            const std::uint64_t seq = pkt.seq + i;
            if (seq >= next_ && buf_.count(seq) == 0) {
                has_new = true;
                break;
            }
        }
        if (!has_new) {
            ++dup_packets_;
            out.events.push_back("feed_duplicate");
            return out;
        }

        if (pkt.seq > next_) {
            // Hole detected: buffer messages and enter WAITING if currently LIVE.
            if (state_ == Feed::LIVE) {
                state_ = Feed::WAITING;
                reorder_start_ms_ = now_ms;
            }
            for (std::size_t i = 0; i < pkt.messages.size(); ++i) {
                if (i > std::numeric_limits<std::uint64_t>::max() - pkt.seq) break;
                if (!buffer_msg(pkt.seq + i, pkt.messages[i], out)) {
                    return out;
                }
            }
            return out;
        }

        // pkt.seq <= next_ with at least one new message -> apply contiguous prefix.
        const std::uint64_t prev_next = next_;
        for (std::size_t i = 0; i < pkt.messages.size(); ++i) {
            if (i > std::numeric_limits<std::uint64_t>::max() - pkt.seq) break;
            const std::uint64_t seq = pkt.seq + i;
            if (seq < next_) continue;
            if (seq == next_) {
                out.apply.emplace_back(next_, pkt.messages[i]);
                ++next_;
            } else {
                if (!buffer_msg(seq, pkt.messages[i], out)) {
                    return out;
                }
            }
        }

        drain_contiguous(out);

        if (state_ == Feed::WAITING || state_ == Feed::STALE) {
            finish_if_caught_up(out);
            if (state_ == Feed::STALE && next_ > prev_next) {
                // Next sequence advanced but holes remain: reset count and request rest at once.
                requests_used_ = 0;
                send_request(out, now_ms);
            }
        }

        return out;
    }

    Out on_tick(std::int64_t now_ms) {
        Out out;
        if (state_ == Feed::WAITING) {
            if (now_ms >= reorder_start_ms_ &&
                now_ms - reorder_start_ms_ >= cfg_.reorder_wait_ms) {
                state_ = Feed::STALE;
                requests_used_ = 0;
                out.events.push_back("feed_gap");
                send_request(out, now_ms);
            }
        } else if (state_ == Feed::STALE) {
            if (now_ms >= last_req_ms_ &&
                now_ms - last_req_ms_ >= cfg_.retry_ms) {
                if (requests_used_ >= cfg_.max_requests) {
                    enter_broken(out);
                } else {
                    send_request(out, now_ms);
                }
            }
        }
        return out;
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
std::uint64_t Recovery::duplicate_packets() const { return p_->dup_packets_; }

} // namespace kit
