#include "fix_codec.hpp"
#include "journal.hpp"
#include "orders.hpp"
#include "resend.hpp"
#include "session.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <exception>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

volatile std::sig_atomic_t g_stop = 0;

void handle_signal(int) {
    g_stop = 1;
}

const char* state_name(kit::State s) {
    switch (s) {
        case kit::State::Disconnected: return "Disconnected";
        case kit::State::LogonSent:    return "LogonSent";
        case kit::State::Active:       return "Active";
        case kit::State::Recovering:   return "Recovering";
        case kit::State::LogoutSent:   return "LogoutSent";
        case kit::State::Halted:       return "Halted";
    }
    return "Disconnected";
}

std::int64_t mono_ns_now() {
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::nanoseconds>(now).count();
}

std::int64_t mono_ms_now() {
    return mono_ns_now() / 1000000;
}

std::uint64_t utc_ns_now() {
    struct timespec ts{};
    clock_gettime(CLOCK_REALTIME, &ts);
    return static_cast<std::uint64_t>(ts.tv_sec) * 1000000000ull +
           static_cast<std::uint64_t>(ts.tv_nsec);
}

std::string utc_start_stamp() {
    struct timespec ts{};
    clock_gettime(CLOCK_REALTIME, &ts);
    std::tm utc_tm{};
    gmtime_r(&ts.tv_sec, &utc_tm);
    char buf[96];
    std::snprintf(buf, sizeof(buf), "%04d%02d%02dT%02d%02d%02d%03ld",
                  utc_tm.tm_year + 1900, utc_tm.tm_mon + 1, utc_tm.tm_mday,
                  utc_tm.tm_hour, utc_tm.tm_min, utc_tm.tm_sec,
                  ts.tv_nsec / 1000000);
    return std::string(buf);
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

std::string utc_wire_ns() {
    struct timespec ts{};
    clock_gettime(CLOCK_REALTIME, &ts);
    std::tm utc_tm{};
    gmtime_r(&ts.tv_sec, &utc_tm);
    char buf[96];
    std::snprintf(buf, sizeof(buf), "%04d%02d%02d-%02d:%02d:%02d.%09ld",
                  utc_tm.tm_year + 1900, utc_tm.tm_mon + 1, utc_tm.tm_mday,
                  utc_tm.tm_hour, utc_tm.tm_min, utc_tm.tm_sec, ts.tv_nsec);
    return std::string(buf);
}

std::string utc_fix_ms() {
    struct timespec ts{};
    clock_gettime(CLOCK_REALTIME, &ts);
    std::tm utc_tm{};
    gmtime_r(&ts.tv_sec, &utc_tm);
    char buf[96];
    std::snprintf(buf, sizeof(buf), "%04d%02d%02d-%02d:%02d:%02d.%03ld",
                  utc_tm.tm_year + 1900, utc_tm.tm_mon + 1, utc_tm.tm_mday,
                  utc_tm.tm_hour, utc_tm.tm_min, utc_tm.tm_sec,
                  ts.tv_nsec / 1000000);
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
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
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

std::string to_hex_prefix(const std::string& bytes, std::size_t max_bytes = 256) {
    static const char* kHex = "0123456789abcdef";
    const std::size_t n = std::min(bytes.size(), max_bytes);
    std::string out;
    out.reserve(n * 2);
    for (std::size_t i = 0; i < n; ++i) {
        const unsigned char b = static_cast<unsigned char>(bytes[i]);
        out.push_back(kHex[b >> 4]);
        out.push_back(kHex[b & 0x0F]);
    }
    return out;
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

std::string trim(const std::string& s) {
    std::size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    std::size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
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

bool valid_price_str(const std::string& s) {
    if (s.empty()) return false;
    std::size_t dot = std::string::npos;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '.') {
            if (dot != std::string::npos) return false;
            dot = i;
        } else if (s[i] < '0' || s[i] > '9') {
            return false;
        }
    }
    if (dot == 0 || dot + 1 == s.size()) return false;
    if (dot != std::string::npos && (s.size() - dot - 1) > 4) return false;
    return true;
}

struct GatewayConfig {
    std::string config_path = "config/gateway.conf";
    std::string run_dir;
    std::string host = "127.0.0.1";
    int port = 9878;
    std::string sender = "GW";
    std::string target = "EXCH";
    int heartbtint = 30;
    int stale_after_s = 10;
    int cancel_stale_after_s = 0;
    int resend_timeout_s = 5;
    int resend_retries = 2;
    bool reset_seq = false;
};

bool load_config_file(const std::string& path, GatewayConfig& cfg) {
    std::ifstream in(path);
    if (!in) return false;
    std::string line;
    while (std::getline(in, line)) {
        line = trim(line);
        if (line.empty() || line[0] == '#') continue;
        const std::size_t eq = line.find('=');
        if (eq == std::string::npos) return false;
        const std::string k = trim(line.substr(0, eq));
        const std::string v = trim(line.substr(eq + 1));
        if (k == "host") cfg.host = v;
        else if (k == "port") { if (!parse_int(v, &cfg.port)) return false; }
        else if (k == "sender_comp_id") cfg.sender = v;
        else if (k == "target_comp_id") cfg.target = v;
        else if (k == "heartbtint") { if (!parse_int(v, &cfg.heartbtint)) return false; }
        else if (k == "stale_after_s") { if (!parse_int(v, &cfg.stale_after_s)) return false; }
        else if (k == "cancel_stale_after_s") { if (!parse_int(v, &cfg.cancel_stale_after_s)) return false; }
        else if (k == "resend_timeout_s") { if (!parse_int(v, &cfg.resend_timeout_s)) return false; }
        else if (k == "resend_retries") { if (!parse_int(v, &cfg.resend_retries)) return false; }
        else return false;
    }
    return true;
}

bool parse_args(int argc, char** argv, GatewayConfig& cfg, std::string& err) {
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--config" && i + 1 < argc) {
            cfg.config_path = argv[++i];
        }
    }
    if (!load_config_file(cfg.config_path, cfg)) {
        err = "failed to load config file: " + cfg.config_path;
        return false;
    }
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        auto need_val = [&](std::string& dst) -> bool {
            if (i + 1 >= argc) {
                err = "missing value for " + arg;
                return false;
            }
            dst = argv[++i];
            return true;
        };
        std::string val;
        if (arg == "--config") {
            if (!need_val(val)) return false;
        } else if (arg == "--run-dir") {
            if (!need_val(cfg.run_dir)) return false;
        } else if (arg == "--port") {
            if (!need_val(val) || !parse_int(val, &cfg.port)) { err = "invalid --port"; return false; }
        } else if (arg == "--heartbtint") {
            if (!need_val(val) || !parse_int(val, &cfg.heartbtint)) { err = "invalid --heartbtint"; return false; }
        } else if (arg == "--stale-after") {
            if (!need_val(val) || !parse_int(val, &cfg.stale_after_s)) { err = "invalid --stale-after"; return false; }
        } else if (arg == "--cancel-stale-after") {
            if (!need_val(val) || !parse_int(val, &cfg.cancel_stale_after_s)) { err = "invalid --cancel-stale-after"; return false; }
        } else if (arg == "--resend-timeout") {
            if (!need_val(val) || !parse_int(val, &cfg.resend_timeout_s)) { err = "invalid --resend-timeout"; return false; }
        } else if (arg == "--resend-retries") {
            if (!need_val(val) || !parse_int(val, &cfg.resend_retries)) { err = "invalid --resend-retries"; return false; }
        } else if (arg == "--reset-seq") {
            cfg.reset_seq = true;
        } else {
            err = "unknown argument: " + arg;
            return false;
        }
    }
    if (cfg.run_dir.empty()) {
        err = "--run-dir is required";
        return false;
    }
    if (cfg.port <= 0 || cfg.port > 65535 || cfg.heartbtint <= 0) {
        err = "invalid port or heartbtint";
        return false;
    }
    return true;
}

