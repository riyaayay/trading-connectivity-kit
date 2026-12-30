#include <gtest/gtest.h>
#include "itch.hpp"
#include "itch_build.hpp"
using namespace kit;

static ItchMsg dec(const Bytes& b) {
    ItchMsg m; EXPECT_TRUE(decode_itch(b.data(), b.size(), m)); return m;
}
TEST(Itch, Adds) {
    for (char t : {'A', 'F'}) {
        auto m = dec(mA(3, 0x0102030405060708ULL, 'S', 70000, "AB", 123456, t));
        EXPECT_EQ(m.type, t); EXPECT_EQ(m.locate, 3); EXPECT_EQ(m.ref, 0x0102030405060708ULL);
        EXPECT_EQ(m.side, 'S'); EXPECT_EQ(m.shares, 70000u); EXPECT_EQ(m.price, 123456u);
        EXPECT_EQ(m.stock, "AB");
    }
}
TEST(Itch, Reductions) {
    for (char t : {'E', 'C', 'X'}) {
        auto m = dec(mQty(t, 1, 9, 25));
        EXPECT_EQ(m.ref, 9u); EXPECT_EQ(m.shares, 25u);
    }
}
TEST(Itch, DeleteReplaceDirectory) {
    EXPECT_EQ(dec(mD(1, 9)).ref, 9u);
    auto u = dec(mU(1, 9, 10, 5, 77));
    EXPECT_EQ(u.ref, 9u); EXPECT_EQ(u.new_ref, 10u); EXPECT_EQ(u.shares, 5u); EXPECT_EQ(u.price, 77u);
    EXPECT_EQ(dec(mR(2, "BBB")).stock, "BBB");
}
TEST(Itch, SystemTradingAndTimestamp) {
    Bytes s = raw('S', 0, 12); s[11] = 'Q'; put(s, 5, 34200000000000ULL, 6);
    EXPECT_EQ(dec(s).event, 'Q'); EXPECT_EQ(dec(s).ts_ns, 34200000000000ULL);
    Bytes h = raw('H', 1, 25); h[19] = 'T';
    EXPECT_EQ(dec(h).state, 'T');
}
TEST(Itch, Rejects) {
    ItchMsg m; Bytes b = mD(1, 9);
    EXPECT_FALSE(decode_itch(b.data(), b.size() - 1, m));
    Bytes p = raw('P', 1, 44);
    EXPECT_FALSE(decode_itch(p.data(), p.size(), m));
    EXPECT_FALSE(decode_itch(p.data(), 0, m));
}
TEST(Mold, DecodeAndRequest) {
    Bytes b = {'K','I','T','0','0','0','0','0','0','1'};
    b.resize(20); put(b, 10, 7, 8); put(b, 18, 1, 2);
    b.insert(b.end(), {0, 2, 'h', 'i'});
    Packet p;
    ASSERT_TRUE(decode_packet(b.data(), b.size(), p));
    EXPECT_EQ(p.session, "KIT0000001"); EXPECT_EQ(p.seq, 7u); EXPECT_EQ(p.messages[0], (Bytes{'h', 'i'}));
    EXPECT_FALSE(decode_packet(b.data(), b.size() - 1, p));
    EXPECT_FALSE(decode_packet(b.data(), 19, p));
    auto r = encode_request("KIT0000001", 7, 4);
    ASSERT_EQ(r.size(), 20u); EXPECT_EQ(r[17], 7); EXPECT_EQ(r[19], 4);
}