#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include "fix_codec.hpp"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* d, std::size_t n) {
    kit::Decoder dec;
    std::size_t step = n ? 1 + d[0] % 32 : 1;
    for (std::size_t i = 0; i < n; i += step) {
        auto r = dec.feed(reinterpret_cast<const char*>(d) + i, n - i < step ? n - i : step);
        for (auto& m : r.messages) {
            if (m.raw.size() < 7) std::abort();
            unsigned sum = 0;
            for (std::size_t j = 0; j + 7 < m.raw.size(); ++j) sum += (unsigned char)m.raw[j];
            if (std::stoul(m.get(10)) != sum % 256) std::abort();
        }
    }
    return 0;
}