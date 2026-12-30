#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include "itch.hpp"

namespace kit {

struct Top {
    std::uint32_t bid_px = 0;
    std::uint32_t bid_qty = 0;
    std::uint32_t ask_px = 0;
    std::uint32_t ask_qty = 0;
};

class Book {
public:
    Book();
    ~Book();
    void apply(const ItchMsg& m);
    Top top(const std::string& symbol) const;
    std::vector<std::string> symbols() const;
    std::uint64_t book_errors() const;
    std::uint64_t unknown_refs() const;
private:
    struct Impl;
    std::unique_ptr<Impl> p_;
};

} // namespace kit
