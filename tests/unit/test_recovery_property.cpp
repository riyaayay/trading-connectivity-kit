#include <gtest/gtest.h>
#include <algorithm>
#include <map>
#include <random>
#include <tuple>
#include "book.hpp"
#include "itch_build.hpp"
#include "recovery.hpp"
using namespace kit;

struct Ord { int loc; char side; std::uint32_t q, px; };
static const char* SYM[] = {"", "AAA", "BBB"};

static std::vector<Bytes> make(std::mt19937& g, std::map<std::uint64_t, Ord>& live) {
    std::vector<Bytes> v = {mR(1, "AAA"), mR(2, "BBB")};
    std::uint64_t ref = 0;
    for (int i = 0; i < 60; ++i) {
        if (live.empty() || g() % 10 < 6) {
            Ord o{int(1 + g() % 2), g() % 2 ? 'B' : 'S', std::uint32_t(1 + g() % 100), 0};
            o.px = (o.side == 'B' ? 100 : 200) + g() % 5;
            live[++ref] = o;
            v.push_back(mA(o.loc, ref, o.side, o.q, SYM[o.loc], o.px));
        } else {
            auto it = std::next(live.begin(), g() % live.size());
            std::uint32_t q = 1 + g() % it->second.q;
            if (g() % 2) { v.push_back(mQty('E', it->second.loc, it->first, q)); it->second.q -= q; }
            else { v.push_back(mD(it->second.loc, it->first)); it->second.q = 0; }
            if (!it->second.q) live.erase(it);
        }
    }
    return v;
}
static bool same(const Book& b, const std::map<std::uint64_t, Ord>& live) {
    for (int loc = 1; loc <= 2; ++loc) {
        Top w;
        for (auto& [r, o] : live) {
            if (o.loc != loc) continue;
            if (o.side == 'B') {
                if (o.px > w.bid_px) { w.bid_px = o.px; w.bid_qty = 0; }
                if (o.px == w.bid_px) w.bid_qty += o.q;
            } else {
                if (!w.ask_px || o.px < w.ask_px) { w.ask_px = o.px; w.ask_qty = 0; }
                if (o.px == w.ask_px) w.ask_qty += o.q;
            }
        }
        Top t = b.top(SYM[loc]);
        if (std::tie(t.bid_px, t.bid_qty, t.ask_px, t.ask_qty) !=
            std::tie(w.bid_px, w.bid_qty, w.ask_px, w.ask_qty)) return false;
    }
    return true;
}
static void apply(Book& b, const Bytes& x) { ItchMsg m; if (decode_itch(x.data(), x.size(), m)) b.apply(m); }

// returns true if the books end equal to the reference
static bool simulate(int seed, bool recover, int reply_loss_budget, Feed* end) {
    std::mt19937 g(seed);
    std::map<std::uint64_t, Ord> live;
    auto msgs = make(g, live);
    auto packet = [&](std::uint64_t seq, std::size_t n) {
        Packet p; p.session = "KIT0000001"; p.seq = seq; p.count = n;
        for (std::size_t i = 0; i < n; ++i) p.messages.push_back(msgs[seq - 1 + i]);
        return p;
    };
    std::vector<Packet> wire;
    for (std::size_t s = 0; s < msgs.size();) {
        std::size_t n = std::min<std::size_t>(1 + g() % 3, msgs.size() - s);
        Packet p = packet(s + 1, n); s += n;
        int f = g() % 20;
        if (f < 3) continue;                       // loss
        wire.push_back(p);
        if (f == 3) wire.push_back(p);             // duplicate
        if (f == 4 && wire.size() > 1) std::swap(wire[wire.size() - 1], wire[wire.size() - 2]);
    }
    Book b; Recovery r{RConfig{}};
    std::vector<Packet> replies;
    std::int64_t t = 0;
    auto handle = [&](const Out& o) {
        for (auto& a : o.apply) apply(b, a.second);
        for (auto& q : o.requests) {
            if (reply_loss_budget > 0 && g() % 2) { --reply_loss_budget; continue; }
            if (reply_loss_budget < 0 && g() % 2) continue;  // unbounded loss
            std::size_t n = std::min<std::size_t>({3, q.second, msgs.size() - q.first + 1});
            replies.push_back(packet(q.first, n));
        }
    };
    auto feed = [&](const Packet& p) {
        if (recover) handle(r.on_packet(p, t));
        else for (auto& m : p.messages) apply(b, m);
    };
    for (auto& p : wire) { feed(p); t += 1; }
    Packet hb; hb.session = "KIT0000001"; hb.seq = msgs.size() + 1;
    for (int i = 0; i < 2000; ++i, t += 10) {
        std::vector<Packet> now; now.swap(replies);
        for (auto& p : now) feed(p);
        if (i % 100 == 0) feed(hb);
        if (recover) handle(r.on_tick(t));
    }
    if (end) *end = r.state();
    return same(b, live);
}
TEST(Property, BoundedReplyLossAlwaysRecovers) {
    for (int s = 0; s < 1000; ++s) {
        Feed end; bool ok = simulate(s, true, 3, &end);
        ASSERT_EQ(end, Feed::LIVE) << "seed " << s;
        ASSERT_TRUE(ok) << "seed " << s;
    }
}
TEST(Property, UnboundedLossNeverWrongWhenLive) {
    for (int s = 0; s < 1000; ++s) {
        Feed end; bool ok = simulate(s, true, -1, &end);
        if (end == Feed::LIVE) ASSERT_TRUE(ok) << "seed " << s;
    }
}
TEST(Property, ControlWithoutRecoveryMismatches) {
    int bad = 0;
    for (int s = 0; s < 1000; ++s) bad += !simulate(s, false, 0, nullptr);
    EXPECT_GT(bad, 0);
}