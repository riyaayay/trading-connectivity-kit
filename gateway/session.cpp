#include "session.hpp"

#include <cstdint>
#include <map>
#include <string>

namespace kit {
namespace {

const char* state_name(State s) {
    switch (s) {
        case State::Disconnected: return "Disconnected";
        case State::LogonSent:    return "LogonSent";
        case State::Active:       return "Active";
        case State::Recovering:   return "Recovering";
        case State::LogoutSent:   return "LogoutSent";
        case State::Halted:       return "Halted";
    }
    return "Disconnected";
}

bool parse_u32(const std::string& s, std::uint32_t* out) {
    if (s.empty() || s.size() > 10) return false;
    std::uint64_t val = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        val = val * 10 + static_cast<std::uint64_t>(c - '0');
        if (val > 0xFFFFFFFFull) return false;
    }
    *out = static_cast<std::uint32_t>(val);
    return true;
}

} // namespace

struct Session::Impl {
    explicit Impl(Config cfg) : cfg_(std::move(cfg)) {}

    Config cfg_;
    State state_ = State::Disconnected;
    std::uint32_t next_out_ = 1;
    std::uint32_t next_in_ = 1;
    std::int64_t last_sent_ms_ = 0;
    std::int64_t last_recv_ms_ = 0;
    std::int64_t logout_sent_ms_ = 0;
    bool sent_test_request_ = false;
    std::uint64_t test_req_seq_ = 0;

    static void emit_event(Actions& out,
                           const std::string& name,
                           std::map<std::string, std::string> detail) {
        Action a;
        a.kind = Action::Event;
        a.name = name;
        a.detail = std::move(detail);
        out.push_back(std::move(a));
    }

    static void emit_disconnect(Actions& out, const std::string& reason) {
        Action a;
        a.kind = Action::Disconnect;
        a.name = reason;
        out.push_back(std::move(a));
    }

    void transition(Actions& out, State to, const std::string& reason) {
        if (state_ == to) return;
        const std::string from = state_name(state_);
        state_ = to;
        emit_event(out, "state_change", {
            {"from", from},
            {"to", state_name(to)},
            {"reason", reason},
        });
    }

    void emit_send(Actions& out,
                   const std::string& msg_type,
                   std::map<int, std::string> body,
                   std::int64_t now_ms) {
        Action a;
        a.kind = Action::Send;
        a.name = msg_type;
        a.seq = next_out_++;
        a.body = std::move(body);
        last_sent_ms_ = now_ms;
        out.push_back(std::move(a));
    }

    void halt_with_logout(Actions& out,
                          const std::string& text,
                          const std::string& reason,
                          std::int64_t now_ms) {
        emit_send(out, "5", {{58, text}}, now_ms);
        emit_event(out, "action_needed", {{"reason", reason}, {"detail", text}});
        emit_disconnect(out, reason);
        transition(out, State::Halted, reason);
    }

    void restore(std::uint32_t next_out, std::uint32_t next_in) {
        next_out_ = (next_out == 0) ? 1 : next_out;
        next_in_ = (next_in == 0) ? 1 : next_in;
    }

    Actions on_connected(std::int64_t now_ms) {
        Actions out;
        if (state_ == State::Halted) return out;
        last_recv_ms_ = now_ms;
        last_sent_ms_ = now_ms;
        sent_test_request_ = false;
        transition(out, State::LogonSent, "connected");
        emit_send(out, "A", {
            {98, "0"},
            {108, std::to_string(cfg_.heartbtint)},
        }, now_ms);
        return out;
    }

    Actions on_disconnected(std::int64_t now_ms) {
        Actions out;
        last_sent_ms_ = now_ms;
        sent_test_request_ = false;
        if (state_ == State::Halted || state_ == State::Disconnected) return out;
        const std::string reason = (state_ == State::LogoutSent) ? "logout_complete" : "tcp_closed";
        transition(out, State::Disconnected, reason);
        return out;
    }

    Actions logout(std::int64_t now_ms) {
        Actions out;
        if (state_ == State::Disconnected || state_ == State::Halted ||
            state_ == State::LogoutSent) {
            return out;
        }
        emit_send(out, "5", {}, now_ms);
        logout_sent_ms_ = now_ms;
        transition(out, State::LogoutSent, "user_logout");
        return out;
    }

