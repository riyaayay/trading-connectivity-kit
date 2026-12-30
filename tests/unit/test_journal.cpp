#include <gtest/gtest.h>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include "journal.hpp"
using namespace kit;
namespace fs = std::filesystem;

static const std::string P = "journal_test.bin";
static std::string slurp() {
    std::ifstream f(P, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), {}};
}
static void spit(const std::string& s) { std::ofstream(P, std::ios::binary | std::ios::trunc) << s; }
static void two() {
    fs::remove(P);
    Journal j(P);
    ASSERT_TRUE(j.append({Rec::OUT, 111, 2, 1, "hello"}));
    ASSERT_TRUE(j.append({Rec::IN, 222, 2, 2, "world!"}));
}
static uint32_t crc(const std::string& s) {
    uint32_t c = 0xFFFFFFFFu;
    for (unsigned char b : s) {
        c ^= b;
        for (int i = 0; i < 8; ++i) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1)));
    }
    return ~c;
}
static uint32_t le32(const std::string& s, size_t o) {
    uint32_t v = 0;
    for (int i = 3; i >= 0; --i) v = (v << 8) | (unsigned char)s[o + i];
    return v;
}
TEST(Journal, FormatOnDisk) {
    two();
    auto d = slurp();
    ASSERT_EQ(d.size(), (28u + 5) + (28u + 6));
    EXPECT_EQ(d.substr(0, 2), "J1");
    EXPECT_EQ(d[2], 1);
    EXPECT_EQ(d[3], 0);
    EXPECT_EQ(le32(d, 4), 5u);
    EXPECT_EQ(le32(d, 16), 2u);
    EXPECT_EQ(le32(d, 20), 1u);
    EXPECT_EQ(le32(d, 29), crc(d.substr(0, 29)));
}
TEST(Journal, RoundTrip) {
    two();
    Journal j(P);
    ASSERT_EQ(j.opened().records.size(), 2u);
    EXPECT_EQ(j.opened().records[1].payload, "world!");
    EXPECT_EQ(j.opened().records[1].next_in, 2u);
    EXPECT_FALSE(j.opened().created);
    EXPECT_FALSE(j.opened().truncated);
}
TEST(Journal, TruncatedAtEveryByte) {
    two();
    auto full = slurp();
    for (size_t n = 34; n < full.size(); ++n) {
        spit(full.substr(0, n));
        Journal j(P);
        EXPECT_EQ(j.opened().records.size(), 1u) << n;
        EXPECT_TRUE(j.opened().truncated) << n;
        EXPECT_EQ(fs::file_size(P), 33u) << n;
    }
}
TEST(Journal, BadLastCrcTruncates) {
    two();
    auto d = slurp(); d.back() ^= 1; spit(d);
    Journal j(P);
    EXPECT_EQ(j.opened().records.size(), 1u);
    EXPECT_TRUE(j.opened().truncated);
}
TEST(Journal, BadMiddleRefuses) {
    two();
    auto d = slurp(); d[25] ^= 1; spit(d);
    EXPECT_THROW(Journal j(P), std::runtime_error);
}
TEST(Journal, Created) {
    fs::remove(P);
    Journal j(P);
    EXPECT_TRUE(j.opened().created);
}