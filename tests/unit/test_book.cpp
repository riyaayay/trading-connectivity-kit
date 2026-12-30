#include <gtest/gtest.h>
#include "book.hpp"
#include "itch_build.hpp"
using namespace kit;

struct B : ::testing::Test {
    Book b;
    void ap(const Bytes& x) { ItchMsg m; ASSERT_TRUE(decode_itch(x.data(), x.size(), m)); b.apply(m); }
    void SetUp() override { ap(mR(1, "AAA")); }
    void top(std::uint32_t bp, std::uint32_t bq, std::uint32_t ap_, std::uint32_t aq) {
        auto t = b.top("AAA");
        EXPECT_EQ(t.bid_px, bp); EXPECT_EQ(t.bid_qty, bq); EXPECT_EQ(t.ask_px, ap_); EXPECT_EQ(t.ask_qty, aq);
    }
};
TEST_F(B, AggregatesBestLevel) {
    ap(mA(1, 1, 'B', 100, "AAA", 10)); ap(mA(1, 2, 'B', 50, "AAA", 10, 'F')); ap(mA(1, 3, 'B', 9, "AAA", 9));
    ap(mA(1, 4, 'S', 7, "AAA", 12)); ap(mA(1, 5, 'S', 8, "AAA", 11));
    top(10, 150, 11, 8);
}
TEST_F(B, ExecuteCancelDelete) {
    ap(mA(1, 1, 'B', 100, "AAA", 10));
    ap(mQty('E', 1, 1, 10)); ap(mQty('X', 1, 1, 20)); top(10, 70, 0, 0);
    ap(mD(1, 1)); top(0, 0, 0, 0);
}
TEST_F(B, ExecutedWithPriceUsesOrderPrice) {
    ap(mA(1, 1, 'S', 100, "AAA", 10));
    Bytes c = mQty('C', 1, 1, 40); put(c, 32, 99, 4); ap(c);
    top(0, 0, 10, 60);
}
TEST_F(B, ReplaceKeepsSide) {
    ap(mA(1, 1, 'S', 100, "AAA", 10)); ap(mU(1, 1, 2, 30, 13)); top(0, 0, 13, 30);
}
TEST_F(B, OverfillClampedAndUnknownCounted) {
    ap(mA(1, 1, 'B', 5, "AAA", 10)); ap(mQty('E', 1, 1, 50));
    top(0, 0, 0, 0); EXPECT_EQ(b.book_errors(), 1u);
    ap(mD(1, 99)); EXPECT_EQ(b.unknown_refs(), 1u);
}