struct OrderMeta {
    std::string symbol;
    std::string side;   // "BUY" or "SELL"
    std::string price;
    int qty = 0;
};

struct CancelRef {
    std::string orig_cl_ord_id;
    std::string cancel_id;
};

class GatewayApp {
public:
    explicit GatewayApp(const GatewayConfig& cfg)
        : cfg_(cfg),
          start_stamp_(utc_start_stamp()),
          gw_dir_(cfg.run_dir + "/gw"),
          wire_path_(gw_dir_ + "/wire.log"),
          events_path_(gw_dir_ + "/events.jsonl"),
          journal_path_(gw_dir_ + "/journal.bin"),
          status_path_(gw_dir_ + "/status.json"),
          sock_path_(gw_dir_ + "/gw.sock"),
          session_(kit::Config{cfg.sender, cfg.target, cfg.heartbtint,
                               cfg.resend_timeout_s, cfg.resend_retries}) {}

    ~GatewayApp() {
        close_tcp();
        if (ctl_fd_ >= 0) {
            ::close(ctl_fd_);
            ::unlink(sock_path_.c_str());
        }
        if (wire_fd_ >= 0) ::close(wire_fd_);
        if (events_fd_ >= 0) ::close(events_fd_);
    }

    int init() {
        if (!mkdir_p(gw_dir_)) {
            std::cerr << "gateway error: cannot create directory " << gw_dir_
                      << ": " << std::strerror(errno) << "\n";
            return 3;
        }

        wire_fd_ = ::open(wire_path_.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (wire_fd_ < 0) {
            std::cerr << "gateway error: cannot open " << wire_path_
                      << ": " << std::strerror(errno) << "\n";
            return 3;
        }
        events_fd_ = ::open(events_path_.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (events_fd_ < 0) {
            std::cerr << "gateway error: cannot open " << events_path_
                      << ": " << std::strerror(errno) << "\n";
            return 3;
        }

        // Open and replay journal before binding or connecting.
        try {
            journal_ = std::make_unique<kit::Journal>(journal_path_);
        } catch (const std::exception& e) {
            std::cerr << "gateway error: " << e.what() << "\n";
            return 3;
        }

        if (const char* crash_env = std::getenv("GW_CRASH_AFTER_JOURNAL")) {
            int seq_val = 0;
            if (parse_int(crash_env, &seq_val) && seq_val > 0) {
                crash_after_seq_ = static_cast<std::uint32_t>(seq_val);
            }
        }

        const auto& opened = journal_->opened();
        std::uint32_t next_out = 1;
        std::uint32_t next_in = 1;
        for (const auto& rec : opened.records) {
            replay_journal_record(rec);
            if (rec.next_out > 0) next_out = rec.next_out;
            if (rec.next_in > 0) next_in = rec.next_in;
        }
        session_.restore(next_out, next_in);

        if (!open_ctl_socket()) {
            return 3;
        }

        log_event_raw("process_start",
                      "\"sender\":" + json_escape(cfg_.sender) +
                      ",\"target\":" + json_escape(cfg_.target) +
                      ",\"heartbtint\":" + std::to_string(cfg_.heartbtint) +
                      ",\"stale_after_s\":" + std::to_string(cfg_.stale_after_s));

        const char* j_ev = opened.created ? "journal_created"
                          : (opened.truncated ? "journal_truncated" : "journal_restored");
        log_event_raw(j_ev,
                      "\"records\":" + std::to_string(opened.records.size()) +
                      ",\"next_out\":" + std::to_string(session_.next_out()) +
                      ",\"next_in\":" + std::to_string(session_.next_in()));

        if (cfg_.reset_seq) {
            for (const auto& cid : order_list_) {
                const kit::Order* ord = orders_.find(cid);
                if (ord && ord->exec_state == "PENDING_NEW") {
                    const std::string detail = "PENDING_NEW order across --reset-seq: " + cid;
                    last_error_ = detail;
                    log_event_raw("action_needed",
                                  "\"reason\":\"reset_seq_pending_order\",\"detail\":" + json_escape(detail));
                }
            }
            sent_history_.clear();
            sent_raw_.clear();
            in_proc_mono_ms_.clear();
            seq_to_order_.clear();
            seq_to_cancel_.clear();
            session_.restore(1, 1);
            send_reset_on_logon_ = true;
            kit::Record reset_rec{kit::Rec::RESET, utc_ns_now(), 1, 1, ""};
            if (!journal_->append(reset_rec)) {
                std::cerr << "gateway error: failed to append RESET record\n";
                return 3;
            }
        }

        write_status();
        last_status_ms_ = mono_ms_now();
        start_connect(last_status_ms_);
        return 0;
    }

    int run() {
        while (true) {
            const std::int64_t now_ms = mono_ms_now();

            if (g_stop && !stopping_) {
                begin_stop(now_ms);
            }

            if (stopping_) {
                if (tcp_fd_ < 0 || session_.state() == kit::State::Disconnected ||
                    session_.state() == kit::State::Halted) {
                    break;
                }
                if (now_ms >= stop_deadline_ms_) {
                    close_tcp();
                    apply_actions(session_.on_disconnected(now_ms), now_ms);
                    break;
                }
            }

            if (!stopping_ && !manual_logout_ && !halted_local_ &&
                tcp_fd_ < 0 && session_.state() == kit::State::Disconnected &&
                now_ms >= next_reconnect_ms_) {
                start_connect(now_ms);
            }

            std::vector<pollfd> fds;
            fds.push_back(pollfd{ctl_fd_, POLLIN, 0});
            if (tcp_fd_ >= 0) {
                short ev = POLLIN;
                if (tcp_connecting_ || !tcp_outbuf_.empty()) {
                    ev |= POLLOUT;
                }
                fds.push_back(pollfd{tcp_fd_, ev, 0});
            }

            const int rc = ::poll(fds.data(), static_cast<nfds_t>(fds.size()), 50);
            if (rc < 0) {
                if (errno == EINTR) continue;
                std::cerr << "gateway poll error: " << std::strerror(errno) << "\n";
                return 3;
            }

            const std::int64_t after_ms = mono_ms_now();

            if (fds[0].revents & POLLIN) {
                handle_ctl_accept(after_ms);
            }

            if (tcp_fd_ >= 0 && fds.size() > 1) {
                const short rev = fds[1].revents;
                if (tcp_connecting_ && (rev & (POLLOUT | POLLERR | POLLHUP))) {
                    handle_connect_complete(after_ms);
                } else {
                    if (rev & POLLIN) {
                        handle_tcp_read(after_ms);
                    }
                    if (tcp_fd_ >= 0 && !tcp_outbuf_.empty() && (rev & (POLLOUT | POLLERR | POLLHUP))) {
                        flush_tcp_outbuf(after_ms);
                    }
                    if (tcp_fd_ >= 0 && (rev & (POLLERR | POLLHUP))) {
                        handle_tcp_close(after_ms);
                    }
                }
            }

            if (tcp_fd_ >= 0 && !tcp_connecting_) {
                apply_actions(session_.on_tick(after_ms), after_ms);
                if (tcp_fd_ >= 0 && !tcp_outbuf_.empty()) {
                    flush_tcp_outbuf(after_ms);
                }
            }

            if (after_ms - last_status_ms_ >= 1000) {
                write_status();
                last_status_ms_ = after_ms;
            }
        }

        write_status();
        return (session_.state() == kit::State::Halted || halted_local_) ? 2 : 0;
    }

private:
    std::string next_cl_ord_id() {
        ++cl_ord_seq_;
        return "G" + start_stamp_ + "-" + std::to_string(cl_ord_seq_);
    }

    void record_order(const std::string& id, const std::string& symbol,
                      const std::string& side_word, int qty,
                      const std::string& price, std::uint32_t seq) {
        orders_.add(id, symbol, side_word, qty, price);
        order_meta_[id] = OrderMeta{symbol, side_word, price, qty};
        order_list_.push_back(id);
        if (seq > 0) seq_to_order_[seq] = id;
    }

    void record_sent(std::uint32_t seq, const std::string& type,
                     const std::string& cl_ord_id, const std::string& orig_id,
                     std::int64_t sent_ms, const std::string& raw,
                     std::int64_t mono_ms = -1) {
        if (seq == 0) return;
        sent_history_.push_back(kit::Sent{seq, type, cl_ord_id, orig_id, sent_ms});
        sent_raw_[seq] = raw;
        if (mono_ms >= 0) {
            in_proc_mono_ms_[seq] = mono_ms;
        }
    }

    void replay_journal_record(const kit::Record& rec) {
        if (rec.type == kit::Rec::OUT || rec.type == kit::Rec::IN) {
            kit::Decoder dec;
            const kit::Decoded d = dec.feed(rec.payload.data(), rec.payload.size());
            if (d.messages.empty()) return;
            const kit::Message& msg = d.messages[0];
            const std::string mt = msg.get(35);
            std::uint32_t seq = 0;
            parse_u32(msg.get(34), &seq);

            if (rec.type == kit::Rec::OUT) {
                const std::string cid = msg.get(11);
                const std::string orig = msg.get(41);
                record_sent(seq, mt, cid, orig,
                            static_cast<std::int64_t>(rec.utc_ns / 1000000ull),
                            rec.payload);
                if (mt == "D") {
                    int qty = 0;
                    parse_int(msg.get(38), &qty);
                    const std::string side_word = (msg.get(54) == "2") ? "SELL" : "BUY";
                    record_order(cid, msg.get(55), side_word, qty, msg.get(44), seq);
                } else if (mt == "F") {
                    orders_.request_cancel(orig, cid);
                    if (seq > 0) seq_to_cancel_[seq] = CancelRef{orig, cid};
                }
            } else {
                apply_app_message(msg, false);
            }
        } else if (rec.type == kit::Rec::MARK) {
            if (rec.payload.rfind("NOT_DELIVERED ", 0) == 0) {
                orders_.mark_not_delivered(rec.payload.substr(14));
            } else if (rec.payload.rfind("CANCEL_NOT_DELIVERED ", 0) == 0) {
                orders_.cancel_not_delivered(rec.payload.substr(21));
            }
        } else if (rec.type == kit::Rec::RESET) {
            sent_history_.clear();
            sent_raw_.clear();
            in_proc_mono_ms_.clear();
            seq_to_order_.clear();
            seq_to_cancel_.clear();
        }
    }

    void log_order_event(const std::string& ev, const std::string& cl_ord_id,
                         const std::string& from_state, const std::string& to_state,
                         const std::string& exec_id, const std::string& detail = "") {
        if (ev == "order_state") {
            log_event_raw("order_state",
                          "\"cl_ord_id\":" + json_escape(cl_ord_id) +
                          ",\"from\":" + json_escape(from_state) +
                          ",\"to\":" + json_escape(to_state) +
                          ",\"exec_id\":" + (exec_id.empty() ? "null" : json_escape(exec_id)));
        } else {
            log_event_raw(ev,
                          "\"cl_ord_id\":" + json_escape(cl_ord_id) +
                          ",\"detail\":" + json_escape(detail));
        }
    }

    void apply_app_message(const kit::Message& msg, bool emit_logs) {
        const std::string mt = msg.get(35);
        if (mt == "8") {
            kit::Report r;
            r.cl_ord_id = msg.get(11);
            r.orig_cl_ord_id = msg.get(41);
            r.exec_id = msg.get(17);
            const std::string et = msg.get(150);
            r.exec_type = et.empty() ? '\0' : et[0];
            parse_int(msg.get(14), &r.cum);
            parse_int(msg.get(151), &r.leaves);

            const std::string key = !r.orig_cl_ord_id.empty() ? r.orig_cl_ord_id : r.cl_ord_id;
            const kit::Order* before = orders_.find(key);
            const std::string prev_shown = before ? before->shown() : "";
            const kit::Events evs = orders_.on_report(r);
            if (!emit_logs) return;
            const kit::Order* after = orders_.find(key);
            const std::string next_shown = after ? after->shown() : prev_shown;
            for (const auto& ev : evs) {
                if (ev == "order_state") {
                    log_order_event(ev, key, prev_shown, next_shown, r.exec_id);
                } else {
                    log_order_event(ev, key, prev_shown, next_shown, r.exec_id,
                                    "exec_type=" + et + " exec_id=" + r.exec_id);
                }
            }
        } else if (mt == "9") {
            const std::string orig = msg.get(41);
            int reason = -1;
            parse_int(msg.get(102), &reason);
            const kit::Order* before = orders_.find(orig);
            const std::string prev_shown = before ? before->shown() : "";
            const kit::Events evs = orders_.on_cancel_reject(orig, reason);
            if (!emit_logs) return;
            const kit::Order* after = orders_.find(orig);
            const std::string next_shown = after ? after->shown() : prev_shown;
            for (const auto& ev : evs) {
                log_order_event(ev, orig, prev_shown, next_shown, "",
                                "cxl_rej_reason=" + std::to_string(reason) +
                                (msg.get(58).empty() ? "" : " text=" + msg.get(58)));
            }
        } else if (mt == "3" || mt == "j") {
            std::uint32_t ref_seq = 0;
            if (!parse_u32(msg.get(45), &ref_seq)) return;
            auto oit = seq_to_order_.find(ref_seq);
            if (oit != seq_to_order_.end()) {
                const std::string& oid = oit->second;
                const kit::Order* before = orders_.find(oid);
                const std::string prev_shown = before ? before->shown() : "";
                const kit::Events evs = orders_.on_reject(oid);
                if (!emit_logs) return;
                const kit::Order* after = orders_.find(oid);
                const std::string next_shown = after ? after->shown() : prev_shown;
                for (const auto& ev : evs) {
                    log_order_event(ev, oid, prev_shown, next_shown, "");
                }
                return;
            }
            // Approved decision 10: reject of a pending cancel clears pending_cancel.
            auto cit = seq_to_cancel_.find(ref_seq);
            if (cit != seq_to_cancel_.end()) {
                orders_.on_cancel_reject(cit->second.orig_cl_ord_id, 99);
            }
        }
    }

    bool open_ctl_socket() {
        ctl_fd_ = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
        if (ctl_fd_ < 0) {
            std::cerr << "gateway error: unix socket failed: " << std::strerror(errno) << "\n";
            return false;
        }
        ::unlink(sock_path_.c_str());
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        int bind_rc = -1;
        int bind_errno = 0;
        if (sock_path_.size() <= sizeof(sockaddr_un::sun_path) - 1) {
            std::memcpy(addr.sun_path, sock_path_.c_str(), sock_path_.size() + 1);
            bind_rc = ::bind(ctl_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
            bind_errno = errno;
        } else {
            // Linux sockaddr_un::sun_path is limited to 108 bytes (107 + NUL);
            // bind using the short basename after temporarily entering gw_dir_.
            const char* base = "gw.sock";
            const int saved_cwd = ::open(".", O_RDONLY | O_DIRECTORY);
            if (saved_cwd < 0) {
                bind_errno = errno;
            } else if (::chdir(gw_dir_.c_str()) != 0) {
                bind_errno = errno;
                ::close(saved_cwd);
            } else {
                std::memcpy(addr.sun_path, base, std::strlen(base) + 1);
                bind_rc = ::bind(ctl_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
                bind_errno = errno;
                const int restore_rc = ::fchdir(saved_cwd);
                (void)restore_rc;
                ::close(saved_cwd);
            }
        }
        if (bind_rc != 0) {
            errno = bind_errno;
            std::cerr << "gateway error: bind " << sock_path_ << " failed: "
                      << std::strerror(errno) << "\n";
            return false;
        }
        if (::chmod(sock_path_.c_str(), 0600) != 0) {
            std::cerr << "gateway error: chmod 0600 " << sock_path_ << " failed: "
                      << std::strerror(errno) << "\n";
            return false;
        }
        if (::listen(ctl_fd_, 16) != 0) {
            std::cerr << "gateway error: listen " << sock_path_ << " failed: "
                      << std::strerror(errno) << "\n";
            return false;
        }
        return true;
    }

    void close_tcp() {
        if (tcp_fd_ >= 0) {
            ::close(tcp_fd_);
            tcp_fd_ = -1;
        }
        tcp_connecting_ = false;
        tcp_outbuf_.clear();
        decoder_ = std::make_unique<kit::Decoder>();
    }

    void schedule_reconnect(std::int64_t now_ms) {
        if (manual_logout_ || stopping_ || halted_local_ ||
            session_.state() == kit::State::Halted) return;
        next_reconnect_ms_ = now_ms + backoff_ms_;
        backoff_ms_ = std::min<std::int64_t>(backoff_ms_ * 2, 30000);
    }

    void start_connect(std::int64_t now_ms) {
        close_tcp();
        tcp_fd_ = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
        if (tcp_fd_ < 0) {
            schedule_reconnect(now_ms);
            return;
        }
        int one = 1;
        ::setsockopt(tcp_fd_, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(static_cast<uint16_t>(cfg_.port));
        if (::inet_pton(AF_INET, cfg_.host.c_str(), &addr.sin_addr) != 1) {
            last_error_ = "invalid host address: " + cfg_.host;
            close_tcp();
            schedule_reconnect(now_ms);
            return;
        }

        const int rc = ::connect(tcp_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        if (rc == 0) {
            tcp_connecting_ = false;
            apply_actions(session_.on_connected(now_ms), now_ms);
            flush_tcp_outbuf(now_ms);
        } else if (errno == EINPROGRESS) {
            tcp_connecting_ = true;
        } else {
            close_tcp();
            schedule_reconnect(now_ms);
        }
    }

    void handle_connect_complete(std::int64_t now_ms) {
        int err = 0;
        socklen_t len = sizeof(err);
        if (::getsockopt(tcp_fd_, SOL_SOCKET, SO_ERROR, &err, &len) != 0 || err != 0) {
            close_tcp();
            schedule_reconnect(now_ms);
            return;
        }
        tcp_connecting_ = false;
        apply_actions(session_.on_connected(now_ms), now_ms);
        flush_tcp_outbuf(now_ms);
    }

    void handle_tcp_close(std::int64_t now_ms) {
        close_tcp();
        apply_actions(session_.on_disconnected(now_ms), now_ms);
        schedule_reconnect(now_ms);
    }

    void handle_tcp_read(std::int64_t now_ms) {
        char buf[16384];
        while (tcp_fd_ >= 0) {
            const ssize_t n = ::recv(tcp_fd_, buf, sizeof(buf), 0);
            if (n > 0) {
                kit::Decoded dec = decoder_->feed(buf, static_cast<std::size_t>(n));
                for (const auto& g : dec.garbled) {
                    log_event_raw("garbled",
                                  "\"reason\":" + json_escape(g.reason) +
                                  ",\"declared\":" + json_escape(g.declared) +
                                  ",\"computed\":" + json_escape(g.computed) +
                                  ",\"len\":" + std::to_string(g.bytes.size()) +
                                  ",\"hex\":" + json_escape(to_hex_prefix(g.bytes)));
                }
                for (const auto& msg : dec.messages) {
                    log_wire(msg.raw);
                    const std::uint32_t prev_in = session_.next_in();
                    const kit::Actions acts = session_.on_message(msg, now_ms);
                    bool delivered_app = false;
                    for (const auto& a : acts) {
                        if (a.kind == kit::Action::Deliver) {
                            delivered_app = true;
                            apply_app_message(msg, true);
                        }
                    }
                    // Journal inbound AFTER applying, only if accepted (advanced next_in).
                    if (session_.next_in() > prev_in && journal_) {
                        kit::Record rec{kit::Rec::IN, utc_ns_now(),
                                        session_.next_out(), session_.next_in(), msg.raw};
                        if (!journal_->append(rec)) {
                            halted_local_ = true;
                            last_error_ = "journal_write_failed";
                            log_event_raw("action_needed",
                                          "\"reason\":\"journal_write_failed\",\"detail\":\"inbound append failed\"");
                            close_tcp();
                            write_status();
                            break;
                        }
                    }
                    apply_actions(acts, now_ms);
                    if (delivered_app) {
                        write_status();
                        last_status_ms_ = now_ms;
                    }
                    if (tcp_fd_ < 0) break;
                }
                if (tcp_fd_ >= 0 && !tcp_outbuf_.empty()) {
                    flush_tcp_outbuf(now_ms);
                }
            } else if (n == 0) {
                handle_tcp_close(now_ms);
                return;
            } else {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) return;
                handle_tcp_close(now_ms);
                return;
            }
        }
    }

    void flush_tcp_outbuf(std::int64_t now_ms) {
        while (tcp_fd_ >= 0 && !tcp_outbuf_.empty()) {
            const ssize_t n = ::send(tcp_fd_, tcp_outbuf_.data(), tcp_outbuf_.size(), MSG_NOSIGNAL);
            if (n > 0) {
                tcp_outbuf_.erase(0, static_cast<std::size_t>(n));
            } else if (n < 0) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) return;
                handle_tcp_close(now_ms);
                return;
            }
        }
    }

    void answer_resend(std::uint32_t begin, std::uint32_t end, std::int64_t) {
        const std::uint32_t last_sent = sent_history_.empty() ? 0 : sent_history_.back().seq;
        log_event_raw("resend_received",
                      "\"begin\":" + std::to_string(begin) +
                      ",\"end\":" + std::to_string(end) +
                      ",\"last_sent\":" + std::to_string(last_sent));

        const std::uint64_t now_utc_ns = utc_ns_now();
        const std::int64_t now_utc_ms = static_cast<std::int64_t>(now_utc_ns / 1000000ull);
        const std::int64_t now_mono_ms = mono_ms_now();
        // Use monotonic elapsed time for in-process messages (immune to wall-clock steps)
        // while keeping journal UTC timestamps for messages restored across restarts (§4.4).
        std::vector<kit::Sent> effective_sent = sent_history_;
        for (auto& s : effective_sent) {
            auto mit = in_proc_mono_ms_.find(s.seq);
            if (mit != in_proc_mono_ms_.end()) {
                s.sent_ms = now_utc_ms - (now_mono_ms - mit->second);
            }
        }
        const kit::Plan plan = kit::plan_resend(effective_sent, orders_, now_utc_ms,
                                                cfg_.stale_after_s, cfg_.cancel_stale_after_s,
                                                begin, end);

        auto find_sent_by_order = [&](const std::string& cid, const std::string& type) -> const kit::Sent* {
            for (const auto& s : effective_sent) {
                if (s.type == type) {
                    if (type == "D" && s.cl_ord_id == cid) return &s;
                    if (type == "F" && s.orig_id == cid) return &s;
                }
            }
            return nullptr;
        };

        // Write MARK records BEFORE sending gap fills (§4.4).
        for (const auto& cid : plan.not_delivered) {
            if (journal_) {
                kit::Record rec{kit::Rec::MARK, now_utc_ns,
                                session_.next_out(), session_.next_in(),
                                "NOT_DELIVERED " + cid};
                if (!journal_->append(rec)) {
                    halted_local_ = true;
                    last_error_ = "journal_write_failed";
                    log_event_raw("action_needed",
                                  "\"reason\":\"journal_write_failed\",\"detail\":\"mark append failed\"");
                    return;
                }
            }
            orders_.mark_not_delivered(cid);
            const kit::Sent* s = find_sent_by_order(cid, "D");
            const std::uint32_t sseq = s ? s->seq : 0;
            const std::int64_t age_ms = s ? (now_utc_ms - s->sent_ms) : 0;
            log_event_raw("order_not_delivered",
                          "\"cl_ord_id\":" + json_escape(cid) +
                          ",\"seq\":" + std::to_string(sseq) +
                          ",\"age_ms\":" + std::to_string(age_ms) +
                          ",\"limit_ms\":" + std::to_string(static_cast<std::int64_t>(cfg_.stale_after_s) * 1000));
        }

        for (const auto& orig_id : plan.cancel_not_delivered) {
            if (journal_) {
                kit::Record rec{kit::Rec::MARK, now_utc_ns,
                                session_.next_out(), session_.next_in(),
                                "CANCEL_NOT_DELIVERED " + orig_id};
                if (!journal_->append(rec)) {
                    halted_local_ = true;
                    last_error_ = "journal_write_failed";
                    log_event_raw("action_needed",
                                  "\"reason\":\"journal_write_failed\",\"detail\":\"mark append failed\"");
                    return;
                }
            }
            const kit::Sent* s = find_sent_by_order(orig_id, "F");
            const std::uint32_t sseq = s ? s->seq : 0;
            const std::int64_t age_ms = s ? (now_utc_ms - s->sent_ms) : 0;
            orders_.cancel_not_delivered(orig_id);
            log_event_raw("cancel_not_delivered",
                          "\"cl_ord_id\":" + json_escape(orig_id) +
                          ",\"seq\":" + std::to_string(sseq) +
                          ",\"age_ms\":" + std::to_string(age_ms) +
                          ",\"limit_ms\":" + std::to_string(static_cast<std::int64_t>(cfg_.cancel_stale_after_s) * 1000));
        }

        for (const auto& cid : plan.skipped_ack) {
            const kit::Sent* s = find_sent_by_order(cid, "D");
            log_event_raw("resend_skipped_acknowledged",
                          "\"cl_ord_id\":" + json_escape(cid) +
                          ",\"seq\":" + std::to_string(s ? s->seq : 0));
        }

        // Send replays and merged GapFills in ascending sequence order (not journaled).
        std::size_t ri = 0;
        std::size_t gi = 0;
        const std::string now_fix = utc_fix_ms();
        while (ri < plan.replay.size() || gi < plan.gapfill.size()) {
            const bool pick_replay = (gi >= plan.gapfill.size()) ||
                                     (ri < plan.replay.size() && plan.replay[ri] < plan.gapfill[gi].first);
            if (pick_replay) {
                const std::uint32_t seq = plan.replay[ri++];
                auto it = sent_raw_.find(seq);
                if (it != sent_raw_.end()) {
                    const std::string rtx = kit::retransmit(it->second, now_fix);
                    if (!rtx.empty()) {
                        log_wire(rtx);
                        tcp_outbuf_ += rtx;
                    }
                }
            } else {
                const auto range = plan.gapfill[gi++];
                const kit::Fields body = {
                    {35, "4"},
                    {49, cfg_.sender},
                    {56, cfg_.target},
                    {34, std::to_string(range.first)},
                    {43, "Y"},
                    {52, now_fix},
                    {122, now_fix},
                    {123, "Y"},
                    {36, std::to_string(range.second + 1)},
                };
                const std::string gf = kit::encode(body);
                log_wire(gf);
                tcp_outbuf_ += gf;
            }
        }

        std::string replayed_json = "[";
        for (std::size_t i = 0; i < plan.replay.size(); ++i) {
            if (i > 0) replayed_json.push_back(',');
            replayed_json += std::to_string(plan.replay[i]);
        }
        replayed_json.push_back(']');

        std::string gapfilled_json = "[";
        for (std::size_t i = 0; i < plan.gapfill.size(); ++i) {
            if (i > 0) gapfilled_json.push_back(',');
            gapfilled_json += "[" + std::to_string(plan.gapfill[i].first) + "," +
                              std::to_string(plan.gapfill[i].second) + "]";
        }
        gapfilled_json.push_back(']');

        log_event_raw("resend_answered",
                      "\"replayed\":" + replayed_json +
                      ",\"gapfilled\":" + gapfilled_json);
    }

    bool apply_actions(const kit::Actions& actions, std::int64_t now_ms,
                       bool* journal_failed = nullptr) {
        if (journal_failed) *journal_failed = false;
        bool status_dirty = false;
        bool want_disconnect = false;
        for (const auto& a : actions) {
            switch (a.kind) {
                case kit::Action::Send: {
                    kit::Fields body;
                    body.emplace_back(35, a.name);
                    body.emplace_back(49, cfg_.sender);
                    body.emplace_back(56, cfg_.target);
                    body.emplace_back(34, std::to_string(a.seq));
                    body.emplace_back(52, utc_fix_ms());
                    for (const auto& kv : a.body) {
                        body.emplace_back(kv.first, kv.second);
                    }
                    if (send_reset_on_logon_ && a.name == "A" && a.seq == 1) {
                        body.emplace_back(141, "Y");
                        send_reset_on_logon_ = false;
                    }
                    const std::string raw = kit::encode(body);
                    const std::uint64_t now_utc_ns = utc_ns_now();
                    // Outbound order of work (§4.7): append to journal FIRST, then send.
                    if (journal_) {
                        kit::Record rec{kit::Rec::OUT, now_utc_ns,
                                        a.seq + 1, session_.next_in(), raw};
                        if (!journal_->append(rec)) {
                            if (journal_failed) *journal_failed = true;
                            halted_local_ = true;
                            last_error_ = "journal_write_failed";
                            log_event_raw("action_needed",
                                          "\"reason\":\"journal_write_failed\",\"detail\":\"outbound append failed\"");
                            want_disconnect = true;
                            status_dirty = true;
                            break;
                        }
                    }
                    if (crash_after_seq_ > 0 && a.seq == crash_after_seq_) {
                        std::raise(SIGKILL);
                    }
                    std::string cid, orig;
                    auto cit = a.body.find(11);
                    if (cit != a.body.end()) cid = cit->second;
                    auto oit = a.body.find(41);
                    if (oit != a.body.end()) orig = oit->second;
                    record_sent(a.seq, a.name, cid, orig,
                                static_cast<std::int64_t>(now_utc_ns / 1000000ull),
                                raw, now_ms);
                    log_wire(raw);
                    tcp_outbuf_ += raw;
                    break;
                }
                case kit::Action::Event: {
                    std::string extra;
                    for (const auto& kv : a.detail) {
                        if (!extra.empty()) extra.push_back(',');
                        extra += json_escape(kv.first) + ":" + json_escape(kv.second);
                    }
                    log_event_raw(a.name, extra);
                    if (a.name == "state_change") {
                        status_dirty = true;
                        auto it = a.detail.find("to");
                        if (it != a.detail.end() && it->second == "Active") {
                            backoff_ms_ = 1000;
                        }
                    } else if (a.name == "action_needed" || a.name == "logon_refused") {
                        auto it = a.detail.find("detail");
                        if (it == a.detail.end()) it = a.detail.find("text");
                        if (it != a.detail.end()) last_error_ = it->second;
                        status_dirty = true;
                    }
                    break;
                }
                case kit::Action::Disconnect: {
                    want_disconnect = true;
                    break;
                }
                case kit::Action::Resend: {
                    answer_resend(a.begin, a.end, now_ms);
                    if (halted_local_) {
                        want_disconnect = true;
                        status_dirty = true;
                    }
                    break;
                }
                case kit::Action::Deliver:
                    break;
            }
        }
        if (want_disconnect) {
            if (!halted_local_ && tcp_fd_ >= 0 && !tcp_outbuf_.empty()) {
                ::send(tcp_fd_, tcp_outbuf_.data(), tcp_outbuf_.size(), MSG_NOSIGNAL);
                tcp_outbuf_.clear();
            }
            close_tcp();
            schedule_reconnect(now_ms);
            status_dirty = true;
        }
        if (status_dirty) {
            write_status();
            last_status_ms_ = now_ms;
        }
        return !halted_local_;
    }

    void begin_stop(std::int64_t now_ms) {
        stopping_ = true;
        stop_deadline_ms_ = now_ms + 2000;
        if (tcp_fd_ >= 0 && !tcp_connecting_ &&
            session_.state() != kit::State::Disconnected &&
            session_.state() != kit::State::Halted &&
            session_.state() != kit::State::LogoutSent) {
            apply_actions(session_.logout(now_ms), now_ms);
            flush_tcp_outbuf(now_ms);
        }
    }

    void handle_ctl_accept(std::int64_t now_ms) {
        while (true) {
            const int cfd = ::accept(ctl_fd_, nullptr, nullptr);
            if (cfd < 0) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) return;
                return;
            }
            std::string req;
            char buf[514];
            bool overflow = false;
            const std::int64_t deadline = mono_ms_now() + 500;
            while (mono_ms_now() < deadline) {
                pollfd pfd{cfd, POLLIN, 0};
                const int rc = ::poll(&pfd, 1, 50);
                if (rc <= 0) break;
                const ssize_t n = ::read(cfd, buf, sizeof(buf));
                if (n <= 0) break;
                req.append(buf, static_cast<std::size_t>(n));
                if (req.size() > 512) {
                    overflow = true;
                    break;
                }
                if (req.find('\n') != std::string::npos) break;
            }
            const std::string reply = handle_ctl_command(trim(req), overflow, now_ms) + "\n";
            write_all_fd(cfd, reply.data(), reply.size());
            ::close(cfd);
        }
    }

    std::string handle_ctl_command(const std::string& line, bool overflow, std::int64_t now_ms) {
        if (overflow || line.empty()) {
            return "{\"ok\":false,\"error\":\"bad_request\"}";
        }
        std::istringstream iss(line);
        std::string verb;
        iss >> verb;

        if (verb == "STATUS") {
            return build_status_json();
        }
        if (verb == "NEW") {
            std::string symbol, side_word, qty_str, price_str, extra;
            if (!(iss >> symbol >> side_word >> qty_str >> price_str) || (iss >> extra)) {
                return "{\"ok\":false,\"error\":\"bad_request\"}";
            }
            if (side_word != "BUY" && side_word != "SELL") {
                return "{\"ok\":false,\"error\":\"bad_request\"}";
            }
            int qty = 0;
            if (!parse_int(qty_str, &qty) || qty <= 0 || !valid_price_str(price_str)) {
                return "{\"ok\":false,\"error\":\"bad_request\"}";
            }
            if (session_.state() != kit::State::Active || halted_local_) {
                return "{\"ok\":false,\"error\":\"session_not_active\"}";
            }

            const std::string cid = next_cl_ord_id();
            const std::string side_fix = (side_word == "BUY") ? "1" : "2";
            const std::map<int, std::string> body = {
                {11, cid},
                {55, symbol},
                {54, side_fix},
                {60, utc_fix_ms()},
                {38, std::to_string(qty)},
                {40, "2"},
                {44, price_str},
            };
            const kit::Actions acts = session_.send_app("D", body, now_ms);
            if (acts.empty()) {
                return "{\"ok\":false,\"error\":\"session_not_active\"}";
            }
            bool jfail = false;
            apply_actions(acts, now_ms, &jfail);
            if (jfail) {
                return "{\"ok\":false,\"error\":\"journal_write_failed\"}";
            }
            record_order(cid, symbol, side_word, qty, price_str, acts[0].seq);
            log_order_event("order_state", cid, "", "PENDING_NEW", "");
            flush_tcp_outbuf(now_ms);
            write_status();
            last_status_ms_ = now_ms;
            return "{\"ok\":true,\"cl_ord_id\":" + json_escape(cid) + "}";
        }
        if (verb == "CANCEL") {
            std::string orig_id, extra;
            if (!(iss >> orig_id) || (iss >> extra)) {
                return "{\"ok\":false,\"error\":\"bad_request\"}";
            }
            if (session_.state() != kit::State::Active || halted_local_) {
                return "{\"ok\":false,\"error\":\"session_not_active\"}";
            }
            const kit::Order* ord = orders_.find(orig_id);
            if (ord == nullptr) {
                return "{\"ok\":false,\"error\":\"unknown_order\"}";
            }
            if (ord->exec_state != "NEW" && ord->exec_state != "PARTIAL") {
                return "{\"ok\":false,\"error\":\"not_cancellable\"}";
            }
            if (ord->pending_cancel) {
                return "{\"ok\":false,\"error\":\"cancel_already_pending\"}";
            }
            const auto mit = order_meta_.find(orig_id);
            if (mit == order_meta_.end()) {
                return "{\"ok\":false,\"error\":\"unknown_order\"}";
            }
            const OrderMeta& meta = mit->second;
            const std::string cancel_id = next_cl_ord_id();
            const std::string side_fix = (meta.side == "BUY") ? "1" : "2";
            const std::map<int, std::string> body = {
                {41, orig_id},
                {11, cancel_id},
                {55, meta.symbol},
                {54, side_fix},
                {60, utc_fix_ms()},
                {38, std::to_string(meta.qty)},
            };
            const kit::Actions acts = session_.send_app("F", body, now_ms);
            if (acts.empty()) {
                return "{\"ok\":false,\"error\":\"session_not_active\"}";
            }
            bool jfail = false;
            apply_actions(acts, now_ms, &jfail);
            if (jfail) {
                return "{\"ok\":false,\"error\":\"journal_write_failed\"}";
            }
            const std::string prev_shown = ord->shown();
            orders_.request_cancel(orig_id, cancel_id);
            seq_to_cancel_[acts[0].seq] = CancelRef{orig_id, cancel_id};
            log_order_event("order_state", orig_id, prev_shown, "PENDING_CANCEL", "");
            flush_tcp_outbuf(now_ms);
            write_status();
            last_status_ms_ = now_ms;
            return "{\"ok\":true,\"cl_ord_id\":" + json_escape(cancel_id) + "}";
        }
        if (verb == "LOGOUT") {
            manual_logout_ = true;
            if (tcp_fd_ >= 0 && !tcp_connecting_) {
                apply_actions(session_.logout(now_ms), now_ms);
                flush_tcp_outbuf(now_ms);
            } else if (tcp_fd_ >= 0 && tcp_connecting_) {
                close_tcp();
            }
            return "{\"ok\":true}";
        }
        if (verb == "LOGON") {
            if (session_.state() == kit::State::Halted || halted_local_) {
                return "{\"ok\":false,\"error\":\"session_not_active\"}";
            }
            manual_logout_ = false;
            backoff_ms_ = 1000;
            next_reconnect_ms_ = now_ms;
            if (tcp_fd_ < 0 && session_.state() == kit::State::Disconnected) {
                start_connect(now_ms);
            }
            return "{\"ok\":true}";
        }
        if (verb == "STOP") {
            begin_stop(now_ms);
            return "{\"ok\":true}";
        }
        return "{\"ok\":false,\"error\":\"bad_request\"}";
    }

    void log_wire(const std::string& raw) {
        const std::string line = utc_wire_ns() + " : " + raw + "\n";
        write_all_fd(wire_fd_, line.data(), line.size());
    }

    void log_event_raw(const std::string& event_name, const std::string& extra_fields) {
        std::string line = "{\"ts\":" + json_escape(utc_iso_us()) +
                           ",\"mono_ns\":" + std::to_string(mono_ns_now()) +
                           ",\"component\":\"gateway\",\"event\":" + json_escape(event_name);
        if (!extra_fields.empty()) {
            line.push_back(',');
            line += extra_fields;
        }
        line += "}\n";
        write_all_fd(events_fd_, line.data(), line.size());
    }

    std::string build_status_json() const {
        std::string orders_json = "[";
        bool first = true;
        for (const auto& cid : order_list_) {
            const kit::Order* ord = orders_.find(cid);
            const auto mit = order_meta_.find(cid);
            if (!ord || mit == order_meta_.end()) continue;
            if (!first) orders_json.push_back(',');
            first = false;
            const OrderMeta& m = mit->second;
            orders_json += "{\"cl_ord_id\":" + json_escape(cid) +
                           ",\"symbol\":" + json_escape(m.symbol) +
                           ",\"side\":" + json_escape(m.side) +
                           ",\"qty\":" + std::to_string(ord->qty) +
                           ",\"price\":" + json_escape(m.price) +
                           ",\"state\":" + json_escape(ord->shown()) +
                           ",\"cum_qty\":" + std::to_string(ord->cum) +
                           ",\"leaves_qty\":" + std::to_string(ord->leaves) + "}";
        }
        orders_json.push_back(']');

        const char* st_str = halted_local_ ? "Halted" : state_name(session_.state());
        return "{\"ts\":" + json_escape(utc_iso_us()) +
               ",\"component\":\"gateway\""
               ",\"state\":" + json_escape(st_str) +
               ",\"next_out\":" + std::to_string(session_.next_out()) +
               ",\"next_in\":" + std::to_string(session_.next_in()) +
               ",\"orders\":" + orders_json +
               ",\"last_error\":" + (last_error_.empty() ? "null" : json_escape(last_error_)) +
               "}";
    }

    void write_status() {
        const std::string tmp = status_path_ + ".tmp";
        const std::string body = build_status_json() + "\n";
        const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) return;
        const bool ok = write_all_fd(fd, body.data(), body.size());
        ::close(fd);
        if (ok) {
            ::rename(tmp.c_str(), status_path_.c_str());
        } else {
            ::unlink(tmp.c_str());
        }
    }

