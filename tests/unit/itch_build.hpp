#pragma once
#include <cstring>
#include "mold.hpp"
namespace kit {
inline void put(Bytes& b, std::size_t off, std::uint64_t v, int n) {
    for (int i = 0; i < n; ++i) b[off + i] = std::uint8_t(v >> (8 * (n - 1 - i)));
}
inline Bytes raw(char type, int locate, std::size_t len) {
    Bytes b(len, 0); b[0] = type; put(b, 1, locate, 2); return b;
}
inline Bytes mR(int loc, const char* s) {
    Bytes b = raw('R', loc, 39); std::memset(&b[11], ' ', 8); std::memcpy(&b[11], s, std::strlen(s)); return b;
}
inline Bytes mA(int loc, std::uint64_t ref, char side, std::uint32_t q, const char* s, std::uint32_t px, char t = 'A') {
    Bytes b = raw(t, loc, t == 'A' ? 36 : 40);
    put(b, 11, ref, 8); b[19] = side; put(b, 20, q, 4);
    std::memset(&b[24], ' ', 8); std::memcpy(&b[24], s, std::strlen(s)); put(b, 32, px, 4); return b;
}
inline Bytes mQty(char t, int loc, std::uint64_t ref, std::uint32_t q) { // E, C, X
    Bytes b = raw(t, loc, t == 'E' ? 31 : t == 'C' ? 36 : 23);
    put(b, 11, ref, 8); put(b, 19, q, 4); return b;
}
inline Bytes mD(int loc, std::uint64_t ref) { Bytes b = raw('D', loc, 19); put(b, 11, ref, 8); return b; }
inline Bytes mU(int loc, std::uint64_t o, std::uint64_t n, std::uint32_t q, std::uint32_t px) {
    Bytes b = raw('U', loc, 35); put(b, 11, o, 8); put(b, 19, n, 8); put(b, 27, q, 4); put(b, 31, px, 4); return b;
}
}