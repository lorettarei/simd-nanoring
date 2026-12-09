#pragma once
#include "itch_messages.h"
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

// A compact price level in the book
struct PriceLevel {
    uint32_t price = 0;
    uint32_t total_shares = 0;
    uint32_t order_count = 0;
};

// Per-order tracking for cancel/execute/replace
struct LiveOrder {
    uint64_t order_ref;
    uint32_t price;
    uint32_t remaining_shares;
    uint16_t locate;          // which symbol's book this order rests in
    char side;
    bool occupied = false;
};
static_assert(sizeof(LiveOrder) == 24, "LiveOrder should stay 24 bytes");

// Open-addressing hash map with linear probing.
// All entries stored inline in one contiguous allocation — no heap nodes,
// no pointer chasing. Typical lookup: 1 cache miss (vs 3+ for std::unordered_map).
//
// Deletion uses backward shift (no tombstones): after removing an entry, any
// later entry in the same probe run that could live earlier is moved back
// into the hole. Probe runs therefore stay as short as the live load factor
// allows, no matter how much insert/erase churn the map has seen.
class FlatOrderMap {
public:
    static constexpr size_t DEFAULT_CAPACITY = 1 << 20; // 1M slots (~24MB), used by active books
    static constexpr size_t INITIAL_CAPACITY = 16;      // until reserve() / growth

    // Starts tiny so that idle books (most of a shard's 512 slots) cost
    // ~400 bytes instead of 24MB. Active books call reserve() up front.
    FlatOrderMap() : capacity_(INITIAL_CAPACITY), mask_(capacity_ - 1), size_(0) {
        slots_.resize(capacity_);
    }

    // Grow to at least `min_capacity` slots (rounded up to a power of 2).
    void reserve(size_t min_capacity) {
        size_t cap = capacity_;
        while (cap < min_capacity) cap *= 2;
        if (cap != capacity_) rehash_to(cap);
    }

    size_t capacity() const { return capacity_; }
    size_t size() const { return size_; }

    LiveOrder* find(uint64_t order_ref) {
        size_t idx = hash(order_ref) & mask_;
        for (;;) {  // terminates: load factor < 75% guarantees an empty slot
            LiveOrder& slot = slots_[idx];
            if (!slot.occupied) return nullptr;
            if (slot.order_ref == order_ref) return &slot;
            idx = (idx + 1) & mask_;
        }
    }

    void insert(uint64_t order_ref, const LiveOrder& order) {
        if ((size_ + 1) * 4 > capacity_ * 3) rehash_to(capacity_ * 2);
        size_t idx = hash(order_ref) & mask_;
        for (;;) {
            LiveOrder& slot = slots_[idx];
            if (!slot.occupied || slot.order_ref == order_ref) {
                if (!slot.occupied) size_++;
                slot = order;
                slot.order_ref = order_ref;
                slot.occupied = true;
                return;
            }
            idx = (idx + 1) & mask_;
        }
    }

    void erase(uint64_t order_ref) {
        size_t hole = hash(order_ref) & mask_;
        for (;;) {
            if (!slots_[hole].occupied) return;  // not present
            if (slots_[hole].order_ref == order_ref) break;
            hole = (hole + 1) & mask_;
        }
        size_--;
        // Backward shift: walk the rest of the run; an entry may move into the
        // hole only if its home slot is not cyclically inside (hole, j].
        size_t j = hole;
        for (;;) {
            j = (j + 1) & mask_;
            if (!slots_[j].occupied) break;
            size_t home = hash(slots_[j].order_ref) & mask_;
            bool stays = (hole <= j) ? (hole < home && home <= j) : (hole < home || home <= j);
            if (stays) continue;
            slots_[hole] = slots_[j];
            hole = j;
        }
        slots_[hole].occupied = false;
    }

    // Public so tests can construct deliberate collisions.
    static inline size_t hash(uint64_t key) {
        key ^= key >> 33;
        key *= 0xff51afd7ed558ccdULL;
        key ^= key >> 33;
        key *= 0xc4ceb9fe1a85ec53ULL;
        key ^= key >> 33;
        return static_cast<size_t>(key);
    }

private:
    void rehash_to(size_t new_cap) {
        std::vector<LiveOrder> new_slots(new_cap);
        size_t new_mask = new_cap - 1;

        for (size_t i = 0; i < capacity_; i++) {
            if (slots_[i].occupied) {
                size_t idx = hash(slots_[i].order_ref) & new_mask;
                while (new_slots[idx].occupied) idx = (idx + 1) & new_mask;
                new_slots[idx] = slots_[i];
            }
        }
        slots_ = std::move(new_slots);
        capacity_ = new_cap;
        mask_ = new_mask;
    }

