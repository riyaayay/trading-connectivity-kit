#include "book.hpp"
#include "itch.hpp"
#include "mold.hpp"
#include "recovery.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

volatile std::sig_atomic_t g_stop = 0;

void handle_signal(int) {
    g_stop = 1;
}

const char* feed_state_name(kit::Feed f) {
    switch (f) {
        case kit::Feed::LIVE:    return "LIVE";
        case kit::Feed::WAITING: return "WAITING";
        case kit::Feed::STALE:   return "STALE";
        case kit::Feed::BROKEN:  return "BROKEN";
    }
    return "LIVE";
}

std::int64_t mono_ns_now() {
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::nanoseconds>(now).count();
}

std::int64_t mono_ms_now() {
    return mono_ns_now() / 1000000;
}

std::string utc_iso_us() {
    struct timespec ts{};
    clock_gettime(CLOCK_REALTIME, &ts);
    std::tm utc_tm{};
    gmtime_r(&ts.tv_sec, &utc_tm);
    char buf[96];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d.%06ldZ",
                  utc_tm.tm_year + 1900, utc_tm.tm_mon + 1, utc_tm.tm_mday,
                  utc_tm.tm_hour, utc_tm.tm_min, utc_tm.tm_sec,
                  ts.tv_nsec / 1000);
    return std::string(buf);
}

std::string json_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 2);
    out.push_back('"');
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char hex[8];
                    std::snprintf(hex, sizeof(hex), "\\u%04x", c);
                    out += hex;
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    out.push_back('"');
    return out;
}

std::string fmt_price(std::uint32_t p) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%u.%04u", p / 10000u, p % 10000u);
    return std::string(buf);
}

bool write_all_fd(int fd, const char* data, std::size_t len) {
    std::size_t off = 0;
    while (off < len) {
        const ssize_t n = ::write(fd, data + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        off += static_cast<std::size_t>(n);
    }
    return true;
}

bool write_file_atomic(const std::string& path, const std::string& content) {
    const std::string tmp = path + ".tmp";
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return false;
    const bool ok = write_all_fd(fd, content.data(), content.size());
    ::close(fd);
    if (ok) {
        return ::rename(tmp.c_str(), path.c_str()) == 0;
    }
    ::unlink(tmp.c_str());
    return false;
}

bool mkdir_p(const std::string& path) {
    std::string cur;
    for (std::size_t i = 0; i < path.size(); ++i) {
        cur.push_back(path[i]);
        if (path[i] == '/' || i + 1 == path.size()) {
            if (cur == "/" || cur.empty()) continue;
            if (::mkdir(cur.c_str(), 0755) != 0 && errno != EEXIST) {
                return false;
            }
        }
    }
    return true;
}

bool parse_int(const std::string& s, int* out) {
    if (s.empty()) return false;
    char* end = nullptr;
    errno = 0;
    const long v = std::strtol(s.c_str(), &end, 10);
    if (errno != 0 || end == s.c_str() || *end != '\0') return false;
    *out = static_cast<int>(v);
    return true;
}

bool parse_u64(const std::string& s, std::uint64_t* out) {
    if (s.empty()) return false;
    char* end = nullptr;
    errno = 0;
    const unsigned long long v = std::strtoull(s.c_str(), &end, 10);
    if (errno != 0 || end == s.c_str() || *end != '\0') return false;
    *out = static_cast<std::uint64_t>(v);
    return true;
}

bool parse_host_port(const std::string& spec, std::string& host, int& port) {
    const std::size_t colon = spec.rfind(':');
    if (colon == std::string::npos || colon == 0) return false;
    host = spec.substr(0, colon);
    if (!parse_int(spec.substr(colon + 1), &port)) return false;
    return port > 0 && port <= 65535;
}

struct AdaptorConfig {
    std::string run_dir;
    std::string listen_host = "127.0.0.1";
    int listen_port = 26400;
    std::string rereq_host = "127.0.0.1";
    int rereq_port = 26401;
    std::uint64_t expect_seq = 1;
    int reorder_wait_ms = 50;
    int retry_ms = 200;
    int max_requests = 5;
    int rcvbuf = 4194304;
};

bool parse_args(int argc, char** argv, AdaptorConfig& cfg, std::string& err) {
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        auto need_val = [&](std::string& dst) -> bool {
            if (i + 1 >= argc) { err = "missing value for " + arg; return false; }
            dst = argv[++i];
            return true;
        };
        std::string val;
        if (arg == "--run-dir") {
            if (!need_val(cfg.run_dir)) return false;
        } else if (arg == "--listen") {
            if (!need_val(val) || !parse_host_port(val, cfg.listen_host, cfg.listen_port)) {
                err = "invalid --listen"; return false;
            }
        } else if (arg == "--rerequest") {
            if (!need_val(val) || !parse_host_port(val, cfg.rereq_host, cfg.rereq_port)) {
                err = "invalid --rerequest"; return false;
            }
        } else if (arg == "--expect-seq") {
            if (!need_val(val) || !parse_u64(val, &cfg.expect_seq) || cfg.expect_seq == 0) {
                err = "invalid --expect-seq"; return false;
            }
        } else if (arg == "--reorder-wait-ms") {
            if (!need_val(val) || !parse_int(val, &cfg.reorder_wait_ms) || cfg.reorder_wait_ms < 0) {
                err = "invalid --reorder-wait-ms"; return false;
            }
        } else if (arg == "--retry-ms") {
            if (!need_val(val) || !parse_int(val, &cfg.retry_ms) || cfg.retry_ms <= 0) {
                err = "invalid --retry-ms"; return false;
            }
        } else if (arg == "--max-requests") {
            if (!need_val(val) || !parse_int(val, &cfg.max_requests) || cfg.max_requests <= 0) {
                err = "invalid --max-requests"; return false;
            }
        } else if (arg == "--rcvbuf") {
            if (!need_val(val) || !parse_int(val, &cfg.rcvbuf) || cfg.rcvbuf <= 0) {
                err = "invalid --rcvbuf"; return false;
            }
        } else {
            err = "unknown argument: " + arg;
            return false;
        }
    }
    if (cfg.run_dir.empty()) {
        err = "--run-dir is required";
        return false;
    }
    return true;
}

