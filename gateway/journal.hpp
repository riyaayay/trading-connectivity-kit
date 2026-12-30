#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>
namespace kit {
enum class Rec : std::uint8_t { OUT = 1, IN = 2, MARK = 3, RESET = 4 };
struct Record { Rec type; std::uint64_t utc_ns; std::uint32_t next_out, next_in; std::string payload; };
struct Opened { std::vector<Record> records; bool created = false, truncated = false; };
class Journal {
public:
    explicit Journal(const std::string& path); // throws std::runtime_error on corruption
    ~Journal();
    const Opened& opened() const;
    bool append(const Record&);
private:
    struct Impl; std::unique_ptr<Impl> p_;
};
}