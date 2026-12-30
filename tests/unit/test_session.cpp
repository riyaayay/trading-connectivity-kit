#include "session_util.hpp"

TEST(Session, LogonFlow) {
    Session s{Config{}};
    auto a = s.on_connected(0);
    ASSERT_EQ(sends(a, "A").size(), 1u);
    EXPECT_EQ(sends(a, "A")[0].seq, 1u);
    EXPECT_EQ(sends(a, "A")[0].body[98], "0");
    EXPECT_EQ(sends(a, "A")[0].body[108], "30");
    EXPECT_EQ(s.state(), State::LogonSent);
    EXPECT_TRUE(s.send_app("D", {}, 0).empty());
    s.on_message(in("A", 1, {{98, "0"}, {108, "30"}}), 0);
    EXPECT_EQ(s.state(), State::Active);
    EXPECT_EQ(sends(s.send_app("D", {}, 0), "D").size(), 1u);
}
TEST(Session, InSequenceAppIsDelivered) {
    Session s{Config{}}; logon(s);
    EXPECT_TRUE(has(s.on_message(in("8", 2), 1), Action::Deliver));
    EXPECT_EQ(s.next_in(), 3u);
}
TEST(Session, WrongCompIdHalts) {
    Session s{Config{}}; logon(s);
    auto m = in("0", 2);
    for (auto& f : m.fields) if (f.first == 49) f.second = "OTHER";
    auto a = s.on_message(m, 1);
    EXPECT_EQ(sends(a, "5").size(), 1u);
    EXPECT_TRUE(has(a, Action::Disconnect));
    EXPECT_EQ(s.state(), State::Halted);
}
TEST(Session, LogonRefused) {
    Session s{Config{}}; s.on_connected(0);
    auto a = s.on_message(in("5", 9, {{58, "no"}}), 1);
    EXPECT_TRUE(has(a, Action::Event, "logon_refused"));
    EXPECT_TRUE(sends(a, "2").empty());
    EXPECT_EQ(s.state(), State::Halted);
}
TEST(Session, TooLowHalts) {
    Session s{Config{}}; logon(s);
    auto a = s.on_message(in("0", 1), 1);
    ASSERT_EQ(sends(a, "5").size(), 1u);
    EXPECT_EQ(sends(a, "5")[0].body[58], "MsgSeqNum too low, expecting 2 but received 1");
    EXPECT_EQ(s.state(), State::Halted);
}
TEST(Session, TooLowPossDupIgnored) {
    Session s{Config{}}; logon(s);
    EXPECT_TRUE(s.on_message(in("8", 1, {{43, "Y"}}), 1).empty());
    EXPECT_EQ(s.state(), State::Active);
    EXPECT_EQ(s.next_in(), 2u);
}
TEST(Session, TestRequestEchoed) {
    Session s{Config{}}; logon(s);
    auto a = s.on_message(in("1", 2, {{112, "abc"}}), 1);
    ASSERT_EQ(sends(a, "0").size(), 1u);
    EXPECT_EQ(sends(a, "0")[0].body[112], "abc");
}
TEST(Session, Timers) {
    Session s{Config{}}; logon(s);
    EXPECT_EQ(sends(s.on_tick(30000), "0").size(), 1u);
    EXPECT_EQ(sends(s.on_tick(36001), "1").size(), 1u);
    auto a = s.on_tick(72001);
    EXPECT_EQ(sends(a, "5").size(), 1u);
    EXPECT_TRUE(has(a, Action::Disconnect));
    EXPECT_TRUE(has(a, Action::Event, "heartbeat_timeout"));
    EXPECT_EQ(s.state(), State::Disconnected);
}
TEST(Session, LogoutNotAcknowledged) {
    Session s{Config{}}; logon(s);
    EXPECT_EQ(sends(s.logout(1000), "5").size(), 1u);
    EXPECT_EQ(s.state(), State::LogoutSent);
    EXPECT_TRUE(has(s.on_tick(61001), Action::Disconnect));
}
TEST(Session, UnexpectedClose) {
    Session s{Config{}}; logon(s);
    s.on_disconnected(1);
    EXPECT_EQ(s.state(), State::Disconnected);
}