    std::vector<LiveOrder> slots_;
    size_t capacity_;
    size_t mask_;
    size_t size_;
};

// One symbol's aggregated book: sorted price levels and BBO. It does not
// track individual orders — the shard's order map does that.
class OrderBook {
public:
    // Levels are a sorted vector, best price first. The initial reservation
    // covers typical depth; deeper books grow instead of dropping levels.
    static constexpr size_t RESERVED_LEVELS = 64;

    OrderBook() {
        bids_.reserve(RESERVED_LEVELS);
        asks_.reserve(RESERVED_LEVELS);
    }

    void add(char side, uint32_t price, uint32_t shares) {
        if (side == 'B') add_to_levels(bids_, price, shares, true);
        else add_to_levels(asks_, price, shares, false);
    }

    // Take `shares` out of the level at `price`. `order_done` means the order
    // itself leaves the book (full fill, delete, replace).
    void reduce(char side, uint32_t price, uint32_t shares, bool order_done) {
        if (side == 'B') remove_from_levels(bids_, price, shares, order_done, true);
        else remove_from_levels(asks_, price, shares, order_done, false);
    }

    uint32_t best_bid() const { return bids_.empty() ? 0 : bids_[0].price; }
    uint32_t best_ask() const { return asks_.empty() ? 0 : asks_[0].price; }
    size_t bid_depth() const { return bids_.size(); }
    size_t ask_depth() const { return asks_.size(); }

    // Snapshot of one side, best price first.
    const std::vector<PriceLevel>& levels(char side) const { return side == 'B' ? bids_ : asks_; }

private:
    std::vector<PriceLevel> bids_;  // descending: best bid first
    std::vector<PriceLevel> asks_;  // ascending: best ask first

    // Returns index where price is found, or insertion point encoded as -(pos + 1).
    static std::ptrdiff_t binary_find(const std::vector<PriceLevel>& levels, uint32_t price,
                                      bool descending) {
        std::ptrdiff_t lo = 0, hi = static_cast<std::ptrdiff_t>(levels.size()) - 1;
        while (lo <= hi) {
            std::ptrdiff_t mid = (lo + hi) >> 1;
            if (levels[mid].price == price) return mid;
            bool go_right = descending ? (levels[mid].price > price) : (levels[mid].price < price);
            if (go_right) lo = mid + 1;
            else hi = mid - 1;
        }
        return -(lo + 1);
    }

    static void add_to_levels(std::vector<PriceLevel>& levels, uint32_t price, uint32_t shares,
                              bool descending) {
        std::ptrdiff_t idx = binary_find(levels, price, descending);
        if (idx >= 0) {
            levels[idx].total_shares += shares;
            levels[idx].order_count++;
            return;
        }
        levels.insert(levels.begin() + (-(idx + 1)), PriceLevel{price, shares, 1});
    }

    static void remove_from_levels(std::vector<PriceLevel>& levels, uint32_t price, uint32_t shares,
                                   bool order_done, bool descending) {
        std::ptrdiff_t idx = binary_find(levels, price, descending);
        if (idx < 0) return;
        PriceLevel& lv = levels[static_cast<size_t>(idx)];
        lv.total_shares -= shares;
        if (order_done) lv.order_count--;
        if (lv.order_count == 0) levels.erase(levels.begin() + idx);
    }
};

// All books owned by one shard (one thread), keyed by ITCH stock_locate, plus
// a single order map for every live order in those books. ITCH order
// references are unique for the whole day, so one map per shard suffices —
// and memory scales with live orders, not with the number of symbols.
class ShardedBookManager {
public:
    static constexpr size_t NUM_LOCATES = 1 << 16;
    static constexpr size_t DEFAULT_ORDER_CAPACITY = 1 << 20;

