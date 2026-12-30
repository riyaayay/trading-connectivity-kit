#pragma once
#include <cstdint>
#include <map>
#include "fix_codec.hpp"
namespace kit {
struct Config {
    std::string sender = "GW", target = "EXCH";
    int heartbtint = 30, resend_timeout_s = 5, resend_retries = 2;
};
enum class State { Disconnected, LogonSent, Active, Recovering, LogoutSent, Halted };
struct Action {
    enum Kind { Send, Deliver, Disconnect, Event, Resend };
    Kind kind;
    std::string name;                          // Send: MsgType. Event: event name
    std::uint32_t seq = 0, begin = 0, end = 0; // Send: seq. Resend: begin, end
    std::map<int, std::string> body;           // Send: non-header fields
    std::map<std::string, std::string> detail; // Event fields
};
using Actions = std::vector<Action>;
class Session {
public:
    explicit Session(Config); ~Session();
    void restore(std::uint32_t next_out, std::uint32_t next_in);
    Actions on_connected(std::int64_t now_ms);
    Actions on_disconnected(std::int64_t now_ms);
    Actions on_message(const Message&, std::int64_t now_ms);
    Actions on_tick(std::int64_t now_ms);
    Actions logout(std::int64_t now_ms);
    Actions send_app(const std::string& type, const std::map<int, std::string>& body,
                     std::int64_t now_ms);     // empty unless Active
    State state() const;
    std::uint32_t next_in() const;
    std::uint32_t next_out() const;
private:
    struct Impl; std::unique_ptr<Impl> p_;
};
}