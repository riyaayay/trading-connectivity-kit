#include "fix_codec.hpp"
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
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <sstream>
#include <string>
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

bool parse_int(const std::string& s, int* out) {
    char* end = nullptr;
    errno = 0;
    const long v = std::strtol(s.c_str(), &end, 10);
    if (errno != 0 || end == s.c_str() || *end != '\0') return false;
    *out = static_cast<int>(v);
    return true;
}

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
    // First pass: check --config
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
    // Second pass: CLI overrides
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

class GatewayApp {
public:
    explicit GatewayApp(const GatewayConfig& cfg)
        : cfg_(cfg),
          gw_dir_(cfg.run_dir + "/gw"),
          wire_path_(gw_dir_ + "/wire.log"),
          events_path_(gw_dir_ + "/events.jsonl"),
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
        if (sock_path_.size() > sizeof(sockaddr_un::sun_path) - 1) {
            std::cerr << "gateway error: unix socket path exceeds 107 bytes: "
                      << sock_path_ << " (" << sock_path_.size() << " bytes)\n";
            return 3;
        }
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

        if (!open_ctl_socket()) {
            return 3;
        }

        log_event_raw("process_start",
                      "\"sender\":" + json_escape(cfg_.sender) +
                      ",\"target\":" + json_escape(cfg_.target) +
                      ",\"heartbtint\":" + std::to_string(cfg_.heartbtint) +
                      ",\"stale_after_s\":" + std::to_string(cfg_.stale_after_s));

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

            if (!stopping_ && !manual_logout_ &&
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
        return (session_.state() == kit::State::Halted) ? 2 : 0;
    }

private:
    bool open_ctl_socket() {
        ctl_fd_ = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
        if (ctl_fd_ < 0) {
            std::cerr << "gateway error: unix socket failed: " << std::strerror(errno) << "\n";
            return false;
        }
        ::unlink(sock_path_.c_str());
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::memcpy(addr.sun_path, sock_path_.c_str(), sock_path_.size() + 1);
        if (::bind(ctl_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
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
        if (manual_logout_ || stopping_ || session_.state() == kit::State::Halted) return;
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
                    apply_actions(session_.on_message(msg, now_ms), now_ms);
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

    void apply_actions(const kit::Actions& actions, std::int64_t now_ms) {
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
                    const std::string raw = kit::encode(body);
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
                case kit::Action::Deliver:
                case kit::Action::Resend:
                    break;
            }
        }
        if (want_disconnect) {
            // Best-effort flush (e.g., Logout frame) before closing socket.
            if (tcp_fd_ >= 0 && !tcp_outbuf_.empty()) {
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
            // One request per connection (<= 512 bytes), read with short poll.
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
            if (session_.state() == kit::State::Halted) {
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
        return "{\"ts\":" + json_escape(utc_iso_us()) +
               ",\"component\":\"gateway\""
               ",\"state\":" + json_escape(state_name(session_.state())) +
               ",\"next_out\":" + std::to_string(session_.next_out()) +
               ",\"next_in\":" + std::to_string(session_.next_in()) +
               ",\"orders\":[]"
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
    std::string gw_dir_;
    std::string wire_path_;
    std::string events_path_;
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

    bool manual_logout_ = false;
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