    GatewayConfig cfg_;
    std::string start_stamp_;
    std::string gw_dir_;
    std::string wire_path_;
    std::string events_path_;
    std::string journal_path_;
    std::string status_path_;
    std::string sock_path_;
    int wire_fd_ = -1;
    int events_fd_ = -1;
    int ctl_fd_ = -1;
    int tcp_fd_ = -1;
    bool tcp_connecting_ = false;
    std::string tcp_outbuf_;
    std::unique_ptr<kit::Decoder> decoder_ = std::make_unique<kit::Decoder>();
    kit::Session session_;
    std::unique_ptr<kit::Journal> journal_;
    kit::OrderStore orders_;
    std::unordered_map<std::string, OrderMeta> order_meta_;
    std::vector<std::string> order_list_;
    std::unordered_map<std::uint32_t, std::string> seq_to_order_;
    std::unordered_map<std::uint32_t, CancelRef> seq_to_cancel_;
    std::vector<kit::Sent> sent_history_;
    std::unordered_map<std::uint32_t, std::string> sent_raw_;
    std::unordered_map<std::uint32_t, std::int64_t> in_proc_mono_ms_;
    std::uint64_t cl_ord_seq_ = 0;

    bool manual_logout_ = false;
    bool halted_local_ = false;
    bool send_reset_on_logon_ = false;
    std::uint32_t crash_after_seq_ = 0;
    bool stopping_ = false;
    std::int64_t stop_deadline_ms_ = 0;
    std::int64_t backoff_ms_ = 1000;
    std::int64_t next_reconnect_ms_ = 0;
    std::int64_t last_status_ms_ = 0;
    std::string last_error_;
};

} // namespace

int main(int argc, char** argv) {
    GatewayConfig cfg;
    std::string err;
    if (!parse_args(argc, argv, cfg, err)) {
        std::cerr << "gateway error: " << err << "\n";
        return 3;
    }

    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);
    std::signal(SIGPIPE, SIG_IGN);

    GatewayApp app(cfg);
    if (app.init() != 0) {
        return 3;
    }
    return app.run();
}
