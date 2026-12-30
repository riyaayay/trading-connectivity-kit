#include <gtest/gtest.h>
#include "resend.hpp"
using namespace kit;
using V = std::vector<std::uint32_t>;
using G = std::vector<std::pair<std::uint32_t, std::uint32_t>>;
using S = std::vector<std::string>;

static void add(OrderStore& s, const char* id) { s.add(id, "ACME", "BUY", 500, "10.0000"); }

TEST(Resend, FreshOrderReplayedSessionFilled) {
    OrderStore s; add(s, "A");
    auto p = plan_resend({{1, "A", "", "", 0}, {2, "D", "A", "", 0}, {3, "0", "", "", 0}}, s, 1000, 10, 0, 1, 0);
    EXPECT_EQ(p.replay, V{2});
    EXPECT_EQ(p.gapfill, (G{{1, 1}, {3, 3}}));
}
TEST(Resend, StaleOrderMergedIntoOneRun) {
    OrderStore s; add(s, "A");
    auto p = plan_resend({{2, "0", "", "", 0}, {3, "D", "A", "", 0}, {4, "0", "", "", 0}}, s, 10000, 10, 0, 2, 0);
    EXPECT_TRUE(p.replay.empty());
    EXPECT_EQ(p.gapfill, (G{{2, 4}}));
    EXPECT_EQ(p.not_delivered, S{"A"});
}
TEST(Resend, AcknowledgedNeverReplayed) {
    OrderStore s; add(s, "A");
    s.on_report({"A", "", "E", '0', 0, 500});
    auto p = plan_resend({{2, "D", "A", "", 0}}, s, 1, 10, 0, 2, 0);
    EXPECT_TRUE(p.replay.empty());
    EXPECT_EQ(p.skipped_ack, S{"A"});
    EXPECT_TRUE(p.not_delivered.empty());
}
static OrderStore* cancelling(OrderStore& s) {
    add(s, "A");
    s.on_report({"A", "", "E", '0', 0, 500});
    s.request_cancel("A", "C");
    return &s;
}
TEST(Resend, CancelNeverExpiresByDefault) {
    OrderStore s; cancelling(s);
    EXPECT_EQ(plan_resend({{3, "F", "C", "A", 0}}, s, 999999, 10, 0, 3, 0).replay, V{3});
}
TEST(Resend, CancelExpiresWhenConfigured) {
    OrderStore s; cancelling(s);
    auto p = plan_resend({{3, "F", "C", "A", 0}}, s, 3000, 10, 2, 3, 0);
    EXPECT_EQ(p.gapfill, (G{{3, 3}}));
    EXPECT_EQ(p.cancel_not_delivered, S{"A"});
    EXPECT_TRUE(p.not_delivered.empty());
}
TEST(Resend, AnsweredCancelFilled) {
    OrderStore s; cancelling(s);
    s.on_report({"C", "A", "E2", '4', 0, 0});
    EXPECT_EQ(plan_resend({{3, "F", "C", "A", 0}}, s, 1, 10, 0, 3, 0).gapfill, (G{{3, 3}}));
}
TEST(Resend, RangeRespected) {
    OrderStore s;
    auto p = plan_resend({{1, "0", "", "", 0}, {2, "0", "", "", 0}, {3, "0", "", "", 0}}, s, 1, 10, 0, 2, 2);
    EXPECT_EQ(p.gapfill, (G{{2, 2}}));
}