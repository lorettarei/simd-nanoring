#pragma once
// Reference order book: deliberately slow and obviously correct.
// std::map for price levels, std::unordered_map for live orders.
// No optimizations — this is the oracle the fast book is checked against.

#include "itch_messages.h"
#include "order_book.h"  // PriceLevel, for comparisons

#include <cstdint>
#include <functional>
#include <map>
#include <unordered_map>
#include <vector>

class ReferenceBook {
public:
    void apply(const DecodedOrder& m) {
        switch (m.type) {
            case DecodedOrder::Type::Add:
                add(m.order_ref, m.side, m.price, m.shares);
                break;
            case DecodedOrder::Type::Execute:
                reduce(m.order_ref, m.shares);
                break;
            case DecodedOrder::Type::Delete:
                remove(m.order_ref);
                break;
            case DecodedOrder::Type::Replace: {
                auto it = orders_.find(m.order_ref);
                if (it == orders_.end()) return;
                char side = it->second.side;  // ITCH Replace keeps the side
                remove(m.order_ref);
                add(m.new_order_ref, side, m.price, m.shares);
                break;
            }
        }
    }

    uint32_t best_bid() const { return bids_.empty() ? 0 : bids_.begin()->first; }
    uint32_t best_ask() const { return asks_.empty() ? 0 : asks_.begin()->first; }
    size_t live_order_count() const { return orders_.size(); }

    // Best price first, same layout as OrderBook::levels().
    std::vector<PriceLevel> levels(char side) const {
        std::vector<PriceLevel> out;
        if (side == 'B')
            for (auto& [p, l] : bids_) out.push_back({p, l.shares, l.count});
        else
            for (auto& [p, l] : asks_) out.push_back({p, l.shares, l.count});
        return out;
    }

private:
    struct Order {
        char side;
        uint32_t price;
        uint32_t shares;
    };
    struct Level {
        uint32_t shares = 0;
        uint32_t count = 0;
    };

    std::unordered_map<uint64_t, Order> orders_;
    std::map<uint32_t, Level, std::greater<uint32_t>> bids_;  // best (highest) first
    std::map<uint32_t, Level> asks_;                          // best (lowest) first

    template <typename F>
    void with_side(char side, F&& f) {
        if (side == 'B') f(bids_);
        else f(asks_);
    }

    void add(uint64_t ref, char side, uint32_t price, uint32_t shares) {
        if (orders_.count(ref)) return;  // duplicate ref: not valid ITCH, ignore
        orders_[ref] = {side, price, shares};
        with_side(side, [&](auto& book) {
            Level& l = book[price];
            l.shares += shares;
            l.count += 1;
        });
    }

    // Execute: remove `shares` (clamped); drop the order when it reaches 0.
    void reduce(uint64_t ref, uint32_t shares) {
        auto it = orders_.find(ref);
        if (it == orders_.end()) return;
        Order& o = it->second;
        if (shares > o.shares) shares = o.shares;
        bool gone = shares == o.shares;
        with_side(o.side, [&](auto& book) {
            Level& l = book.at(o.price);
            l.shares -= shares;
            if (gone) l.count -= 1;
            if (l.count == 0) book.erase(o.price);
        });
        o.shares -= shares;
        if (gone) orders_.erase(it);
    }

    void remove(uint64_t ref) {
        auto it = orders_.find(ref);
        if (it == orders_.end()) return;
        reduce(ref, it->second.shares);
    }
};

// One ReferenceBook per symbol.
class ReferenceMarket {
public:
    void apply(const DecodedOrder& m) { books_[m.ticker_key].apply(m); }
    const ReferenceBook* get(uint64_t key) const {
        auto it = books_.find(key);
        return it == books_.end() ? nullptr : &it->second;
    }
    const std::unordered_map<uint64_t, ReferenceBook>& books() const { return books_; }

private:
    std::unordered_map<uint64_t, ReferenceBook> books_;
};