    Actions send_app(const std::string& type,
                     const std::map<int, std::string>& body,
                     std::int64_t now_ms) {
        Actions out;
        if (state_ != State::Active) return out;
        emit_send(out, type, body, now_ms);
        return out;
    }

    Actions on_message(const Message& msg, std::int64_t now_ms) {
        Actions out;
        if (state_ == State::Halted || state_ == State::Disconnected) return out;

        last_recv_ms_ = now_ms;
        sent_test_request_ = false;

        const std::string begin_str = msg.get(8);
        const std::string sender = msg.get(49);
        const std::string target = msg.get(56);
        const std::string msg_type = msg.get(35);
        const std::string seq_str = msg.get(34);
        const std::string poss_dup = msg.get(43);
        const std::string text = msg.get(58);

        // Rule 2: Wrong BeginString or CompIDs
        if (begin_str != "FIX.4.4" || sender != cfg_.target || target != cfg_.sender) {
            halt_with_logout(out, "Invalid BeginString or CompIDs", "invalid_comp_id", now_ms);
            return out;
        }

        // Rule 3: Logout received in LogonSent (any sequence number)
        if (state_ == State::LogonSent && msg_type == "5") {
            emit_event(out, "logon_refused", {{"text", text}});
            emit_event(out, "action_needed", {{"reason", "logon_refused"}, {"detail", text}});
            emit_disconnect(out, "logon_refused");
            transition(out, State::Halted, "logon_refused");
            return out;
        }

        std::uint32_t seq = 0;
        if (!parse_u32(seq_str, &seq) || seq == 0) {
            halt_with_logout(out, "Invalid MsgSeqNum", "invalid_seq", now_ms);
            return out;
        }

        // Rule 4: SequenceReset without 123=Y (both omitted 123 and 123=N)
        const std::string gap_fill = msg.get(123);
        if (msg_type == "4" && gap_fill != "Y") {
            std::uint32_t new_seq = 0;
            if (parse_u32(msg.get(36), &new_seq) && new_seq >= next_in_) {
                next_in_ = new_seq;
            } else {
                const std::string detail = "NewSeqNo " + msg.get(36) +
                                           " < expected " + std::to_string(next_in_);
                emit_send(out, "3", {
                    {45, seq_str},
                    {371, "36"},
                    {372, "4"},
                    {373, "5"},
                    {58, "Value is incorrect (out of range) for this tag"},
                }, now_ms);
                emit_event(out, "action_needed", {
                    {"reason", "sequence_reset_lower"},
                    {"detail", detail},
                });
            }
            return out;
        }

        // Rule 5: Sequence higher than expected (gap handling arrives in M4)
        if (seq > next_in_) {
            if (state_ == State::LogoutSent && msg_type == "5") {
                emit_disconnect(out, "logout_ack");
                transition(out, State::Disconnected, "logout_ack");
                return out;
            }
            const std::string detail = "expected " + std::to_string(next_in_) +
                                       " but received " + std::to_string(seq);
            emit_event(out, "action_needed", {
                {"reason", "sequence_gap_unsupported"},
                {"detail", detail},
            });
            emit_disconnect(out, "sequence_gap");
            transition(out, State::Halted, "sequence_gap");
            return out;
        }

        // Rule 6: Sequence lower, 43=Y -> ignore
        if (seq < next_in_ && poss_dup == "Y") {
            return out;
        }

        // Rule 7: Sequence lower, no 43=Y -> Logout, disconnect, Halted
        if (seq < next_in_) {
            const std::string msg_text = "MsgSeqNum too low, expecting " +
                                         std::to_string(next_in_) +
                                         " but received " + std::to_string(seq);
            halt_with_logout(out, msg_text, "seq_too_low", now_ms);
            return out;
        }

        // Rule 8: Sequence as expected
        if (msg_type == "4") { // gap_fill == "Y"
            std::uint32_t new_seq = 0;
            if (parse_u32(msg.get(36), &new_seq) && new_seq > seq) {
                next_in_ = new_seq;
            } else {
                emit_send(out, "3", {
                    {45, seq_str},
                    {371, "36"},
                    {372, "4"},
                    {373, "5"},
                    {58, "Value is incorrect (out of range) for this tag"},
                }, now_ms);
                ++next_in_;
            }
            return out;
        }

        ++next_in_;

        if (msg_type == "A") {
            if (state_ == State::LogonSent) {
                transition(out, State::Active, "logon_accepted");
                sent_test_request_ = false;
            }
        } else if (msg_type == "0") {
            // Heartbeat: last_recv_ms_ already updated.
        } else if (msg_type == "1") {
            std::map<int, std::string> hb;
            const std::string req_id = msg.get(112);
            if (!req_id.empty()) {
                hb[112] = req_id;
            }
            emit_send(out, "0", std::move(hb), now_ms);
        } else if (msg_type == "5") {
            if (state_ == State::LogoutSent) {
                emit_disconnect(out, "logout_ack");
                transition(out, State::Disconnected, "logout_ack");
            } else {
                emit_send(out, "5", {}, now_ms);
                emit_disconnect(out, "peer_logout");
                transition(out, State::Disconnected, "peer_logout");
            }
        } else if (msg_type == "2") {
            // ResendRequest answering arrives in M4.
        } else {
            Action deliver;
            deliver.kind = Action::Deliver;
            deliver.name = msg_type;
            deliver.seq = seq;
            out.push_back(std::move(deliver));
        }

        return out;
    }

