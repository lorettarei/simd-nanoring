#pragma once
// Reference order books: deliberately slow and obviously correct.
// std::map for price levels, std::unordered_map for live orders.
// No optimizations — this is the oracle the fast books are checked against.
//
// Like real ITCH, an order's symbol is fixed by its Add; later messages for
// the order are matched by order reference.

#include "itch_messages.h"
#include "order_book.h"  // PriceLevel, for comparisons

#include <cstdint>
#include <functional>
#include <map>
#include <unordered_map>
#include <vector>

class ReferenceMarket {
public:
    void apply(const DecodedOrder& m) {
        switch (m.type) {
            case DecodedOrder::Type::Add:
                add(m.order_ref, m.stock_locate, m.side, m.price, m.shares);
                break;
            case DecodedOrder::Type::Execute:
            case DecodedOrder::Type::Cancel:
                reduce(m.order_ref, m.shares);
                break;
            case DecodedOrder::Type::Delete:
                remove(m.order_ref);
                break;
            case DecodedOrder::Type::Replace: {
                auto it = orders_.find(m.order_ref);
                if (it == orders_.end()) return;
                Order old = it->second;  // ITCH Replace keeps symbol and side
                remove(m.order_ref);
                add(m.new_order_ref, old.locate, old.side, m.price, m.shares);
                break;
            }
        }
    }

    bool has_book(uint16_t locate) const { return books_.count(locate) != 0; }
    uint32_t best_bid(uint16_t locate) const {
        auto it = books_.find(locate);
        return it == books_.end() || it->second.bids.empty() ? 0 : it->second.bids.begin()->first;
    }
    uint32_t best_ask(uint16_t locate) const {
        auto it = books_.find(locate);
        return it == books_.end() || it->second.asks.empty() ? 0 : it->second.asks.begin()->first;
    }
    size_t live_order_count() const { return orders_.size(); }
    bool has_order(uint64_t ref) const { return orders_.count(ref) != 0; }

    // Best price first, same layout as OrderBook::levels().
    std::vector<PriceLevel> levels(uint16_t locate, char side) const {
        std::vector<PriceLevel> out;
        auto it = books_.find(locate);
        if (it == books_.end()) return out;
        if (side == 'B')
            for (auto& [p, l] : it->second.bids) out.push_back({p, l.shares, l.count});
        else
            for (auto& [p, l] : it->second.asks) out.push_back({p, l.shares, l.count});
        return out;
    }

    template <typename F>
    void for_each_locate(F&& fn) const {
        for (auto& [loc, b] : books_) fn(loc);
    }

private:
    struct Order {
        uint16_t locate;
        char side;
        uint32_t price;
        uint32_t shares;
    };
    struct Level {
        uint32_t shares = 0;
        uint32_t count = 0;
    };
    struct Book {
        std::map<uint32_t, Level, std::greater<uint32_t>> bids;  // best (highest) first
        std::map<uint32_t, Level> asks;                          // best (lowest) first
    };

    std::unordered_map<uint64_t, Order> orders_;
    std::unordered_map<uint16_t, Book> books_;

    template <typename F>
    void with_side(const Order& o, F&& f) {
        Book& b = books_[o.locate];
        if (o.side == 'B') f(b.bids);
        else f(b.asks);
    }

    void add(uint64_t ref, uint16_t locate, char side, uint32_t price, uint32_t shares) {
        if (orders_.count(ref)) return;  // duplicate ref: not valid ITCH, ignore
        Order o{locate, side, price, shares};
        orders_[ref] = o;
        with_side(o, [&](auto& levels) {
            Level& l = levels[price];
            l.shares += shares;
            l.count += 1;
        });
    }

    // Execute / Cancel: remove `shares` (clamped); drop the order at 0.
    void reduce(uint64_t ref, uint32_t shares) {
        auto it = orders_.find(ref);
        if (it == orders_.end()) return;
        Order& o = it->second;
        if (shares > o.shares) shares = o.shares;
        bool gone = shares == o.shares;
        with_side(o, [&](auto& levels) {
            Level& l = levels.at(o.price);
            l.shares -= shares;
            if (gone) l.count -= 1;
            if (l.count == 0) levels.erase(o.price);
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