class AdaptorApp {
public:
    explicit AdaptorApp(const AdaptorConfig& cfg)
        : cfg_(cfg),
          feed_dir_(cfg.run_dir + "/feed"),
          events_path_(feed_dir_ + "/events.jsonl"),
          status_path_(feed_dir_ + "/status.json"),
          book_path_(feed_dir_ + "/book.csv"),
          snap_path_(feed_dir_ + "/snapshots.csv"),
          recovery_(kit::RConfig{cfg.expect_seq, cfg.reorder_wait_ms,
                                 cfg.retry_ms, cfg.max_requests}) {
        snap_rows_.push_back("seq,symbol,bid_px,bid_qty,ask_px,ask_qty");
    }

    ~AdaptorApp() {
        if (data_fd_ >= 0) ::close(data_fd_);
        if (req_fd_ >= 0) ::close(req_fd_);
        if (events_fd_ >= 0) ::close(events_fd_);
    }

    int init() {
        if (!mkdir_p(feed_dir_)) {
            std::cerr << "adaptor error: cannot create " << feed_dir_ << ": "
                      << std::strerror(errno) << "\n";
            return 3;
        }
        events_fd_ = ::open(events_path_.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (events_fd_ < 0) {
            std::cerr << "adaptor error: cannot open " << events_path_ << ": "
                      << std::strerror(errno) << "\n";
            return 3;
        }

        data_fd_ = ::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
        if (data_fd_ < 0) {
            std::cerr << "adaptor error: data socket failed: " << std::strerror(errno) << "\n";
            return 3;
        }
        int one = 1;
        ::setsockopt(data_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        ::setsockopt(data_fd_, SOL_SOCKET, SO_RCVBUF, &cfg_.rcvbuf, sizeof(cfg_.rcvbuf));
        socklen_t optlen = sizeof(rcvbuf_effective_);
        if (::getsockopt(data_fd_, SOL_SOCKET, SO_RCVBUF, &rcvbuf_effective_, &optlen) != 0) {
            rcvbuf_effective_ = 0;
        }
#ifdef SO_RXQ_OVFL
        ::setsockopt(data_fd_, SOL_SOCKET, SO_RXQ_OVFL, &one, sizeof(one));
#endif

        sockaddr_in daddr{};
        daddr.sin_family = AF_INET;
        daddr.sin_port = htons(static_cast<uint16_t>(cfg_.listen_port));
        if (::inet_pton(AF_INET, cfg_.listen_host.c_str(), &daddr.sin_addr) != 1) {
            std::cerr << "adaptor error: invalid listen host: " << cfg_.listen_host << "\n";
            return 3;
        }
        if (::bind(data_fd_, reinterpret_cast<sockaddr*>(&daddr), sizeof(daddr)) != 0) {
            std::cerr << "adaptor error: bind " << cfg_.listen_host << ":" << cfg_.listen_port
                      << " failed: " << std::strerror(errno) << "\n";
            return 3;
        }

        req_fd_ = ::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
        if (req_fd_ < 0) {
            std::cerr << "adaptor error: rerequest socket failed: " << std::strerror(errno) << "\n";
            return 3;
        }
        sockaddr_in local{};
        local.sin_family = AF_INET;
        local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        local.sin_port = 0;
        if (::bind(req_fd_, reinterpret_cast<sockaddr*>(&local), sizeof(local)) != 0) {
            std::cerr << "adaptor error: bind rerequest socket failed: " << std::strerror(errno) << "\n";
            return 3;
        }
        rereq_addr_.sin_family = AF_INET;
        rereq_addr_.sin_port = htons(static_cast<uint16_t>(cfg_.rereq_port));
        if (::inet_pton(AF_INET, cfg_.rereq_host.c_str(), &rereq_addr_.sin_addr) != 1) {
            std::cerr << "adaptor error: invalid rerequest host: " << cfg_.rereq_host << "\n";
            return 3;
        }

        write_status();
        last_status_ms_ = mono_ms_now();
        log_event_raw("feed_ready",
                      "\"rcvbuf_effective\":" + std::to_string(rcvbuf_effective_));
        return 0;
    }

    int run() {
        bool saw_eos = false;
        while (!g_stop) {
            pollfd fds[2] = {
                pollfd{data_fd_, POLLIN, 0},
                pollfd{req_fd_, POLLIN, 0},
            };
            const int rc = ::poll(fds, 2, 10);
            if (rc < 0) {
                if (errno == EINTR) continue;
                std::cerr << "adaptor poll error: " << std::strerror(errno) << "\n";
                write_outputs();
                return 3;
            }
            const std::int64_t now_ms = mono_ms_now();

            if (fds[0].revents & POLLIN) {
                drain_socket(data_fd_, now_ms, saw_eos);
            }
            if (fds[1].revents & POLLIN) {
                drain_socket(req_fd_, now_ms, saw_eos);
            }

            const kit::Feed prev_state = recovery_.state();
            handle_out(recovery_.on_tick(now_ms), now_ms, nullptr, true);
            if (recovery_.state() != prev_state) {
                write_status();
                last_status_ms_ = now_ms;
            }

            if (now_ms - last_status_ms_ >= 1000) {
                write_status();
                last_status_ms_ = now_ms;
            }

            if (saw_eos && (recovery_.state() == kit::Feed::LIVE ||
                            recovery_.state() == kit::Feed::BROKEN)) {
                break;
            }
        }

        write_outputs();
        return (recovery_.state() == kit::Feed::BROKEN) ? 2 : 0;
    }

private:
    void drain_socket(int fd, std::int64_t now_ms, bool& saw_eos) {
        std::uint8_t buf[2048];
        char cmsg_buf[128];
        while (true) {
            iovec iov{buf, sizeof(buf)};
            msghdr msg{};
            msg.msg_iov = &iov;
            msg.msg_iovlen = 1;
            msg.msg_control = cmsg_buf;
            msg.msg_controllen = sizeof(cmsg_buf);

            const ssize_t n = ::recvmsg(fd, &msg, 0);
            if (n < 0) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) return;
                return;
            }

#ifdef SO_RXQ_OVFL
            for (cmsghdr* cm = CMSG_FIRSTHDR(&msg); cm != nullptr; cm = CMSG_NXTHDR(&msg, cm)) {
                if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SO_RXQ_OVFL &&
                    cm->cmsg_len >= CMSG_LEN(sizeof(std::uint32_t))) {
                    std::uint32_t drops = 0;
                    std::memcpy(&drops, CMSG_DATA(cm), sizeof(drops));
                    if (drops > rx_dropped_) rx_dropped_ = drops;
                }
            }
#endif

            kit::Packet pkt;
            if (!kit::decode_packet(buf, static_cast<std::size_t>(n), pkt)) {
                continue;
            }
            if (session_.empty()) {
                session_ = pkt.session;
            } else if (pkt.session != session_) {
                continue;
            }
            if (pkt.count == 0xFFFFu) {
                saw_eos = true;
            }
            const kit::Feed prev_state = recovery_.state();
            const std::uint64_t prev_next = recovery_.next_seq();
            const kit::Out out = recovery_.on_packet(pkt, now_ms);

            if (prev_state == kit::Feed::LIVE && recovery_.state() == kit::Feed::WAITING) {
                reorder_first_ = prev_next;
                reorder_last_ = (pkt.seq > prev_next) ? (pkt.seq - 1) : prev_next;
            }
            if (pkt.count > 0 && pkt.count != 0xFFFFu) {
                for (std::size_t i = 0; i < pkt.messages.size(); ++i) {
                    const std::uint64_t s = pkt.seq + i;
                    if (s >= recovery_.next_seq() && recovery_.state() != kit::Feed::BROKEN) {
                        pending_seqs_.insert(s);
                    }
                }
            }

            handle_out(out, now_ms, &pkt, false);
            if (recovery_.state() != prev_state) {
                write_status();
                last_status_ms_ = now_ms;
            }
        }
    }

    void track_gap_msg(std::uint64_t seq, const kit::ItchMsg& m) {
        if (!in_gap_) return;
        if (seq < gap_seq_first_ || seq > gap_seq_last_) return;
        if (m.type != 0) {
            ++gap_types_[m.type];
        }
        std::string sym = m.stock;
        if (sym.empty() && m.ref != 0) {
            auto it = ref_to_symbol_.find(m.ref);
            if (it != ref_to_symbol_.end()) sym = it->second;
        }
        if (!sym.empty()) {
            gap_symbols_.insert(sym);
        }
    }

    void handle_out(const kit::Out& out, std::int64_t now_ms, const kit::Packet* pkt, bool from_tick) {
        for (const auto& item : out.apply) {
            const std::uint64_t seq = item.first;
            pending_seqs_.erase(seq);
            const kit::Bytes& bytes = item.second;
            kit::ItchMsg m;
            if (kit::decode_itch(bytes.data(), bytes.size(), m)) {
                if ((m.type == 'A' || m.type == 'F') && !m.stock.empty()) {
                    ref_to_symbol_[m.ref] = m.stock;
                } else if (m.type == 'U') {
                    auto it = ref_to_symbol_.find(m.ref);
                    if (it != ref_to_symbol_.end()) {
                        ref_to_symbol_[m.new_ref] = it->second;
                    }
                }
                track_gap_msg(seq, m);
                const std::uint64_t prev_errs = book_.book_errors();
                book_.apply(m);
                if (book_.book_errors() > prev_errs) {
                    log_event_raw("book_error",
                                  "\"seq\":" + std::to_string(seq) +
                                  ",\"ref\":" + std::to_string(m.ref) +
                                  ",\"detail\":\"overfill_or_overcancel_clamped\"");
                }
            }
            last_applied_seq_ = seq;
            if (seq % 1000 == 0) {
                record_snapshot(seq);
            }
        }

        bool saw_gap_start = false;
        for (const auto& ev : out.events) {
            if (ev == "feed_gap") {
                saw_gap_start = true;
                in_gap_ = true;
                gap_start_ms_ = now_ms;
                gap_seq_first_ = recovery_.next_seq();
                gap_seq_last_ = (!out.requests.empty())
                                    ? (out.requests[0].first + out.requests[0].second - 1)
                                    : reorder_last_;
                gap_requests_ = 0;
                gap_types_.clear();
                gap_symbols_.clear();
                break;
            }
        }

        for (const auto& req : out.requests) {
            const kit::Bytes raw = kit::encode_request(
                session_.empty() ? "KIT0000001" : session_, req.first, req.second);
            ::sendto(req_fd_, raw.data(), raw.size(), 0,
                     reinterpret_cast<const sockaddr*>(&rereq_addr_), sizeof(rereq_addr_));
            ++requests_sent_;
            if (in_gap_) {
                ++gap_requests_;
                const std::uint64_t req_end = req.first + req.second - 1;
                if (req_end > gap_seq_last_) gap_seq_last_ = req_end;
            }
        }

        for (const auto& ev : out.events) {
            if (ev == "feed_duplicate") {
                const std::uint64_t sf = pkt ? pkt->seq : recovery_.next_seq();
                const std::uint64_t cnt = pkt ? pkt->messages.size() : 1;
                log_event_raw("feed_duplicate",
                              "\"seq_first\":" + std::to_string(sf) +
                              ",\"count\":" + std::to_string(cnt));
            } else if (ev == "feed_reorder_healed") {
                ++reorders_healed_;
                log_event_raw("feed_reorder_healed",
                              "\"seq_first\":" + std::to_string(reorder_first_) +
                              ",\"seq_last\":" + std::to_string(reorder_last_));
                pending_seqs_.clear();
            } else if (ev == "feed_gap" && saw_gap_start) {
                log_event_raw("feed_gap",
                              "\"seq_first\":" + std::to_string(gap_seq_first_) +
                              ",\"seq_last\":" + std::to_string(gap_seq_last_));
            } else if (ev == "feed_recovered") {
                const std::int64_t ms = now_ms - gap_start_ms_;
                std::string types_json = "{";
                bool first = true;
                for (const auto& kv : gap_types_) {
                    if (!first) types_json.push_back(',');
                    first = false;
                    types_json += json_escape(std::string(1, kv.first)) + ":" + std::to_string(kv.second);
                }
                types_json.push_back('}');

                std::string syms_json = "[";
                first = true;
                for (const auto& sym : gap_symbols_) {
                    if (!first) syms_json.push_back(',');
                    first = false;
                    syms_json += json_escape(sym);
                }
                syms_json.push_back(']');

                log_event_raw("feed_recovered",
                              "\"seq_first\":" + std::to_string(gap_seq_first_) +
                              ",\"seq_last\":" + std::to_string(gap_seq_last_) +
                              ",\"ms\":" + std::to_string(ms) +
                              ",\"types\":" + types_json +
                              ",\"symbols\":" + syms_json);
                in_gap_ = false;
                gap_requests_ = 0;
                pending_seqs_.clear();
            } else if (ev == "feed_broken") {
                const std::uint64_t sf = in_gap_ ? gap_seq_first_ : recovery_.next_seq();
                const std::uint64_t sl = in_gap_ ? gap_seq_last_ : recovery_.next_seq();
                const char* reason = from_tick ? "rerequest_unanswered" : "buffer_limit";
                log_event_raw("feed_broken",
                              "\"seq_first\":" + std::to_string(sf) +
                              ",\"seq_last\":" + std::to_string(sl) +
                              ",\"requests\":" + std::to_string(gap_requests_) +
                              ",\"reason\":" + json_escape(reason));
                in_gap_ = false;
                gap_requests_ = 0;
                pending_seqs_.clear();
            } else {
                log_event_raw(ev, "\"seq_first\":" + std::to_string(recovery_.next_seq()));
            }
        }
    }

    void record_snapshot(std::uint64_t seq) {
        for (const auto& sym : book_.symbols()) {
            const kit::Top t = book_.top(sym);
            std::string row = std::to_string(seq) + "," + sym + ",";
            if (t.bid_qty > 0) row += fmt_price(t.bid_px) + "," + std::to_string(t.bid_qty);
            else row += ",";
            row += ",";
            if (t.ask_qty > 0) row += fmt_price(t.ask_px) + "," + std::to_string(t.ask_qty);
            else row += ",";
            snap_rows_.push_back(std::move(row));
        }
        last_snap_seq_ = seq;
    }

    void write_status() {
        const std::string body =
            "{\"ts\":" + json_escape(utc_iso_us()) +
            ",\"component\":\"feed\""
            ",\"state\":" + json_escape(feed_state_name(recovery_.state())) +
            ",\"session\":" + json_escape(session_.empty() ? "KIT0000001" : session_) +
            ",\"next_seq\":" + std::to_string(recovery_.next_seq()) +
            ",\"buffered\":" + std::to_string(pending_seqs_.size()) +
            ",\"requests_sent\":" + std::to_string(requests_sent_) +
            ",\"duplicate_packets\":" + std::to_string(recovery_.duplicate_packets()) +
            ",\"reorders_healed\":" + std::to_string(reorders_healed_) +
            ",\"unknown_refs\":" + std::to_string(book_.unknown_refs()) +
            ",\"rx_dropped\":" + std::to_string(rx_dropped_) +
            ",\"rcvbuf_effective\":" + std::to_string(rcvbuf_effective_) + "}\n";
        write_file_atomic(status_path_, body);
    }

    void write_outputs() {
        write_status();

        const char* st = feed_state_name(recovery_.state());
        std::string csv = "symbol,bid_px,bid_qty,ask_px,ask_qty,state,last_seq\n";
        for (const auto& sym : book_.symbols()) {
            const kit::Top t = book_.top(sym);
            csv += sym + ",";
            if (t.bid_qty > 0) csv += fmt_price(t.bid_px) + "," + std::to_string(t.bid_qty);
            else csv += ",";
            csv += ",";
            if (t.ask_qty > 0) csv += fmt_price(t.ask_px) + "," + std::to_string(t.ask_qty);
            else csv += ",";
            csv += "," + std::string(st) + "," + std::to_string(last_applied_seq_) + "\n";
        }
        write_file_atomic(book_path_, csv);

        if (last_snap_seq_ != last_applied_seq_) {
            record_snapshot(last_applied_seq_);
        }
        std::string snaps;
        for (const auto& row : snap_rows_) {
            snaps += row + "\n";
        }
        write_file_atomic(snap_path_, snaps);
    }

    void log_event_raw(const std::string& event_name, const std::string& extra_fields) {
        std::string line = "{\"ts\":" + json_escape(utc_iso_us()) +
                           ",\"mono_ns\":" + std::to_string(mono_ns_now()) +
                           ",\"component\":\"feed\",\"event\":" + json_escape(event_name);
        if (!extra_fields.empty()) {
            line.push_back(',');
            line += extra_fields;
        }
        line += "}\n";
        write_all_fd(events_fd_, line.data(), line.size());
    }

    AdaptorConfig cfg_;
    std::string feed_dir_;
    std::string events_path_;
    std::string status_path_;
    std::string book_path_;
    std::string snap_path_;
    int events_fd_ = -1;
    int data_fd_ = -1;
    int req_fd_ = -1;
    int rcvbuf_effective_ = 0;
    sockaddr_in rereq_addr_{};

    kit::Recovery recovery_;
    kit::Book book_;
    std::string session_;
    std::uint64_t last_applied_seq_ = 0;
    std::uint64_t last_snap_seq_ = static_cast<std::uint64_t>(-1);
    std::uint64_t requests_sent_ = 0;
    std::uint64_t reorders_healed_ = 0;
    std::uint32_t rx_dropped_ = 0;
    std::int64_t last_status_ms_ = 0;
    std::vector<std::string> snap_rows_;

    std::set<std::uint64_t> pending_seqs_;
    std::unordered_map<std::uint64_t, std::string> ref_to_symbol_;
    std::uint64_t reorder_first_ = 0;
    std::uint64_t reorder_last_ = 0;
    bool in_gap_ = false;
    std::int64_t gap_start_ms_ = 0;
    std::uint64_t gap_seq_first_ = 0;
    std::uint64_t gap_seq_last_ = 0;
    std::uint64_t gap_requests_ = 0;
    std::map<char, std::uint64_t> gap_types_;
    std::set<std::string> gap_symbols_;
};

} // namespace

int main(int argc, char** argv) {
    AdaptorConfig cfg;
    std::string err;
    if (!parse_args(argc, argv, cfg, err)) {
        std::cerr << "adaptor error: " << err << "\n";
        return 3;
    }

    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);

    AdaptorApp app(cfg);
    if (app.init() != 0) {
        return 3;
    }
    return app.run();
}