    Actions on_tick(std::int64_t now_ms) {
        Actions out;
        const std::int64_t hbi_ms = static_cast<std::int64_t>(cfg_.heartbtint) * 1000;
        if (hbi_ms <= 0) return out;

        if (state_ == State::LogoutSent) {
            if (now_ms - logout_sent_ms_ >= hbi_ms * 2) {
                emit_disconnect(out, "logout_timeout");
                transition(out, State::Disconnected, "logout_timeout");
            }
            return out;
        }

        if (state_ == State::Active || state_ == State::Recovering) {
            const std::int64_t silent_ms = now_ms - last_recv_ms_;
            if (silent_ms * 10 >= hbi_ms * 24) {
                emit_send(out, "5", {{58, "Heartbeat timeout"}}, now_ms);
                emit_event(out, "heartbeat_timeout", {
                    {"silent_ms", std::to_string(silent_ms)},
                });
                emit_disconnect(out, "heartbeat_timeout");
                transition(out, State::Disconnected, "heartbeat_timeout");
                return out;
            }
            if (silent_ms * 10 >= hbi_ms * 12 && !sent_test_request_) {
                sent_test_request_ = true;
                ++test_req_seq_;
                emit_send(out, "1", {{112, "TR-" + std::to_string(test_req_seq_)}}, now_ms);
                return out;
            }
            if (now_ms - last_sent_ms_ >= hbi_ms) {
                emit_send(out, "0", {}, now_ms);
            }
        }
        return out;
    }
};

Session::Session(Config cfg) : p_(std::make_unique<Impl>(std::move(cfg))) {}
Session::~Session() = default;

void Session::restore(std::uint32_t next_out, std::uint32_t next_in) {
    p_->restore(next_out, next_in);
}

Actions Session::on_connected(std::int64_t now_ms) {
    return p_->on_connected(now_ms);
}

Actions Session::on_disconnected(std::int64_t now_ms) {
    return p_->on_disconnected(now_ms);
}

Actions Session::on_message(const Message& msg, std::int64_t now_ms) {
    return p_->on_message(msg, now_ms);
}

Actions Session::on_tick(std::int64_t now_ms) {
    return p_->on_tick(now_ms);
}

Actions Session::logout(std::int64_t now_ms) {
    return p_->logout(now_ms);
}

Actions Session::send_app(const std::string& type,
                          const std::map<int, std::string>& body,
                          std::int64_t now_ms) {
    return p_->send_app(type, body, now_ms);
}

State Session::state() const { return p_->state_; }
std::uint32_t Session::next_in() const { return p_->next_in_; }
std::uint32_t Session::next_out() const { return p_->next_out_; }

} // namespace kit
