#pragma once
#include <memory>
#include <string>
#include <utility>
#include <vector>
namespace kit {
using Fields = std::vector<std::pair<int, std::string>>;
struct Message {
    Fields fields;              // every field, 8 through 10, in order
    std::string raw;
    std::string get(int tag) const {
        for (auto& f : fields) if (f.first == tag) return f.second;
        return "";
    }
};
struct Garbled { std::string reason, declared, computed, bytes; }; // checksum | body_length | header
struct Decoded { std::vector<Message> messages; std::vector<Garbled> garbled; };
class Decoder {
public:
    Decoder(); ~Decoder();
    Decoded feed(const char* data, std::size_t n);
private:
    struct Impl; std::unique_ptr<Impl> p_;
};
std::string encode(const Fields& body);   // body starts with 35; adds 8, 9, 10
std::string retransmit(const std::string& raw, const std::string& sending_time); // 43=Y, 122, new 52
}