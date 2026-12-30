#include "book.hpp"
#include "itch.hpp"

#include <chrono>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

namespace {

using Bytes = std::vector<std::uint8_t>;

void put_be16(std::uint8_t* p, std::uint16_t v) {
    p[0] = static_cast<std::uint8_t>((v >> 8) & 0xFF);
    p[1] = static_cast<std::uint8_t>(v & 0xFF);
}

void put_be32(std::uint8_t* p, std::uint32_t v) {
    p[0] = static_cast<std::uint8_t>((v >> 24) & 0xFF);
    p[1] = static_cast<std::uint8_t>((v >> 16) & 0xFF);
    p[2] = static_cast<std::uint8_t>((v >> 8) & 0xFF);
    p[3] = static_cast<std::uint8_t>(v & 0xFF);
}

void put_be64(std::uint8_t* p, std::uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        p[7 - i] = static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF);
    }
}

Bytes make_add(std::uint16_t locate, std::uint64_t ref, char side,
               std::uint32_t shares, const char* stock8, std::uint32_t px) {
    Bytes b(36, 0);
    b[0] = 'A';
    put_be16(b.data() + 1, locate);
    put_be64(b.data() + 11, ref);
    b[19] = static_cast<std::uint8_t>(side);
    put_be32(b.data() + 20, shares);
    std::memcpy(b.data() + 24, stock8, 8);
    put_be32(b.data() + 32, px);
    return b;
}

Bytes make_exec(std::uint16_t locate, std::uint64_t ref, std::uint32_t shares) {
    Bytes b(31, 0);
    b[0] = 'E';
    put_be16(b.data() + 1, locate);
    put_be64(b.data() + 11, ref);
    put_be32(b.data() + 19, shares);
    return b;
}

Bytes make_cancel(std::uint16_t locate, std::uint64_t ref, std::uint32_t shares) {
    Bytes b(23, 0);
    b[0] = 'X';
    put_be16(b.data() + 1, locate);
    put_be64(b.data() + 11, ref);
    put_be32(b.data() + 19, shares);
    return b;
}

Bytes make_delete(std::uint16_t locate, std::uint64_t ref) {
    Bytes b(19, 0);
    b[0] = 'D';
    put_be16(b.data() + 1, locate);
    put_be64(b.data() + 11, ref);
    return b;
}

} // namespace

int main() {
    // Build a deterministic in-memory workload of 100,000 ITCH messages across 5 symbols.
    // Every cycle of 5 messages adds an order, executes part, cancels part, deletes it,
    // and adds/deletes another so live order count stays bounded.
    const char* syms[5] = {"AAPL    ", "MSFT    ", "AMZN    ", "INTC    ", "QQQ     "};
    constexpr std::size_t kCount = 100000;
    std::vector<Bytes> msgs;
    msgs.reserve(kCount);

    std::uint64_t ref = 1;
    for (std::size_t i = 0; i < kCount / 4; ++i) {
        const std::size_t sidx = i % 5;
        const std::uint16_t loc = static_cast<std::uint16_t>(sidx + 1);
        const char side = (i % 2 == 0) ? 'B' : 'S';
        const std::uint32_t base_px = (side == 'B') ? 1000000u : 1001000u;
        const std::uint32_t px = base_px + static_cast<std::uint32_t>((i % 20) * 100u);
        msgs.push_back(make_add(loc, ref, side, 500u, syms[sidx], px));
        msgs.push_back(make_exec(loc, ref, 100u));
        msgs.push_back(make_cancel(loc, ref, 100u));
        msgs.push_back(make_delete(loc, ref));
        ++ref;
    }

    // Warm-up
    volatile std::uint64_t sink = 0;
    {
        kit::Book b;
        kit::ItchMsg m;
        for (const auto& raw : msgs) {
            if (kit::decode_itch(raw.data(), raw.size(), m)) {
                b.apply(m);
            }
        }
        sink += b.symbols().size();
    }

    constexpr int kRounds = 10;
    const std::uint64_t total_msgs = static_cast<std::uint64_t>(kRounds) * msgs.size();
    kit::Book book;
    kit::ItchMsg m;

    const auto t0 = std::chrono::steady_clock::now();
    std::uint64_t decoded = 0;
    for (int r = 0; r < kRounds; ++r) {
        for (const auto& raw : msgs) {
            if (kit::decode_itch(raw.data(), raw.size(), m)) {
                book.apply(m);
                ++decoded;
            }
        }
    }
    const auto t1 = std::chrono::steady_clock::now();
    sink += book.unknown_refs() + book.book_errors();

    const double elapsed_s = std::chrono::duration<double>(t1 - t0).count();
    const double ns_per_msg = (elapsed_s * 1e9) / static_cast<double>(decoded);
    const double msgs_per_sec = static_cast<double>(decoded) / elapsed_s;

    if (decoded != total_msgs || book.unknown_refs() != 0 || book.book_errors() != 0) {
        std::cerr << "bench_feed error: decoded=" << decoded
                  << " unknown=" << book.unknown_refs()
                  << " errs=" << book.book_errors() << "\n";
        return 1;
    }

    std::cout << "bench_feed: msgs=" << decoded
              << " elapsed_s=" << elapsed_s
              << " ns_per_msg=" << ns_per_msg
              << " msgs_per_sec=" << msgs_per_sec
              << " sink=" << sink << "\n";
    return 0;
}
