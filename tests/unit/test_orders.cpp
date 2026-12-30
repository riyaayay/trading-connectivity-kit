#include <gtest/gtest.h>
#include <algorithm>
#include "orders.hpp"
using namespace kit;

static bool has(const Events& e, const char* n) { return std::find(e.begin(), e.end(), n) != e.end(); }
struct O : ::testing::Test {
    OrderStore s;
    int n = 0;
    void SetUp() override { s.add("A", "ACME", "BUY", 500, "10.0000"); }
    Events rep(char t, int cum, int leaves, std::string exec = "") {
        if (exec.empty()) exec = "E" + std::to_string(++n);
        return s.on_report({t == '4' ? "C" : "A", t == '4' ? "A" : "", exec, t, cum, leaves});
    }
    std::string st() { return s.find("A")->shown(); }
    void live() { rep('0', 0, 500); }
    void cancel() { ASSERT_EQ(s.request_cancel("A", "C"), ""); }
};
TEST_F(O, NewThenFills) {
    EXPECT_EQ(st(), "PENDING_NEW");
    live(); EXPECT_EQ(st(), "NEW");
    rep('F', 100, 400); EXPECT_EQ(st(), "PARTIAL");
    rep('F', 500, 0); EXPECT_EQ(st(), "FILLED");
}
TEST_F(O, LateNewAndInfoIgnored) {
    rep('F', 100, 400); rep('0', 0, 500); rep('A', 0, 500); rep('6', 0, 500);
    EXPECT_EQ(st(), "PARTIAL");
}
TEST_F(O, DuplicateExecIdIgnored) {
    rep('F', 100, 400, "X"); rep('F', 200, 300, "X");
    EXPECT_EQ(s.find("A")->cum, 100);
}
TEST_F(O, CancelRules) {
    EXPECT_EQ(s.request_cancel("zz", "C"), "unknown_order");
    EXPECT_EQ(s.request_cancel("A", "C"), "not_cancellable");
    live(); cancel();
    EXPECT_EQ(st(), "PENDING_CANCEL");
    EXPECT_EQ(s.request_cancel("A", "C2"), "cancel_already_pending");
    rep('F', 100, 400);
    EXPECT_EQ(st(), "PENDING_CANCEL");
    rep('4', 100, 0);
    EXPECT_EQ(st(), "CANCELED");
}
TEST_F(O, FillThenTooLate) {
    live(); cancel(); rep('F', 500, 0);
    EXPECT_EQ(st(), "FILLED");
    EXPECT_FALSE(has(s.on_cancel_reject("A", 0), "order_state_disputed"));
    EXPECT_FALSE(s.find("A")->pending_cancel);
}
TEST_F(O, CancelRejectWhileLiveIsDisputed) {
    for (int reason : {0, 1}) {
        OrderStore t;
        t.add("A", "ACME", "BUY", 500, "10.0000");
        t.on_report({"A", "", "E", '0', 0, 500});
        t.request_cancel("A", "C");
        EXPECT_TRUE(has(t.on_cancel_reject("A", reason), "order_state_disputed"));
        EXPECT_EQ(t.find("A")->shown(), "NEW");
    }
}
TEST_F(O, OtherCancelRejectRestores) {
    live(); cancel();
    EXPECT_FALSE(has(s.on_cancel_reject("A", 99), "order_state_disputed"));
    EXPECT_EQ(st(), "NEW");
}
TEST_F(O, Rejected) { rep('8', 0, 0); EXPECT_EQ(st(), "REJECTED"); }
TEST_F(O, SessionReject) { s.on_reject("A"); EXPECT_EQ(st(), "REJECTED"); }
TEST_F(O, NotDeliveredThenExecuted) {
    EXPECT_TRUE(has(s.mark_not_delivered("A"), "order_not_delivered"));
    EXPECT_EQ(st(), "NOT_DELIVERED");
    EXPECT_TRUE(has(rep('F', 500, 0), "unexpected_execution"));
    EXPECT_EQ(st(), "FILLED");
}
TEST_F(O, CancelNotDeliveredKeepsOrder) {
    live(); cancel();
    EXPECT_TRUE(has(s.cancel_not_delivered("A"), "cancel_not_delivered"));
    EXPECT_EQ(st(), "NEW");
}
TEST_F(O, FillAfterCanceled) {
    live(); cancel(); rep('4', 0, 0);
    EXPECT_TRUE(has(rep('F', 500, 0), "unexpected_execution"));
}