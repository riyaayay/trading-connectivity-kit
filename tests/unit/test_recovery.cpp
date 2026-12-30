#include <gtest/gtest.h>
#include <algorithm>
#include "recovery.hpp"
using namespace kit;

static Packet pk(std::uint64_t seq, int n) {
    Packet p; p.session = "KIT0000001"; p.seq = seq; p.count = n;
    for (int i = 0; n != 0xFFFF && i < n; ++i) p.messages.push_back(Bytes{std::uint8_t(seq + i)});
    return p;
}
static bool ev(const Out& o, const char* n) { return std::find(o.events.begin(), o.events.end(), n) != o.events.end(); }
using Req = std::vector<std::pair<std::uint64_t, std::uint16_t>>;

TEST(Rec, InOrder) {
    Recovery r{RConfig{}};
    EXPECT_EQ(r.on_packet(pk(1, 2), 0).apply.size(), 2u);
    EXPECT_EQ(r.next_seq(), 3u); EXPECT_EQ(r.state(), Feed::LIVE);
}
TEST(Rec, ReorderHeals) {
    Recovery r{RConfig{}};
    EXPECT_TRUE(r.on_packet(pk(3, 2), 0).apply.empty());
    EXPECT_EQ(r.state(), Feed::WAITING);
    EXPECT_TRUE(r.on_tick(49).requests.empty());
    auto o = r.on_packet(pk(1, 2), 49);
    ASSERT_EQ(o.apply.size(), 4u);
    for (int i = 0; i < 4; ++i) EXPECT_EQ(o.apply[i].first, std::uint64_t(i + 1));
    EXPECT_TRUE(ev(o, "feed_reorder_healed"));
    EXPECT_EQ(r.state(), Feed::LIVE);
}
TEST(Rec, GapRequestPartialThenRecovered) {
    Recovery r{RConfig{}};
    r.on_packet(pk(5, 2), 0);
    auto o = r.on_tick(51);
    EXPECT_TRUE(ev(o, "feed_gap")); EXPECT_EQ(o.requests, (Req{{1, 4}})); EXPECT_EQ(r.state(), Feed::STALE);
    EXPECT_EQ(r.on_packet(pk(1, 2), 60).requests, (Req{{3, 2}}));
    auto done = r.on_packet(pk(3, 2), 70);
    EXPECT_TRUE(ev(done, "feed_recovered"));
    EXPECT_EQ(r.state(), Feed::LIVE); EXPECT_EQ(r.next_seq(), 7u);
}
TEST(Rec, FiveRequestsThenBroken) {
    Recovery r{RConfig{}};
    r.on_packet(pk(3, 1), 0);
    int sent = 0; bool broken = false;
    for (int t = 10; t <= 2000; t += 10) {
        auto o = r.on_tick(t);
        sent += o.requests.size(); broken |= ev(o, "feed_broken");
    }
    EXPECT_EQ(sent, 5); EXPECT_TRUE(broken); EXPECT_EQ(r.state(), Feed::BROKEN);
    EXPECT_TRUE(r.on_packet(pk(1, 2), 2100).apply.empty());
    EXPECT_EQ(r.next_seq(), 1u);
}
TEST(Rec, BufferLimit) {
    RConfig c; c.max_buffer_msgs = 3;
    Recovery r{c};
    r.on_packet(pk(3, 2), 0);
    EXPECT_TRUE(ev(r.on_packet(pk(5, 2), 1), "feed_broken"));
    EXPECT_EQ(r.state(), Feed::BROKEN);
}
TEST(Rec, DuplicatesCounted) {
    Recovery r{RConfig{}};
    r.on_packet(pk(1, 2), 0);
    auto o = r.on_packet(pk(1, 2), 1);
    EXPECT_TRUE(o.apply.empty()); EXPECT_TRUE(ev(o, "feed_duplicate"));
    EXPECT_EQ(r.duplicate_packets(), 1u);
}
TEST(Rec, HeartbeatAndEndRevealLoss) {
    for (int count : {0, 0xFFFF}) {
        Recovery r{RConfig{}};
        r.on_packet(pk(4, count), 0);
        EXPECT_EQ(r.state(), Feed::WAITING);
        EXPECT_EQ(r.on_tick(51).requests, (Req{{1, 3}}));
    }
}
TEST(Rec, RequestCapped) {
    Recovery r{RConfig{}};
    r.on_packet(pk(100000, 0), 0);
    EXPECT_EQ(r.on_tick(51).requests, (Req{{1, 65534}}));
}