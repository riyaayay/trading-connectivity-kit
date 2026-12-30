#include "book.hpp"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace kit {
namespace {

struct LiveOrder {
    std::string symbol;
    char side = 'B';
    std::uint32_t shares = 0;
    std::uint32_t price = 0;
};

struct SymbolLevels {
    std::map<std::uint32_t, std::uint64_t, std::greater<std::uint32_t>> bids;
    std::map<std::uint32_t, std::uint64_t> asks;
};

} // namespace

struct Book::Impl {
    std::unordered_map<std::uint64_t, LiveOrder> orders;
    std::unordered_map<std::string, SymbolLevels> levels;
    std::unordered_map<std::uint16_t, std::string> locate_to_sym;
    std::set<std::string> all_symbols;
    std::uint64_t errors = 0;
    std::uint64_t unknowns = 0;

    void add_qty(const std::string& sym, char side, std::uint32_t price, std::uint32_t shares) {
        if (shares == 0) return;
        SymbolLevels& lvl = levels[sym];
        if (side == 'B') {
            lvl.bids[price] += shares;
        } else if (side == 'S') {
            lvl.asks[price] += shares;
        }
    }

    void sub_qty(const std::string& sym, char side, std::uint32_t price, std::uint32_t shares) {
        auto sit = levels.find(sym);
        if (sit == levels.end()) return;
        if (side == 'B') {
            auto lit = sit->second.bids.find(price);
            if (lit != sit->second.bids.end()) {
                if (lit->second <= shares) sit->second.bids.erase(lit);
                else lit->second -= shares;
            }
        } else if (side == 'S') {
            auto lit = sit->second.asks.find(price);
            if (lit != sit->second.asks.end()) {
                if (lit->second <= shares) sit->second.asks.erase(lit);
                else lit->second -= shares;
            }
        }
    }

    void add_order(std::uint64_t ref, const std::string& sym, char side,
                   std::uint32_t shares, std::uint32_t price) {
        if (sym.empty()) return;
        all_symbols.insert(sym);
        if (shares == 0) return;
        orders[ref] = LiveOrder{sym, side, shares, price};
        add_qty(sym, side, price, shares);
    }

    void reduce_order(std::uint64_t ref, std::uint32_t shares) {
        auto it = orders.find(ref);
        if (it == orders.end()) {
            ++unknowns;
            return;
        }
        LiveOrder& ord = it->second;
        std::uint32_t take = shares;
        if (take > ord.shares) {
            ++errors;
            take = ord.shares;
        }
        sub_qty(ord.symbol, ord.side, ord.price, take);
        ord.shares -= take;
        if (ord.shares == 0) {
            orders.erase(it);
        }
    }

    void delete_order(std::uint64_t ref) {
        auto it = orders.find(ref);
        if (it == orders.end()) {
            ++unknowns;
            return;
        }
        const LiveOrder& ord = it->second;
        sub_qty(ord.symbol, ord.side, ord.price, ord.shares);
        orders.erase(it);
    }

    void replace_order(std::uint64_t old_ref, std::uint64_t new_ref,
                       std::uint32_t shares, std::uint32_t price) {
        auto it = orders.find(old_ref);
        if (it == orders.end()) {
            ++unknowns;
            return;
        }
        const std::string sym = it->second.symbol;
        const char side = it->second.side;
        sub_qty(sym, side, it->second.price, it->second.shares);
        orders.erase(it);
        add_order(new_ref, sym, side, shares, price);
    }

    void apply(const ItchMsg& m) {
        switch (m.type) {
            case 'R':
                if (!m.stock.empty()) {
                    locate_to_sym[m.locate] = m.stock;
                    all_symbols.insert(m.stock);
                }
                break;

            case 'A':
            case 'F': {
                std::string sym = m.stock;
                if (sym.empty()) {
                    auto it = locate_to_sym.find(m.locate);
                    if (it != locate_to_sym.end()) sym = it->second;
                }
                add_order(m.ref, sym, m.side, m.shares, m.price);
                break;
            }

            case 'E':
            case 'C':
            case 'X':
                reduce_order(m.ref, m.shares);
                break;

            case 'D':
                delete_order(m.ref);
                break;

            case 'U':
                replace_order(m.ref, m.new_ref, m.shares, m.price);
                break;

            default:
                break;
        }
    }

    Top top(const std::string& symbol) const {
        Top t;
        auto it = levels.find(symbol);
        if (it == levels.end()) return t;
        if (!it->second.bids.empty()) {
            t.bid_px = it->second.bids.begin()->first;
            t.bid_qty = static_cast<std::uint32_t>(
                std::min<std::uint64_t>(it->second.bids.begin()->second, 0xFFFFFFFFull));
        }
        if (!it->second.asks.empty()) {
            t.ask_px = it->second.asks.begin()->first;
            t.ask_qty = static_cast<std::uint32_t>(
                std::min<std::uint64_t>(it->second.asks.begin()->second, 0xFFFFFFFFull));
        }
        return t;
    }
};

Book::Book() : p_(std::make_unique<Impl>()) {}
Book::~Book() = default;

void Book::apply(const ItchMsg& m) { p_->apply(m); }
Top Book::top(const std::string& symbol) const { return p_->top(symbol); }

std::vector<std::string> Book::symbols() const {
    return std::vector<std::string>(p_->all_symbols.begin(), p_->all_symbols.end());
}

std::uint64_t Book::book_errors() const { return p_->errors; }
std::uint64_t Book::unknown_refs() const { return p_->unknowns; }

} // namespace kit
