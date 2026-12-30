#include "fix_codec.hpp"

#include <chrono>
#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

int main() {
    const std::vector<std::string> msgs = {
        kit::encode({{35, "A"}, {34, "1"}, {49, "GW"}, {56, "EXCH"},
                     {52, "20261230-10:00:00.000"}, {98, "0"}, {108, "30"}}),
        kit::encode({{35, "0"}, {34, "2"}, {49, "GW"}, {56, "EXCH"},
                     {52, "20261230-10:00:30.000"}}),
        kit::encode({{35, "D"}, {34, "3"}, {49, "GW"}, {56, "EXCH"},
                     {52, "20261230-10:00:31.000"}, {11, "G20261230T100031000-1"},
                     {55, "ACME"}, {54, "1"}, {38, "50"}, {40, "2"},
                     {44, "10.0000"}, {59, "0"}, {60, "20261230-10:00:31.000"}}),
        kit::encode({{35, "8"}, {34, "2"}, {49, "EXCH"}, {56, "GW"},
                     {52, "20261230-10:00:31.001"}, {37, "E1"}, {17, "X1"},
                     {11, "G20261230T100031000-1"}, {150, "0"}, {39, "0"},
                     {55, "ACME"}, {54, "1"}, {38, "50"}, {151, "50"},
                     {14, "0"}, {6, "0"}}),
        kit::encode({{35, "8"}, {34, "3"}, {49, "EXCH"}, {56, "GW"},
                     {52, "20261230-10:00:31.002"}, {37, "E1"}, {17, "X2"},
                     {11, "G20261230T100031000-1"}, {150, "2"}, {39, "2"},
                     {55, "ACME"}, {54, "1"}, {38, "50"}, {151, "0"},
                     {14, "50"}, {6, "10.0000"}, {32, "50"}, {31, "10.0000"}}),
        kit::encode({{35, "F"}, {34, "4"}, {49, "GW"}, {56, "EXCH"},
                     {52, "20261230-10:00:32.000"}, {11, "G20261230T100032000-2"},
                     {41, "G20261230T100031000-1"}, {55, "ACME"}, {54, "1"},
                     {38, "500"}, {60, "20261230-10:00:32.000"}}),
    };

    std::string stream;
    for (const auto& m : msgs) stream += m;

    // Warm-up
    volatile std::uint64_t sink = 0;
    {
        kit::Decoder dec;
        for (int i = 0; i < 5000; ++i) {
            auto d = dec.feed(stream.data(), stream.size());
            sink += d.messages.size();
        }
    }

    constexpr int kRounds = 100000;
    const std::uint64_t total_msgs = static_cast<std::uint64_t>(kRounds) * msgs.size();
    kit::Decoder dec;

    const auto t0 = std::chrono::steady_clock::now();
    std::uint64_t parsed = 0;
    std::uint64_t field_sum = 0;
    for (int i = 0; i < kRounds; ++i) {
        auto d = dec.feed(stream.data(), stream.size());
        parsed += d.messages.size();
        for (const auto& m : d.messages) {
            field_sum += m.fields.size();
        }
    }
    const auto t1 = std::chrono::steady_clock::now();
    sink += field_sum;

    const double elapsed_s = std::chrono::duration<double>(t1 - t0).count();
    const double ns_per_msg = (elapsed_s * 1e9) / static_cast<double>(parsed);
    const double msgs_per_sec = static_cast<double>(parsed) / elapsed_s;

    if (parsed != total_msgs) {
        std::cerr << "bench_fix error: parsed " << parsed << " expected " << total_msgs << "\n";
        return 1;
    }

    std::cout << "bench_fix: msgs=" << parsed
              << " elapsed_s=" << elapsed_s
              << " ns_per_msg=" << ns_per_msg
              << " msgs_per_sec=" << msgs_per_sec
              << " sink=" << sink << "\n";
    return 0;
}