    struct Stats {
        uint64_t adds = 0, executes = 0, cancels = 0, deletes = 0, replaces = 0;
        uint64_t unknown_ref = 0;      // reduce/delete/replace for an order not in the book
        uint64_t overfill = 0;         // reduce larger than the order's remaining shares
        uint64_t locate_mismatch = 0;  // message locate != the order's locate
    };

    explicit ShardedBookManager(size_t order_capacity = DEFAULT_ORDER_CAPACITY)
        : book_index_(NUM_LOCATES, NO_BOOK) {
        orders_.reserve(order_capacity);
    }

    void apply(const DecodedOrder& m) {
        total_messages_++;
        switch (m.type) {
            case DecodedOrder::Type::Add:
                stats_.adds++;
                add_order(m.order_ref, m.stock_locate, m.side, m.price, m.shares);
                break;
            case DecodedOrder::Type::Execute:
                stats_.executes++;
                reduce_order(m, m.shares);
                break;
            case DecodedOrder::Type::Cancel:
                stats_.cancels++;
                reduce_order(m, m.shares);
                break;
            case DecodedOrder::Type::Delete:
                stats_.deletes++;
                reduce_order(m, UINT32_MAX);
                break;
            case DecodedOrder::Type::Replace: {
                stats_.replaces++;
                LiveOrder* lo = lookup(m);
                if (!lo) return;
                char side = lo->side;
                uint16_t locate = lo->locate;
                book_at(locate).reduce(side, lo->price, lo->remaining_shares, true);
                orders_.erase(m.order_ref);
                add_order(m.new_order_ref, locate, side, m.price, m.shares);
                break;
            }
        }
    }

    // Create the book for `locate` ahead of time (e.g. on the ITCH Stock
    // Directory message) so it exists before the first order arrives.
    void register_symbol(uint16_t locate) { (void)book_at(locate); }

    const OrderBook* get_book(uint16_t locate) const {
        int32_t i = book_index_[locate];
        return i == NO_BOOK ? nullptr : &books_[static_cast<size_t>(i)];
    }

    // fn(locate, const OrderBook&) for every symbol this shard owns.
    template <typename F>
    void for_each_book(F&& fn) const {
        for (size_t i = 0; i < books_.size(); i++) fn(book_locate_[i], books_[i]);
    }

    size_t total_messages() const { return total_messages_; }
    size_t symbol_count() const { return books_.size(); }
    size_t live_order_count() const { return orders_.size(); }
    const Stats& stats() const { return stats_; }

private:
    static constexpr int32_t NO_BOOK = -1;

    FlatOrderMap orders_;
    std::vector<OrderBook> books_;           // dense: only symbols this shard has seen
    std::vector<uint16_t> book_locate_;      // books_[i] belongs to book_locate_[i]
    std::vector<int32_t> book_index_;        // locate -> index into books_, or NO_BOOK
    size_t total_messages_ = 0;
    Stats stats_;

    OrderBook& book_at(uint16_t locate) {
        int32_t& i = book_index_[locate];
        if (i == NO_BOOK) {
            i = static_cast<int32_t>(books_.size());
            books_.emplace_back();
            book_locate_.push_back(locate);
        }
        return books_[static_cast<size_t>(i)];
    }

    void add_order(uint64_t ref, uint16_t locate, char side, uint32_t price, uint32_t shares) {
        orders_.insert(ref, LiveOrder{ref, price, shares, locate, side, true});
        book_at(locate).add(side, price, shares);
    }

    LiveOrder* lookup(const DecodedOrder& m) {
        LiveOrder* lo = orders_.find(m.order_ref);
        if (!lo) {
            stats_.unknown_ref++;
            return nullptr;
        }
        if (lo->locate != m.stock_locate) stats_.locate_mismatch++;
        return lo;
    }

    // Execute / Cancel / Delete (Delete passes UINT32_MAX = everything).
    void reduce_order(const DecodedOrder& m, uint32_t shares) {
        LiveOrder* lo = lookup(m);
        if (!lo) return;
        if (shares > lo->remaining_shares) {
            if (shares != UINT32_MAX) stats_.overfill++;
            shares = lo->remaining_shares;
        }
        bool done = shares == lo->remaining_shares;
        book_at(lo->locate).reduce(lo->side, lo->price, shares, done);
        lo->remaining_shares -= shares;
        if (done) orders_.erase(m.order_ref);
    }
};
