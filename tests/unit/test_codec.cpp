#include <gtest/gtest.h>
#include <cstdio>
#include "fix_codec.hpp"
using namespace kit;

static std::string frame(const std::string& body, int lenDelta = 0, int sumDelta = 0) {
    std::string m = "8=FIX.4.4\x01" "9=" + std::to_string(body.size() + lenDelta) + "\x01" + body;
    unsigned s = 0;
    for (unsigned char c : m) s += c;
    char t[16];
    std::snprintf(t, sizeof t, "10=%03u\x01", (s + sumDelta) % 256);
    return m + t;
}
static const std::string BODY = "35=0\x01" "34=2\x01" "49=GW\x01" "56=EXCH\x01" "52=20261230-10:00:00.000\x01";
static Decoded run(const std::string& s) { Decoder d; return d.feed(s.data(), s.size()); }

TEST(Codec, SplitAtEveryByte) {
    std::string m = frame(BODY);
    for (size_t i = 1; i < m.size(); ++i) {
        Decoder d;
        EXPECT_TRUE(d.feed(m.data(), i).messages.empty()) << i;
        auto r = d.feed(m.data() + i, m.size() - i);
        ASSERT_EQ(r.messages.size(), 1u) << i;
        EXPECT_EQ(r.messages[0].raw, m);
        EXPECT_TRUE(r.garbled.empty());
    }
}
TEST(Codec, TwoInOneRead) { EXPECT_EQ(run(frame(BODY) + frame(BODY)).messages.size(), 2u); }
static void expectBadThenGood(const std::string& bad, const std::string& reason) {
    auto r = run(bad + frame(BODY));
    ASSERT_GE(r.garbled.size(), 1u);
    EXPECT_EQ(r.garbled[0].reason, reason);
    ASSERT_EQ(r.messages.size(), 1u);
    EXPECT_EQ(r.messages[0].get(34), "2");
}
TEST(Codec, BadChecksum) { expectBadThenGood(frame(BODY, 0, 1), "checksum"); }
TEST(Codec, LengthTooShort) { expectBadThenGood(frame(BODY, -5), "body_length"); }
TEST(Codec, LengthTooLong) { expectBadThenGood(frame(BODY, 500), "body_length"); }
TEST(Codec, WrongThirdTag) { expectBadThenGood(frame("34=2\x01" "35=0\x01"), "header"); }
TEST(Codec, OversizeDoesNotSwallow) {
    auto r = run("8=FIX.4.4\x01" "9=70000\x01" "35=0\x01" + frame(BODY));
    EXPECT_GE(r.garbled.size(), 1u);
    EXPECT_EQ(r.messages.size(), 1u);
}
TEST(Codec, ResyncAfterJunk) { EXPECT_EQ(run("junk\x01more" + frame(BODY)).messages.size(), 1u); }
TEST(Codec, EncodeRoundTrip) {
    auto r = run(encode({{35, "1"}, {34, "7"}, {112, "x"}}));
    ASSERT_EQ(r.messages.size(), 1u);
    EXPECT_EQ(r.messages[0].get(112), "x");
    EXPECT_TRUE(r.garbled.empty());
}
TEST(Codec, Retransmission) {
    auto r = run(retransmit(frame(BODY), "20261230-10:00:09.000"));
    ASSERT_EQ(r.messages.size(), 1u);
    auto& m = r.messages[0];
    EXPECT_EQ(m.get(34), "2");
    EXPECT_EQ(m.get(43), "Y");
    EXPECT_EQ(m.get(122), "20261230-10:00:00.000");
    EXPECT_EQ(m.get(52), "20261230-10:00:09.000");
}